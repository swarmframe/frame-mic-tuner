#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."

image=frame-mic-tuner-build:bookworm-arm64
docker build --platform linux/arm64 --tag "$image" - < scripts/steam-frame.Dockerfile
mkdir -p build/ccache
docker run --rm --platform linux/arm64 --user "$(id -u):$(id -g)" \
    --mount "type=bind,source=$PWD,target=/work" --workdir /work \
    --env FRAME_MIC_BUILD_DIR=build/steam-frame-release \
    --env CMAKE_CXX_COMPILER_LAUNCHER=ccache --env CCACHE_DIR=/work/build/ccache \
    --env XDG_CACHE_HOME=/tmp/frame-mic-tuner-cache \
    "$image" flock build/steam-frame-build.lock bash scripts/package.sh
