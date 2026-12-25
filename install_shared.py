"""Shared paths, locking, and audio recovery for Frame Mic Tuner setup."""

from contextlib import contextmanager
import fcntl
import json
import math
import os
from pathlib import Path
import re
import shlex
import shutil
import signal
import stat
import subprocess
import sys
import time


APP = "frame-mic-tuner"
RELEASE_MANIFEST = ".frame-mic-tuner-release"
PANEL_PREVIEW_FILES = tuple(f"docs/panel-{language}-{tab}.png"
                            for language in ("en", "sc") for tab in ("quick", "fine"))
SHARED_MODULE = "install_shared.py"
PANEL = f"{APP}.service"
FILTER = f"{APP}-denoise.service"
FILTER_CONFIG = "frame-mic-denoise.conf"
FILTER_COMPAT_CONFIG = "frame-mic-denoise-compat.conf"
NOISE_MODE_KEY = "frame-mic.noise-mode"
NOISE_TRIAL_KEY = "frame-mic.noise-trial"
NOISE_DEFERRED_KEY = "frame-mic.noise-deferred"
DENOISE_PLUGINS = {
    "frame-mic-denoise.so": ("@PLUGIN_PATH@", "frame_mic_denoise_capture"),
    "frame-mic-fft-v2.so": ("@FFT_V2_PATH@", "frame_mic_fft_v2_capture"),
    "frame-mic-xiphrnn.so": ("@XIPHRNN_PATH@", "frame_mic_xiphrnn_capture"),
    "frame-mic-fft-v3.so": ("@FFT_V3_PATH@", "frame_mic_fft_v3_capture"),
    "frame-mic-live-noise.so": ("@LIVE_NOISE_PATH@", "frame_mic_live_noise_capture"),
}
UPDATE = f"{APP}-update.service"
WIREPLUMBER = "wireplumber.service"
UNIT_TARGETS = {PANEL: ("steamvr.service",), FILTER: ("pipewire.service", WIREPLUMBER)}
LEGACY_FILTER_WANTS = f"steamvr.service.wants/{FILTER}"
TRACKER_GUARD = f"systemd/user/{WIREPLUMBER}.d/90-frame-mic-guard.conf"
TRACKER_FEATURE = "custom.frame-mic-tracker"
TRACKER_READY = "frame-mic.tracker-ready"
PLAYBACK_POLICY = "91-frame-mic-tuner-playback.conf"
STEAMOS_FILTERS = "steamos-filters"
FRAME_MIC = "alsa_loopback_device.alsa_input.platform-sound.HiFi__Mic__source"
VAD_CONTROLS = ("noise_suppressor_mono:VAD Threshold (%)", "noise_suppressor_mono:VAD Grace Period (ms)")
NATIVE_POLICY = "# Frame Mic Tuner is using the SteamOS microphone tracker.\n"


class OperationError(Exception):
    pass


def log(message):
    print(f"[{APP}] {message}", flush=True)


def run(*args, check=True, timeout=15):
    env = {**os.environ, "LC_ALL": "C"}
    # Install, recovery and uninstall must see the same nodes as the panel.
    if args[0] == "wpctl" or os.path.basename(args[0]).startswith("pw-"):
        env["PIPEWIRE_REMOTE"] = "[pipewire-0-manager,pipewire-0]"
    try:
        result = subprocess.run(args, text=True, errors="replace", capture_output=True,
                                stdin=subprocess.DEVNULL, timeout=timeout,
                                env=env)
    except (OSError, subprocess.TimeoutExpired) as exc:
        raise OperationError(f"{shlex.join(args)}: {exc}") from exc
    if check and result.returncode:
        detail = result.stderr.strip() or result.stdout.strip() or f"exit {result.returncode}"
        raise OperationError(f"{shlex.join(args)}: {detail}")
    return result


def systemctl(*args, **kwargs):
    return run("systemctl", "--user", *args, **kwargs)


