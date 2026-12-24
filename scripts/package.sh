#!/usr/bin/env bash
# Linux ARM64 でテストを実行し、Steam Frame 用のリリース tar.gz を作る。macOS / Linux では just build を使う。
#   scripts/package.sh   → dist/frame-mic-tuner-<バージョン>.tar.gz, dist/SHA256SUMS
# 中身: 実行ファイル、ノイズ除去のプラグイン（frame-mic-denoise.so）、install.sh（tar.gz からならビルドせずそのまま入れられる）、vendor/frame-updater/frame-update.sh
# （install.sh が ~/.local/share/frame-mic-tuner/ に置く更新スクリプト）、contrib（WirePlumber・.desktop・.service・
# アイコン・設定の例）、README・CHANGELOG・LICENSE など。CMakeLists.txt や src/ は入れない
# （install.sh はそれが無ければ「tar.gz から」と見なし、ビルドをせずに入れる）。
set -euo pipefail
cd "$(dirname "$0")/.."

name="frame-mic-tuner"
build_dir="${FRAME_MIC_BUILD_DIR:-build-release}"

if [[ "$(uname -s)" != "Linux" || "$(uname -m)" != "aarch64" ]]; then
    echo "Packaging requires Linux ARM64. Run just build to use Docker." >&2
    exit 1
fi

version="$(python3 scripts/version.py show)"

# 開発用の build/ とは別のフォルダで、Release でビルドし直す
cmake -G Ninja -S . -B "$build_dir" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build "$build_dir"
ctest --test-dir "$build_dir" --output-on-failure
lua5.4 tests/test_tracker.lua contrib/wireplumber/frame-mic-tracker.lua
python3 -B -m unittest discover -s tests

# 安定版 SteamOS（glibc 2.39）でも起動するか: 要求する glibc の版が 2.38 を超えていたら止める
# （ベータの Frame でビルドすると、関数によっては新しい版につながる。0.3.6 の前に log10f が GLIBC_2.43 になった）
max_glibc="2.38"
plugins=(frame-mic-denoise.so frame-mic-fft-v2.so frame-mic-xiphrnn.so frame-mic-fft-v3.so frame-mic-live-noise.so)
# 実行ファイルと、ノイズ除去のプラグイン（frame-mic-denoise.so）の両方を確かめる
for artifact in "$name" "${plugins[@]}"; do
    built="$build_dir/$artifact"
    need_glibc="$(objdump -T "$built" | grep -oE 'GLIBC_[0-9]+\.[0-9]+' | sed 's/GLIBC_//' | sort -Vu | tail -n 1)"
    if [[ -z "$need_glibc" ]]; then
        echo "Could not read the glibc versions from $built (objdump -T)" >&2
        exit 1
    fi
    if [[ "$(printf '%s\n%s\n' "$need_glibc" "$max_glibc" | sort -V | tail -n 1)" != "$max_glibc" ]]; then
        echo "$built needs GLIBC_$need_glibc (stable SteamOS has 2.39; allowed up to $max_glibc):" >&2
        objdump -T "$built" | grep -E "GLIBC_$need_glibc" >&2
        exit 1
    fi
    echo "glibc: $(basename "$built") needs up to GLIBC_$need_glibc (allowed up to $max_glibc)"
done

if [[ "$("$build_dir/$name" --version)" != "$name $version" ]]; then
    echo "$build_dir/$name --version does not match VERSION ($version)." >&2
    exit 1
fi

stage="$(mktemp -d)"
trap 'rm -rf "$stage"' EXIT
root="$stage/$name"
mkdir -p "$root/contrib/icons" "$root/contrib/wireplumber" "$root/contrib/denoise" "$root/vendor/frame-updater" "$root/third_party/openvr"
install -m755 "$build_dir/$name" "$root/$name"
strip "$root/$name"
# 一定の雑音を消すノイズ除去（LADSPA プラグインと、それを動かす PipeWire の設定・systemd のユニット）
for plugin in "${plugins[@]}"; do
    install -m644 "$build_dir/$plugin" "$root/$plugin"
    strip "$root/$plugin"
done
install -m644 contrib/denoise/* "$root/contrib/denoise/"
install -m755 install.sh uninstall.py "$root/"
install -m644 apply_release.py install_shared.py "$root/"
install -m644 LICENSE THIRD_PARTY_LICENSES.md README.md README.sc.md CHANGELOG.md "$root/"
install -Dm644 assets/app-icon.png "$root/assets/app-icon.png"
previews="$(python3 -B -c 'from install_shared import PANEL_PREVIEW_FILES; print(*PANEL_PREVIEW_FILES, sep="\n")')"
while IFS= read -r preview; do
    install -Dm644 "$preview" "$root/$preview"
done <<< "$previews"
install -m644 "contrib/$name.service" "contrib/$name.desktop" contrib/config.example.json "$root/contrib/"
install -m644 contrib/icons/*.png "$root/contrib/icons/"
install -m644 contrib/wireplumber/* "$root/contrib/wireplumber/"
install -Dm644 third_party/openvr/LICENSE "$root/third_party/openvr/LICENSE"
install -Dm644 src/denoise/xiphrnn/rnnoise/COPYING "$root/third_party/rnnoise/COPYING"
# install.sh が ~/.local/share/frame-mic-tuner/ に入れる更新スクリプト（cpp/*・python/* は不要。パネルにはもう埋め込み済み）
install -m755 vendor/frame-updater/frame-update.sh "$root/vendor/frame-updater/"

# List the files owned by the extracted package so uninstall can remove just those files.
(cd "$root" && find . -type f ! -name .frame-mic-tuner-release -print | sed 's|^\./||' |
    LC_ALL=C sort > .frame-mic-tuner-release)

mkdir -p dist
out="dist/$name-$version.tar.gz"
# 持ち主の名前は入れない（uid 0 にそろえる）
tar -C "$stage" --owner=0 --group=0 --numeric-owner --sort=name -czf "$out" "$name"
(cd dist && sha256sum "$(basename "$out")" > SHA256SUMS)
echo "Created $out and dist/SHA256SUMS"
