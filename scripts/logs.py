"""Fetch Frame Mic Tuner diagnostics and exported WAVs over SSH."""

import argparse
from datetime import datetime, timezone
import ipaddress
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile


TEMP = Path(__file__).resolve().parents[1] / "temp"
COLLECTOR = Path(__file__).with_name("collect_frame_logs.py")


def headset_ip(explicit, saved):
    if not explicit:
        try:
            explicit = saved.read_text(encoding="ascii").strip()
        except FileNotFoundError:
            explicit = input("Steam Frame IP: ").strip()
    return str(ipaddress.ip_address(explicit))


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


def fetch(address, parent):
    ssh = [
        "ssh", "-T", "-o", "BatchMode=no", "-o", "ControlPath=none",
        "-o", "ConnectTimeout=10", "-o", "ServerAliveInterval=10",
        "-o", "ServerAliveCountMax=3", "-o", "PubkeyAuthentication=no",
        "-o", "PreferredAuthentications=keyboard-interactive,password", f"steamos@{address}",
        "LC_ALL=C TMPDIR=/tmp python3 -B -",
    ]
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S.%fZ")
    destination = parent / stamp
    with tempfile.TemporaryDirectory(prefix=".collect-", dir=parent) as work:
        staging = Path(work) / "bundle"
        # OpenSSH reads the password from the terminal. Standard input carries
        # the script and standard output carries the diagnostic archive.
        with tempfile.TemporaryFile(dir=work) as stream:
            subprocess.run(ssh, input=COLLECTOR.read_bytes(), stdout=stream, check=True)
            stream.seek(0)
            unpack(stream, staging)
        manifest = json.loads((staging / "manifest.json").read_text(encoding="utf-8"))
        staging.chmod(0o700)
        staging.rename(destination)
    return destination, manifest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ip", nargs="?", help="Set or replace the saved Steam Frame IP address")
    args = parser.parse_args()
    saved = TEMP / "steam-frame-ip"
    try:
        address = headset_ip(args.ip, saved)
        parent = TEMP / "logs"
        parent.mkdir(parents=True, exist_ok=True, mode=0o700)
        destination, manifest = fetch(address, parent)
        with tempfile.TemporaryDirectory(dir=TEMP) as work:
            cache = Path(work) / saved.name
            cache.write_text(address + "\n", encoding="ascii")
            cache.replace(saved)
        print(f"Saved to {destination}")
        print(f"Exported WAVs: {manifest['recordings']}. See manifest.json for collection results.")
    except KeyboardInterrupt:
        return 130
    except (OSError, EOFError, ValueError, subprocess.CalledProcessError, tarfile.TarError) as error:
        print(f"Could not collect Steam Frame diagnostics: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
