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

if __package__:
    from . import check_frame_services as services
else:
    import check_frame_services as services


APP_MARKER = re.compile(r"frame[-_]mic(?:[-_.]|$)|\b(?:Frame Mic Tuner|Dragon[-_ ]Mic)\b", re.IGNORECASE)
STOCK_TRACKER_DISABLED = re.compile(r'''["']?steamos\.microphone-tracker["']?\s*=\s*["']?disabled\b''')
STOCK_TRACKER = Path("/etc/wireplumber/scripts/microphone-tracker.lua")
STATE_FILES = ("sm-settings", "steamos-filters", "default-routes", "default-nodes", "default-streams",
               *uninstall.STREAM_STATE_FILES)
SYSTEM_DIRS = tuple(Path(base) / name for base in ("/etc", "/usr/share", "/usr/local/share", "/usr/local/etc")
                    for name in ("pipewire", "wireplumber"))
SYSTEM_UNITS = tuple(Path(base) / session for base in ("/etc/systemd", "/usr/lib/systemd", "/run/systemd",
                                                        "/usr/local/lib/systemd", "/usr/local/share/systemd")
                     for session in ("user", "system"))


class Audit:
    def __init__(self):
        self.residues = set()
        self.health = set()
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
        except (shared.OperationError, OSError, EOFError, ValueError, TypeError, KeyError) as error:
            self.unknown.add(f"{label}: {error}")
            return None

    def findings(self):
        for label, findings in (("RESIDUE", self.residues), ("HEALTH", self.health),
                                ("UNVERIFIED", self.unknown), ("INFO", self.notes)):
            for item in sorted(findings):
                yield f"[{label}] {item}"


def exists(path):
    # lstat detects broken links and distinguishes unreadable paths from absent ones.
    try:
        path.lstat()
        return True
    except FileNotFoundError:
        return False


def known_paths(audit, home, roots, state_path, records):
    files, trees, filter_configs, update_scripts = uninstall.collected_paths(home, roots)
    files.update(uninstall.steam_client_logs(home, roots))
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


def read_regular_text(path, limit, *, follow_symlinks):
    def open_file(name, flags):
        flags |= os.O_NONBLOCK
        if not follow_symlinks:
            flags |= os.O_NOFOLLOW
        return os.open(name, flags)

    with open(path, "rb", opener=open_file) as source:
        if not stat.S_ISREG(os.fstat(source.fileno()).st_mode):
            raise ValueError("Expected a regular file")
        data = source.read(limit + 1)
    if len(data) > limit:
        raise ValueError(f"File exceeds the {limit}-byte audit limit")
    return data.decode("utf-8", errors="replace")


def inspect_source_project(audit, path):
    try:
        if path.is_symlink():
            return False
        cmake = read_regular_text(path, 1024 * 1024, follow_symlinks=False)
    except OSError as error:
        audit.filesystem_error("source-project", path, error)
        return False
    except ValueError as error:
        audit.unknown.add(f"Project identity {path}: {error}")
        return False
    if re.search(r"(?im)^\s*project\s*\(\s*frame-mic-tuner\b", cmake):
        audit.residues.add(f"Source checkout {path.parent}")
        return True
    return False


def related_tree(audit, root, deadline):
    for directory, subdirs, files in walk(audit, root, scan="related", deadline=deadline):
        if {"CMakeLists.txt", "install.sh"} <= set(files) and inspect_source_project(audit, directory / "CMakeLists.txt"):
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
                if name in subdirs:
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


def user_mounts(home):
    bases = (home, Path("/run/media"), Path("/media"), Path("/mnt"))
    mounts = set()
    for line in Path("/proc/self/mountinfo").read_text().splitlines():
        escaped = line.split()[4]
        mount = Path(re.sub(r"\\([0-7]{3})", lambda match: chr(int(match[1], 8)), escaped))
        if any(mount.is_relative_to(base) for base in bases):
            mounts.add(mount)
    return mounts


def related_files(audit, home, roots):
    deadline = time.monotonic() + 30
    locations = {home, Path("/etc"), Path("/opt"), Path("/usr/local"),
                 *(dirs[key] for dirs in roots for key in ("config", "data", "cache", "runtime", "wp_state"))}
    locations.update(audit.attempt("Mounted storage inventory", user_mounts, home) or ())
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
    text = read_regular_text(path, 1024 * 1024, follow_symlinks=not privileged)
    for line in text.splitlines():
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
    properties = ("LoadState,ActiveState,SubState,MainPID,Result,UnitFileState,NeedDaemonReload,Listen,"
                  "NRestarts,InvocationID,ActiveEnterTimestampMonotonic,ActiveExitTimestampMonotonic,"
                  "FragmentPath,DropInPaths,Environment,EnvironmentFiles,ExecCondition,ExecStartPre,ExecStart,"
                  "ExecStartPost,ExecReload,ExecStop,ExecStopPost,Wants,WantedBy,Requires,RequiredBy,Requisite,"
                  "PartOf,ConsistsOf,BindsTo,BoundBy,Conflicts,OnFailure,OnSuccess,Triggers,TriggeredBy,"
                  "Upholds,UpheldBy,PropagatesStopTo,StopPropagatedFrom,PropagatesReloadTo,ReloadPropagatedFrom")
    result = shared.systemctl("show", "--property=" + properties, unit, check=False)
    fields = dict(line.split("=", 1) for line in result.stdout.splitlines() if "=" in line)
    if not {"LoadState", "ActiveState"} <= fields.keys():
        raise shared.OperationError(result.stderr.strip() or f"Could not verify {unit}")
    return fields


