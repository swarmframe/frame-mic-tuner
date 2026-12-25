default:
    @just --list

# Build and test the Steam Frame release in Linux ARM64, on macOS or Linux.
build:
    ./scripts/build.sh

# Bump the app version in VERSION.
up-version part="patch":
    python3 scripts/version.py bump -- {{quote(part)}}

# Fetch Steam Frame diagnostics and exported WAVs into temp/logs.
logs ip="" seconds="0":
    python3 -B scripts/logs.py --live {{quote(seconds)}} {{quote(ip)}}

# Check the Steam Frame for uninstall remnants and verify its audio stack.
[no-exit-message]
check-clean ip="" baseline="" since="":
    python3 -B scripts/check_clean.py --baseline {{quote(baseline)}} --since={{quote(since)}} -- {{quote(ip)}}

# Run the audio matrix in a prepared ARM64 PipeWire test container.
[positional-arguments]
e2e container="frame-channel-lab" *suites:
    bash scripts/audio-e2e.sh "$@"
