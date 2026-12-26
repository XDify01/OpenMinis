/*
 * audio_host.h - the app end of the minis audio bridge.
 *
 * Listens on a SOCK_SEQPACKET unix socket for the guest's
 * minis-audio-bridge, plays what it sends through the device output and
 * streams the microphone back while the guest records. One guest
 * connection at a time; a new one replaces the old.
 *
 * Threads: one I/O thread (socket, control, reopening streams) plus the
 * device's callback threads. The Java side polls events with
 * mah_poll_event() on a thread of its own.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef MINIS_AUDIO_HOST_H
#define MINIS_AUDIO_HOST_H

#include <stddef.h>
#include <stdint.h>

struct mah_config {
    char socket_path[256];
    int margin_ms;     /* extra playback buffer beyond the guest's period, ms */
    int buffer_bursts; /* device output buffer in bursts */
    int input_preset;  /* enum map_input_preset */
    int exclusive;     /* ask for exclusive (MMAP) streams */
    int mic_allowed;   /* RECORD_AUDIO granted at start */
    int debug;
};

enum mah_event {
    MAH_EV_NONE = 0,
    MAH_EV_CLIENT_CONNECTED = 1,
    MAH_EV_CLIENT_GONE = 2,
    MAH_EV_PLAYBACK_STARTED = 3,
    MAH_EV_PLAYBACK_STOPPED = 4,
    MAH_EV_CAPTURE_WANTED = 5,   /* the guest records but RECORD_AUDIO is missing */
    MAH_EV_CAPTURE_STARTED = 6,
    MAH_EV_CAPTURE_STOPPED = 7,
    MAH_EV_OUTPUT_ERROR = 8,     /* arg: error code; the host retries */
    MAH_EV_INPUT_ERROR = 9,
};

/* 0 on success (listening), negative errno otherwise. */
int mah_start(const struct mah_config *cfg);
void mah_stop(void);
int mah_running(void);
void mah_set_mic_allowed(int allowed);
void mah_set_input_preset(int preset);
/* Waits up to timeout_ms for an event; returns MAH_EV_NONE on timeout. */
int mah_poll_event(int timeout_ms, int32_t *arg);
/* JSON object with counters and state. */
void mah_stats_json(char *buf, size_t len);

#endif
