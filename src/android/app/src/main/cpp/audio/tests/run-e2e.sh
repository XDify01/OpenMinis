#!/bin/bash
# End-to-end test of the sandbox audio on desktop Linux: the real guest
# side (minis-audio run: PipeWire, WirePlumber, pipewire-pulse and
# minis-audio-bridge) in an Arch Linux (ARM) root, against the app's audio
# host built with the fake clocked device (tests/audio_platform_fake.c).
#
#   GUEST="chroot-wrapper" HOST_RUN_DIR=/tmp/minis-test ./run-e2e.sh
#
# GUEST runs a command inside the guest root, where HOST_RUN_DIR is bound at
# /run/minis and minis-audio is installed and set up (minis-audio setup).
# On the development machine this was a chroot of the Arch Linux ARM
# aarch64 tarball run through qemu-user (binfmt), see docs/audio/README.md.
#
# SPDX-License-Identifier: GPL-3.0-or-later
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
GUEST=${GUEST:?set GUEST to a command prefix that runs a command in the guest}
RUN=${HOST_RUN_DIR:-/tmp/minis-test}
OUT=${OUT_DIR:-/tmp/minis-audio-e2e}
mkdir -p "$OUT" "$RUN/audio"
chmod 700 "$RUN/audio"

gcc -std=c11 -O1 -g -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined -I"$HERE/.." \
    -o "$OUT/audio_host_test" "$HERE/../audio_host.c" "$HERE/audio_platform_fake.c" "$HERE/audio_host_test.c" \
    -lm -lpthread || exit 1

GENV='export PIPEWIRE_RUNTIME_DIR=/run/minis/xdg PULSE_SERVER=unix:/run/minis/xdg/pulse/native;'
fails=0
pass() { echo "PASS $*"; }
fail() { echo "FAIL $*"; fails=$((fails + 1)); }

analyze_out() {
    python3 - "$1" "$2" <<'EOF'
import sys, wave, struct, math
w = wave.open(sys.argv[1]); n = w.getnframes(); ch = w.getnchannels(); r = w.getframerate()
d = struct.unpack('<%dh' % (n * ch), w.readframes(n)); L = d[0::ch]
expect = float(sys.argv[2])
nz = [i for i, v in enumerate(L) if v != 0]
if not nz:
    print("no sound"); sys.exit(1)
seg = L[nz[0]:nz[-1]]
run = mx = 0
for v in seg:
    run = run + 1 if v == 0 else 0
    mx = max(mx, run)
steps = sorted(abs(seg[i + 1] - seg[i]) for i in range(len(seg) - 1))
clean = 2 * math.pi * 440 * 8192 / r
dur = len(seg) / r
print("sound %.2f s (expected %.1f), longest gap %.1f ms, max step %d (clean %.0f)" % (dur, expect, mx * 1000 / r, steps[-1], clean))
sys.exit(0 if abs(dur - expect) < 0.3 and mx * 1000 / r < float(sys.argv[3] if len(sys.argv) > 3 else 5) else 1)
EOF
}

start_guest() {
    printf 'MINIS_AUDIO_LATENCY=%s\nMINIS_AUDIO_MIC=1\nMINIS_AUDIO_DEBUG=0\n' "$1" > "$RUN/audio/audio.env"
    $GUEST /bin/bash -c 'minis-audio run' > "$OUT/guest.log" 2>&1 &
    GUEST_PID=$!
    for _ in $(seq 1 100); do
        [ -S "$RUN/xdg/pulse/native" ] && return 0
        sleep 0.2
    done
    return 1
}

stop_guest() {
    kill "$GUEST_PID" 2>/dev/null
    wait "$GUEST_PID" 2>/dev/null
    sleep 1
}

play() { $GUEST /bin/bash -c "$GENV minis-audio-tool tone 440 $1 > /tmp/e2e-tone.wav && paplay /tmp/e2e-tone.wav"; }