def systemd_environment(text):
    return dict(item.split("=", 1) for item in shlex.split(text) if "=" in item)


def xdg(env, name, fallback):
    path = Path(env.get(name) or fallback)
    return path.resolve() if path.is_absolute() else Path(fallback).resolve()


def locations(env, home):
    return {
        "config": xdg(env, "XDG_CONFIG_HOME", home / ".config"),
        "data": xdg(env, "XDG_DATA_HOME", home / ".local/share"),
        "cache": xdg(env, "XDG_CACHE_HOME", home / ".cache"),
        "runtime": xdg(env, "XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}"),
        "wp_state": xdg(env, "WIREPLUMBER_STATE_DIR",
                        xdg(env, "XDG_STATE_HOME", home / ".local/state") / "wireplumber"),
    }


def user_paths():
    if sys.platform != "linux" or os.getuid() == 0:
        raise OperationError("Run this on SteamOS as the user who installed Frame Mic Tuner, without sudo.")
    home = Path.home().resolve()
    return home, locations(os.environ, home), home / ".local/state" / APP / "restore.json"


def present(path):
    return os.path.lexists(path)


def sync_dir(path):
    fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def durable_mkdir(path, mode=0o777):
    if not path.is_dir():
        durable_mkdir(path.parent)
        path.mkdir(mode=mode, exist_ok=True)
        sync_dir(path.parent)


def install_tmp(path):
    return path.with_name(f".{path.name}.{APP}.tmp")


def atomic_write(path, text, mode=0o600):
    # The fixed, app-specific staging path can also be removed after an abrupt shutdown.
    staging = install_tmp(path)
    staging.unlink(missing_ok=True)
    fd = os.open(staging, os.O_WRONLY | os.O_CREAT | os.O_EXCL, mode)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as output:
            output.write(text)
            output.flush()
            os.fsync(output.fileno())
        staging.replace(path)
        sync_dir(path.parent)
    finally:
        staging.unlink(missing_ok=True)


def write_state(path, state):
    durable_mkdir(path.parent, mode=0o700)
    if path.parent.is_symlink():
        raise OperationError(f"Unexpected symlink for recovery directory: {path.parent}")
    atomic_write(path, json.dumps(state, ensure_ascii=False, allow_nan=False) + "\n")


def read_state(path):
    if not present(path):
        return None
    if path.is_symlink() or not path.is_file():
        raise OperationError(f"Unexpected recovery file type: {path}")
    state = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(state, dict) or state.get("version") != 1:
        raise OperationError(f"Unrecognized recovery file: {path}")
    return state


@contextmanager
def operation_lock(home, wait=0):
    # Use an existing, stable inode so install and uninstall can exclude each other
    # without leaving a lock file or racing a waiter when it is deleted.
    fd = os.open(home, os.O_RDONLY | os.O_DIRECTORY)
    try:
        deadline = time.monotonic() + wait
        while True:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except BlockingIOError as exc:
                if time.monotonic() >= deadline:
                    raise OperationError("Another install, update, audio change or uninstall is running.") from exc
                time.sleep(0.1)
        yield
    finally:
        os.close(fd)


def graph():
    objects = json.loads(run("pw-dump", timeout=5).stdout)
    if not isinstance(objects, list):
        raise OperationError("PipeWire returned an invalid graph.")
    return objects


def metadata_entries(objects, name):
    for obj in objects:
        if obj.get("props", {}).get("metadata.name") == name:
            return obj.get("metadata") or []
    return None


def metadata(objects, name):
    entries = metadata_entries(objects, name)
    if entries is None:
        return None
    return {entry["key"]: entry.get("value") for entry in entries if entry.get("subject") == 0}


def metadata_object_present(objects, name):
    if metadata_entries(objects, name) is not None:
        return True
    # pw-dump can omit registered metadata objects that have no entries.
    listing = run("pw-metadata", "--list", timeout=2).stdout
    entry = re.compile(rf'Found "{re.escape(name)}" metadata [0-9]+')
    return any(entry.fullmatch(line.strip()) for line in listing.splitlines())


