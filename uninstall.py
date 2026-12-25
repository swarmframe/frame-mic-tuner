#!/usr/bin/env python3
"""Remove Frame Mic Tuner and restore the audio preferences it changed."""

import argparse
from contextlib import contextmanager
import errno
import fcntl
import io
import json
import math
import os
from pathlib import Path
import re
import signal
import stat
import sys
import tempfile
import time

if __name__ == "__main__":
    sys.dont_write_bytecode = True

import install_shared as shared


UNITS = (shared.PANEL, shared.FILTER, shared.UPDATE)
PIPEWIRE = "pipewire.service"
PIPEWIRE_PULSE = "pipewire-pulse.service"
PIPEWIRE_PULSE_SOCKET = "pipewire-pulse.socket"
PULSE_UNITS = ((PIPEWIRE_PULSE_SOCKET, "pulse_socket_active"), (PIPEWIRE_PULSE, "pulse_active"))
LEGACY_SETTINGS = {f"frame-mic.{key}" for key in ("echo-cancel", "noise-suppression", "steady-noise", "auto-gain")}
SETTINGS = LEGACY_SETTINGS | {
    shared.NOISE_MODE_KEY, shared.NOISE_TRIAL_KEY, shared.NOISE_DEFERRED_KEY, "frame-mic.keep-warm",
}
STREAM_STATE_FILES = ("stream-properties", "stream-props", "stream-target")
STREAM_IDS = ("Frame Mic Tuner", "Frame Mic Tuner keep-awake", f"{shared.APP}-record",
              f"{shared.APP}-play", f"{shared.APP}-keep-awake")
STREAM_IDENTITIES = {name.replace(" ", r"\s") for name in STREAM_IDS} | set(STREAM_IDS)
PLAYBACK_STATE_KEY = re.compile(
    rf"(?:Audio/Sink|Output/Audio):media\.name:{shared.APP}-play\.[0-9]+\.spatialize_filter_chain")
WP_STATE_FILES = ("sm-settings", "default-routes", *STREAM_STATE_FILES, "default-nodes", "default-streams")
STATE_FILE_LIMIT = 32 * 1024 * 1024
INVOCATION_ID = re.compile(r"[0-9a-f]{32}")
TRACKER_PROVIDES = re.compile(r'^\s*provides = "(custom\.frame-mic-tracker\.[0-9a-f]{32})",?\s*$', re.M)
NATIVE_TRACKER_DISABLED = re.compile(r'^\s*"steamos\.microphone-tracker"\s*=\s*"disabled"\s*,?\s*$', re.M)


def node_name(value):
    if isinstance(value, str):
        value = json.loads(value)
    if isinstance(value, dict) and isinstance(value.get("name"), str) and value["name"]:
        return value["name"]
    return None


def default_metadata(objects):
    values = shared.metadata(objects, "default")
    if values is None:
        raise shared.OperationError("WirePlumber has not published default audio metadata.")
    return values


def live_audio_defaults(objects):
    defaults = shared.metadata(objects, "default")
    if defaults is None:
        return False
    nodes = [shared.node_props(obj) for obj in objects]
    for kind in ("source", "sink"):
        name = node_name(defaults.get(f"default.audio.{kind}"))
        media_class = f"Audio/{kind.title()}/"
        if name is None or not any(props.get("node.name") == name
                                   and f"{props.get('media.class')}/".startswith(media_class)
                                   for props in nodes):
            return False
    return True


def mute_value(device):
    result = shared.run("wpctl", "get-volume", str(device), timeout=5).stdout.strip()
    if not result.startswith("Volume:"):
        raise shared.OperationError(f"Cannot read mute for audio node {device}: {result}")
    return "[MUTED]" in result


def record_config(state_path, config):
    state = shared.read_state(state_path)
    if state is None or state["uninstalling"]:
        raise shared.OperationError("No active installation for recording the configuration file.")
    config = config.parent.resolve() / config.name
    # A pre-existing custom config belongs to the caller. Record only paths created by the app.
    if not shared.present(config) and str(config) not in state["extra_configs"]:
        state["extra_configs"].append(str(config))
        shared.write_state(state_path, state)


def mute_state_key(objects, node):
    props = shared.node_props(node)
    # WirePlumber's mixer writes either the active device Route or the node's Props.
    device = next((obj for obj in objects if obj.get("type") == "PipeWire:Interface:Device"
                   and str(obj.get("id")) == str(props.get("device.id"))), None)
    if device and "card.profile.device" in props:
        name = shared.node_props(device).get("device.name")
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
    state = shared.read_state(path)
    if state is None:
        raise shared.OperationError("The audio recovery record is missing. Re-run install.sh before changing system audio.")
    if state["uninstalling"]:
        raise shared.OperationError("The program is being uninstalled.")
    objects = shared.graph()
    name = node_name(default_metadata(objects).get("default.audio.source"))
    node = shared.microphone(objects, name) if name else None
    if node is None:
        raise shared.OperationError("The default microphone is unavailable.")
    device = node["id"]
    current = mute_value(device)
    filename, key = mute_state_key(objects, node)
    identity = f"{filename}:{key}" if key else name
    previous = state["mutes"].get(identity)
    before = current
    if isinstance(previous, dict) and current in (previous["applied"], previous.get("pending")):
        before = previous["before"]
    change = {"name": name, "file": filename, "key": key, "before": before, "applied": current}
    if current == muted:
        if isinstance(previous, dict) and "pending" in previous:
            state["mutes"][identity] = change
            shared.write_state(path, state)
        return

    # Record the attempt before touching audio so uninstall can recover if we
    # are interrupted between the write and its readback.
    change["pending"] = muted
    state["mutes"][identity] = change
    shared.write_state(path, state)
    write_error = None
    try:
        shared.run("wpctl", "set-mute", str(device), "1" if muted else "0", timeout=5)
    except shared.OperationError as error:
        write_error = error
    applied = mute_value(device)
    change["applied"] = applied
    del change["pending"]
    shared.write_state(path, state)
    if write_error is not None:
        raise write_error
    if applied != muted:
        raise shared.OperationError(f"Could not verify mute change for audio node {device}.")


def tracker_start_ready(objects, pid):
    settings = shared.metadata(objects, "sm-settings")
    filters = shared.metadata_entries(objects, "filters")
    if settings is None or not LEGACY_SETTINGS <= settings.keys() or filters is None:
        return False
    if not shared.tracker_ready(objects, pid):
        return False

    # The Lua tracker verifies its own writes. Check for a capture-stage entry
    # without treating the rest of the audio graph as a tracker dependency.
    observed = {entry.get("subject") for entry in filters
                if entry.get("key") == "filter.smart.disabled"
                and (isinstance(entry.get("value"), bool) or entry.get("value") in ("true", "false"))}
    return any(obj.get("id") in observed for obj in shared.tracker_filter_nodes(objects)
               if shared.node_props(obj).get("node.name") in ("echo_cancel_source", "dsp_source"))


