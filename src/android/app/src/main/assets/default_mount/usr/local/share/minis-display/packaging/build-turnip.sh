#!/bin/bash
# Build Turnip (Mesa's Vulkan driver for Adreno) for Android's KGSL kernel
# driver, on the phone, inside the OpenMinis sandbox.
#
# Arch Linux ARM's Mesa builds Turnip for the upstream msm kernel driver
# only; Android phones expose /dev/kgsl-3d0 instead. This builds just the
# Vulkan driver (no OpenGL: the system Mesa's Zink runs OpenGL on top of it)
# from the same Mesa release and installs it under a prefix of its own, so
# nothing of the system Mesa is replaced.
#
#   build-turnip.sh [--prefix /opt/minis-turnip] [--version 26.3.3] [--jobs N] [--keep] [--debug]
#
# --debug builds with debug info (-O2 -g), so crash reports and gdb name the
# source file and line inside Turnip; the driver file gets several times
# bigger.
#
# Takes a long while on a phone (tens of minutes) and about 2 GB of space
# while building. Nothing is uploaded anywhere.
#
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail

PREFIX=/opt/minis-turnip
VERSION=26.3.3
JOBS=$(nproc 2>/dev/null || echo 4)
KEEP=0
BUILDTYPE=release
while [ $# -gt 0 ]; do
    case "$1" in
        --prefix) PREFIX=$2; shift 2 ;;
        --version) VERSION=$2; shift 2 ;;
        --jobs) JOBS=$2; shift 2 ;;
        --keep) KEEP=1; shift ;;
        --debug) BUILDTYPE=debugoptimized; shift ;;
        -h|--help) sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "unknown option $1" >&2; exit 2 ;;
    esac
done

log() { printf 'build-turnip: %s\n' "$*" >&2; }

DEPS="base-devel meson ninja python-mako python-packaging python-yaml glslang libdrm expat zlib zstd \
wayland wayland-protocols libx11 libxcb libxshmfence libxrandr libxxf86vm xcb-util-keysyms vulkan-icd-loader \
bison flex curl"
log "installing build dependencies"
# shellcheck disable=SC2086
pacman -S --needed --noconfirm $DEPS

WORK=/var/cache/minis-display/turnip-$VERSION
mkdir -p "$WORK"
cd "$WORK"
TARBALL=mesa-$VERSION.tar.xz
if [ ! -f "$TARBALL" ]; then
    log "downloading Mesa $VERSION"
    curl -fL --retry 3 -o "$TARBALL.part" "https://archive.mesa3d.org/$TARBALL"
    mv "$TARBALL.part" "$TARBALL"
fi
log "sha256 $(sha256sum "$TARBALL" | cut -d' ' -f1) $TARBALL"
rm -rf "mesa-$VERSION"
tar xf "$TARBALL"
cd "mesa-$VERSION"

for p in "$(dirname "$(readlink -f "$0")")"/vulkan-freedreno-kgsl/*.patch; do
    [ -f "$p" ] || continue
    log "applying $(basename "$p")"
    patch -p1 < "$p"
done

log "configuring"
meson setup build \
    --prefix="$PREFIX" \
    --buildtype="$BUILDTYPE" \
    -Db_ndebug=true \
    -Dvulkan-drivers=freedreno \
    -Dfreedreno-kmds=kgsl \
    -Dgallium-drivers= \
    -Dplatforms=wayland,x11 \
    -Dopengl=false \
    -Dglx=disabled \
    -Degl=disabled \
    -Dgbm=disabled \
    -Dgles1=disabled \
    -Dgles2=disabled \
    -Dllvm=disabled \
    -Dvalgrind=disabled \
    -Dlibunwind=disabled \
    -Dvulkan-layers= \
    -Dtools=

log "building with $JOBS jobs (long)"
ninja -C build -j "$JOBS"
log "installing to $PREFIX"
ninja -C build install

ICD=$(ls "$PREFIX"/share/vulkan/icd.d/freedreno_icd.*.json 2>/dev/null | head -1 || true)
[ -n "$ICD" ] || { log "no ICD file was installed; check the build log"; exit 1; }
log "Turnip installed: $ICD"
[ "$KEEP" = 1 ] || rm -rf "$WORK/mesa-$VERSION"
if [ -e /dev/kgsl-3d0 ]; then
    VK_DRIVER_FILES=$ICD vulkaninfo --summary 2>/dev/null | grep -E "deviceName|driverName|driverInfo" || true
fi
log "done; the next desktop start uses it when GPU acceleration is on (minis-display test checks it)"