def node_props(obj):
    return (obj.get("info") or {}).get("props") or {}


def microphone(objects, name):
    for obj in objects:
        props = node_props(obj)
        if props.get("node.name") == name and props.get("media.class") == "Audio/Source":
            return obj
    return None


def vad_params(objects):
    for obj in objects:
        if node_props(obj).get("node.name") != "ns_capture":
            continue
        controls = {}
        for prop in (obj["info"].get("params") or {}).get("Props", []):
            pairs = iter(prop.get("params", []))
            controls.update(zip(pairs, pairs))
        values = [controls.get(key) for key in VAD_CONTROLS]
        if all(type(value) in (int, float) and math.isfinite(value) for value in values):
            return obj["id"], values
    return None, None


def make_state(legacy, objects=None):
    vad = vad_params(objects)[1] if objects is not None else None
    state = {"version": 1, "legacy": legacy, "roots": [], "releases": [], "builds": [], "mutes": {},
             "extra_configs": [], "vad": vad, "audio_reloaded": False, "uninstalling": False}
    if objects is not None:
        state["stock_filter_metadata"] = metadata(objects, STEAMOS_FILTERS) is not None
    return state


def wp_dropin(config):
    return config / "wireplumber/wireplumber.conf.d/90-frame-mic.conf"


def wp_playback_dropin(config):
    return wp_dropin(config).with_name(PLAYBACK_POLICY)


def check_playback_fragment(path):
    if not present(path):
        return
    if path.is_file():
        with path.open(encoding="utf-8") as fragment:
            if fragment.readline().rstrip("\n") == "# Frame Mic Tuner playback state policy":
                return
    elif path.is_symlink() and path.readlink().parts[-2:] == ("current", PLAYBACK_POLICY) and not path.exists():
        # An interrupted install can publish the link before activating its release.
        return
    raise OperationError(f"Existing WirePlumber fragment belongs to another configuration: {path}")


def tracker_filter_nodes(objects):
    return [obj for obj in objects if (props := node_props(obj))
            and props.get("steamos.mic_filter") in (True, "true")
            and props.get("filter.smart") in (True, "true")]


def tracker_graph_compatible(objects):
    filters = {node_props(obj).get("node.name") for obj in tracker_filter_nodes(objects)}
    has_fallback_source = "echo_cancel_fallback_source" in filters
    has_fallback_sink = "echo_cancel_fallback_sink" in filters
    standard_filters = {"eq_source", "echo_cancel_source", "echo_cancel_sink", "ns_source"}
    legacy_dsp = not has_fallback_source and "dsp_source" in filters
    return (metadata(objects, "default") is not None
            and microphone(objects, FRAME_MIC) is not None
            and has_fallback_source == has_fallback_sink
            and (standard_filters <= filters or legacy_dsp))


def tracker_ready(objects, pid=None):
    for obj in objects:
        if obj.get("type") != "PipeWire:Interface:Client":
            continue
        props = node_props(obj)
        owner = str(props.get("application.process.id"))
        if props.get(TRACKER_READY) in (True, "true") and (pid is None or owner == pid):
            return True
    return False


def own_tracker_fragment(path):
    text = path.read_text(encoding="utf-8")
    return TRACKER_FEATURE in text or text == NATIVE_POLICY


def check_tracker_fragment(path):
    if path.is_file() and not own_tracker_fragment(path):
        raise OperationError(f"Existing WirePlumber fragment belongs to another configuration: {path}")


