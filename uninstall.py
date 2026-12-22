#!/usr/bin/env python3
"""Remove Frame Mic Tuner and restore the audio preferences it changed."""

import argparse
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
PANEL = f"{APP}.service"
FILTER = f"{APP}-denoise.service"
UPDATE = f"{APP}-update.service"
UNITS = (PANEL, FILTER, UPDATE)
WIREPLUMBER = "wireplumber.service"
TRACKER_GUARD = f"systemd/user/{WIREPLUMBER}.d/90-frame-mic-guard.conf"
TRACKER_FEATURE = "custom.frame-mic-tracker"
TRACKER_READY = "frame-mic.tracker-ready"
FRAME_MIC = "alsa_loopback_device.alsa_input.platform-sound.HiFi__Mic__source"
VALVE_TRACKER = Path("/etc/wireplumber/scripts/microphone-tracker.lua")
PIPEWIRE = "pipewire.service"
PIPEWIRE_PULSE = "pipewire-pulse.service"
SETTINGS = {f"frame-mic.{key}" for key in ("echo-cancel", "noise-suppression", "steady-noise", "auto-gain")}
STREAM_STATE_FILES = ("stream-properties", "stream-props", "stream-target")
VAD_CONTROLS = ("noise_suppressor_mono:VAD Threshold (%)", "noise_suppressor_mono:VAD Grace Period (ms)")


class UninstallError(Exception):
    pass


def log(message):
    print(f"[{APP}] {message}", flush=True)


def run(*args, check=True, timeout=15):
    try:
        result = subprocess.run(args, text=True, errors="replace", capture_output=True,
                                stdin=subprocess.DEVNULL, timeout=timeout,
                                env={**os.environ, "LC_ALL": "C"})
    except (OSError, subprocess.TimeoutExpired) as exc:
        raise UninstallError(f"{shlex.join(args)}: {exc}") from exc
    if check and result.returncode:
        detail = result.stderr.strip() or result.stdout.strip() or f"exit {result.returncode}"
        raise UninstallError(f"{shlex.join(args)}: {detail}")
    return result


def systemctl(*args, **kwargs):
    return run("systemctl", "--user", *args, **kwargs)


def environment(text):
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


def present(path):
    return os.path.lexists(path)


def atomic_write(path, text, mode=0o600):
    # The fixed, app-specific staging path can also be removed after an abrupt shutdown.
    staging = path.with_name(f".{path.name}.{APP}.tmp")
    staging.unlink(missing_ok=True)
    fd = os.open(staging, os.O_WRONLY | os.O_CREAT | os.O_EXCL, mode)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as output:
            output.write(text)
            output.flush()
            os.fsync(output.fileno())
        staging.replace(path)
        fd = os.open(path.parent, os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)
    finally:
        staging.unlink(missing_ok=True)


def write_state(path, state):
    path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    if path.parent.is_symlink():
        raise UninstallError(f"Unexpected symlink for recovery directory: {path.parent}")
    atomic_write(path, json.dumps(state, ensure_ascii=False, allow_nan=False) + "\n")


def read_state(path):
    if not present(path):
        return None
    if path.is_symlink() or not path.is_file():
        raise UninstallError(f"Unexpected recovery file type: {path}")
    state = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(state, dict) or state.get("version") != 1:
        raise UninstallError(f"Unrecognized recovery file: {path}")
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
                    raise UninstallError("Another install, update, audio change or uninstall is running.") from exc
                time.sleep(0.1)
        yield
    finally:
        os.close(fd)


def graph():
    objects = json.loads(run("pw-dump", timeout=5).stdout)
    if not isinstance(objects, list):
        raise UninstallError("PipeWire returned an invalid graph.")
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


def node_name(value):
    if isinstance(value, str):
        value = json.loads(value)
    if isinstance(value, dict) and isinstance(value.get("name"), str) and value["name"]:
        return value["name"]
    return None


def default_metadata(objects):
    values = metadata(objects, "default")
    if values is None:
        raise UninstallError("WirePlumber has not published default audio metadata.")
    return values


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


def mute_value(device):
    result = run("wpctl", "get-volume", str(device), timeout=5).stdout.strip()
    if not result.startswith("Volume:"):
        raise UninstallError(f"Cannot read mute for audio node {device}: {result}")
    return "[MUTED]" in result


