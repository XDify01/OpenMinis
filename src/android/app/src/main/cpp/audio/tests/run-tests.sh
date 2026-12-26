#!/bin/bash
# Desktop Linux checks for the app's audio code: the jitter buffer in
# simulated time, and that the shared headers in the app and in the guest
# sources are still identical. The end-to-end test against PipeWire is
# run-e2e.sh (needs an Arch Linux root with minis-audio set up).
#
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
GUEST_SRC=$HERE/../../../assets/default_mount/usr/local/share/minis-audio/bridge
OUT=${OUT_DIR:-/tmp/minis-audio-tests}
mkdir -p "$OUT"

for f in minis_audio_proto.h mau_ring.h; do
    if cmp -s "$HERE/../$f" "$GUEST_SRC/$f"; then
        echo "PASS $f is the same in the app and the guest sources"
    else
        echo "FAIL $f differs between cpp/audio and the guest sources"
        exit 1
    fi
done

gcc -std=c11 -O2 -g -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined \
    -o "$OUT/mau_ring_test" "$HERE/mau_ring_test.c" -lm
"$OUT/mau_ring_test"

# The host compiles on desktop Linux with the fake device (no PipeWire needed).
gcc -std=c11 -O1 -g -Wall -Wextra -Wno-unused-parameter -Werror -fsanitize=address,undefined -I"$HERE/.." \
    -o "$OUT/audio_host_test" "$HERE/../audio_host.c" "$HERE/audio_platform_fake.c" "$HERE/audio_host_test.c" \
    -lm -lpthread
echo "PASS audio host builds with -Werror"
