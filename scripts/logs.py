"""Fetch Frame Mic Tuner diagnostics and exported WAVs over SSH."""

import argparse
from datetime import datetime, timezone
import ipaddress
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile


TEMP = Path(__file__).resolve().parents[1] / "temp"
SAVED_IP = TEMP / "steam-frame-ip"
COLLECTOR = Path(__file__).with_name("collect_frame_logs.py")
EVENTS = "diagnostics/events.txt"
DIAGNOSTIC_EVENT = re.compile(r"frame-mic-diag level=(notice|warning) event=([a-z][a-z0-9_.]*)\b")


def live_snapshot(staging, commands):
    units_path = "system/user-unit-properties.txt"
    unit_names = {"frame-mic-tuner.service", "frame-mic-tuner-denoise.service",
                  "pipewire.service", "wireplumber.service"}
    properties = {"LoadState", "ActiveState", "SubState", "Result", "NRestarts", "MainPID", "ExecMainCode",
                  "ExecMainStatus", "Slice", "CPUWeight", "MemoryCurrent", "MemoryPeak", "MemoryLow",
                  "ManagedOOMPreference", "Restart", "RestartUSec"}
    units = {}
    for block in (staging / units_path).read_text(encoding="utf-8", errors="replace").split("\n\n"):
        fields = dict(line.split("=", 1) for line in block.splitlines() if "=" in line)
        if fields.get("Id") in unit_names:
            units[fields["Id"]] = {key: value for key, value in fields.items() if key in properties}

    graph_path = "audio/pw-dump.json"
    tracker_ready = None
    if commands[graph_path].get("exit") == 0:
        try:
            graph = json.loads((staging / graph_path).read_bytes())
            if not isinstance(graph, list):
                raise ValueError("Expected an array of PipeWire objects")
            tracker_ready = any(obj.get("type") == "PipeWire:Interface:Client"
                                and ((obj.get("info") or {}).get("props") or {}).get("frame-mic.tracker-ready")
                                in (True, "true") for obj in graph)
        except (ValueError, AttributeError):
            pass
    return {"tracker_ready_property_observed": tracker_ready, "user_units": units}


def journal_timestamp(line):
    # journalctl's short-iso-precise format uses an ISO timestamp with a UTC offset.
    token = line.split(maxsplit=1)[0]
    if token.endswith("Z"):
        token = token[:-1] + "+00:00"
    try:
        stamp = datetime.fromisoformat(token)
    except ValueError:
        return datetime.min.replace(tzinfo=timezone.utc)
    return stamp if stamp.tzinfo is not None else stamp.replace(tzinfo=timezone.utc)


