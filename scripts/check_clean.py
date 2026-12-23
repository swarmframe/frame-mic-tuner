"""Check a Steam Frame for uninstall remnants over SSH."""

import argparse
import json
from pathlib import Path
import subprocess
import sys

if __package__:
    from . import logs
else:
    import logs


ROOT = Path(__file__).resolve().parents[1]
CHECKER = ROOT / "scripts/check_frame_clean.py"


def remote_script(baseline):
    # Supply the current uninstaller's inventory in memory. The headset may
    # have already removed its copies of both modules.
    sources = [(name, (ROOT / f"{name}.py").read_bytes()) for name in ("install_shared", "uninstall")]
    return f"""
import sys
from types import ModuleType
for name, source in {sources!r}:
    module = ModuleType(name)
    sys.modules[name] = module
    exec(compile(source, name + '.py', 'exec'), module.__dict__)
exec(compile({CHECKER.read_bytes()!r}, 'check_frame_clean.py', 'exec'))
sys.exit(10 + main({baseline!r}))
""".encode("utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ip", nargs="?", help="Set or replace the saved Steam Frame IP address")
    parser.add_argument("--baseline", help="Pre-uninstall app/restore.json from this installation and headset")
    args = parser.parse_args()
    try:
        baseline = Path(args.baseline).read_text(encoding="utf-8") if args.baseline else None
        if baseline is not None and not isinstance(json.loads(baseline), dict):
            raise ValueError("Expected a JSON object in the baseline")
        address = logs.headset_ip(args.ip, logs.SAVED_IP)
        result = subprocess.run(logs.headset_ssh(address), input=remote_script(baseline))
        if result.returncode not in (10, 11, 12):
            raise ValueError(f"SSH or remote checker exited with status {result.returncode}")
        logs.save_headset_ip(address, logs.SAVED_IP)
        return result.returncode - 10
    except KeyboardInterrupt:
        return 130
    except (OSError, EOFError, ValueError) as error:
        print(f"Could not complete Steam Frame cleanup check: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
