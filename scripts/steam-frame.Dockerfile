FROM debian:bookworm-slim

RUN apt-get update && apt-get install -y --no-install-recommends \
    binutils ca-certificates ccache cmake fonts-noto-cjk g++ git libcairo2-dev libfontconfig1-dev \
    libfreetype-dev libpipewire-0.3-dev libvulkan-dev lua5.4 ninja-build pkg-config python3 \
    && rm -rf /var/lib/apt/lists/*

# Build the SDK matching third_party/openvr/openvr.h (v2.15.6) for linking and tests.
# The release uses the SteamVR copy at this path on the headset.
RUN git init /tmp/openvr && git -C /tmp/openvr remote add origin https://github.com/ValveSoftware/openvr.git \
    && git -C /tmp/openvr fetch --depth 1 --filter=blob:none origin 0924064316de3effbcd1acf1e309182a2deb1c05 \
    && git -C /tmp/openvr sparse-checkout set headers src \
    && git -C /tmp/openvr checkout --detach FETCH_HEAD \
    && cmake -G Ninja -S /tmp/openvr -B /tmp/openvr-build -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED=ON \
    && cmake --build /tmp/openvr-build \
    && install -Dm755 /tmp/openvr/bin/linux64/libopenvr_api.so /opt/steamvr/bin/linuxarm64/libopenvr_api.so \
    && rm -rf /tmp/openvr /tmp/openvr-build
