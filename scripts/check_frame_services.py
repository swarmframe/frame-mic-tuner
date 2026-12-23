"""Read-only SteamOS service, package and recovery checks."""

import gzip
import hashlib
import json
from pathlib import Path
import re

import install_shared as shared
import uninstall


PIPEWIRE_SOCKET = "pipewire.socket"
CORE_UNITS = (uninstall.PIPEWIRE, PIPEWIRE_SOCKET, shared.WIREPLUMBER)
PULSE_UNITS = (uninstall.PIPEWIRE_PULSE, uninstall.PIPEWIRE_PULSE_SOCKET)
AUDIO_UNITS = CORE_UNITS + PULSE_UNITS
STARTED = "39f53479d3a045ac8e11786248231fbf"
STOPPED = "9d1aaa27d60140bd96365438aad20286"


def rows(text):
    return [line.split() for line in text.splitlines() if line.strip()]


def inspect_manager(audit, scope, app_marker):
    def query(*args):
        return shared.run("systemctl", f"--{scope}", "--no-pager", "--no-legend", "--plain", "--full", *args).stdout

    installed = audit.attempt(f"Installed {scope} units", query, "list-unit-files")
    for fields in rows(installed or ""):
        if app_marker.search(fields[0]):
            audit.residues.add(f"Installed {scope} unit {fields[0]} ({fields[1]})")
    loaded = audit.attempt(f"Loaded {scope} units", query, "list-units", "--all")
    failures = []
    for name, load, active, *_ in rows(loaded or ""):
        if app_marker.search(name) and (load, active) != ("not-found", "inactive"):
            audit.residues.add(f"Loaded {scope} unit {name} ({load}, {active})")
        if active == "failed" and name.endswith((".service", ".socket")):
            failures.append(name)
            audit.health.add(f"Failed {scope} unit {name}")
    if loaded is not None and not failures:
        audit.notes.add(f"No failed {scope} services or sockets.")
    pending = audit.attempt(f"Pending {scope} jobs", query, "list-jobs")
    for _, name, operation, *_ in rows(pending or ""):
        if name in AUDIO_UNITS and operation in ("stop", "restart", "try-restart", "reload-or-restart"):
            audit.unknown.add(f"A {scope} {operation} job for {name} is still pending")


def socket_ready(fields):
    # Socket activation transitions an active socket from listening to running.
    return (fields.get("LoadState") == "loaded" and fields.get("ActiveState") == "active"
            and fields.get("SubState") in ("listening", "running") and bool(fields.get("Listen")))


def probe_units_running(audit, probe, *units):
    # Connecting to an idle activation socket can start its service.
    for unit in units:
        status = audit.attempt(f"Status before {probe} of {unit}", uninstall.unit_status, unit)
        if status is None or not uninstall.audio_unit_ready(unit, status):
            audit.unknown.add(f"Skipped {probe} because {unit} was not confirmed running")
            return False
    return True


def inspect_audio_units(audit, fields, before):
    for unit in AUDIO_UNITS:
        current = fields.get(unit)
        if current is None:
            audit.unknown.add(f"Missing the systemd status of {unit}")
            continue
        load, active, sub = (current.get(key, "unknown") for key in ("LoadState", "ActiveState", "SubState"))
        prior = before.get(unit, {})
        # A socket-activated PulseAudio daemon can legitimately be idle.
        required = unit in (*CORE_UNITS, uninstall.PIPEWIRE_PULSE_SOCKET) or prior.get("ActiveState") == "active"
        if load != "loaded" or current.get("UnitFileState") in ("masked", "masked-runtime"):
            audit.health.add(f"Native audio unit {unit} is unavailable ({load}, {current.get('UnitFileState', '')})")
        if active == "failed" or current.get("Result") not in (None, "", "success"):
            audit.health.add(f"Native audio unit {unit} has failed ({active}, {current.get('Result', '')})")
        elif active not in ("active", "inactive"):
            audit.unknown.add(f"Native audio unit {unit} is still {active}")
        elif required and active != "active":
            audit.health.add(f"Expected {unit} to be active, found {active}")
        elif active == "active":
            if unit.endswith(".socket"):
                ready = socket_ready(current)
            else:
                ready = sub == "running" and current.get("MainPID", "0").isdigit() and int(current["MainPID"]) > 0
            if not ready:
                audit.health.add(f"Native audio unit {unit} is active but is not ready ({sub})")
        if current.get("NeedDaemonReload") == "yes":
            audit.unknown.add(f"systemd has not loaded the current on-disk definition of {unit}")
        if prior.get("ActiveState") in ("active", "inactive") and prior["ActiveState"] != active:
            audit.health.add(f"{unit} differs from the saved service state ({prior['ActiveState']} → {active})")
        audit.notes.add(f"Native audio {unit}: {load}, {active}/{sub}")


