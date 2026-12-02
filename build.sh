#!/bin/sh
# Build mtk_fe_dump.ko with the official OpenWrt 25.12.5 mediatek/filogic SDK.
# Usage: ./build.sh <extracted SDK directory>
#   https://downloads.openwrt.org/releases/25.12.5/targets/mediatek/filogic/
#   openwrt-sdk-25.12.5-mediatek-filogic_gcc-14.3.0_musl.Linux-x86_64.tar.zst
set -e
SDK=$(cd "$1" && pwd)
KD=$(ls -d "$SDK"/build_dir/target-*/linux-*/linux-6.12.94)
TC=$(ls -d "$SDK"/staging_dir/toolchain-*)
SRC=$(mktemp -d)
cp "$(dirname "$0")"/mtk_fe_dump.c "$(dirname "$0")"/Kbuild "$SRC"/
export STAGING_DIR="$SDK/staging_dir"
make -C "$KD" ARCH=arm64 CROSS_COMPILE="$TC/bin/aarch64-openwrt-linux-musl-" M="$SRC" modules
cp "$SRC"/mtk_fe_dump.ko "$(dirname "$0")"/
rm -rf "$SRC"
modinfo "$(dirname "$0")"/mtk_fe_dump.ko | grep -E 'vermagic|depends'
