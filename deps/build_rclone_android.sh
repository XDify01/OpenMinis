#!/usr/bin/env bash
# Build rclone as an Android .aar via gomobile.
#
# Android is the EASIER of the two platforms here: rclone ships an official
# gomobile binding (librclone/gomobile) and upstream documents this exact
# command. iOS is the one upstream has not tested.
#
# One deviation from upstream's command: their gomobile package hardcodes
# `backend/all` (all 70 backends). We bind ./gomobile instead, which re-exports
# the same API against the trimmed backend list in backends/backends.go.
#
# Output: deps/build/rclone/rclone.aar
# Consume it by copying the .so into src/android/app/src/main/jniLibs/arm64-v8a/
# (the same place libproot.so lives), or by importing the .aar directly.
#
# The same .aar carries the embedded Tailscale node (deps/rclone-mobile/tsnet)
# and the local network entry (nethub): an app can load only one gomobile
# library (one Go runtime). GO_TAGS trims Tailscale features at build time,
# with the same default as deps/build_rclone_ios.sh:
#   ts_omit_logtail    never upload logs to log.tailscale.com
#   ts_omit_portmapper no UPnP / NAT-PMP / PCP to the LAN gateway (NAT
#                      traversal then relies on STUN + DERP)
# Do NOT add ts_omit_acme: tsnet does not compile without it.
# Override with GO_TAGS="" (nothing omitted) or your own comma-separated list.
set -euo pipefail

GO_TAGS="${GO_TAGS-ts_omit_logtail,ts_omit_portmapper}"

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SRC="$ROOT/deps/rclone-mobile"
BUILD="$ROOT/deps/build/rclone"

command -v go >/dev/null || { echo "error: go toolchain not found" >&2; exit 1; }
command -v gomobile >/dev/null || {
  echo "error: gomobile not installed. Run:" >&2
  echo "  go install golang.org/x/mobile/cmd/gomobile@latest" >&2
  echo "  gomobile init" >&2
  exit 1
}
[ -n "${ANDROID_NDK_HOME:-}${ANDROID_HOME:-}" ] || {
  echo "error: set ANDROID_NDK_HOME (or ANDROID_HOME) first" >&2; exit 1; }

mkdir -p "$BUILD"
cd "$SRC"

# Go 1.27 turns the jsonv2 experiment on by default. With it on, the pinned
# github.com/go-json-experiment/json (pulled in by tailscale) compiles its
# alias.go against the standard library's encoding/json/v2, whose API has
# since moved on ("undefined: json.SkipFunc / json.DiscardUnknownMembers").
# nojsonv2 makes it use its own implementation, which is what Go 1.25 and
# 1.26 do by default, so the result is the same on every supported Go.
# Leave GOEXPERIMENT alone if the caller already decided about jsonv2.
case ",${GOEXPERIMENT:-}," in
  *jsonv2*) ;;
  *) export GOEXPERIMENT="${GOEXPERIMENT:+$GOEXPERIMENT,}nojsonv2" ;;
esac

echo "==> $(go version) tags='${GO_TAGS}' GOEXPERIMENT='${GOEXPERIMENT}'"

# arm64-v8a only, matching the app's existing ndk abiFilters.
gomobile bind -v \
  -target=android/arm64 \
  -androidapi 24 \
  -javapkg=com.openminis.rclone \
  -ldflags="-s -w" \
  ${GO_TAGS:+-tags "$GO_TAGS"} \
  -o "$BUILD/rclone.aar" \
  ./gomobile

echo "==> $BUILD/rclone.aar"
du -sh "$BUILD/rclone.aar" | awk '{print "    size:", $1}'
