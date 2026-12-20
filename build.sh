#!/bin/sh
# Build mtk_fe_dump.ko for one OpenWrt release (mediatek/filogic).
# Usage: ./build.sh <extracted SDK directory> <kernel-debug vmlinux>
#   Both come from https://downloads.openwrt.org/releases/<version>/targets/mediatek/filogic/
#   (openwrt-sdk-*.tar.zst and kernel-debug.tar.zst, which holds debug/vmlinux).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
SDK=$(cd "$1" && pwd)
VMLINUX=$2
KD=$(ls -d "$SDK"/build_dir/target-*/linux-*/linux-[0-9]*)
TC=$(ls -d "$SDK"/staging_dir/toolchain-*)
SRC=$(mktemp -d)
"$HERE"/tools/gen-layout.sh "$VMLINUX" > "$SRC"/layout.h
cp "$HERE"/mtk_fe_dump.c "$HERE"/stall.h "$HERE"/Kbuild "$SRC"/
export STAGING_DIR="$SDK/staging_dir"
make -C "$KD" ARCH=arm64 CROSS_COMPILE="$TC/bin/aarch64-openwrt-linux-musl-" M="$SRC" modules
cp "$SRC"/mtk_fe_dump.ko "$SRC"/layout.h "$HERE"/
rm -rf "$SRC"
modinfo "$HERE"/mtk_fe_dump.ko | grep -E 'vermagic|depends'
