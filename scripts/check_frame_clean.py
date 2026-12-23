"""Read-only uninstall audit streamed to the Steam Frame by check_clean.py."""

import json
import math
import os
from pathlib import Path
import re
import stat
import time

import install_shared as shared
import uninstall


APP_MARKER = re.compile(r"frame[-_]mic[-_.]|\b(?:Frame Mic Tuner|Dragon Mic)\b", re.IGNORECASE)
STOCK_TRACKER_DISABLED = re.compile(r'''["']?steamos\.microphone-tracker["']?\s*=\s*["']?disabled\b''')
STOCK_TRACKER = Path("/etc/wireplumber/scripts/microphone-tracker.lua")
AUDIO_UNITS = (uninstall.PIPEWIRE, shared.WIREPLUMBER, uninstall.PIPEWIRE_PULSE)
STATE_FILES = ("sm-settings", "steamos-filters", "default-routes", "default-nodes", "default-streams",
               *uninstall.STREAM_STATE_FILES)
SYSTEM_DIRS = tuple(Path(base) / name for base in ("/etc", "/usr/share") for name in ("pipewire", "wireplumber"))
SYSTEM_UNITS = tuple(Path(base) / session for base in ("/etc/systemd", "/usr/lib/systemd", "/run/systemd")
                     for session in ("user", "system"))


class Audit:
    def __init__(self):
        self.residues = set()
        self.unknown = set()
        self.notes = set()
        self.blocked = set()

    def filesystem_error(self, scan, path, error, owner=None):
        if isinstance(error, PermissionError) and path.is_absolute() and os.geteuid() != 0:
            self.blocked.add((scan, os.fspath(path), owner))
        elif not isinstance(error, FileNotFoundError):
            self.unknown.add(f"Filesystem {path}: {error}")

    def attempt(self, label, probe, *args):
        try:
            return probe(*args)
        except (shared.OperationError, OSError, ValueError, TypeError, KeyError) as error:
            self.unknown.add(f"{label}: {error}")
            return None

    def findings(self):
        for label, findings in (("RESIDUE", self.residues), ("UNVERIFIED", self.unknown), ("INFO", self.notes)):
            for item in sorted(findings):
                yield f"[{label}] {item}"


def recorded_state(text):
    state = json.loads(text)
    if not isinstance(state, dict) or state.get("version") != 1:
        raise ValueError("Expected a version 1 restore.json")
    return state


def exists(path):
    # lstat detects broken links and distinguishes unreadable paths from absent ones.
    try:
        path.lstat()
        return True
    except FileNotFoundError:
        return False


def known_paths(audit, home, roots, state_path, records):
    files, trees, filter_configs, update_scripts = uninstall.collected_paths(home, roots)
    files.add(state_path.parent)
    for state in records:
        trees.update(map(Path, state["builds"]))
        for name in state["extra_configs"]:
            files.update({Path(name), Path(name + ".tmp")})
        for directory in map(Path, state["releases"]):
            manifest = directory / shared.RELEASE_MANIFEST
            files.add(manifest)
            release = audit.attempt(f"Release inventory {directory}", shared.release_files, directory)
            files.update(release or ())
            if not release and not (directory / "CMakeLists.txt").is_file():
                # The manifest may already be deleted after a partial cleanup.
                files.update(directory / name for name in (shared.APP, "uninstall.py", shared.SHARED_MODULE))
    for path in sorted(files | trees):
        inspect_path(audit, path)
    return filter_configs, update_scripts


def inspect_path(audit, path):
    try:
        if exists(path):
            audit.residues.add(f"Path {path}")
    except OSError as error:
        audit.filesystem_error("path", path, error)


def walk(audit, root, *, scan, owner=None, deadline=math.inf):
    def on_error(error, path=root):
        blocked_path = Path(error.filename) if error.filename else path
        audit.filesystem_error(scan, blocked_path, error, owner)

    def descend(path, device):
        try:
            info = path.lstat()
        except OSError as error:
            on_error(error, path)
            return False
        return (stat.S_ISDIR(info.st_mode) and info.st_dev == device
                and (owner is None or info.st_uid == owner))

    try:
        device = root.stat().st_dev
    except OSError as error:
        on_error(error)
        return
    for directory, subdirs, files in os.walk(root, onerror=on_error):
        if time.monotonic() >= deadline:
            audit.unknown.add(f"Filesystem scan timed out under {root}")
            return
        parent = Path(directory)
        children = []
        for name in subdirs:
            if descend(parent / name, device):
                children.append(name)
            else:
                files.append(name)
        subdirs[:] = children
        yield parent, subdirs, files


