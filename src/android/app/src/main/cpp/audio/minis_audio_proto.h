/*
 * minis_audio_proto.h - wire protocol between the guest's minis-audio-bridge
 * (a PipeWire client in the Arch Linux ARM sandbox) and the app's audio host
 * (AAudio). One SOCK_SEQPACKET unix socket, host side listening at
 * <filesDir>/audio/pcm, bound into the guest at /run/minis/audio/pcm.
 *
 * Every packet starts with struct mau_hdr. Packets keep their boundaries
 * (SEQPACKET), so a PCM packet is always whole: header + frames * stride.
 * All fields are little endian (both ends are aarch64).
 *
 * This file exists twice, identical: in the app
 * (src/android/app/src/main/cpp/audio/) and in the guest sources
 * (assets/default_mount/usr/local/share/minis-audio/bridge/). The Linux test
 * (cpp/audio/tests/run-tests.sh) checks that they match.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef MINIS_AUDIO_PROTO_H
#define MINIS_AUDIO_PROTO_H

#include <stdint.h>

#define MAU_MAGIC 0x4455414du /* "MAUD" */
#define MAU_VERSION 1u
#define MAU_SOCKET_NAME "pcm"

/* Largest packet either side sends or accepts, header included. */
#define MAU_MAX_PACKET 16384u

enum mau_type {
    /* guest -> host */
    MAU_HELLO = 1,      /* struct mau_hello, first packet on a connection */
    MAU_PLAY_START = 2, /* the speaker node started running */
    MAU_PLAY_STOP = 3,  /* it went idle (no client for a while) */
    MAU_PLAY_DATA = 4,  /* hdr.frames frames of playback PCM follow */
    MAU_CAP_START = 5,  /* the microphone node started running (someone records) */
    MAU_CAP_STOP = 6,   /* nobody records any more */
    /* host -> guest */
    MAU_HELLO_ACK = 16, /* struct mau_hello_ack */
    MAU_CAP_DATA = 17,  /* hdr.frames frames of microphone PCM follow */
    MAU_STATUS = 18,    /* struct mau_status, when something changes */
};

enum mau_format {
    MAU_FMT_S16LE = 1,
};

struct mau_hdr {
    uint32_t type;
    uint32_t frames; /* PCM packets: frames that follow; others: 0 */
};

struct mau_hello {
    struct mau_hdr hdr;
    uint32_t magic;
    uint32_t version;
    uint32_t rate;          /* graph rate of both nodes, e.g. 48000 */
    uint32_t format;        /* enum mau_format */
    uint32_t play_channels; /* 2 */
    uint32_t cap_channels;  /* 1, or 0 when the guest has no microphone node */
    uint32_t quantum;       /* the graph's period in frames (burst size of PLAY_DATA) */
    uint32_t flags;         /* reserved, 0 */
};

#define MAU_ACK_OUTPUT_OK 0x1u   /* the host could open its audio output */
#define MAU_ACK_MIC_ALLOWED 0x2u /* RECORD_AUDIO is granted */

struct mau_hello_ack {
    struct mau_hdr hdr;
    uint32_t magic;
    uint32_t version;
    uint32_t out_rate;      /* rate the host plays at (it resamples if != hello.rate) */
    uint32_t in_rate;       /* rate of MAU_CAP_DATA (the guest resamples if != hello.rate) */
    uint32_t cap_chunk;     /* frames per MAU_CAP_DATA packet */
    uint32_t target_frames; /* playback buffer the host aims for, at hello.rate */
    uint32_t flags;         /* MAU_ACK_* */
    uint32_t reserved;
};

#define MAU_ST_MIC_ALLOWED 0x1u  /* permission granted */
#define MAU_ST_MIC_DENIED 0x2u   /* permission refused: the guest gets silence */
#define MAU_ST_OUTPUT_ERROR 0x4u /* the output stream failed and is being reopened */
#define MAU_ST_INPUT_ERROR 0x8u  /* the input stream failed */
#define MAU_ST_CAPTURING 0x10u   /* the microphone is open */
#define MAU_ST_PLAYING 0x20u     /* the output stream is open */

struct mau_status {
    struct mau_hdr hdr;
    uint32_t flags;      /* MAU_ST_* */
    uint32_t in_rate;    /* current capture rate (changes after a reopen) */
    uint32_t underruns;  /* playback underruns so far */
    uint32_t latency_ms; /* estimated output latency: buffer + device */
};

#endif