def release_destinations(home, paths):
    data = paths["data"]
    destinations = {
        APP: home / ".local/bin" / APP,
        f"{APP}-uninstall": home / ".local/bin" / f"{APP}-uninstall",
        f"{APP}.desktop": data / f"applications/{APP}.desktop",
        "frame-update.sh": data / APP / "frame-update.sh",
        **{name: home / ".local/lib" / APP / name for name in DENOISE_PLUGINS},
        **{name: data / APP / name for name in (FILTER_CONFIG, FILTER_COMPAT_CONFIG)},
        "frame-mic-tracker.lua": data / "wireplumber/scripts/frame-mic-tracker.lua",
        "90-frame-mic.conf": wp_dropin(paths["config"]),
        PLAYBACK_POLICY: wp_playback_dropin(paths["config"]),
    }
    for size in (48, 128, 256):
        destinations[f"{APP}-{size}.png"] = data / f"icons/hicolor/{size}x{size}/apps/{APP}.png"
    return destinations


def remove(path, tree=False):
    if not present(path):
        return
    info = path.lstat()
    if info.st_uid != os.getuid():
        raise OperationError(f"Path is not owned by the installing user: {path}")
    if tree and stat.S_ISDIR(info.st_mode):
        shutil.rmtree(path)
    else:
        path.unlink()
    log(f"Removed {path}")


def wait_for_graph(predicate, description, timeout=18):
    deadline = time.monotonic() + timeout
    detail = ""
    while time.monotonic() < deadline:
        try:
            objects = graph()
            if predicate(objects):
                return objects
        except (OperationError, ValueError) as exc:
            detail = f" ({exc})"
        time.sleep(0.25)
    raise OperationError(f"Could not verify {description}{detail}")


def refresh_desktop(roots):
    for data in sorted(roots):
        applications = data / "applications"
        icons = data / "icons/hicolor"
        if shutil.which("update-desktop-database") and applications.is_dir():
            run("update-desktop-database", str(applications))
        if shutil.which("gtk-update-icon-cache") and (icons / "index.theme").is_file():
            run("gtk-update-icon-cache", "-f", "-q", str(icons))


def release_files(directory):
    manifest = directory / RELEASE_MANIFEST
    if not present(manifest):
        return set()
    if manifest.is_symlink() or manifest.stat().st_uid != os.getuid():
        raise OperationError(f"Unexpected release manifest: {manifest}")
    names = {Path(name) for name in manifest.read_text(encoding="utf-8").splitlines()}
    # Keep install.py in the allowlist for cleanup of older extracted releases.
    root_files = {APP, *DENOISE_PLUGINS, "install.sh", "apply_release.py", "install.py",
                  "uninstall.py", SHARED_MODULE,
                  "README.md", "README.sc.md", "LICENSE", "THIRD_PARTY_LICENSES.md", "CHANGELOG.md"}
    nested_files = {*PANEL_PREVIEW_FILES, "assets/app-icon.png", "vendor/frame-updater/frame-update.sh",
                    "third_party/openvr/LICENSE", "third_party/rnnoise/COPYING"}
    if not {Path("install.sh"), Path("uninstall.py"), Path(APP)} <= names:
        raise OperationError(f"Incomplete release manifest: {manifest}")
    for name in names:
        if not name.parts or name.is_absolute() or ".." in name.parts or not (
                name.as_posix() in root_files or name.parts[0] == "contrib" or name.as_posix() in nested_files):
            raise OperationError(f"Unexpected release path: {name}")
        if (directory / name).parent.resolve() != (directory / name).parent:
            raise OperationError(f"Unexpected symlink in extracted release: {name}")
    return {directory / name for name in names}


def run_cli(main):
    def interrupted(_signal, _frame):
        raise KeyboardInterrupt

    signal.signal(signal.SIGTERM, interrupted)
    signal.signal(signal.SIGHUP, interrupted)
    try:
        sys.exit(main())
    except (OperationError, OSError, ValueError, KeyError, TypeError,
            KeyboardInterrupt, subprocess.CalledProcessError) as error:
        log(f"Stopped: {error or 'interrupted'}. You can retry the operation.")
        sys.exit(1)