def related_tree(audit, root, deadline):
    for directory, subdirs, files in walk(audit, root, scan="related", deadline=deadline):
        if "CMakeLists.txt" in files and {"install.sh", "install_shared.py"} <= set(files):
            audit.notes.add(f"Source checkout {directory}")
            subdirs.clear()
            continue
        manifest = directory / shared.RELEASE_MANIFEST
        if shared.RELEASE_MANIFEST in files and f"Path {manifest}" not in audit.residues:
            audit.residues.add(f"Extracted release {manifest}")
        for name in (*subdirs, *files):
            if APP_MARKER.search(name) and name != shared.RELEASE_MANIFEST:
                path = directory / name
                if f"Path {path}" in audit.residues:
                    continue
                if name in subdirs or name.endswith((".tar.gz", ".tar.xz", ".tar.zst", ".zip", ".wav")):
                    audit.notes.add(f"Related file or directory {path}")
                else:
                    audit.residues.add(f"Path {path}")


def inspect_temp_path(audit, path, owner):
    try:
        if path.lstat().st_uid == owner:
            audit.residues.add(f"Temporary path {path}")
    except OSError as error:
        audit.filesystem_error("temp-entry", path, error, owner)


def temp_tree(audit, root, owner, deadline):
    for directory, subdirs, files in walk(audit, root, scan="temp", owner=owner, deadline=deadline):
        for name in (*subdirs, *files):
            if APP_MARKER.search(name) or name == shared.RELEASE_MANIFEST:
                inspect_temp_path(audit, directory / name, owner)


def related_files(audit, home, roots):
    deadline = time.monotonic() + 30
    locations = {home, *(dirs[key] for dirs in roots for key in ("config", "data", "cache", "runtime", "wp_state"))}
    scanned = {}
    for root in sorted(locations):
        try:
            info = root.stat()
        except OSError as error:
            audit.filesystem_error("related", root, error)
            continue
        if any(scanned.get(parent) == info.st_dev for parent in root.parents):
            continue
        related_tree(audit, root, deadline)
        scanned[root] = info.st_dev
    for root in (Path("/tmp"), Path("/var/tmp")):
        temp_tree(audit, root, os.getuid(), deadline)


def read_config(audit, path, *, privileged=False):
    if path.is_symlink():
        target = os.readlink(path)
        if APP_MARKER.search(target):
            audit.residues.add(f"Configuration link {path} -> {target}")
        if privileged:
            raise ValueError("Protected configuration is a symlink")
    try:
        info = path.stat()
    except FileNotFoundError:
        return
    if not stat.S_ISREG(info.st_mode):
        return
    def open_config(name, flags):
        return os.open(name, flags | os.O_NONBLOCK | (os.O_NOFOLLOW if privileged else 0))

    with open(path, "rb", opener=open_config) as source:
        if not stat.S_ISREG(os.fstat(source.fileno()).st_mode):
            raise ValueError("Configuration is not a regular file")
        text = source.read(1024 * 1024 + 1)
    if len(text) > 1024 * 1024:
        raise ValueError("Configuration exceeds 1 MiB")
    for line in text.decode("utf-8", errors="replace").splitlines():
        setting = line.strip()
        if setting.startswith(("#", ";", "--")):
            continue
        if APP_MARKER.search(setting) or STOCK_TRACKER_DISABLED.search(setting):
            audit.residues.add(f"Application or tracker override in {path}")
            break


def inspect_config_file(audit, path, *, privileged=False):
    try:
        read_config(audit, path, privileged=privileged)
    except OSError as error:
        audit.filesystem_error("config-file", path, error)
    except ValueError as error:
        audit.unknown.add(f"Configuration {path}: {error}")


def config_tree(audit, root, deadline=math.inf, *, privileged=False):
    for directory, subdirs, files in walk(audit, root, scan="config-tree", deadline=deadline):
        for name in (*subdirs, *files):
            path = directory / name
            if APP_MARKER.search(name):
                if f"Path {path}" not in audit.residues:
                    audit.residues.add(f"Configuration path {path}")
            elif path.suffix in (".conf", ".lua", ".desktop", ".service", ".socket", ".target", ".timer", ".path"):
                inspect_config_file(audit, path, privileged=privileged)


