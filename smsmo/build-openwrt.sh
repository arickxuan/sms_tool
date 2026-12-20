#!/usr/bin/env bash
# Build smsmo for the router: OpenWrt 24.10 / ramips/mt7621 / mipsel_24kc / musl.
#
# Run this INSIDE a Linux x86_64 environment (Docker / VM / GitHub Actions).
# On macOS the OpenWrt SDK binaries are Linux ELF and cannot run directly.
#
# Host prerequisites (Debian/Ubuntu):
#   apt-get update && apt-get install -y curl wget git make zstd xz-utils file
#
# Optional overrides:
#   VER=24.10.7  SDK_DIR=/path/to/sdk  SMSMO_DIR=/path/to/smsmo  ./build-openwrt.sh

set -euo pipefail

VER="${VER:-24.10.7}"
TOOLCHAIN_DIR="toolchain-mipsel_24kc_gcc-13.3.0_musl"
TARGET_DIR="target-mipsel_24kc_musl"
SDK_NAME="openwrt-sdk-${VER}-ramips-mt7621_gcc-13.3.0_musl.Linux-x86_64"
ARCHIVE="${SDK_NAME}.tar.zst"
BASE_URL="https://downloads.openwrt.org/releases/${VER}/targets/ramips/mt7621"
MIRROR_URL="https://mirrors.tuna.tsinghua.edu.cn/openwrt/releases/${VER}/targets/ramips/mt7621"

SDK_DIR="${SDK_DIR:-$(pwd)/${SDK_NAME}}"
SMSMO_DIR="${SMSMO_DIR:-$(cd "$(dirname "$0")" && pwd)}"

if [ ! -x "${SDK_DIR}/staging_dir/${TOOLCHAIN_DIR}/bin/mipsel-openwrt-linux-musl-gcc" ]; then
    echo ">> Downloading OpenWrt SDK (about 200 MB) ..."
    if ! curl -fL --retry 3 -o "${ARCHIVE}" "${BASE_URL}/${ARCHIVE}"; then
        echo ">> Official download failed, trying TUNA mirror ..."
        curl -fL --retry 3 -o "${ARCHIVE}" "${MIRROR_URL}/${ARCHIVE}"
    fi
    echo ">> Extracting ${ARCHIVE} ..."
    tar --zstd -xf "${ARCHIVE}"
fi

cd "${SDK_DIR}"

# smsmo links against libcurl; build the curl package so headers and libs land
# in staging_dir/target-mipsel_24kc_musl/usr/{include,lib}.
echo ">> Preparing feeds and libcurl ..."
./scripts/feeds update -a
./scripts/feeds install curl
# The SDK ships without .config; package targets need a generated config.
make defconfig
make package/feeds/packages/curl/compile V=s

export STAGING_DIR="${SDK_DIR}/staging_dir/${TARGET_DIR}"
export PATH="${SDK_DIR}/staging_dir/${TOOLCHAIN_DIR}/bin:${PATH}"

echo ">> Toolchain:"
mipsel-openwrt-linux-musl-gcc --version | head -1

cd "${SMSMO_DIR}"
make clean
make CROSS=mipsel-openwrt-linux-musl- \
     STAGING_DIR="${STAGING_DIR}" \
     CFLAGS="-O2 -Wall -mips32r2 -msoft-float"
make CROSS=mipsel-openwrt-linux-musl- strip

echo ">> Result:"
ls -lh smsmo
file smsmo
echo ">> Deploy with:"
echo "   scp smsmo root@192.168.1.1:/usr/bin/smsmo"