def inspect_audio_environment(audit, context, environment):
    for key, value in environment.items():
        if (key in ("LD_PRELOAD", "LD_LIBRARY_PATH", "LADSPA_PATH")
                or key.startswith(("PIPEWIRE_", "WIREPLUMBER_"))) and APP_MARKER.search(value):
            audit.residues.add(f"{context} still references the application in {key}")


def inspect_units(audit, before):
    environments = {}
    for unit in uninstall.UNITS:
        status = audit.attempt(f"Unit {unit}", uninstall.unit_status, unit)
        if status and (status["LoadState"] != "not-found" or not uninstall.stopped(status)):
            audit.residues.add(f"Unit {unit}: {status['LoadState']}, {status['ActiveState']}")
    audio_fields = {}
    for unit in (*services.AUDIO_UNITS, "steamvr.service"):
        fields = audit.attempt(f"Service {unit}", unit_properties, unit)
        if not fields:
            continue
        if unit in services.AUDIO_UNITS:
            audio_fields[unit] = fields
        else:
            audit.notes.add(f"SteamVR service: {fields['LoadState']}, {fields['ActiveState']}/{fields.get('SubState', 'unknown')}")
            previous = before.get(unit, {}).get("ActiveState")
            if previous == "active" and fields["ActiveState"] != previous:
                audit.health.add(f"SteamVR was active in the baseline and is now {fields['ActiveState']}")
        for key, value in fields.items():
            if APP_MARKER.search(value):
                audit.residues.add(f"Service {unit} still references the application in {key}")
        environments[unit] = audit.attempt(f"Environment of {unit}", shared.systemd_environment,
                                           fields.get("Environment", "")) or {}
        pid = fields.get("MainPID", "0")
        if unit in services.AUDIO_UNITS and pid.isdecimal() and pid != "0":
            maps = audit.attempt(f"Loaded libraries for {unit}", Path(f"/proc/{pid}/maps").read_text) or ""
            for line in maps.splitlines():
                mapping = line.split(maxsplit=5)
                if len(mapping) == 6 and APP_MARKER.search(mapping[5]):
                    audit.residues.add(f"{unit} has mapped {mapping[5]}")
            raw = audit.attempt(f"Running environment of {unit}", Path(f"/proc/{pid}/environ").read_bytes)
            if raw is not None:
                pairs = (entry.split("=", 1) for entry in os.fsdecode(raw).split("\0") if "=" in entry)
                inspect_audio_environment(audit, unit, dict(pairs))
    return environments, audio_fields


def active_audio_files(audit, units):
    paths = {STOCK_TRACKER}
    for fields in units.values():
        for key in ("FragmentPath", "DropInPaths"):
            paths.update(Path(part) for part in fields.get(key, "").split() if part.startswith("/"))
        pid = fields.get("MainPID", "0")
        if pid.isdecimal() and pid != "0":
            executable = audit.attempt(f"Native audio executable PID {pid}", os.readlink, f"/proc/{pid}/exe")
            if executable and executable.endswith(" (deleted)"):
                audit.health.add(f"An audio service is running a deleted executable: {executable}")
            elif executable and Path(executable).is_absolute():
                paths.add(Path(executable))
        environment = fields.get("EnvironmentFiles", "")
        for filename in re.findall(r"(/\S+) \(ignore_errors=(?:yes|no)\)", environment):
            inspect_config_file(audit, Path(filename))
    return paths


