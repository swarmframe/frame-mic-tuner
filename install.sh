#!/usr/bin/env bash
# Install or update Frame Mic Tuner on a Steam Frame. Run it on the headset as the normal user (no sudo
# needed), either from a downloaded release (extract the tar.gz first) or from a cloned repository
# (this builds it):
#   ./install.sh                     build if needed, then install or update
#   ./install.sh --autostart         same, and also start it together with SteamVR from now on
#   ./uninstall.py                   stop, remove and verify the app and restore SteamOS audio
#   ./install.sh --uninstall         same as ./uninstall.py (--purge is accepted for older callers)
#
# Installation does not restart system audio. A new WirePlumber script takes effect after the next reboot.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
usage() {
    sed -n '2,7p' "$0" | sed 's/^# \{0,1\}//'
}

uninstall=0
purge=0
for arg in "$@"; do
    case "$arg" in
        --autostart) ;;
        --uninstall) uninstall=1 ;;
        --purge) purge=1 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Unknown option: $arg" >&2; usage >&2; exit 2 ;;
    esac
done
if [[ $purge -eq 1 && $uninstall -eq 0 ]]; then
    echo "--purge only works together with --uninstall." >&2
    exit 2
fi

if [[ $uninstall -eq 1 ]]; then
    if [[ -x "$here/uninstall.py" ]]; then
        exec "$here/uninstall.py"
    fi
    exec "$HOME/.local/bin/frame-mic-tuner-uninstall"
fi

if ! command -v python3 >/dev/null 2>&1; then
    echo "Missing tool: python3" >&2
    exit 1
fi
exec python3 "$here/apply_release.py" "$@"