def inspect_config(audit, roots, environments):
    locations = set(SYSTEM_DIRS + SYSTEM_UNITS)
    for dirs in roots:
        locations.update(dirs["config"] / name for name in ("wireplumber", "pipewire", "systemd/user", "autostart"))
        locations.update(dirs["data"] / name for name in ("wireplumber", "pipewire", "systemd/user", "applications"))
        locations.update(dirs["runtime"] / "systemd" / name for name in ("user", "transient"))
    for environment in environments:
        for key in ("WIREPLUMBER_CONFIG_DIR", "WIREPLUMBER_DATA_DIR", "PIPEWIRE_CONFIG_DIR"):
            if value := environment.get(key):
                locations.update(Path(part) for part in value.split(":") if Path(part).is_absolute())
    for root in sorted(locations):
        config_tree(audit, root)


def inspect_state(audit, roots, mute_root):
    saved_mutes = {}
    for directory in uninstall.wp_state_dirs({dirs["wp_state"] for dirs in roots} | {mute_root}):
        for name in STATE_FILES:
            path = directory / name
            temporary = shared.install_tmp(path)
            if audit.attempt(f"Path {temporary}", exists, temporary):
                audit.residues.add(f"Path {temporary}")
            if not audit.attempt(f"Path {path}", exists, path):
                continue
            text = audit.attempt(f"WirePlumber state {path}", uninstall.wp_state_text, path) or ""
            for line in text.splitlines():
                key, separator, value = line.partition("=")
                if not separator:
                    continue
                if APP_MARKER.search(line):
                    audit.residues.add(f"Saved WirePlumber entry {path}: {key.strip()}")
                if directory.is_relative_to(mute_root) and name in ("default-routes", "stream-properties", "stream-props"):
                    state_file = "stream-props" if name.startswith("stream-") else name
                    saved_mutes.setdefault((state_file, key.strip()), []).append((path, value))
    return saved_mutes


def unit_properties(unit):
    properties = ("LoadState,ActiveState,MainPID,FragmentPath,DropInPaths,Environment,"
                  "ExecCondition,ExecStartPre,ExecStart,ExecStartPost,EnvironmentFiles,Wants,Requires")
    result = shared.systemctl("show", "--property=" + properties, unit, check=False)
    fields = dict(line.split("=", 1) for line in result.stdout.splitlines() if "=" in line)
    if not {"LoadState", "ActiveState"} <= fields.keys():
        raise shared.OperationError(result.stderr.strip() or f"Could not verify {unit}")
    return fields


def inspect_units(audit):
    environments = {}
    for unit in uninstall.UNITS:
        status = audit.attempt(f"Unit {unit}", uninstall.unit_status, unit)
        if status and (status["LoadState"] != "not-found" or not uninstall.stopped(status)):
            audit.residues.add(f"Unit {unit}: {status['LoadState']}, {status['ActiveState']}")
    audio_fields = {}
    for unit in (*AUDIO_UNITS, uninstall.PIPEWIRE_PULSE_SOCKET, "steamvr.service"):
        fields = audit.attempt(f"Service {unit}", unit_properties, unit)
        if not fields:
            continue
        audio_fields[unit] = fields
        if unit in (uninstall.PIPEWIRE, shared.WIREPLUMBER) and (
                fields.get("LoadState") != "loaded" or fields.get("ActiveState") != "active"
                or fields.get("MainPID", "0") == "0"):
            audit.unknown.add(f"Native audio service {unit} is not running")
        if unit in (uninstall.PIPEWIRE_PULSE, uninstall.PIPEWIRE_PULSE_SOCKET) and fields.get("ActiveState") == "failed":
            audit.unknown.add(f"Native audio unit {unit} has failed")
        for key, value in fields.items():
            if APP_MARKER.search(value):
                audit.residues.add(f"Service {unit} still references the application in {key}")
        environments[unit] = audit.attempt(f"Environment of {unit}", shared.systemd_environment,
                                           fields.get("Environment", "")) or {}
        pid = fields.get("MainPID", "0")
        if unit in AUDIO_UNITS and pid.isdecimal() and pid != "0":
            maps = audit.attempt(f"Loaded libraries for {unit}", Path(f"/proc/{pid}/maps").read_text) or ""
            for line in maps.splitlines():
                mapping = line.split(maxsplit=5)
                if len(mapping) == 6 and APP_MARKER.search(mapping[5]):
                    audit.residues.add(f"{unit} has mapped {mapping[5]}")
    pulse = audio_fields.get(uninstall.PIPEWIRE_PULSE, {})
    if (pulse.get("ActiveState") == "active"
            and uninstall.PIPEWIRE_PULSE_SOCKET in pulse.get("Requires", "").split()
            and audio_fields.get(uninstall.PIPEWIRE_PULSE_SOCKET, {}).get("ActiveState") != "active"):
        audit.unknown.add(f"{uninstall.PIPEWIRE_PULSE_SOCKET} is required by running PulseAudio but is not active")
    return environments


