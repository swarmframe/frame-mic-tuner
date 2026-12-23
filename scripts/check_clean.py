"""Check a Steam Frame for uninstall remnants over SSH."""

import argparse
import base64
from datetime import datetime, timezone
import json
from pathlib import Path
import shlex
import subprocess
import sys
import zlib

if __package__:
    from . import logs
else:
    import logs


ROOT = Path(__file__).resolve().parents[1]
CHECKER = ROOT / "scripts/check_frame_clean.py"


def remote_script(entry, argument):
    # Supply the current uninstaller's inventory in memory. The headset may
    # have already removed its copies of both modules.
    sources = [(name, (ROOT / f"{name}.py").read_bytes()) for name in ("install_shared", "uninstall")]
    sources.append(("check_frame_services", CHECKER.with_name("check_frame_services.py").read_bytes()))
    return f"""
import sys
from types import ModuleType
for name, source in {sources!r}:
    module = ModuleType(name)
    sys.modules[name] = module
    exec(compile(source, name + '.py', 'exec'), module.__dict__)
exec(compile({CHECKER.read_bytes()!r}, 'check_frame_clean.py', 'exec'))
sys.exit({entry}({argument!r}))
""".encode("utf-8")


def check_protected(ssh, checks):
    paths = sorted({path for _, path, _ in checks})
    print(f"Rechecking {len(paths)} protected path(s) with sudo on the Steam Frame…", flush=True)
    for path in paths:
        print(f"  {path}", flush=True)
    source = base64.b64encode(zlib.compress(remote_script("report_privileged", checks))).decode("ascii")
    launcher = f"import base64,zlib; exec(zlib.decompress(base64.b64decode({source!r})))"
    # A remote TTY lets sudo prompt directly. When there is no terminal, sudo
    # can still run if the headset authorizes the command without a prompt.
    interactive = sys.stdin.isatty()
    sudo = ["sudo", *([] if interactive else ["-n"]), "--", "/usr/bin/python3", "-I", "-B", "-c", launcher]
    command = [ssh[0], "-tt" if interactive else "-T", *ssh[2:-1], shlex.join(sudo)]
    try:
        result = subprocess.run(command, stdin=None if interactive else subprocess.DEVNULL)
        if 10 <= result.returncode <= 13:
            flags = result.returncode - 10
            if not flags & 2:
                print(f"Protected filesystem checks completed for {len(paths)} path(s).", flush=True)
            return bool(flags & 1), bool(flags & 2)
        failure = f"SSH or sudo exited with status {result.returncode}"
    except OSError as error:
        failure = str(error)
    for path in paths:
        print(f"[UNVERIFIED] Protected path {path}: {failure}")
    return False, True


def finish(residue, unknown, unhealthy=False):
    if unknown:
        print("Some checks remain unverified.")
    if residue:
        if unknown:
            print("Confirmed uninstall remnants or audio changes were found.")
        else:
            print("Check completed. Uninstall remnants or audio changes were found.")
        return 1
    if unhealthy:
        print("The check found SteamOS service or audio health problems.")
        return 1
    if unknown:
        print("Result: cleanup could not be verified.")
        return 2
    print("No uninstall remnants found in the inspected scope. Native audio checks passed.")
    return 0


def read_baseline(path):
    state = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(state, dict) or state.get("version") != 1:
        raise ValueError("Expected a version 1 restore.json baseline")
    bundle = path.parent.parent
    manifest_path = bundle / "manifest.json"
    manifest = json.loads(manifest_path.read_bytes()) if manifest_path.is_file() else {}
    commands = manifest.get("commands", {})
    units, defaults = {}, None
    unit_path = "system/user-unit-properties.txt"
    if commands.get(unit_path, {}).get("exit") == 0:
        for block in (bundle / unit_path).read_text(encoding="utf-8").split("\n\n"):
            fields = dict(line.split("=", 1) for line in block.splitlines() if "=" in line)
            if unit := fields.get("Id"):
                units[unit] = {key: fields[key] for key in ("LoadState", "ActiveState") if key in fields}
    graph_path = "audio/pw-dump.json"
    if commands.get(graph_path, {}).get("exit") == 0:
        for obj in json.loads((bundle / graph_path).read_bytes()):
            if obj.get("props", {}).get("metadata.name") == "default":
                defaults = {item["key"]: item.get("value") for item in obj.get("metadata", ())
                            if item.get("subject") == 0 and item["key"].startswith("default.configured.audio.")}
                break
    captured = manifest.get("collected_at")
    since = datetime.fromisoformat(captured).astimezone(timezone.utc).strftime("%Y-%m-%d %H:%M:%S UTC") if captured else ""
    return {"state": state, "units": units, "defaults": defaults, "since": since}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ip", nargs="?", help="Set or replace the saved Steam Frame IP address")
    parser.add_argument("--baseline", help="Pre-uninstall app/restore.json from this installation and headset")
    parser.add_argument("--since", default="", help="Headset journal time at or before the uninstall started")
    args = parser.parse_args()
    try:
        baseline = read_baseline(Path(args.baseline)) if args.baseline else {}
        if args.since:
            baseline["since"] = args.since
        address = logs.headset_ip(args.ip, logs.SAVED_IP)
        ssh = logs.headset_ssh(address)
        print("Checking Steam Frame files, user services and audio state…", flush=True)
        result = subprocess.run(ssh, input=remote_script("report", baseline), stdout=subprocess.PIPE)
        if result.returncode:
            raise ValueError(f"SSH or remote checker exited with status {result.returncode}")
        report = json.loads(result.stdout)
        logs.save_headset_ip(address, logs.SAVED_IP)
        for line in report["findings"]:
            print(line)
        residue, unknown = report["residue"], report["unknown"]
        if report["blocked"]:
            extra_residue, extra_unknown = check_protected(ssh, report["blocked"])
            residue |= extra_residue
            unknown |= extra_unknown
        return finish(residue, unknown, report["unhealthy"])
    except KeyboardInterrupt:
        return 130
    except (OSError, EOFError, ValueError, KeyError, TypeError) as error:
        print(f"Could not complete Steam Frame cleanup check: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
