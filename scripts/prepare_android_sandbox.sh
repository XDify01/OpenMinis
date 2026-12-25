#!/usr/bin/env bash
#
# Prepare Android sandbox assets in src/android/app/src/main/assets/:
#   1. Download the official Arch Linux ARM aarch64 tarball (cached)
#   2. Prune it into assets/archlinuxarm-rootfs.tar.gz
#      (scripts/build_archlinuxarm_rootfs.py: kernel, firmware and boot
#      packages out, pacman configured for PRoot)
#   3. Check that the PRoot binary is present
#
# The PRoot binary (assets/proot-aarch64) is produced by deps/build_proot.sh,
# which must run first.
#
# Environment overrides:
#   ALARM_TARBALL  use this local ArchLinuxARM-aarch64 tarball, skip the download
#   ALARM_URL      download from here instead of the official site
#   ALARM_REFRESH=1  download a fresh tarball even if one is cached
#
# Usage: ./deps/build_proot.sh && ./scripts/prepare_android_sandbox.sh
#

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
ASSETS_DIR="$PROJECT_ROOT/src/android/app/src/main/assets"
CACHE_DIR="$PROJECT_ROOT/deps/.cache/archlinuxarm"

ALARM_URL="${ALARM_URL:-http://os.archlinuxarm.org/os/ArchLinuxARM-aarch64-latest.tar.gz}"

mkdir -p "$ASSETS_DIR" "$CACHE_DIR"

ROOTFS_FILE="$ASSETS_DIR/archlinuxarm-rootfs.tar.gz"
PROOT_FILE="$ASSETS_DIR/proot-aarch64"

# The Alpine rootfs of older builds would still be packed into the APK.
for legacy in "$ASSETS_DIR/alpine-minirootfs.tar.gz" "$ASSETS_DIR/alpine-minirootfs.tar"; do
    if [ -f "$legacy" ]; then
        echo "Removing old Alpine asset: $legacy"
        rm -f "$legacy"
    fi
done

if ! command -v python3 >/dev/null 2>&1; then
    echo "Error: python3 is required to build the rootfs." >&2
    exit 1
fi

# --- Arch Linux ARM rootfs ---
if [ -f "$ROOTFS_FILE" ] && [ "${ALARM_REFRESH:-0}" != "1" ] && [ -z "${ALARM_TARBALL:-}" ]; then
    echo "✓ Arch Linux ARM rootfs already exists: $ROOTFS_FILE"
    echo "  (delete it, or set ALARM_REFRESH=1, to rebuild from a fresh tarball)"
else
    if [ -n "${ALARM_TARBALL:-}" ]; then
        SOURCE="$ALARM_TARBALL"
        echo "Using local tarball: $SOURCE"
    else
        SOURCE="$CACHE_DIR/ArchLinuxARM-aarch64-latest.tar.gz"
        if [ ! -f "$SOURCE" ] || [ "${ALARM_REFRESH:-0}" = "1" ]; then
            echo "Downloading Arch Linux ARM aarch64 tarball (~600 MB)..."
            curl -fSL -o "$SOURCE.partial" "$ALARM_URL"
            mv "$SOURCE.partial" "$SOURCE"
            rm -f "$SOURCE.md5" "$SOURCE.sig"
        fi
        # Integrity: the md5 published next to the tarball.
        if [ ! -f "$SOURCE.md5" ]; then
            curl -fsSL -o "$SOURCE.md5" "$ALARM_URL.md5" || rm -f "$SOURCE.md5"
        fi
        if [ -f "$SOURCE.md5" ]; then
            want="$(awk '{print $1}' "$SOURCE.md5")"
            if command -v md5sum >/dev/null 2>&1; then
                got="$(md5sum "$SOURCE" | awk '{print $1}')"
            else
                got="$(md5 -q "$SOURCE")"
            fi
            if [ "$want" != "$got" ]; then
                echo "Error: md5 mismatch for $SOURCE (want $want, got $got). Delete it and rerun." >&2
                exit 1
            fi
            echo "✓ md5 matches"
        else
            echo "Warning: could not fetch $ALARM_URL.md5; tarball not checked." >&2
        fi
        # Authenticity: the release signature, when gpg and the Arch Linux ARM
        # build key (68B3537F39A313B3E574D06777193F152BDBE6A6) are available.
        if command -v gpg >/dev/null 2>&1; then
            [ -f "$SOURCE.sig" ] || curl -fsSL -o "$SOURCE.sig" "$ALARM_URL.sig" || rm -f "$SOURCE.sig"
            if [ -f "$SOURCE.sig" ]; then
                if gpg --verify "$SOURCE.sig" "$SOURCE" 2>/dev/null; then
                    echo "✓ signature verified"
                else
                    echo "Warning: signature not verified (import key 68B3537F39A313B3E574D06777193F152BDBE6A6 to check it)." >&2
                fi
            fi
        fi
    fi

    echo "Pruning the tarball into $ROOTFS_FILE ..."
    python3 "$SCRIPT_DIR/build_archlinuxarm_rootfs.py" "$SOURCE" "$ROOTFS_FILE"
    echo "✓ Built: $ROOTFS_FILE ($(du -h "$ROOTFS_FILE" | cut -f1))"
fi

# --- PRoot binary ---
if [ -f "$PROOT_FILE" ]; then
    echo "✓ PRoot binary present: $PROOT_FILE"
else
    echo "Error: $PROOT_FILE is missing." >&2
    echo "       It is built from source by ./deps/build_proot.sh — run that first," >&2
    echo "       then rerun this script." >&2
    exit 1
fi

echo ""
echo "Assets ready in: $ASSETS_DIR"
ls -lh "$ASSETS_DIR"