def check_tracker_start(fragment):
    if not shared.present(fragment):
        return
    pid = os.environ.get("MAINPID")
    shared.wait_for_graph(lambda objects: tracker_start_ready(objects, pid),
                   "the Frame Mic Tuner tracker at WirePlumber startup", timeout=8)


def capture_startup_settled(objects):
    filters = shared.metadata(objects, "filters") or {}
    status = filters.get("frame-mic.capture-status")
    epoch = filters.get("frame-mic.capture-epoch")
    # Older trackers don't publish capture readiness. Keep their startup behavior.
    if status is None:
        return epoch is None and shared.tracker_ready(objects)
    if status == "disabled":
        return True
    if status not in ("ready", "fallback", "bypass") or not isinstance(epoch, str):
        return False
    _, separation, serials = epoch.rpartition("/")
    if not separation or not serials:
        return False
    active_links = {str(shared.node_props(obj).get("object.serial", obj.get("id")))
                    for obj in objects if obj.get("type") == "PipeWire:Interface:Link"
                    and obj.get("info", {}).get("state") == "active"}
    if not active_links.issuperset(serials.split(",")):
        return False
    return any(obj.get("type") == "PipeWire:Interface:Node"
               and obj["info"].get("state") == "running"
               and props.get("node.name") == "frame-mic-tuner-capture-health"
               and props.get("frame-mic.capture-warm") in (True, "true")
               and props.get("frame-mic.capture-health") == "flowing"
               and props.get("frame-mic.capture-epoch") == epoch
               for obj in objects if (props := shared.node_props(obj)))


def stage_native_config(home, fragment, runtime, *, environment=None):
    """Give this WirePlumber session a temporary view without the failing fragment."""
    if environment is None:
        environment = os.environ
    wp_config = fragment.parent.parent
    override = environment.get("WIREPLUMBER_CONFIG_DIR")
    if override:
        dirs = override.split(os.pathsep)
        matches = [i for i, path in enumerate(dirs) if path and Path(path).resolve() == wp_config]
        if not matches:
            raise shared.OperationError(f"Cannot isolate {fragment} in WIREPLUMBER_CONFIG_DIR.")
        source, key = wp_config, "WIREPLUMBER_CONFIG_DIR"
    else:
        source, key = shared.locations(environment, home)["config"], "XDG_CONFIG_HOME"
    relative = fragment.relative_to(source)
    shadow = Path(tempfile.mkdtemp(prefix="native-config-", dir=runtime))
    output = shadow
    for name in relative.parts:
        for entry in source.iterdir():
            if entry.name != name:
                (output / entry.name).symlink_to(entry)
        source /= name
        output /= name
        if source != fragment:
            output.mkdir()

    if override:
        for index in matches:
            dirs[index] = str(shadow)
        value = os.pathsep.join(dirs)
    else:
        value = str(shadow)
    shared.atomic_write(runtime / "native.env", f"{key}={json.dumps(value, ensure_ascii=False)}\n")


def check_native_recovery():
    try:
        if native_audio_running(shared.graph()):
            shared.log("frame-mic-diag level=notice event=tracker.native_recovered")
            return
    except (shared.OperationError, ValueError):
        pass
    shared.log("frame-mic-diag level=notice event=tracker.native_recovery_unverified")


def remember_tracker_start(fragment, runtime, invocation):
    if not INVOCATION_ID.fullmatch(invocation) or not fragment.is_file() or (runtime / "native.env").exists():
        return
    policy = fragment.read_text(encoding="utf-8")
    if TRACKER_PROVIDES.search(policy) and NATIVE_TRACKER_DISABLED.search(policy):
        shared.atomic_write(runtime / "tracker-start", f"{invocation}\n{policy}")


def tracker_load_failed(feature, invocation, pid=None, *, disabled_native_tracker=False):
    if not INVOCATION_ID.fullmatch(invocation) or (pid is not None and not re.fullmatch(r"[0-9]+", pid)):
        return False
    # MAINPID is gone after a fatal startup. Use journal identity fields and the
    # exact per-release component name to attribute the error to this invocation.
    process = f"_PID={pid}" if pid is not None else "_COMM=wireplumber"
    journal = shared.run("journalctl", "--user", "--boot", "--no-pager", "--output=cat",
                         f"_SYSTEMD_USER_UNIT={shared.WIREPLUMBER}", f"_SYSTEMD_INVOCATION_ID={invocation}",
                         process, timeout=2)
    component = rf"'{re.escape(feature)} \[script/lua: [^\n]+?\]'"
    if re.search(
        rf"(?:optional component {component} failed to load:|"
        rf"skipping component {component} because some of its dependencies were not loaded|"
        rf"failed to load (?:required )?component {component}(?::| \(required by )|"
        rf"(?:no component provides '[^'\n]+'|component '[^'\n]+' is disabled), required by {component})",
        journal.stdout,
    ):
        return True
    # This fatal error names Valve's feature instead of the custom component.
    return disabled_native_tracker and re.search(
        r"^failed to load components: component 'steamos\.microphone-tracker(?: \[[^'\n]+\])?'"
        r" is disabled, required by\b",
        journal.stdout, re.M,
    ) is not None


def stage_tracker_fallback(home, fragment, runtime, *, restart="", wireplumber_pid=None):
    pending = runtime / "native-pending"
    shared.atomic_write(pending, restart)
    try:
        environment = None
        if wireplumber_pid is not None:
            entries = os.fsdecode(Path(f"/proc/{wireplumber_pid}/environ").read_bytes()).split("\0")
            environment = dict(item.split("=", 1) for item in entries
                               if item.startswith(("XDG_CONFIG_HOME=", "WIREPLUMBER_CONFIG_DIR=")))
        stage_native_config(home, fragment, runtime, environment=environment)
    except (shared.OperationError, OSError, ValueError):
        pending.unlink(missing_ok=True)
        raise


def guard_tracker(home, fragment, runtime, *, after_failure=False):
    pending = runtime / "native-pending"
    if pending.exists():
        if fragment.is_file() and not (runtime / "native.env").is_file():
            # Recovery may have been interrupted before its config changed.
            pending.unlink(missing_ok=True)
        elif not after_failure:
            pending.unlink(missing_ok=True)
            shared.log("frame-mic-diag level=notice event=tracker.native_retry_started")
            return False
        else:
            return False
    if (runtime / "native.env").exists() or not fragment.is_file():
        return False
    policy = fragment.read_text(encoding="utf-8")
    marker = TRACKER_PROVIDES.search(policy)
    if not marker:
        return False
    # Reading the live graph here delays completion of WirePlumber's own start
    # job. Only inspect its journal in this hook.
    invocation = os.environ.get("INVOCATION_ID", "")
    disabled_native_tracker = False
    if after_failure and NATIVE_TRACKER_DISABLED.search(policy):
        try:
            started = (runtime / "tracker-start").read_text(encoding="utf-8")
            disabled_native_tracker = started == f"{invocation}\n{policy}"
        except (OSError, UnicodeError):
            pass
    pid = None if after_failure else os.environ.get("MAINPID", "")
    if not tracker_load_failed(marker[1], invocation, pid, disabled_native_tracker=disabled_native_tracker):
        return False
    # A preference write can briefly hold the lock. Bound the wait because an
    # installer may itself be waiting on a service ordered after WirePlumber.
    with shared.operation_lock(home, wait=2):
        if (pending.exists() or (runtime / "native.env").exists()
                or not fragment.is_file() or fragment.read_text(encoding="utf-8") != policy):
            return False
        stage_tracker_fallback(home, fragment, runtime)
    shared.log("frame-mic-diag level=warning event=tracker.load_failed action=restore_steamos_tracker")
    return True