def inspect_graph(audit, objects, label):
    for obj in objects:
        properties = {**(obj.get("props") or {}), **shared.node_props(obj)}
        for key, value in properties.items():
            if APP_MARKER.search(key) or APP_MARKER.search(str(value)):
                audit.residues.add(f"{label} object {obj.get('id')}: {key}={str(value)[:160]}")
        for entry in obj.get("metadata") or ():
            if APP_MARKER.search(str(entry.get("key"))) or APP_MARKER.search(str(entry.get("value"))):
                audit.residues.add(f"{label} metadata {properties.get('metadata.name')}: "
                                   f"{entry.get('key')}={str(entry.get('value'))[:160]}")


def manager_graph():
    result = shared.run("env", "PIPEWIRE_REMOTE=pipewire-0-manager", "pw-dump", timeout=5)
    objects = json.loads(result.stdout)
    if not isinstance(objects, list) or not all(isinstance(obj, dict) for obj in objects):
        raise ValueError("Invalid PipeWire manager graph")
    return objects


def inspect_audio(audit):
    if not STOCK_TRACKER.is_file():
        audit.unknown.add(f"SteamOS microphone tracker unavailable at {STOCK_TRACKER}")
    client = shared.graph()
    inspect_graph(audit, client, "PipeWire")
    manager = client
    if shared.metadata_entries(client, "filters") is None:
        manager = audit.attempt("PipeWire manager graph", manager_graph)
        if manager is not None:
            inspect_graph(audit, manager, "PipeWire manager")
    if (not uninstall.live_audio_defaults(client) or shared.metadata(client, "sm-settings") is None
            or manager is None or not shared.tracker_graph_compatible(manager)
            or shared.metadata(client, shared.STEAMOS_FILTERS) is None):
        audit.unknown.add("SteamOS microphone filters, tracker metadata or default audio nodes could not be verified")
    else:
        for kind in ("source", "sink"):
            name = uninstall.node_name(shared.metadata(client, "default")[f"default.audio.{kind}"])
            audit.notes.add(f"Default audio {kind}: {name}")
    return manager if manager is not None else client


def check_preferences(audit, objects, baseline, saved_mutes):
    vad = shared.vad_params(objects)[1]
    if vad is not None:
        audit.notes.add(f"Current SteamOS VAD threshold is {vad[0]}% with a grace period of {vad[1]} ms")
    if baseline is None:
        audit.notes.add("Historical VAD and microphone mute values require a pre-uninstall restore.json baseline.")
        return
    if baseline.get("legacy"):
        audit.notes.add("The baseline predates tracking some audio changes.")
    if (expected := baseline.get("vad")) is not None:
        if len(expected) != 2 or not all(type(value) in (int, float) and math.isfinite(value) for value in expected):
            raise ValueError("Invalid VAD baseline")
        if vad is None:
            audit.unknown.add("The saved VAD values cannot be checked because the controls are unavailable")
        elif not all(math.isclose(actual, before, abs_tol=0.001) for actual, before in zip(vad, expected)):
            audit.residues.add(f"VAD differs from baseline: current {vad}, before installation {expected}")
        else:
            audit.notes.add("VAD matches the baseline.")
    for identity, change in baseline["mutes"].items():
        name, before = (change["name"], change["before"]) if isinstance(change, dict) else (identity, change)
        key = (change["file"], change["key"]) if isinstance(change, dict) else (None, None)
        if isinstance(change, dict) and before == uninstall.applied_mute_for_recovery(change):
            continue
        readings = []
        node = shared.microphone(objects, name)
        if node is not None and (not key[1] or uninstall.mute_state_key(objects, node) == key):
            muted = audit.attempt(f"Live mute for {name}", uninstall.mute_value, node["id"])
            if muted is not None:
                readings.append(("live input", muted))
        for path, value in saved_mutes.get(key, ()):
            payload = audit.attempt(f"Saved mute in {path} for {name}", json.loads, value)
            if isinstance(payload, dict) and isinstance(payload.get("mute"), bool):
                readings.append((str(path), payload["mute"]))
            else:
                audit.unknown.add(f"Saved mute in {path} for {name} is unreadable")
        if not readings:
            audit.unknown.add(f"Mute for {name} could not be compared with the baseline")
        for location, muted in readings:
            if muted != before:
                audit.residues.add(f"Mute differs from baseline for {name} ({location}): {muted}, previously {before}")


