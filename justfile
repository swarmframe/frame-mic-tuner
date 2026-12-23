default:
    @just --list

# Build and test the Steam Frame release in Linux ARM64, on macOS or Linux.
build:
    ./scripts/build.sh

# Bump the app version in VERSION.
up-version part="patch":
    python3 scripts/version.py bump -- {{quote(part)}}

# Fetch Steam Frame diagnostics and exported WAVs into temp/logs.
logs ip="":
    python3 -B scripts/logs.py {{quote(ip)}}

# Check the Steam Frame for uninstall remnants and verify its audio stack.
[no-exit-message]
check-clean ip="" baseline="" since="":
    python3 -B scripts/check_clean.py --baseline {{quote(baseline)}} --since={{quote(since)}} -- {{quote(ip)}}