def boot_recovery_invocation():
    result = shared.systemctl("show", "--property=Id,ActiveState,ActiveEnterTimestampMonotonic,InvocationID,MainPID",
                              shared.WIREPLUMBER, "steamvr.service", timeout=3).stdout
    units = {}
    for block in result.strip().split("\n\n"):
        fields = dict(line.split("=", 1) for line in block.splitlines() if "=" in line)
        units[fields.get("Id")] = fields
    wireplumber = units.get(shared.WIREPLUMBER, {})
    steamvr = units.get("steamvr.service", {})
    invocation, pid = wireplumber.get("InvocationID", ""), wireplumber.get("MainPID", "")
    if (steamvr.get("ActiveEnterTimestampMonotonic") == "0"
            and steamvr.get("ActiveState") in ("inactive", "failed", "activating")
            and wireplumber.get("ActiveState") == "active" and INVOCATION_ID.fullmatch(invocation)
            and re.fullmatch(r"[1-9][0-9]*", pid)):
        return invocation, pid
    return None


def recover_boot_audio(home, fragment, runtime, *, graph_unreadable):
    # This runs in the optional filter process after the audio start jobs.
    # Never restart audio once SteamVR has started successfully in this boot.
    pending = runtime / "native-pending"
    shadow = runtime / "native.env"
    if not pending.is_file() and (shadow.is_file() or not fragment.is_file()):
        return False
    identity = boot_recovery_invocation()
    if identity is None:
        return False
    invocation, pid = identity
    restart = f"audio {invocation}\n"
    staged = not fragment.is_file() or shadow.is_file()
    if not staged:
        policy = fragment.read_text(encoding="utf-8")
        marker = TRACKER_PROVIDES.search(policy)
        snapshot = runtime / "tracker-start"
        expected = f"{invocation}\n{policy}"
        if not marker or not snapshot.is_file() or snapshot.read_text(encoding="utf-8") != expected:
            return False
        if graph_unreadable:
            try:
                shared.run("wpctl", "status", timeout=3)
                return False
            except shared.OperationError:
                pass
        elif not tracker_load_failed(marker[1], invocation, pid):
            return False
    with shared.operation_lock(home, wait=2):
        if boot_recovery_invocation() != identity:
            return False
        if staged:
            if not pending.is_file() or pending.read_text(encoding="utf-8") != restart:
                return False
        else:
            if (shadow.is_file() or not fragment.is_file() or fragment.read_text(encoding="utf-8") != policy
                    or snapshot.read_text(encoding="utf-8") != expected):
                return False
            stage_tracker_fallback(home, fragment, runtime, restart=restart, wireplumber_pid=pid)
        shared.log("frame-mic-diag level=warning event=tracker.boot_recovery action=restart_native_audio")
        shared.systemctl("restart", "--no-block", PIPEWIRE, shared.WIREPLUMBER, timeout=3)
        return True


def filters_boot_graph(home, paths):
    fragment = Path(os.environ.get("FRAME_MIC_TRACKER_FRAGMENT") or shared.wp_dropin(paths["config"]))
    runtime = paths["runtime"] / f"{shared.APP}-wireplumber"
    if (runtime / "native-pending").is_file() and recover_boot_audio(home, fragment, runtime, graph_unreadable=False):
        return None
    if (runtime / "native.env").is_file() or not fragment.is_file():
        return None
    if shared.TRACKER_FEATURE not in fragment.read_text(encoding="utf-8"):
        return None
    readable = False

    def ready(objects):
        nonlocal readable
        readable = True
        return shared.tracker_ready(objects)

    try:
        return shared.wait_for_graph(ready, "the microphone tracker before starting filters", timeout=8)
    except (shared.OperationError, ValueError):
        if recover_boot_audio(home, fragment, runtime, graph_unreadable=not readable):
            return None
        raise


def unit_status(unit):
    result = shared.systemctl("show", "--property=LoadState,ActiveState,ControlPID,MainPID", unit, check=False)
    fields = dict(line.split("=", 1) for line in result.stdout.splitlines() if "=" in line)
    if unit.endswith(".socket"):
        fields.setdefault("MainPID", "0")
    if fields.get("LoadState") == "not-found" and fields.get("ActiveState") == "inactive":
        fields.setdefault("MainPID", "0")
        fields.setdefault("ControlPID", "0")
    if not {"LoadState", "ActiveState", "ControlPID", "MainPID"} <= fields.keys():
        raise shared.OperationError(f"Could not verify {unit}: {result.stderr.strip() or result.stdout.strip()}")
    return fields


def stopped(status):
    return status["ActiveState"] in ("inactive", "failed") and status["MainPID"] == status["ControlPID"] == "0"


def stop_unit(unit):
    status = unit_status(unit)
    if not stopped(status):
        shared.log(f"Stopping {unit}")
        try:
            shared.systemctl("stop", unit, timeout=55)
        except shared.OperationError:
            if not stopped(unit_status(unit)):
                if unit not in UNITS:
                    raise
                shared.log(f"Normal stop failed for {unit}. Terminating the unit's processes and retrying.")
                shared.systemctl("kill", "--signal=KILL", unit, check=False)
                shared.systemctl("stop", unit, timeout=10)
    status = unit_status(unit)
    if not stopped(status):
        detail = ", ".join(f"{key}={status[key]}" for key in ("ActiveState", "MainPID", "ControlPID"))
        raise shared.OperationError(f"{unit} has not stopped ({detail})")


def audio_unit_ready(unit, status):
    return (status["LoadState"] == "loaded" and status["ActiveState"] == "active"
            and (unit.endswith(".socket") or status["MainPID"].isdigit() and status["MainPID"] != "0"))


def snapshot_pulse_state(state):
    failed = []
    for unit, key in PULSE_UNITS:
        active = unit_status(unit)["ActiveState"]
        if key not in state:
            state[key] = (active in ("active", "activating", "reloading")
                          or unit == PIPEWIRE_PULSE and active == "failed" and state["pulse_socket_active"])
        if active == "failed":
            failed.append(unit)
    state["preexisting_pulse_failures"] = failed


def verify_audio_services(state):
    required = {PIPEWIRE, shared.WIREPLUMBER}
    known_failures = None
    if state is not None:
        required.update(unit for unit, key in PULSE_UNITS if state.get(key))
        known_failures = set(state["preexisting_pulse_failures"])
    for unit in (PIPEWIRE, shared.WIREPLUMBER, PIPEWIRE_PULSE_SOCKET, PIPEWIRE_PULSE):
        status = unit_status(unit)
        new_failure = known_failures is not None and status["ActiveState"] == "failed" and unit not in known_failures
        if ((unit in required and not audio_unit_ready(unit, status))
                or new_failure):
            raise shared.OperationError(f"Could not verify native audio service {unit}: {status}")


