default:
    @just --list

# Build and test the Steam Frame release in Linux ARM64, on macOS or Linux.
build:
    ./scripts/build.sh

# Bump the app version in VERSION.
up-version part="patch":
    python3 scripts/version.py bump -- {{quote(part)}}