def summarize_diagnostics(staging, manifest):
    collection = manifest["commands"][EVENTS]
    events = {}
    newest = {}
    total = warnings = 0
    with (staging / EVENTS).open(encoding="utf-8", errors="replace") as timeline:
        for line in timeline:
            match = DIAGNOSTIC_EVENT.search(line)
            if not match:
                continue
            level, name = match.groups()
            item = events.setdefault(name, {"observed": 0, "warnings": 0})
            item["observed"] += 1
            total += 1
            fields = ("latest",)
            if level == "warning":
                item["warnings"] += 1
                warnings += 1
                fields = ("latest", "latest_warning")
            stamp = journal_timestamp(line)
            for field in fields:
                key = (name, field)
                if key not in newest or stamp >= newest[key]:
                    newest[key] = stamp
                    item[field] = line.rstrip("\n")
    summary = {
        "journal_query": collection,
        "events_observed": total,
        "warnings_observed": warnings,
        "events": events,
        "live_snapshot": live_snapshot(staging, manifest["commands"]),
        "scope": "At most 2000 tagged events in accessible journals from the past 7 days. "
                 "Counts describe collected evidence. Use the live snapshots to check current state.",
    }
    if "audio_trace" in manifest:
        summary["audio_trace"] = manifest["audio_trace"]
    (staging / "diagnostics/summary.json").write_text(
        json.dumps(summary, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    return summary


def headset_ip(explicit, saved):
    if not explicit:
        try:
            explicit = saved.read_text(encoding="ascii").strip()
        except FileNotFoundError:
            explicit = input("Steam Frame IP: ").strip()
    return str(ipaddress.ip_address(explicit))


def save_headset_ip(address, saved):
    saved.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    with tempfile.TemporaryDirectory(dir=saved.parent) as work:
        cache = Path(work) / saved.name
        cache.write_text(address + "\n", encoding="ascii")
        cache.replace(saved)


def headset_ssh(address, live_seconds=0):
    return [
        "ssh", "-T", "-o", "BatchMode=no", "-o", "ControlPath=none",
        "-o", "ClearAllForwardings=yes", "-o", "ForwardAgent=no", "-o", "ForwardX11=no",
        "-o", "PermitLocalCommand=no",
        "-o", "ConnectTimeout=10", "-o", "ServerAliveInterval=10",
        "-o", "ServerAliveCountMax=3", "-o", "PubkeyAuthentication=no",
        "-o", "PreferredAuthentications=keyboard-interactive,password", f"steamos@{address}",
        f"LC_ALL=C TMPDIR=/tmp python3 -B - {int(live_seconds)}",
    ]


def unpack(stream, destination):
    with tarfile.open(fileobj=stream, mode="r:gz") as archive:
        for item in archive:
            parts = item.name.split("/")
            if not item.isfile() or any(part in ("", ".", "..") for part in parts):
                raise ValueError(f"Unexpected diagnostic archive entry: {item.name!r}")
            target = destination.joinpath(*parts)
            target.parent.mkdir(parents=True, exist_ok=True)
            with archive.extractfile(item) as source, target.open("xb") as output:
                shutil.copyfileobj(source, output)


def fetch(address, parent, live_seconds=0):
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S.%fZ")
    destination = parent / stamp
    with tempfile.TemporaryDirectory(prefix=".collect-", dir=parent) as work:
        staging = Path(work) / "bundle"
        # OpenSSH reads the password from the terminal. Standard input carries
        # the script and standard output carries the diagnostic archive.
        with tempfile.TemporaryFile(dir=work) as stream:
            subprocess.run(headset_ssh(address, live_seconds), input=COLLECTOR.read_bytes(), stdout=stream, check=True)
            stream.seek(0)
            unpack(stream, staging)
        manifest = json.loads((staging / "manifest.json").read_text(encoding="utf-8"))
        summary = summarize_diagnostics(staging, manifest)
        staging.chmod(0o700)
        staging.rename(destination)
    return destination, manifest, summary


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ip", nargs="?", help="Set or replace the saved Steam Frame IP address")
    parser.add_argument("--live", type=int, default=0, metavar="SECONDS",
                        help="Sample the live audio graph for up to 60 seconds (0 takes a single snapshot)")
    args = parser.parse_args()
    if not 0 <= args.live <= 60:
        parser.error("--live must be between 0 and 60 seconds")
    try:
        address = headset_ip(args.ip, SAVED_IP)
        parent = TEMP / "logs"
        parent.mkdir(parents=True, exist_ok=True, mode=0o700)
        destination, manifest, summary = fetch(address, parent, args.live)
        save_headset_ip(address, SAVED_IP)
        print(f"Saved to {destination}")
        print(f"Diagnostic events observed: {summary['events_observed']} ({summary['warnings_observed']} warnings). "
              "See diagnostics/summary.json and diagnostics/events.txt.")
        if summary["journal_query"].get("exit") != 0:
            print("The diagnostic journal query did not complete successfully. See manifest.json.")
        if "audio_trace" in summary:
            trace = summary["audio_trace"]
            print(f"Audio trace: {trace['graph_samples']} graph snapshots, "
                  f"{trace['samples_with_capture']} with active capture streams, "
                  f"{trace['profile_samples']} profiler samples. See audio/live/timeline.json.")
        print(f"Exported WAVs: {manifest['recordings']}. See manifest.json for collection results.")
    except KeyboardInterrupt:
        return 130
    except (OSError, EOFError, ValueError, subprocess.CalledProcessError, tarfile.TarError) as error:
        print(f"Could not collect Steam Frame diagnostics: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