def verify_audio_stack(state, description):
    if state is None:
        # A no-op uninstall must not wake a stopped PipeWire through its socket.
        verify_audio_services(state)
    expect_stock_filters = state is not None and state.get("stock_filter_metadata")
    shared.wait_for_graph(lambda objects: native_audio(objects) and (
        not expect_stock_filters or shared.metadata_object_present(objects, shared.STEAMOS_FILTERS)),
        description)
    verify_audio_services(state)


def start_audio_services(units):
    # Try every dependency and then retry failures. A later start can satisfy a
    # dependency whose individual start failed, so use idempotent start jobs.
    pending = dict.fromkeys(units)
    interrupted = None
    for _ in range(2):
        for unit in tuple(pending):
            try:
                shared.systemctl("start", unit, timeout=55)
                if not audio_unit_ready(unit, unit_status(unit)):
                    raise shared.OperationError(f"{unit} did not stay active after being started")
            except (shared.OperationError, KeyboardInterrupt) as error:
                pending[unit] = error
                if isinstance(error, KeyboardInterrupt):
                    interrupted = error
                shared.log(f"Could not start {unit} during audio recovery ({error or 'interrupted'}).")
            else:
                pending.pop(unit, None)
    return interrupted if interrupted is not None else next(iter(pending.values()), None)


def reload_audio(state_path, state, state_roots, mute_root):
    # Older installs did not record stock filter metadata. Retain the expectation
    # when it can still be observed before the live audio graph is replaced.
    if "stock_filter_metadata" not in state:
        try:
            objects = shared.graph()
        except (shared.OperationError, ValueError):
            pass
        else:
            if shared.metadata(objects, shared.STEAMOS_FILTERS) is not None:
                state["stock_filter_metadata"] = True
    # The snapshot must survive a terminal loss or a failure halfway through stopping the stack.
    shared.write_state(state_path, state)
    restore = (shared.WIREPLUMBER, *(unit for unit, key in PULSE_UNITS if state[key]))
    pipewire_restarted = False
    try:
        # Close the listener first so reconnecting clients cannot reactivate PulseAudio.
        for unit, _ in PULSE_UNITS:
            stop_unit(unit)
        stop_unit(shared.WIREPLUMBER)
        state["saved_mutes_restored"] = clean_wp_state(state_roots, state, mute_root)
        shared.systemctl("restart", PIPEWIRE, timeout=55)
        pipewire_restarted = True
    finally:
        recovery_error = start_audio_services(restore if pipewire_restarted else (PIPEWIRE, *restore))
    if recovery_error is not None:
        raise recovery_error
    verify_audio_stack(state, "native SteamOS audio with the Frame Mic Tuner filters removed")
    state["audio_reloaded"] = True
    shared.write_state(state_path, state)


def disable_unit(unit):
    if unit_status(unit)["LoadState"] not in ("not-found", "masked"):
        shared.systemctl("disable", unit)


def app_processes(filter_configs, update_scripts):
    for entry in Path("/proc").iterdir():
        if not entry.name.isdecimal():
            continue
        try:
            if entry.stat().st_uid != os.getuid():
                continue
            exe = Path(os.readlink(entry / "exe").removesuffix(" (deleted)"))
            argv = (entry / "cmdline").read_bytes().decode(errors="surrogateescape").split("\0")
            if exe.name == shared.APP or (exe.name == "pipewire" and any(str(p) in argv for p in filter_configs)):
                yield int(entry.name)
            elif any(str(p) in argv for p in update_scripts) and ("--app", shared.APP) in zip(argv, argv[1:]):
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
                    shared.log(f"Sending {signum.name} to application process {pid}")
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
        raise shared.OperationError(f"Application processes still running: {remaining}")


def wp_state_dirs(roots):
    for directory in sorted(set(roots)):
        yield directory
        version_dirs = (path for path in directory.glob("*") if not path.is_symlink()
                        and path.is_dir() and re.fullmatch(r"\d+\.\d+", path.name))
        yield from sorted(version_dirs)


def verify_wp_stopped():
    jobs = shared.systemctl("list-jobs", "--no-legend", "--no-pager", shared.WIREPLUMBER, timeout=5)
    if jobs.stdout.strip():
        raise shared.OperationError("A WirePlumber service job was queued during state cleanup.")
    if not stopped(unit_status(shared.WIREPLUMBER)):
        raise shared.OperationError("WirePlumber started again during state cleanup.")
    if sys.platform == "linux":
        for process in Path("/proc").iterdir():
            if process.name.isdecimal():
                try:
                    if (process.stat().st_uid == os.getuid()
                            and (process / "comm").read_bytes().rstrip(b"\n") == b"wireplumber"):
                        raise shared.OperationError(f"Another WirePlumber process is running (PID {process.name}).")
                except (FileNotFoundError, ProcessLookupError, PermissionError):
                    continue


def owned_file_info(info):
    return (stat.S_ISREG(info.st_mode) and info.st_uid == os.getuid() and info.st_nlink == 1
            and not info.st_mode & 0o7022)