# 1. Guest first, app later: the bridge waits and connects; a 3 s tone comes out whole.
start_guest normal || { fail "guest server did not start"; cat "$OUT/guest.log"; exit 1; }
sleep 2
"$OUT/audio_host_test" "$RUN/audio/pcm" 12 "$OUT/t1.wav" > "$OUT/t1.json" 2> "$OUT/t1.err" &
HOST=$!
sleep 3
play 3
wait "$HOST"
if analyze_out "$OUT/t1.wav" 3 > "$OUT/t1.txt"; then pass "1 late app, playback: $(cat "$OUT/t1.txt")"; else fail "1 late app, playback: $(cat "$OUT/t1.txt")"; fi
grep -q '"underruns":0' "$OUT/t1.json" && grep -q '"play_drops":0' "$OUT/t1.json" &&
    pass "1 no underruns or drops" || fail "1 underruns or drops: $(tail -n1 "$OUT/t1.json")"

# 2. Microphone without permission: the host asks, "grants", then records.
"$OUT/audio_host_test" "$RUN/audio/pcm" 10 "$OUT/t2.wav" --mic-later > "$OUT/t2.json" 2> "$OUT/t2.err" &
HOST=$!
sleep 3
$GUEST /bin/bash -c "$GENV timeout 5 parecord --device=minis_mic --file-format=wav --channels=1 --rate=48000 /tmp/e2e-rec.wav; minis-audio-tool analyze /tmp/e2e-rec.wav 2.5" > "$OUT/t2.txt" 2>&1
wait "$HOST"
if grep -q capture-wanted "$OUT/t2.json" && grep -q capture-started "$OUT/t2.json" && grep -q 'frequency_hz=4[34][0-9]' "$OUT/t2.txt"; then
    pass "2 mic permission flow, then tone recorded: $(tr '\n' ' ' < "$OUT/t2.txt")"
else
    fail "2 mic permission flow: $(tr '\n' ' ' < "$OUT/t2.txt") / $(grep -o '"event":"[a-z-]*"' "$OUT/t2.json" | tr '\n' ' ')"
fi

# 3. Route change: the output dies 1 s into playback and is reopened.
FAKE_OUT_FAIL_AFTER=48000 "$OUT/audio_host_test" "$RUN/audio/pcm" 10 "$OUT/t3.wav" > "$OUT/t3.json" 2> "$OUT/t3.err" &
HOST=$!
sleep 3
play 3
wait "$HOST"
if grep -q '"output_opens":2' "$OUT/t3.json" && grep -q output-error "$OUT/t3.json"; then
    analyze_out "$OUT/t3.wav" 3 400 > "$OUT/t3.txt"
    pass "3 output reopened after a disconnect: $(cat "$OUT/t3.txt")"
else
    fail "3 output reopen: $(tail -n1 "$OUT/t3.json")"
fi

# 4. Two sounds with a pause: the output stays open in between (no second
#    open), and running dry at the end of a sound is not an underrun.
"$OUT/audio_host_test" "$RUN/audio/pcm" 10 "$OUT/t5.wav" > "$OUT/t5.json" 2> "$OUT/t5.err" &
HOST=$!
sleep 3
play 1
sleep 1.5
play 1
wait "$HOST"
if grep -q '"output_opens":1' "$OUT/t5.json" && grep -q '"underruns":0' "$OUT/t5.json" &&
    [ "$(grep -c playback-started "$OUT/t5.json")" = 2 ]; then
    pass "4 two sounds, one output stream, no underruns"
else
    fail "4 two sounds: $(grep -o '"event":"[a-z-]*"' "$OUT/t5.json" | tr '\n' ' ') $(tail -n1 "$OUT/t5.json")"
fi
stop_guest

# 5. Low latency setting: still whole.
start_guest low || fail "5 guest did not start"
"$OUT/audio_host_test" "$RUN/audio/pcm" 9 "$OUT/t4.wav" > "$OUT/t4.json" 2> "$OUT/t4.err" &
HOST=$!
sleep 3
play 3
wait "$HOST"
if analyze_out "$OUT/t4.wav" 3 > "$OUT/t4.txt"; then pass "5 low latency: $(cat "$OUT/t4.txt"), $(grep -o '"latency_ms":[0-9]*\|"underruns":[0-9]*' "$OUT/t4.err" "$OUT/t4.json" | tail -n2 | tr '\n' ' ')"; else fail "5 low latency: $(cat "$OUT/t4.txt") $(tail -n1 "$OUT/t4.json")"; fi
grep -o 'target [0-9]* frames ([0-9]* ms)' "$OUT/t4.err" | head -n1
stop_guest

echo
[ "$fails" = 0 ] && echo "all end-to-end checks passed" || echo "$fails end-to-end check(s) failed (logs in $OUT)"
exit "$fails"
