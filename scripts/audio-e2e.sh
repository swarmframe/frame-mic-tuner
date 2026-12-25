#!/usr/bin/env bash
# Run against a prepared ARM64 audio lab, without using its existing audio session.
set -euo pipefail
cd "$(dirname "$0")/.."
lab=${1:?specify a running audio test container}
shift
image=frame-mic-tuner-build:bookworm-arm64
docker exec "$lab" sh -ec 'export LD_LIBRARY_PATH=/usr/local/lib
    pipewire --version | grep "Linked with libpipewire 1.6.8$"
    wireplumber --version | grep "Linked with libwireplumber 0.5.18$"'
docker build --platform linux/arm64 --tag "$image" - < scripts/steam-frame.Dockerfile
mkdir -p build/ccache
result=$(mktemp -d build/audio-results.XXXXXX)
echo "Audio test results in $result"
# Ship the current binaries, policy and fixtures together. Do not depend on a
# mounted checkout, an old dist archive or a system SteamVR installation.
docker run --rm --platform linux/arm64 --user "$(id -u):$(id -g)" \
    --mount "type=bind,source=$PWD,target=/work" --workdir /work \
    --env CMAKE_CXX_COMPILER_LAUNCHER=ccache --env CCACHE_DIR=/work/build/ccache \
    "$image" bash -ec '
        exec 9>build/audio-e2e.lock
        flock 9
        cmake -G Ninja -S . -B build/audio-e2e -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DFRAME_MIC_AUDIO_LAB=ON >&2
        cmake --build build/audio-e2e >&2
        cd build/audio-e2e
        tar cf - audio-lab frame-mic-tuner frame-mic-*.so \
            -C /work install_shared.py uninstall.py contrib/denoise contrib/wireplumber \
            tests/pipewire_startup.py tests/pipewire_echo.conf tests/pipewire_rnn.cpp src/denoise/ladspa.h src/mic_panel.h tests/audio_lab.py \
            -C /opt/steamvr/bin/linuxarm64 libopenvr_api.so
    ' | docker exec -i -u nobody "$lab" sh -ec '
        dir=$(mktemp -d)
        trap "rm -rf -- $dir" EXIT
        cd "$dir"
        tar xf -
        export LD_LIBRARY_PATH="/usr/local/lib:$dir"
        dbus-run-session -- python3 -uB tests/pipewire_startup.py "$dir" "$@"
    ' sh "$@" | tee "$result/run.log"
python3 -B tests/audio_report.py "$result/run.log" "$result/matrix.csv"