def make_state(legacy, objects=None):
    vad = vad_params(objects)[1] if objects is not None else None
    return {"version": 1, "legacy": legacy, "roots": [], "releases": [], "builds": [], "mutes": {},
            "extra_configs": [], "vad": vad, "audio_reloaded": False, "uninstalling": False}


def prepare_install(path, paths, source):
    state = read_state(path)
    if state is not None and state["uninstalling"]:
        raise UninstallError("Uninstall recovery is pending. Finish uninstalling before installing again.")
    if state is None:
        dropin = wp_dropin(paths["config"])
        legacy = present(dropin)
        if legacy and TRACKER_FEATURE not in dropin.read_text(encoding="utf-8"):
            raise UninstallError(f"Existing WirePlumber fragment belongs to another configuration: {dropin}")
        # Upgrading an old release must never claim the already modified settings are original.
        objects = None if legacy else wait_for_graph(lambda graph: metadata(graph, "default") is not None,
                                                      "pre-install audio preferences")
        state = make_state(legacy, objects)
    roots = {name: str(value) for name, value in paths.items()}
    if roots not in state["roots"]:
        state["roots"].append(roots)
    if release_files(source) and str(source) not in state["releases"]:
        state["releases"].append(str(source))
    build = source / "build"
    if (source / "CMakeLists.txt").is_file() and not present(build) and str(build) not in state["builds"]:
        state["builds"].append(str(build))
    write_state(path, state)


def record_config(state_path, config):
    state = read_state(state_path)
    if state is None or state["uninstalling"]:
        raise UninstallError("No active installation for recording the configuration file.")
    config = config.parent.resolve() / config.name
    # A pre-existing custom config belongs to the caller. Record only paths created by the app.
    if not present(config) and str(config) not in state["extra_configs"]:
        state["extra_configs"].append(str(config))
        write_state(state_path, state)


def mute_state_key(objects, node):
    props = node_props(node)
    # WirePlumber's mixer writes either the active device Route or the node's Props.
    device = next((obj for obj in objects if obj.get("type") == "PipeWire:Interface:Device"
                   and str(obj.get("id")) == str(props.get("device.id"))), None)
    if device and "card.profile.device" in props:
        name = node_props(device).get("device.name")
        routes = (device["info"].get("params") or {}).get("Route", [])
        matching = [route for route in routes if str(route.get("device")) == str(props["card.profile.device"])
                    and str(route.get("direction", "")).lower() == "input"
                    and isinstance((route.get("props") or {}).get("mute"), bool)
                    and isinstance(route["props"].get("channelVolumes"), list) and route.get("name")]
        if name and len(matching) == 1:
            return "default-routes", f"{name}:input:{matching[0]['name']}"
        if matching or routes:
            return None, None
    # A named source can store its mixer state as stream properties. A generic media/app
    # name may be shared by multiple sources, so only use it when WirePlumber keys by node.name.
    if props.get("node.name") and not any(props.get(key) for key in (
            "media.role", "application.id", "application.name", "media.name", "state.stream-key")):
        return "stream-props", f"Audio/Source:node.name:{props['node.name']}"
    return None, None


def change_mute(path, muted):
    state = read_state(path)
    if state is None:
        raise UninstallError("The audio recovery record is missing. Re-run install.sh before changing system audio.")
    if state["uninstalling"]:
        raise UninstallError("The program is being uninstalled.")
    objects = graph()
    name = node_name(default_metadata(objects).get("default.audio.source"))
    node = microphone(objects, name) if name else None
    if node is None:
        raise UninstallError("The default microphone is unavailable.")
    current = mute_value(node["id"])
    if current == muted:
        return
    filename, key = mute_state_key(objects, node)
    identity = f"{filename}:{key}" if key else name
    previous = state["mutes"].get(identity)
    before = previous["before"] if isinstance(previous, dict) and previous["applied"] == current else current
    state["mutes"][identity] = {"name": name, "file": filename, "key": key, "before": before, "applied": muted}
    write_state(path, state)
    run("wpctl", "set-mute", str(node["id"]), "1" if muted else "0", timeout=5)