@contextmanager
def open_cleanup_file(path, *, write=False):
    # Hold the directory itself open so a renamed or replaced directory cannot redirect a write.
    try:
        directory = os.open(path.parent, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    except FileNotFoundError:
        yield None, None
        return
    try:
        flags = (os.O_RDWR if write else os.O_RDONLY) | os.O_NONBLOCK | os.O_NOFOLLOW
        try:
            info = os.stat(path.name, dir_fd=directory, follow_symlinks=False)
            if not owned_file_info(info):
                raise shared.OperationError(f"Unexpected file type, owner, links or permissions: {path}")
            fd = os.open(path.name, flags, dir_fd=directory)
        except FileNotFoundError:
            yield None, None
            return
        with os.fdopen(fd, "rb") as source:
            opened = os.fstat(fd)
            if not owned_file_info(opened):
                raise shared.OperationError(f"Unexpected file type, owner, links or permissions: {path}")
            if write and not os.path.samestat(info, opened):
                raise shared.OperationError(f"File changed while opening for cleanup: {path}")
            yield directory, source
    finally:
        os.close(directory)


def file_snapshot(info):
    return (info.st_dev, info.st_ino, info.st_mode, info.st_uid, info.st_gid, info.st_nlink,
            info.st_size, info.st_mtime_ns, info.st_ctime_ns)


def verify_cleanup_file(path, directory, source, original):
    parent = os.fstat(directory)
    current_parent = path.parent.stat(follow_symlinks=False)
    current = os.stat(path.name, dir_fd=directory, follow_symlinks=False)
    if (parent.st_uid != os.getuid() or parent.st_mode & 0o022 or not os.path.samestat(parent, current_parent)
            or path.parent.resolve(strict=True) != path.parent
            or file_snapshot(current) != original or file_snapshot(os.fstat(source.fileno())) != original):
        raise shared.OperationError(f"File or directory changed during cleanup: {path}")


def lock_cleanup_file(source, path):
    try:
        fcntl.flock(source.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        # Linux uses separate flock and POSIX lock namespaces on local filesystems.
        if sys.platform == "linux":
            fcntl.lockf(source.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError as error:
        if error.errno not in (errno.EACCES, errno.EAGAIN):
            raise
        raise shared.OperationError(f"File is locked; retry cleanup when it is free: {path}") from error


def verify_no_open_writer(path, info):
    if sys.platform != "linux":
        return
    # Readers can keep using the old inode after replacement. An open writer could lose its updates.
    for process in Path("/proc").iterdir():
        if not process.name.isdecimal() or int(process.name) == os.getpid():
            continue
        try:
            if process.stat().st_uid != os.getuid():
                continue
            for fd in (process / "fd").iterdir():
                try:
                    if os.readlink(fd) != str(path) or not os.path.samestat(fd.stat(), info):
                        continue
                    fdinfo = (process / "fdinfo" / fd.name).read_text()
                    flags = re.search(r"^flags:\s+([0-7]+)$", fdinfo, re.MULTILINE)
                    if flags is None or int(flags[1], 8) & os.O_ACCMODE != os.O_RDONLY:
                        raise shared.OperationError(f"File is open for writing by PID {process.name}: {path}")
                except (FileNotFoundError, ProcessLookupError):
                    continue
        except (FileNotFoundError, ProcessLookupError, PermissionError):
            continue


def read_wp_state(path, source):
    data = source.read(STATE_FILE_LIMIT + 1)
    if len(data) > STATE_FILE_LIMIT or b"\0" in data:
        raise shared.OperationError(f"Unexpected WirePlumber state content: {path}")
    return data.decode("utf-8")


def wp_state_text(path):
    with open_cleanup_file(path) as (_, source):
        return "" if source is None else read_wp_state(path, source)


def replace_wp_state(path, original, text, updated):
    with open_cleanup_file(path, write=True) as (directory, source):
        if source is None:
            raise shared.OperationError(f"WirePlumber state disappeared during cleanup: {path}")
        lock_cleanup_file(source, path)
        verify_cleanup_file(path, directory, source, original)
        info = os.fstat(source.fileno())
        # Refuse to replace a file with ACLs or other metadata we cannot preserve.
        if hasattr(os, "listxattr") and os.listxattr(source.fileno()):
            raise shared.OperationError(f"Unexpected extended attributes on WirePlumber state: {path}")
        staging = shared.install_tmp(path).name
        fd = os.open(staging, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600, dir_fd=directory)
        staged = os.fstat(fd)
        try:
            with os.fdopen(fd, "wb") as output:
                output.write(updated.encode("utf-8"))
                output.flush()
                if os.fstat(fd).st_gid != info.st_gid:
                    os.fchown(fd, -1, info.st_gid)
                os.fchmod(fd, stat.S_IMODE(info.st_mode))
                if hasattr(os, "listxattr") and os.listxattr(fd):
                    raise shared.OperationError(f"Unexpected extended attributes on replacement for {path}")
                os.fsync(fd)
                verify_no_open_writer(path, info)
                source.seek(0)
                if read_wp_state(path, source) != text:
                    raise shared.OperationError(f"WirePlumber state changed during cleanup: {path}")
                verify_wp_stopped()
                verify_cleanup_file(path, directory, source, original)
                if not os.path.samestat(staged, os.stat(staging, dir_fd=directory, follow_symlinks=False)):
                    raise shared.OperationError(f"Staging file changed during cleanup: {path}")
                os.replace(staging, path.name, src_dir_fd=directory, dst_dir_fd=directory)
                os.fsync(directory)
                verify_wp_stopped()
        finally:
            try:
                if os.path.samestat(staged, os.stat(staging, dir_fd=directory, follow_symlinks=False)):
                    os.unlink(staging, dir_fd=directory)
            except FileNotFoundError:
                pass


def remove_cleanup_file(path):
    with open_cleanup_file(path, write=True) as (directory, source):
        if source is None:
            return
        lock_cleanup_file(source, path)
        info = os.fstat(source.fileno())
        verify_no_open_writer(path, info)
        verify_cleanup_file(path, directory, source, file_snapshot(info))
        os.unlink(path.name, dir_fd=directory)
        os.fsync(directory)


def applied_mute_for_recovery(change):
    # A confirmed change remains recoverable while a reversal is pending.
    # If the old value is still recorded, recover a pending write if it took effect.
    return change["applied"] if change["applied"] != change["before"] else change.get("pending", change["applied"])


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
    if (match[2] == "true") != applied_mute_for_recovery(change):
        return payload
    return payload[:match.start(2)] + json.dumps(change["before"]) + payload[match.end(2):]


def app_state_key(filename, key):
    if filename == "sm-settings":
        return key in SETTINGS
    if filename not in STREAM_STATE_FILES:
        return False
    if PLAYBACK_STATE_KEY.fullmatch(key):
        return True
    media_class, _, identity = key.partition(":")
    prop, _, value = identity.partition(":")
    return (media_class in {"Audio/Source", "Audio/Sink", "Input/Audio", "Output/Audio"}
            and prop in {"application.id", "application.name", "media.name", "node.name"}
            and value in STREAM_IDENTITIES)


def wp_state_rows(text, filename):
    # WirePlumber stores GKeyFile groups named after their state file. Keep all
    # original line endings and ignore lookalike keys in comments and other groups.
    in_group = False
    for line in io.StringIO(text, newline="\n"):
        entry = line.lstrip(" \t")
        if entry.startswith("["):
            in_group = entry.rstrip(" \t\r\n") == f"[{filename}]"
        key, equals, value = entry.partition("=")
        if not in_group or not equals or entry.startswith(("#", ";", "[")):
            key = ""
        yield line, key.rstrip(" \t"), value


def wp_state_temporaries(roots):
    return (shared.install_tmp(directory / name)
            for directory in wp_state_dirs(roots) for name in WP_STATE_FILES)


def wp_app_entries(roots):
    for directory in wp_state_dirs(roots):
        for filename in ("sm-settings", *STREAM_STATE_FILES):
            path = directory / filename
            for _, key, _ in wp_state_rows(wp_state_text(path), filename):
                if app_state_key(filename, key):
                    yield path, key


def verify_wp_state(roots):
    verify_removed(wp_state_temporaries(roots))
    for path, key in wp_app_entries(roots):
        raise shared.OperationError(f"Application audio state remains in {path}: {key}")


def clean_wp_state(roots, state, mute_root):
    changes = {(change["file"], change["key"]): (identity, change) for identity, change in state["mutes"].items()
               if isinstance(change, dict) and change["key"] and change["before"] != applied_mute_for_recovery(change)}
    resolved = set()
    for path in wp_state_temporaries(roots):
        remove_cleanup_file(path)
    for directory in wp_state_dirs(roots):
        for filename in ("sm-settings", "default-routes", *STREAM_STATE_FILES):
            path = directory / filename
            if filename == "default-routes" and (not changes or not path.is_relative_to(mute_root)):
                continue
            with open_cleanup_file(path) as (_, source):
                if source is None:
                    continue
                original = file_snapshot(os.fstat(source.fileno()))
                text = read_wp_state(path, source)
            kept = []
            state_file = "stream-props" if filename in ("stream-properties", "stream-props") else filename
            restored = []
            for line, key, payload in wp_state_rows(text, filename):
                if app_state_key(filename, key):
                    continue
                entry = changes.get((state_file, key)) if path.is_relative_to(mute_root) else None
                if entry:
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
                replace_wp_state(path, original, text, updated)
                shared.log(f"Cleaned application state in {path}")
                for name in restored:
                    shared.log(f"Restored persisted microphone mute for {name}")
    return sorted(resolved)


def app_audio_policy_present(objects, *, include_saved=False):
    scopes = ("sm-settings", "persistent-sm-settings") if include_saved else ("sm-settings",)
    return (any(SETTINGS.intersection(shared.metadata(objects, scope) or {}) for scope in scopes)
            or any(str(shared.node_props(obj).get("node.name", "")).startswith(("frame_mic_", shared.APP + "-"))
                   for obj in objects)
            or include_saved and shared.tracker_ready(objects))


def native_audio_running(objects, *, include_saved=False):
    return (live_audio_defaults(objects) and shared.metadata(objects, "sm-settings") is not None
            and not app_audio_policy_present(objects, include_saved=include_saved))


def native_audio(objects):
    # The startup fallback can be live while old settings still exist. Uninstall
    # requires the persisted settings and the app tracker client to be gone too.
    return native_audio_running(objects, include_saved=True)


def running_app_audio_policy_present():
    if not audio_unit_ready(PIPEWIRE, unit_status(PIPEWIRE)):
        return False
    try:
        objects = shared.graph()
    except (shared.OperationError, ValueError):
        # The final audio check still requires a readable, healthy graph.
        return False
    return app_audio_policy_present(objects, include_saved=True)


def restore_audio(state):
    for identity, change in state["mutes"].items():
        if isinstance(change, dict):
            name, before, applied = change["name"], change["before"], applied_mute_for_recovery(change)
            saved_key = change["file"], change["key"]
        else:
            name, before, applied, saved_key = identity, change, None, (None, None)
        if before == applied:
            continue
        objects = shared.wait_for_graph(native_audio, "native SteamOS audio before restoring microphone mute")
        node = shared.microphone(objects, name)
        if node is None or (saved_key[0] and mute_state_key(objects, node) != saved_key):
            if identity not in state.get("saved_mutes_restored", []):
                shared.log(f"Microphone {name}: no matching live input or saved mute entry. No mute change applied.")
            continue
        try:
            current = mute_value(node["id"])
            if current != before and (applied is None or current == applied):
                shared.run("wpctl", "set-mute", str(node["id"]), "1" if before else "0")
                shared.wait_for_graph(lambda objects: (found := shared.microphone(objects, name)) is not None
                               and mute_value(found["id"]) == before, f"mute for {name}", timeout=5)
            shared.log(f"Verified microphone {name}: {'muted' if before else 'unmuted'}")
        except shared.OperationError as exc:
            # A device can disappear while the graph is being rebuilt, for example a Bluetooth profile switch.
            if shared.microphone(shared.graph(), name) is not None:
                raise
            shared.log(f"Microphone {name} disconnected during recovery: {exc}")

    restore_vad(state["vad"])


def restore_vad(saved_vad):
    if saved_vad is None:
        shared.log("No pre-install noise suppression readings. The audio restart loads SteamOS defaults.")
        return

    try:
        objects = shared.wait_for_graph(lambda objects: shared.vad_params(objects)[1] is not None,
                                       "SteamOS noise suppression controls")
    except shared.OperationError:
        objects = shared.graph()
        if not native_audio(objects):
            raise
        if shared.vad_params(objects)[1] is None:
            shared.log("The running SteamOS audio graph does not expose the saved noise suppression controls. "
                       "Keeping the current SteamOS noise suppression settings.")
            return

    device, values = shared.vad_params(objects)

    def same_vad(values):
        return values is not None and all(math.isclose(actual, saved, abs_tol=0.001)
                                          for actual, saved in zip(values, saved_vad))

    if not same_vad(values):
        controls = " ".join(f'"{key}" {float(value)!r}' for key, value in zip(shared.VAD_CONTROLS, saved_vad))
        shared.run("pw-cli", "set-param", str(device), "Props", "{ params = [ " + controls + " ] }")
        shared.wait_for_graph(lambda objects: same_vad(shared.vad_params(objects)[1]),
                              "restored SteamOS noise suppression controls")
    shared.log(f"Verified noise suppression sensitivity {saved_vad[0]}% and hold {saved_vad[1]} ms")


def collected_paths(home, roots):
    files = {home / ".local/bin" / shared.APP, Path(f"/tmp/{shared.APP}-{os.getuid()}.lock")}
    trees = {home / ".local/lib" / shared.APP}
    filter_configs = set()
    update_scripts = set()
    for dirs in roots:
        config, data, cache, runtime = (dirs[key] for key in ("config", "data", "cache", "runtime"))
        desktop = data / f"applications/{shared.APP}.desktop"
        units = config / "systemd/user"
        tracker = data / "wireplumber/scripts/frame-mic-tracker.lua"
        fragment = shared.wp_dropin(config)
        guard = config / shared.TRACKER_GUARD
        destinations = shared.release_destinations(home, dirs)
        files.update(destinations.values())
        files.update(shared.install_tmp(path) for path in (*destinations.values(), guard, units / shared.PANEL, units / shared.FILTER))
        files.update({desktop.with_suffix(".desktop.tmp"), guard,
                      tracker.with_name(tracker.name + f".{shared.APP}.tmp"),
                      fragment.with_name(fragment.name + f".{shared.APP}.tmp"),
                      runtime / f"{shared.APP}.lock"})
        files.update(units / f"{target}.wants" / unit
                     for unit, targets in shared.UNIT_TARGETS.items() for target in targets)
        for directory in (units, runtime / "systemd/user"):
            dependencies = [*directory.glob("*.wants"), *directory.glob("*.requires")]
            for unit in UNITS:
                # Older pathlib drops dangling links when the glob ends in a
                # literal filename. Check the directory entry without following it.
                for dependency in dependencies:
                    link = dependency / unit
                    if shared.present(link):
                        files.add(link)
                files.add(directory / unit)
                trees.add(directory / (unit + ".d"))
        trees.update({config / shared.APP, data / shared.APP, cache / shared.APP, runtime / f"{shared.APP}-wireplumber"})
        filter_configs.update(data / shared.APP / name for name in (shared.FILTER_CONFIG, shared.FILTER_COMPAT_CONFIG))
        update_scripts.update({data / shared.APP / "frame-update.sh", cache / shared.APP / "update/frame-update.sh"})
    return files, trees, filter_configs, update_scripts


def steam_client_logs(home, roots):
    log_dirs = {home / ".steam/steam/logs", home / ".local/share/Steam/logs"}
    log_dirs.update(dirs["data"] / "Steam/logs" for dirs in roots)
    return {directory / f"vrclient_{shared.APP}.txt" for directory in log_dirs}


def remove_steam_client_logs(paths):
    for path in sorted(paths):
        resolved = path.parent.resolve() / path.name
        if resolved == path:
            remove_cleanup_file(path)
        elif resolved not in paths and shared.present(path):
            raise shared.OperationError(f"SteamVR client log is in an unexpected redirected directory: {path}")
    verify_removed(paths)


def verify_units():
    deadline = time.monotonic() + 5
    while True:
        remaining = {unit: unit_status(unit) for unit in UNITS}
        remaining = {unit: status for unit, status in remaining.items()
                     if not stopped(status) or status["LoadState"] != "not-found"}
        if not remaining:
            return
        if time.monotonic() >= deadline:
            raise shared.OperationError(f"Units still exist or are running: {remaining}")
        time.sleep(0.2)


def verify_removed(paths):
    leftovers = []
    for path in sorted(set(paths)):
        try:
            path.lstat()
        except FileNotFoundError:
            continue
        leftovers.append(str(path))
    if leftovers:
        raise shared.OperationError("Files still present: " + ", ".join(leftovers))


def remove_release(directory):
    files = shared.release_files(directory)
    helpers = files & {directory / "uninstall.py", directory / shared.SHARED_MODULE}
    parents = set()
    for path in sorted(files - helpers):
        shared.remove(path)
        parents.update(parent for parent in path.parents if directory in parent.parents)
    verify_removed(files - helpers)
    for parent in sorted(parents, key=lambda path: -len(path.parts)):
        if parent.is_dir() and not any(parent.iterdir()):
            parent.rmdir()
    return helpers


def finish_uninstall(script, installed_script, state_path, release_helpers):
    # Delete the invoking copy last. A failure cleaning another copy leaves this entry point usable.
    keep_source = script.name == "uninstall.py" and (
        (script.parent / "CMakeLists.txt").is_file() or (script.parent / ".git").exists())
    active_helpers = {script, script.with_name(shared.SHARED_MODULE)}
    directories = {helper.parent for helper in release_helpers}
    for helper in sorted((release_helpers | {installed_script}) - active_helpers):
        shared.remove(helper)
    for directory in sorted(directories - {script.parent}):
        shared.remove(directory / shared.RELEASE_MANIFEST)
    shared.remove(state_path.parent, tree=True)
    if not keep_source:
        shared.remove(script)
        for dependency in sorted(release_helpers & (active_helpers - {script})):
            shared.remove(dependency)
    if script.parent in directories:
        shared.remove(script.parent / shared.RELEASE_MANIFEST)
    cleanup = release_helpers | {installed_script, state_path.parent} | {
        directory / shared.RELEASE_MANIFEST for directory in directories}
    verify_removed(cleanup - active_helpers if keep_source else cleanup | {script})
    for directory in sorted(directories):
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
            if shared.present(path):
                if path.is_symlink() or not path.is_file():
                    raise shared.OperationError(f"Custom config path now contains a different file type: {path}")
                if path == config:
                    settings = json.loads(path.read_text(encoding="utf-8"))
                    if not isinstance(settings, dict) or not {"language", "tab", "update_check"} <= settings.keys():
                        raise shared.OperationError(f"Custom config was replaced with another file: {path}")
                shared.remove(path)


def uninstall(home, state_path, current, script):
    manager_env = shared.systemd_environment(shared.systemctl("show-environment").stdout)
    managed = shared.locations(manager_env, home)
    defaults = shared.locations({}, home)
    installed_script = home / ".local/bin" / f"{shared.APP}-uninstall"
    with shared.operation_lock(home, wait=20):
        state = shared.read_state(state_path)
        roots = [current, managed, defaults]
        if state:
            roots.extend({key: Path(value) for key, value in dirs.items()} for dirs in state["roots"])
        for dirs in roots:
            shared.check_tracker_fragment(shared.wp_dropin(dirs["config"]))
            shared.check_playback_fragment(shared.wp_playback_dropin(dirs["config"]))
        files, trees, filter_configs, update_scripts = collected_paths(home, roots)
        # The installed uninstaller is the retry entry point until verification succeeds.
        files.discard(installed_script)
        if state:
            trees.update(Path(path) for path in state["builds"])
        policy_present = any(shared.present(path) for dirs in roots for path in (
            shared.wp_dropin(dirs["config"]), shared.wp_playback_dropin(dirs["config"]),
            dirs["config"] / shared.TRACKER_GUARD))
        has_audio_files = policy_present or any(shared.present(file) for file in filter_configs)

        stop_unit(shared.UPDATE)
        stop_unit(shared.PANEL)
        for unit in (shared.PANEL, shared.FILTER):
            disable_unit(unit)
            stop_unit(unit)
        stop_processes(filter_configs, update_scripts)
        stop_unit(shared.UPDATE)

        # Persist this phase before removing the fragment so interruption can be retried.
        if has_audio_files or state is not None:
            state = state if state is not None else shared.make_state(True)
            state["uninstalling"] = True
            if policy_present:
                state["audio_reloaded"] = False
            shared.write_state(state_path, state)

        guard_removed = False
        for dirs in roots:
            dropin = shared.wp_dropin(dirs["config"])
            shared.check_tracker_fragment(dropin)
            shared.remove(dropin)
            playback = shared.wp_playback_dropin(dirs["config"])
            shared.check_playback_fragment(playback)
            shared.remove(playback)
            files.discard(playback)
            guard = dirs["config"] / shared.TRACKER_GUARD
            if shared.present(guard):
                shared.remove(guard)
                guard_removed = True
        if guard_removed:
            shared.systemctl("daemon-reload")

        # Withdraw the launcher once the app is stopped so Steam cannot restart it during audio recovery.
        shared.remove(home / ".local/bin" / shared.APP)
        stop_processes(filter_configs, update_scripts)
        stop_unit(shared.UPDATE)
        service_env = shared.systemd_environment(
            shared.systemctl("show", "--property=Environment", "--value", shared.WIREPLUMBER).stdout)
        mute_root = shared.locations({**manager_env, **service_env}, home)["wp_state"]
        state_roots = {dirs["wp_state"] for dirs in roots} | {mute_root}
        if state is None:
            for path in wp_state_temporaries(state_roots):
                remove_cleanup_file(path)
            if next(wp_app_entries(state_roots), None) is not None or running_app_audio_policy_present():
                shared.log("Found Frame Mic Tuner audio remnants without an installation record. "
                           "Cleaning the known audio policy and restoring SteamOS audio.")
                state = shared.make_state(True)
                state["uninstalling"] = True
                shared.write_state(state_path, state)
        elif state["audio_reloaded"] and next(wp_app_entries(state_roots), None) is not None:
            state["audio_reloaded"] = False
            shared.write_state(state_path, state)
        if state is not None and "preexisting_pulse_failures" not in state:
            snapshot_pulse_state(state)
            shared.write_state(state_path, state)
        if state is not None and not state["audio_reloaded"]:
            shared.log("Reloading SteamOS audio. Dashboard sounds, microphone input, and audio in open apps "
                       "may be interrupted. Active games and streaming sessions may need to reconnect.")
            reload_audio(state_path, state, state_roots, mute_root)

        for path in sorted(files):
            shared.remove(path)
        for path in sorted(trees, key=lambda path: -len(path.parts)):
            shared.remove(path, tree=True)
        if state is not None:
            remove_extra_configs(state["extra_configs"])
            for name in state["extra_configs"]:
                files.update((Path(name), Path(name + ".tmp")))
        shared.systemctl("daemon-reload")
        shared.refresh_desktop({dirs["data"] for dirs in roots})
        verify_units()
        remaining_files, remaining_trees, _, _ = collected_paths(home, roots)
        remaining_files.discard(installed_script)
        verify_removed(files | trees | remaining_files | remaining_trees)

        try:
            if state is not None:
                if state["legacy"]:
                    shared.log("Legacy installation: settings changed before audio tracking was added cannot be reconstructed.")
                if state["mutes"] or state["vad"] is not None:
                    verify_audio_stack(state, "native SteamOS audio before restoring preferences")
                restore_audio(state)
            verify_audio_stack(state, "native SteamOS audio after cleanup")
            verify_wp_state(state_roots)
        except (shared.OperationError, OSError, ValueError):
            # A successful restart earlier in the same run does not prove that a
            # service or the saved policy is still clean on the next attempt.
            if state is not None:
                state["audio_reloaded"] = False
                shared.write_state(state_path, state)
            raise
        shared.log("Verified SteamOS audio services, default devices and removal of the Frame Mic Tuner audio policy.")

        if list(app_processes(filter_configs, update_scripts)):
            raise shared.OperationError("An application process reappeared during removal.")
        remove_steam_client_logs(steam_client_logs(home, roots))
        releases = {Path(path) for path in state["releases"]} if state is not None else set()
        releases.add(script.parent.resolve())
        release_helpers = set()
        for directory in sorted(releases):
            release_helpers.update(remove_release(directory))
        # Keep the installed helper and the recovery record until every check has passed.
        finish_uninstall(script, installed_script, state_path, release_helpers)
        shared.log("Uninstall verified. Application services, processes, files and private caches are gone.")
        shared.log("Shared system journal, older shared application-list caches and user-downloaded copies are retained.")
        if state is not None and state["audio_reloaded"]:
            shared.log("If SteamVR dashboard sounds or the microphone test stop working, restart SteamVR "
                       "on the headset or reboot the headset.")
            shared.log("To restart SteamVR from the headset terminal, run 'systemctl --user restart steamvr.service'. "
                       "This ends the current VR session.")
            shared.log("Reopen any other apps that lost audio, or reconnect Steam Link if you were streaming.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--purge", action="store_true", help=argparse.SUPPRESS)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--set-mute", choices=("0", "1"), help=argparse.SUPPRESS)
    modes.add_argument("--record-config", type=Path, help=argparse.SUPPRESS)
    modes.add_argument("--tracker-started", type=Path, help=argparse.SUPPRESS)
    modes.add_argument("--tracker-native", action="store_true", help=argparse.SUPPRESS)
    modes.add_argument("--guard-tracker-before-start", nargs=2, type=Path, help=argparse.SUPPRESS)
    modes.add_argument("--guard-tracker", nargs=2, type=Path, help=argparse.SUPPRESS)
    modes.add_argument("--guard-tracker-after-failure", nargs=2, type=Path, help=argparse.SUPPRESS)
    modes.add_argument("--stage-native-config", nargs=2, type=Path, help=argparse.SUPPRESS)
    modes.add_argument("--tracker-active", action="store_true", help=argparse.SUPPRESS)
    modes.add_argument("--run-filters", type=Path, help=argparse.SUPPRESS)
    modes.add_argument("--wait-capture-startup", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args()
    home, current, state_path = shared.user_paths()

    if guard_paths := args.guard_tracker_before_start or args.guard_tracker or args.guard_tracker_after_failure:
        try:
            if args.guard_tracker_before_start:
                remember_tracker_start(*guard_paths, os.environ.get("INVOCATION_ID", ""))
                return 0
            after_failure = args.guard_tracker_after_failure is not None
            staged = guard_tracker(home, *guard_paths, after_failure=after_failure)
            return 42 if staged and not after_failure else 0
        except (shared.OperationError, OSError, ValueError) as error:
            shared.log(f"frame-mic-diag level=warning event=tracker.guard_unverified detail={error}")
            return 0
    if args.tracker_started:
        try:
            check_tracker_start(args.tracker_started)
        except (shared.OperationError, ValueError) as error:
            shared.log(f"frame-mic-diag level=warning event=tracker.start_unverified detail={error}")
        return 0
    if args.tracker_native:
        check_native_recovery()
        return 0
    if args.stage_native_config:
        stage_native_config(home, *args.stage_native_config)
        return 0
    if args.tracker_active:
        try:
            objects = shared.wait_for_graph(lambda _: True, "the PipeWire graph before starting filters", timeout=8)
        except (shared.OperationError, ValueError) as error:
            shared.log(f"frame-mic-diag level=warning event=filters.start_failed reason=graph_unreadable detail={error}")
            # ExecCondition treats 255 as a failure, so systemd can retry the service.
            return 255
        if shared.tracker_ready(objects):
            return 0
        shared.log("frame-mic-diag level=warning event=filters.skipped reason=tracker_not_ready")
        return 1

    if args.wait_capture_startup:
        try:
            shared.wait_for_graph(capture_startup_settled, "initial microphone capture readiness", timeout=20)
        except (shared.OperationError, ValueError) as error:
            # Leave the audio services running so the tracker can continue to recover.
            shared.log(f"frame-mic-diag level=warning event=filters.startup_unverified detail={error}")
        return 0

    if args.run_filters:
        objects = filters_boot_graph(home, current)
        if objects is None:
            return 0
        settings = shared.metadata(objects, "sm-settings") or {}
        has_selector = shared.NOISE_MODE_KEY in settings
        config = args.run_filters if has_selector else args.run_filters.with_name(shared.FILTER_COMPAT_CONFIG)
        plugins = home / ".local/lib" / shared.APP
        os.environ["LADSPA_PATH"] = str(plugins)
        shared.log(f"frame-mic-diag level=notice event=filters.exec config={'current' if has_selector else 'compat'}")
        if any(shared.node_props(obj).get("frame-mic.capture-preflight") in ("true", True)
               for obj in objects if obj.get("type") == "PipeWire:Interface:Client"):
            binary = home / ".local/bin" / shared.APP
            os.execv(binary, [str(binary), "--run-filter-host", str(config)])
        os.execv("/usr/bin/pipewire", ["pipewire", "-c", str(config)])

    if args.set_mute is not None:
        with shared.operation_lock(home):
            change_mute(state_path, args.set_mute == "1")
    elif args.record_config:
        with shared.operation_lock(home):
            record_config(state_path, args.record_config)
    else:
        uninstall(home, state_path, current, Path(__file__).absolute())
    return 0


if __name__ == "__main__":
    shared.run_cli(main)