def inspect_pulse(audit, fields):
    pulse = fields.get(uninstall.PIPEWIRE_PULSE, {})
    socket = fields.get(uninstall.PIPEWIRE_PULSE_SOCKET, {})
    if pulse.get("ActiveState") != "active":
        if pulse.get("ActiveState") == "inactive" and socket_ready(socket):
            if socket["SubState"] == "listening":
                audit.notes.add("PulseAudio compatibility is idle with a listening socket. The audit left it idle.")
            else:
                audit.unknown.add("PulseAudio compatibility is idle while its socket reports running")
        return
    if not socket_ready(socket):
        audit.health.add("Running PulseAudio compatibility service has no usable native socket")
        return
    match = re.search(r"(/\S+) \(Stream\)", socket.get("Listen", ""))
    if not match:
        audit.unknown.add("Could not identify the native PulseAudio Unix socket")
        return
    if not probe_units_running(audit, "PulseAudio probe", uninstall.PIPEWIRE, uninstall.PIPEWIRE_PULSE):
        return
    result = audit.attempt("PulseAudio compatibility endpoint", shared.run,
                           "pactl", f"--server=unix:{match[1]}", "info")
    if result:
        reported = dict(line.split(": ", 1) for line in result.stdout.splitlines() if ": " in line)
        if "PipeWire" in reported.get("Server Name", "") and reported.get("Default Sink") and reported.get("Default Source"):
            audit.notes.add("The live PipeWire PulseAudio endpoint returned its default sink and source.")
        else:
            audit.health.add("The PulseAudio endpoint did not return PipeWire default audio devices")


def mtree_hashes(data):
    if data.startswith(b"\x1f\x8b"):
        data = gzip.decompress(data)
    hashes = {}
    for line in data.decode("utf-8").splitlines():
        fields = line.split()
        if fields and fields[0].startswith("./"):
            for field in fields[1:]:
                if field.startswith("sha256digest="):
                    hashes[fields[0][2:]] = field.partition("=")[2]
                    break
    return hashes


def verify_vendor_files(audit, paths):
    db = shared.run("pacman-conf", "DBPath", timeout=5).stdout.strip()
    if not Path(db).is_absolute():
        raise ValueError("Could not locate the SteamOS package database")
    manifests = {}
    verified = 0
    for path in sorted(paths):
        def verify():
            resolved = path.resolve(strict=True)
            owner = shared.run("pacman", "-Qoq", "--", str(resolved), timeout=5).stdout.strip()
            if owner not in manifests:
                package, version = shared.run("pacman", "-Q", "--", owner, timeout=5).stdout.split()
                manifest = Path(db) / "local" / f"{package}-{version}" / "mtree"
                manifests[owner] = mtree_hashes(manifest.read_bytes())
            expected = manifests[owner].get(resolved.as_posix().lstrip("/"))
            if not expected:
                raise ValueError("SteamOS package has no recorded digest for this file")
            with resolved.open("rb") as source:
                actual = hashlib.file_digest(source, "sha256").hexdigest()
            if actual != expected:
                audit.health.add(f"Native audio file differs from its installed SteamOS package: {path}")
                return False
            return True

        verified += audit.attempt(f"SteamOS package integrity for {path}", verify) is True
    if verified:
        audit.notes.add(f"SteamOS package digests matched {verified} of {len(paths)} inspected native audio files.")


def inspect_recovery_events(audit, entries, current, before):
    pending, stopped, restored = set(), set(), set()
    for entry in entries:
        unit = entry.get("USER_UNIT")
        if unit not in AUDIO_UNITS or entry.get("JOB_RESULT") != "done":
            continue
        message_id = entry.get("MESSAGE_ID")
        if message_id == STOPPED:
            pending.add(unit)
            stopped.add(unit)
        elif message_id == STARTED and unit in pending:
            pending.remove(unit)
            restored.add(unit)
    for unit in sorted(pending):
        if before.get(unit, {}).get("ActiveState") == current.get(unit, {}).get("ActiveState") == "inactive":
            audit.notes.add(f"After its last recorded stop, {unit} matches its original inactive state.")
        else:
            audit.unknown.add(f"The journal has a stop for {unit} without a later successful start in the checked window")
    for unit in sorted(restored - pending):
        audit.notes.add(f"The journal records a successful start after the stop of {unit}.")
    if not stopped:
        audit.notes.add("No completed audio stops were recorded in the inspected journal window.")


def inspect_recovery_journal(audit, since, current, before):
    if not since:
        audit.unknown.add("Audio restart history requires the start time of the uninstall (check-clean's since argument)")
        return
    command = ("journalctl", "--user", "--no-pager", "--output=json", "--output-fields=USER_UNIT,JOB_RESULT,MESSAGE_ID")
    matches = ("_COMM=systemd", *(f"USER_UNIT={unit}" for unit in AUDIO_UNITS))
    previous = shared.run(*command, f"--until={since}", "--lines=1", *matches, timeout=10).stdout
    if not previous.strip():
        audit.unknown.add("The retained user journal does not demonstrate coverage at the start of the uninstall window")
    result = shared.run(*command, f"--since={since}", "--lines=513", *matches, timeout=10)
    entries = [json.loads(line) for line in result.stdout.splitlines() if line.strip()]
    if len(entries) > 512:
        audit.unknown.add("The audio journal exceeds the inspection limit. Supply a narrower uninstall window")
    inspect_recovery_events(audit, entries, current, before)