def inspect(audit, home, current, state_path, baseline):
    manager = audit.attempt("User systemd environment", shared.systemctl, "show-environment")
    manager_env = audit.attempt("User systemd environment", shared.systemd_environment, manager.stdout) if manager else {}
    manager_env = manager_env or {}
    service_envs = inspect_units(audit)
    environments = [manager_env, *({**manager_env, **env} for env in service_envs.values())]
    roots = [current, shared.locations({}, home), *(shared.locations(env, home) for env in environments)]
    mute_root = shared.locations({**manager_env, **service_envs.get(shared.WIREPLUMBER, {})}, home)["wp_state"]
    state = audit.attempt("On-headset restore.json", shared.read_state, state_path)
    if state and state.get("uninstalling") is True:
        checkpoint = "after audio reload" if state.get("audio_reloaded") else "at the audio reload checkpoint"
        audit.notes.add(f"The headset has an incomplete uninstall {checkpoint}.")
    records = [record for record in (state, baseline) if record is not None]
    for record in records:
        recorded = audit.attempt("Recorded install paths", lambda: [
            {key: Path(dirs[key]) for key in current} for dirs in record["roots"]])
        roots.extend(recorded or ())
    configs, updaters = audit.attempt("Installed paths", known_paths, audit, home, roots, state_path, records) or (set(), set())
    processes = audit.attempt("Application processes", lambda: list(uninstall.app_processes(configs, updaters))) or []
    audit.residues.update(f"Application process PID {pid}" for pid in processes)
    audit.attempt("Filesystem scan", related_files, audit, home, roots)
    audit.attempt("Integration config", inspect_config, audit, roots, environments)
    saved_mutes = audit.attempt("Saved audio state", inspect_state, audit, roots, mute_root) or {}
    objects = audit.attempt("Live audio", inspect_audio, audit)
    if objects is not None:
        audit.attempt("Historical audio values", check_preferences, audit, objects, baseline or state, saved_mutes)


def collect_audit(baseline_text):
    os.environ.setdefault("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}")
    os.environ.setdefault("DBUS_SESSION_BUS_ADDRESS", f"unix:path={os.environ['XDG_RUNTIME_DIR']}/bus")
    audit = Audit()
    if baseline_text is not None:
        baseline = audit.attempt("Baseline", recorded_state, baseline_text)
    else:
        baseline = None
    try:
        home, current, state_path = shared.user_paths()
        with shared.operation_lock(home):
            inspect(audit, home, current, state_path, baseline)
    except (shared.OperationError, OSError, ValueError) as error:
        audit.unknown.add(str(error))
    return audit


def report(baseline_text):
    audit = collect_audit(baseline_text)
    print(json.dumps({
        "findings": list(audit.findings()),
        "residue": bool(audit.residues),
        "unknown": bool(audit.unknown),
        "blocked": sorted(audit.blocked),
    }))
    return 0


def privileged_audit(checks):
    audit = Audit()
    if os.geteuid() != 0:
        audit.unknown.add("The protected filesystem checks require sudo on the Steam Frame")
        return audit
    deadline = time.monotonic() + 30
    for scan, name, owner in checks:
        path = Path(name)
        if not path.is_absolute() or ".." in path.parts:
            audit.unknown.add(f"Invalid protected path {path}")
        elif scan == "path":
            inspect_path(audit, path)
        elif scan == "config-file":
            inspect_config_file(audit, path, privileged=True)
        elif scan == "temp-entry":
            inspect_temp_path(audit, path, owner)
        elif path.is_symlink():
            audit.unknown.add(f"Protected scan root is a symlink: {path}")
        elif scan == "related":
            related_tree(audit, path, deadline)
        elif scan == "temp":
            temp_tree(audit, path, owner, deadline)
        elif scan == "config-tree":
            config_tree(audit, path, deadline, privileged=True)
        else:
            audit.unknown.add(f"Unknown filesystem check for {path}")
    return audit


def report_privileged(checks):
    audit = privileged_audit(checks)
    for line in audit.findings():
        print(line)
    # Keep the two flags independent because a privileged pass can find both
    # a remnant and a second path that remains unreadable.
    return 10 + bool(audit.residues) + 2 * bool(audit.unknown)