def confirm_audio_stability(audit, units):
    keys = ("ActiveState", "SubState", "MainPID", "NRestarts", "InvocationID",
            "ActiveEnterTimestampMonotonic", "ActiveExitTimestampMonotonic")
    stable = True
    for unit, before in units.items():
        after = audit.attempt(f"Final status of {unit}", unit_properties, unit)
        if after is None:
            stable = False
        elif any(before.get(key) != after.get(key) for key in keys):
            audit.unknown.add(f"{unit} changed state or restarted during the audit")
            stable = False
    if stable and len(units) == len(services.AUDIO_UNITS):
        audit.notes.add("Audio service state and restart counters stayed stable during the audit.")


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
    if not services.probe_units_running(audit, "live audio graph check", uninstall.PIPEWIRE, shared.WIREPLUMBER):
        return None
    client = shared.graph()
    inspect_graph(audit, client, "PipeWire")
    manager = client
    if shared.metadata_entries(client, "filters") is None:
        if not services.probe_units_running(audit, "PipeWire manager graph check", uninstall.PIPEWIRE, shared.WIREPLUMBER):
            return None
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
        audit.unknown.add("Historical VAD and microphone mute values require a pre-uninstall restore.json baseline")
        return
    if baseline.get("legacy"):
        audit.unknown.add("The baseline predates tracking some audio changes")
    if (expected := baseline.get("vad")) is not None:
        if len(expected) != 2 or not all(type(value) in (int, float) and math.isfinite(value) for value in expected):
            raise ValueError("Invalid VAD baseline")
        if vad is None:
            audit.unknown.add("The saved VAD values cannot be checked because the controls are unavailable")
        elif not all(math.isclose(actual, before, abs_tol=0.001) for actual, before in zip(vad, expected)):
            audit.residues.add(f"VAD differs from baseline: current {vad}, before installation {expected}")
        else:
            audit.notes.add("VAD matches the baseline.")
    elif vad is not None:
        audit.unknown.add("The available VAD controls have no recorded pre-installation values")
    for identity, change in baseline["mutes"].items():
        name, before = (change["name"], change["before"]) if isinstance(change, dict) else (identity, change)
        key = (change["file"], change["key"]) if isinstance(change, dict) else (None, None)
        if isinstance(change, dict) and before == uninstall.applied_mute_for_recovery(change):
            continue
        readings = []
        node = shared.microphone(objects, name)
        if node is not None and (not key[1] or uninstall.mute_state_key(objects, node) == key):
            if services.probe_units_running(audit, f"live mute check of {name}", uninstall.PIPEWIRE, shared.WIREPLUMBER):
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


def configured_audio_defaults(audit, objects, before):
    if before is None:
        audit.unknown.add("Configured default audio routes require a pre-uninstall PipeWire snapshot from just logs")
        return
    current = shared.metadata(objects, "default") or {}
    for key in set(before) | {key for key in current if key.startswith("default.configured.audio.")}:
        saved, observed = uninstall.node_name(before.get(key)), uninstall.node_name(current.get(key))
        if saved != observed:
            audit.health.add(f"Configured audio route differs for {key}: {saved} → {observed}")


def inspect(audit, home, current, state_path, reference):
    baseline = reference.get("state")
    manager = audit.attempt("User systemd environment", shared.systemctl, "show-environment")
    manager_env = audit.attempt("User systemd environment", shared.systemd_environment, manager.stdout) if manager else {}
    manager_env = manager_env or {}
    inspect_audio_environment(audit, "User systemd environment", manager_env)
    for scope in ("user", "system"):
        audit.attempt(f"{scope} systemd inventory", services.inspect_manager, audit, scope, APP_MARKER)
    before = reference.get("units", {})
    service_envs, audio_units = inspect_units(audit, before)
    missing = set(services.AUDIO_UNITS) - before.keys()
    if missing:
        audit.unknown.add("Missing pre-uninstall service states for " + ", ".join(sorted(missing)))
    services.inspect_audio_units(audit, audio_units, before)
    services.inspect_pulse(audit, audio_units)
    audit.attempt("Audio recovery journal", services.inspect_recovery_journal,
                  audit, reference.get("since"), audio_units, before)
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
    process_names = audit.attempt("System process inventory", shared.run, "ps", "-eo", "pid=,comm=")
    if process_names:
        for line in process_names.stdout.splitlines():
            pid, _, name = line.strip().partition(" ")
            if pid.isdecimal() and APP_MARKER.search(name):
                audit.residues.add(f"Application process PID {pid}")
    audit.attempt("Filesystem scan", related_files, audit, home, roots)
    audit.attempt("Integration config", inspect_config, audit, roots, environments)
    saved_mutes = audit.attempt("Saved audio state", inspect_state, audit, roots, mute_root) or {}
    objects = audit.attempt("Live audio", inspect_audio, audit)
    if objects is not None:
        audit.attempt("Historical audio values", check_preferences, audit, objects, baseline or state, saved_mutes)
        audit.attempt("Historical audio routes", configured_audio_defaults, audit, objects, reference.get("defaults"))
    paths = active_audio_files(audit, audio_units)
    for path in sorted(paths):
        if path == STOCK_TRACKER or path.suffix in (".service", ".socket", ".conf", ".lua"):
            inspect_config_file(audit, path)
    audit.attempt("Effective SteamOS audio files", services.verify_vendor_files, audit, paths)
    confirm_audio_stability(audit, audio_units)


def collect_audit(reference):
    os.environ.setdefault("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}")
    os.environ.setdefault("DBUS_SESSION_BUS_ADDRESS", f"unix:path={os.environ['XDG_RUNTIME_DIR']}/bus")
    audit = Audit()
    try:
        home, current, state_path = shared.user_paths()
        with shared.operation_lock(home):
            inspect(audit, home, current, state_path, reference)
    except (shared.OperationError, OSError, ValueError) as error:
        audit.unknown.add(str(error))
    return audit


def report(reference):
    audit = collect_audit(reference)
    print(json.dumps({
        "findings": list(audit.findings()),
        "residue": bool(audit.residues),
        "unhealthy": bool(audit.health),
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
        elif scan == "source-project":
            inspect_source_project(audit, path)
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