def wp_dropin(config):
    return config / "wireplumber/wireplumber.conf.d/90-frame-mic.conf"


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
    return (metadata(objects, "filters") is not None
            and metadata(objects, "default") is not None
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


def configure_tracker(source, paths):
    fragment = wp_dropin(paths["config"])
    guard = paths["config"] / TRACKER_GUARD
    previous = fragment.read_text(encoding="utf-8") if present(fragment) else None
    if previous is not None and TRACKER_FEATURE not in previous:
        raise UninstallError(f"Existing WirePlumber fragment belongs to another configuration: {fragment}")

    try:
        if not VALVE_TRACKER.is_file():
            raise UninstallError("Valve's microphone tracker was not found")
        wait_for_graph(tracker_graph_compatible, "the Steam Frame microphone filter layout", timeout=5)
        # Replace only the app-owned fragment. Escape the absolute path for systemd, including specifiers.
        escaped = json.dumps(str(fragment), ensure_ascii=False)[1:-1].replace("%", "%%")
        guard_text = (source / guard.name).read_text(encoding="utf-8").replace("@FRAGMENT@", escaped)
        guard.parent.mkdir(parents=True, exist_ok=True)
        if not guard.is_file() or guard.read_text(encoding="utf-8") != guard_text:
            atomic_write(guard, guard_text, mode=0o644)
            systemctl("daemon-reload")
        phases = ("ExecStartPre", "ExecStartPost", "ExecStopPost")
        hooks = systemctl("show", f"--property={','.join(phases)}", WIREPLUMBER).stdout
        if not all(any(line.startswith(f"{phase}=") and "frame-mic-guard" in line
                       for line in hooks.splitlines()) for phase in phases):
            raise UninstallError("WirePlumber did not load the startup guard")

        script = paths["data"] / "wireplumber/scripts/frame-mic-tracker.lua"
        script_text = (source / script.name).read_text(encoding="utf-8")
        policy = (source / fragment.name).read_text(encoding="utf-8").replace(
            '"@SCRIPT_PATH@"', json.dumps(str(script), ensure_ascii=False))
    except (UninstallError, OSError, ValueError) as error:
        remove(fragment)
        log(f"Using the SteamOS microphone tracker at the next start: {error}")
        return

    script_changed = not script.is_file() or script.read_text(encoding="utf-8") != script_text
    if script_changed:
        script.parent.mkdir(parents=True, exist_ok=True)
        atomic_write(script, script_text, mode=0o644)
    if policy != previous:
        fragment.parent.mkdir(parents=True, exist_ok=True)
        atomic_write(fragment, policy, mode=0o644)
    if script_changed or policy != previous:
        log("Restart the headset to apply the guarded microphone configuration.")


def tracker_start_ready(objects, pid):
    settings = metadata(objects, "sm-settings")
    if (settings is None or not SETTINGS <= settings.keys()
            or not tracker_ready(objects, pid) or not tracker_graph_compatible(objects)):
        return False

    defaults = default_metadata(objects)
    audio_nodes = {props.get("node.name") for obj in objects if (props := node_props(obj))
                   and (props.get("media.class") or "").startswith("Audio/")
                   and props.get("node.name")}
    if any(node_name(defaults.get(key)) not in audio_nodes for key in ("default.audio.source", "default.audio.sink")):
        return False

    # The Lua marker confirms the expected values. Verify that pw-dump can see
    # the boolean entries for the current node IDs, including newly added nodes.
    observed = {entry.get("subject") for entry in metadata_entries(objects, "filters")
                if entry.get("key") == "filter.smart.disabled"
                and (isinstance(entry.get("value"), bool) or entry.get("value") in ("true", "false"))}
    return all(obj.get("id") in observed for obj in tracker_filter_nodes(objects))


def check_tracker_start(fragment):
    if not present(fragment):
        return
    pid = os.environ.get("MAINPID")
    wait_for_graph(lambda objects: tracker_start_ready(objects, pid),
                   "the Frame Mic Tuner tracker at WirePlumber startup", timeout=8)


def unit_status(unit):
    result = systemctl("show", "--property=LoadState,ActiveState,ControlPID,MainPID", unit, check=False)
    fields = dict(line.split("=", 1) for line in result.stdout.splitlines() if "=" in line)
    if not {"LoadState", "ActiveState", "ControlPID", "MainPID"} <= fields.keys():
        raise UninstallError(f"Could not verify {unit}: {result.stderr.strip() or result.stdout.strip()}")
    return fields


def stopped(status):
    return status["ActiveState"] in ("inactive", "failed") and status["MainPID"] == status["ControlPID"] == "0"


def stop_unit(unit):
    status = unit_status(unit)
    if not stopped(status):
        log(f"Stopping {unit}")
        try:
            systemctl("stop", unit, timeout=55)
        except UninstallError:
            if not stopped(unit_status(unit)):
                if unit not in UNITS:
                    raise
                log(f"Normal stop failed for {unit}. Terminating the unit's processes and retrying.")
                systemctl("kill", "--signal=KILL", unit, check=False)
                systemctl("stop", unit, timeout=10)
    if not stopped(unit_status(unit)):
        raise UninstallError(f"{unit} has not stopped.")


def disable_unit(unit):
    if unit_status(unit)["LoadState"] not in ("not-found", "masked"):
        systemctl("disable", unit)


def app_processes(filter_configs, update_scripts):
    for entry in Path("/proc").iterdir():
        if not entry.name.isdecimal():
            continue
        try:
            if entry.stat().st_uid != os.getuid():
                continue
            exe = Path(os.readlink(entry / "exe").removesuffix(" (deleted)"))
            argv = (entry / "cmdline").read_bytes().decode(errors="surrogateescape").split("\0")
            if exe.name == APP or (exe.name == "pipewire" and any(str(p) in argv for p in filter_configs)):
                yield int(entry.name)
            elif any(str(p) in argv for p in update_scripts) and ("--app", APP) in zip(argv, argv[1:]):
                yield int(entry.name)
        except (FileNotFoundError, ProcessLookupError, PermissionError):
            continue


def stop_processes(filter_configs, update_scripts):
    for signum, delay in ((signal.SIGTERM, 5), (signal.SIGKILL, 3)):
        pids = list(app_processes(filter_configs, update_scripts))
        if not pids:
            return
        for pid in pids:
            try:
                fd = os.pidfd_open(pid)
            except ProcessLookupError:
                continue
            try:
                if pid in app_processes(filter_configs, update_scripts):
                    log(f"Sending {signum.name} to application process {pid}")
                    signal.pidfd_send_signal(fd, signum)
            except ProcessLookupError:
                continue
            finally:
                os.close(fd)
        deadline = time.monotonic() + delay
        while time.monotonic() < deadline:
            if not list(app_processes(filter_configs, update_scripts)):
                return
            time.sleep(0.1)
    remaining = list(app_processes(filter_configs, update_scripts))
    if remaining:
        raise UninstallError(f"Application processes still running: {remaining}")


def remove(path, tree=False):
    if not present(path):
        return
    info = path.lstat()
    if info.st_uid != os.getuid():
        raise UninstallError(f"Path is not owned by the installing user: {path}")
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
        except (UninstallError, ValueError) as exc:
            detail = f" ({exc})"
        time.sleep(0.25)
    raise UninstallError(f"Could not verify {description}{detail}")


def wp_state_dirs(roots):
    for directory in sorted(set(roots)):
        yield directory
        version_dirs = (path for path in directory.glob("*") if not path.is_symlink()
                        and path.is_dir() and re.fullmatch(r"\d+\.\d+", path.name))
        yield from sorted(version_dirs)


def wp_state_text(path):
    if not present(path):
        return ""
    if path.is_symlink() or not path.is_file() or path.stat().st_uid != os.getuid():
        raise UninstallError(f"Unexpected WirePlumber state file: {path}")
    return path.read_bytes().decode("utf-8")


def restore_saved_mute(payload, change):
    # Change just the boolean token, leaving other route properties and keyfile escaping intact.
    try:
        props = json.loads(payload)
    except ValueError:
        return None
    if not isinstance(props, dict) or not isinstance(props.get("mute"), bool):
        return None
    pattern = r'("mute"\s*:\s*)(true|false)(?=\s*[,}])'
    matches = list(re.finditer(pattern, payload))
    if len(matches) != 1:
        return None
    match = matches[0]
    if (match[2] == "true") != change["applied"]:
        return payload
    return payload[:match.start(2)] + json.dumps(change["before"]) + payload[match.end(2):]


def clean_wp_state(roots, state, mute_root):
    stream_ids = ("Frame Mic Tuner", "Frame Mic Tuner keep-awake", f"{APP}-record", f"{APP}-play",
                  f"{APP}-keep-awake")
    changes = {(change["file"], change["key"]): (identity, change) for identity, change in state["mutes"].items()
               if isinstance(change, dict) and change["key"] and change["before"] != change["applied"]}
    resolved = set()
    for directory in wp_state_dirs(roots):
        for filename in ("sm-settings", "default-routes", *STREAM_STATE_FILES, "default-nodes", "default-streams"):
            remove(directory / f".{filename}.{APP}.tmp")
        for filename in ("sm-settings", "default-routes", *STREAM_STATE_FILES):
            path = directory / filename
            if filename == "default-routes" and (not changes or not path.is_relative_to(mute_root)):
                continue
            text = wp_state_text(path)
            kept = []
            state_file = "stream-props" if filename in ("stream-properties", "stream-props") else filename
            restored = []
            for line in text.splitlines(keepends=True):
                key, equals, payload = line.partition("=")
                key = key.strip()
                app_stream = filename in STREAM_STATE_FILES and any(
                    key.endswith(":" + name) or f":{name}:" in key for name in stream_ids)
                if equals and (filename == "sm-settings" and key in SETTINGS or app_stream):
                    continue
                entry = changes.get((state_file, key)) if path.is_relative_to(mute_root) else None
                if equals and entry:
                    identity, change = entry
                    replacement = restore_saved_mute(payload, change)
                    if replacement is not None:
                        resolved.add(identity)
                        if replacement != payload:
                            restored.append(change["name"])
                            line = line[:len(line) - len(payload)] + replacement
                kept.append(line)
            updated = "".join(kept)
            if updated != text:
                atomic_write(path, updated, stat.S_IMODE(path.stat().st_mode))
                log(f"Cleaned application state in {path}")
                for name in restored:
                    log(f"Restored persisted microphone mute for {name}")
    return sorted(resolved)


def native_audio(objects):
    values = metadata(objects, "default")
    settings = metadata(objects, "sm-settings")
    persistent = metadata(objects, "persistent-sm-settings")
    filters_gone = not any(str(node_props(obj).get("node.name", "")).startswith(("frame_mic_", APP + "-"))
                           for obj in objects)
    return (values is not None and settings is not None and persistent is not None and filters_gone
            and not SETTINGS.intersection(settings) and not SETTINGS.intersection(persistent))


def restore_audio(state):
    for identity, change in state["mutes"].items():
        if isinstance(change, dict):
            name, before, applied = change["name"], change["before"], change["applied"]
            saved_key = change["file"], change["key"]
        else:
            name, before, applied, saved_key = identity, change, None, (None, None)
        if before == applied:
            continue
        objects = graph()
        node = microphone(objects, name)
        if node is None or (saved_key[0] and mute_state_key(objects, node) != saved_key):
            if identity not in state.get("saved_mutes_restored", []):
                log(f"Microphone {name}: no matching live input or saved mute entry. No mute change applied.")
            continue
        try:
            current = mute_value(node["id"])
            if current != before and (applied is None or current == applied):
                run("wpctl", "set-mute", str(node["id"]), "1" if before else "0")
                wait_for_graph(lambda objects: (found := microphone(objects, name)) is not None
                               and mute_value(found["id"]) == before, f"mute for {name}", timeout=5)
            log(f"Verified microphone {name}: {'muted' if before else 'unmuted'}")
        except UninstallError as exc:
            # A device can disappear while the graph is being rebuilt, for example a Bluetooth profile switch.
            if microphone(graph(), name) is not None:
                raise
            log(f"Microphone {name} disconnected during recovery: {exc}")

    saved_vad = state["vad"]
    if saved_vad is not None:
        objects = wait_for_graph(lambda objects: vad_params(objects)[1] is not None,
                                 "SteamOS noise suppression controls")
        device, values = vad_params(objects)
        def same_vad(values):
            return values is not None and all(math.isclose(actual, saved, abs_tol=0.001)
                                              for actual, saved in zip(values, saved_vad))

        if not same_vad(values):
            controls = " ".join(f'"{key}" {float(value)!r}' for key, value in zip(VAD_CONTROLS, saved_vad))
            run("pw-cli", "set-param", str(device), "Props", "{ params = [ " + controls + " ] }")
        wait_for_graph(lambda objects: same_vad(vad_params(objects)[1]),
                       "restored SteamOS noise suppression controls")
        log(f"Verified noise suppression sensitivity {saved_vad[0]}% and hold {saved_vad[1]} ms")
    else:
        log("No pre-install noise suppression readings. The audio restart loads SteamOS defaults.")

def refresh_desktop(roots):
    for data in sorted(roots):
        applications = data / "applications"
        icons = data / "icons/hicolor"
        if shutil.which("update-desktop-database") and applications.is_dir():
            run("update-desktop-database", str(applications))
        if shutil.which("gtk-update-icon-cache") and (icons / "index.theme").is_file():
            run("gtk-update-icon-cache", "-f", "-q", str(icons))


def collected_paths(home, roots):
    files = {home / ".local/bin" / APP, Path(f"/tmp/{APP}-{os.getuid()}.lock")}
    trees = {home / ".local/lib" / APP}
    filter_configs = set()
    update_scripts = set()
    for dirs in roots:
        config, data, cache, runtime = (dirs[key] for key in ("config", "data", "cache", "runtime"))
        desktop = data / f"applications/{APP}.desktop"
        units = config / "systemd/user"
        tracker = data / "wireplumber/scripts/frame-mic-tracker.lua"
        fragment = wp_dropin(config)
        guard = config / TRACKER_GUARD
        files.update({desktop, desktop.with_suffix(".desktop.tmp"), fragment, guard,
                      tracker, tracker.with_name(tracker.name + f".{APP}.tmp"),
                      fragment.with_name(fragment.name + f".{APP}.tmp"),
                      tracker.with_name(f".{tracker.name}.{APP}.tmp"),
                      fragment.with_name(f".{fragment.name}.{APP}.tmp"),
                      guard.with_name(f".{guard.name}.{APP}.tmp"),
                      units / PANEL, units / FILTER, runtime / f"{APP}.lock",
                      units / f"steamvr.service.wants/{PANEL}", units / f"pipewire.service.wants/{FILTER}",
                      units / f"{WIREPLUMBER}.wants/{FILTER}"})
        for size in (48, 128, 256):
            files.add(data / f"icons/hicolor/{size}x{size}/apps/{APP}.png")
        for directory in (units, runtime / "systemd/user"):
            for unit in UNITS:
                files.update(directory.glob(f"*.wants/{unit}"))
                files.update(directory.glob(f"*.requires/{unit}"))
                files.add(directory / unit)
                trees.add(directory / (unit + ".d"))
        trees.update({config / APP, data / APP, cache / APP, runtime / f"{APP}-wireplumber"})
        filter_configs.add(data / APP / "frame-mic-denoise.conf")
        update_scripts.update({data / APP / "frame-update.sh", cache / APP / "update/frame-update.sh"})
    return files, trees, filter_configs, update_scripts


def verify_units():
    deadline = time.monotonic() + 5
    while True:
        remaining = {unit: unit_status(unit) for unit in UNITS}
        remaining = {unit: status for unit, status in remaining.items()
                     if not stopped(status) or status["LoadState"] != "not-found"}
        if not remaining:
            return
        if time.monotonic() >= deadline:
            raise UninstallError(f"Units still exist or are running: {remaining}")
        time.sleep(0.2)


def release_files(directory):
    manifest = directory / RELEASE_MANIFEST
    if not present(manifest):
        return set()
    if manifest.is_symlink() or manifest.stat().st_uid != os.getuid():
        raise UninstallError(f"Unexpected release manifest: {manifest}")
    names = {Path(name) for name in manifest.read_text(encoding="utf-8").splitlines()}
    root_files = {APP, "frame-mic-denoise.so", "install.sh", "uninstall.py", "README.md", "README.sc.md",
                  "LICENSE", "THIRD_PARTY_LICENSES.md", "CHANGELOG.md"}
    if not {Path("install.sh"), Path("uninstall.py"), Path(APP)} <= names:
        raise UninstallError(f"Incomplete release manifest: {manifest}")
    for name in names:
        if not name.parts or name.is_absolute() or ".." in name.parts or not (
                name.as_posix() in root_files or name.parts[0] == "contrib"
                or name.as_posix() in ("vendor/frame-updater/frame-update.sh", "third_party/openvr/LICENSE")):
            raise UninstallError(f"Unexpected release path: {name}")
        if (directory / name).parent.resolve() != (directory / name).parent:
            raise UninstallError(f"Unexpected symlink in extracted release: {name}")
    return {directory / name for name in names}


def remove_release(directory):
    files = release_files(directory)
    uninstaller = directory / "uninstall.py"
    parents = set()
    for path in sorted(files - {uninstaller}):
        remove(path)
        parents.update(parent for parent in path.parents if directory in parent.parents)
    for parent in sorted(parents, key=lambda path: -len(path.parts)):
        if parent.is_dir() and not any(parent.iterdir()):
            parent.rmdir()
    return uninstaller if files else None


def finish_uninstall(script, installed_script, state_path, release_scripts):
    # Delete the invoking copy last. A failure cleaning another copy leaves this entry point usable.
    keep_source = script.name == "uninstall.py" and (
        (script.parent / "CMakeLists.txt").is_file() or (script.parent / ".git").exists())
    scripts = set(release_scripts) | {installed_script}
    for helper in release_scripts:
        remove(helper.parent / RELEASE_MANIFEST)
    for helper in sorted(scripts - {script}):
        remove(helper)
    remove(state_path.parent, tree=True)
    if not keep_source:
        remove(script)
    for directory in sorted({helper.parent for helper in release_scripts}):
        try:
            directory.rmdir()
        except OSError:
            # Other files (including an open directory) belong to the user, not the release.
            pass


def remove_extra_configs(paths):
    for name in paths:
        config = Path(name)
        temporary = config.with_name(config.name + ".tmp")
        for path in (config, temporary):
            if present(path):
                if path.is_symlink() or not path.is_file():
                    raise UninstallError(f"Custom config path now contains a different file type: {path}")
                if path == config:
                    settings = json.loads(path.read_text(encoding="utf-8"))
                    if not isinstance(settings, dict) or not {"language", "tab", "update_check"} <= settings.keys():
                        raise UninstallError(f"Custom config was replaced with another file: {path}")
                remove(path)


def uninstall(home, state_path, current, script):
    manager_env = environment(systemctl("show-environment").stdout)
    managed = locations(manager_env, home)
    defaults = locations({}, home)
    installed_script = home / ".local/bin" / f"{APP}-uninstall"
    stop_unit(UPDATE)
    stop_unit(PANEL)

    with operation_lock(home, wait=20):
        state = read_state(state_path)
        roots = [current, managed, defaults]
        if state:
            roots.extend({key: Path(value) for key, value in dirs.items()} for dirs in state["roots"])
        files, trees, filter_configs, update_scripts = collected_paths(home, roots)
        if state:
            trees.update(Path(path) for path in state["builds"])
        audio_touched = any(present(wp_dropin(dirs["config"])) for dirs in roots)
        has_audio_files = audio_touched or any(present(file) for file in filter_configs)

        for unit in (PANEL, FILTER):
            disable_unit(unit)
            stop_unit(unit)
        stop_processes(filter_configs, update_scripts)
        stop_unit(UPDATE)

        # Persist this phase before removing the fragment so interruption can be retried.
        if has_audio_files or state is not None:
            state = state if state is not None else make_state(True)
            state["uninstalling"] = True
            write_state(state_path, state)

        guard_removed = False
        for dirs in roots:
            dropin = wp_dropin(dirs["config"])
            if present(dropin) and TRACKER_FEATURE not in dropin.read_text(encoding="utf-8"):
                raise UninstallError(f"WirePlumber fragment appears to belong to another application: {dropin}")
            remove(dropin)
            guard = dirs["config"] / TRACKER_GUARD
            if present(guard):
                remove(guard)
                guard_removed = True
        if guard_removed:
            systemctl("daemon-reload")

        # Withdraw the launcher once the app is stopped so Steam cannot restart it during audio recovery.
        remove(home / ".local/bin" / APP)
        stop_processes(filter_configs, update_scripts)
        stop_unit(UPDATE)
        if state is not None and not state["audio_reloaded"]:
            log("Reloading SteamOS audio. Active games or streaming sessions may need to reconnect.")
            service_env = environment(systemctl("show", "--property=Environment", "--value", WIREPLUMBER).stdout)
            mute_root = locations({**manager_env, **service_env}, home)["wp_state"]
            state_roots = {dirs["wp_state"] for dirs in roots} | {mute_root}
            if "pulse_active" not in state:
                state["pulse_active"] = systemctl("is-active", "--quiet", PIPEWIRE_PULSE, check=False).returncode == 0
                write_state(state_path, state)
            try:
                if state["pulse_active"]:
                    stop_unit(PIPEWIRE_PULSE)
                stop_unit(WIREPLUMBER)
                state["saved_mutes_restored"] = clean_wp_state(state_roots, state, mute_root)
                systemctl("restart", PIPEWIRE, timeout=55)
            finally:
                # Restore the running parts of the native stack even if state cleanup fails.
                systemctl("start", WIREPLUMBER, timeout=55)
                if state["pulse_active"]:
                    systemctl("restart", PIPEWIRE_PULSE, timeout=55)
            wait_for_graph(native_audio, "native SteamOS audio with the Frame Mic Tuner filters removed")
            log("Verified SteamOS audio policy and removal of the four Frame Mic Tuner filter settings.")
            log("Preserved system default input and output preferences.")
            state["audio_reloaded"] = True
            write_state(state_path, state)

        for path in sorted(files):
            remove(path)
        for path in sorted(trees, key=lambda path: -len(path.parts)):
            remove(path, tree=True)
        if state is not None:
            remove_extra_configs(state["extra_configs"])
        systemctl("daemon-reload")
        refresh_desktop({dirs["data"] for dirs in roots})
        verify_units()
        if list(app_processes(filter_configs, update_scripts)):
            raise UninstallError("An application process reappeared during removal.")
        leftovers = sorted(path for path in files | trees if present(path))
        if leftovers:
            raise UninstallError("Files still present: " + ", ".join(map(str, leftovers)))

        if state is not None:
            if state["legacy"]:
                log("Legacy installation: settings changed before audio tracking was added cannot be reconstructed.")
            restore_audio(state)
            wait_for_graph(native_audio, "native SteamOS audio after restoring preferences")

        releases = {Path(path) for path in state["releases"]} if state is not None else set()
        releases.add(script.parent.resolve())
        release_scripts = [helper for directory in sorted(releases) if (helper := remove_release(directory))]
        # Keep the installed helper and the recovery record until every check has passed.
        finish_uninstall(script, installed_script, state_path, release_scripts)
        log("Uninstall verified. Application services, processes, files and private caches are gone.")
        log("Shared system journal, older shared application-list caches and user-downloaded copies are retained.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--purge", action="store_true", help=argparse.SUPPRESS)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--install", type=Path, help=argparse.SUPPRESS)
    modes.add_argument("--set-mute", choices=("0", "1"), help=argparse.SUPPRESS)
    modes.add_argument("--record-config", type=Path, help=argparse.SUPPRESS)
    modes.add_argument("--configure-tracker", type=Path, help=argparse.SUPPRESS)
    modes.add_argument("--tracker-started", type=Path, help=argparse.SUPPRESS)
    modes.add_argument("--tracker-active", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("install_args", nargs=argparse.REMAINDER, help=argparse.SUPPRESS)
    args = parser.parse_args()
    if sys.platform != "linux" or os.getuid() == 0:
        raise UninstallError("Run this on SteamOS as the user who installed Frame Mic Tuner, without sudo.")
    home = Path.home().resolve()
    current = locations(os.environ, home)
    state_path = home / ".local/state" / APP / "restore.json"

    if args.configure_tracker:
        configure_tracker(args.configure_tracker, current)
        return 0
    if args.tracker_started:
        try:
            check_tracker_start(args.tracker_started)
            return 0
        except (UninstallError, ValueError) as error:
            log(f"Tracker startup check failed: {error}")
            return 1
    if args.tracker_active:
        try:
            return 0 if tracker_ready(graph()) else 1
        except (UninstallError, ValueError):
            return 1

    if args.install:
        with operation_lock(home):
            prepare_install(state_path, current, args.install.resolve().parent)
            env = {**os.environ, "XDG_CONFIG_HOME": str(current["config"]), "XDG_DATA_HOME": str(current["data"]),
                   "XDG_CACHE_HOME": str(current["cache"])}
            options = args.install_args
            if options[:1] == ["--"]:
                options = options[1:]
            return subprocess.run([str(args.install), "--audio-backup-ready", *options], env=env).returncode
    if args.set_mute is not None:
        with operation_lock(home):
            change_mute(state_path, args.set_mute == "1")
    elif args.record_config:
        with operation_lock(home):
            record_config(state_path, args.record_config)
    else:
        if args.install_args:
            parser.error("unexpected arguments")
        uninstall(home, state_path, current, Path(__file__).absolute())
    return 0


if __name__ == "__main__":
    def interrupted(_signal, _frame):
        raise KeyboardInterrupt

    signal.signal(signal.SIGTERM, interrupted)
    signal.signal(signal.SIGHUP, interrupted)
    try:
        sys.exit(main())
    except (UninstallError, OSError, ValueError, KeyError, TypeError, KeyboardInterrupt) as error:
        log(f"Stopped: {error or 'interrupted'}. The uninstaller has been kept so you can retry.")
        sys.exit(1)
