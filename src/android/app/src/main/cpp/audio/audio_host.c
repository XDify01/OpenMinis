/*
 * audio_host.c - the app end of the minis audio bridge. See audio_host.h
 * and minis_audio_proto.h.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#define _GNU_SOURCE
#include "audio_host.h"

#include "audio_platform.h"
#include "mau_ring.h"
#include "minis_audio_proto.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifdef __ANDROID__
#include <android/log.h>
#define MAH_LOG(prio, ...) __android_log_print(prio, "MinisAudio", __VA_ARGS__)
#define LOG_I ANDROID_LOG_INFO
#define LOG_W ANDROID_LOG_WARN
#define LOG_D ANDROID_LOG_DEBUG
#else
#define LOG_I 0
#define LOG_W 1
#define LOG_D 2
#define MAH_LOG(prio, ...)                                                                                             \
    do {                                                                                                               \
        if ((prio) != LOG_D || getenv("MAH_DEBUG")) {                                                                  \
            fprintf(stderr, "audio-host: " __VA_ARGS__);                                                               \
            fputc('\n', stderr);                                                                                       \
        }                                                                                                              \
    } while (0)
#endif

#define CTL_QUIT 'q'
#define CTL_MIC 'm'
#define CTL_OUT_ERR 'o'
#define CTL_IN_ERR 'i'
#define CTL_PRESET 'p'

#define RETRY_MS 1500
/* Keep the output open this long after the guest goes quiet, so the next
 * sound starts at once instead of waiting for a new AAudio stream. */
#define OUTPUT_LINGER_MS 15000

struct host {
    struct mah_config cfg;
    pthread_t thread;
    int thread_started;
    int listen_fd;
    int client_fd;
    int ctl[2];
    int cap_efd;

    /* from the guest's HELLO */
    int have_hello;
    uint32_t rate, play_ch, cap_ch, quantum;

    /* playback */
    int play_wanted;
    int out_open;
    struct map_stream_info out_info;
    _Atomic int play_active;
    struct mau_ring play_ring;
    int16_t *play_buf;
    struct mau_reader play_rd;
    uint32_t target_frames;
    int64_t out_retry_at; /* ms, 0 = none */
    int64_t out_close_at; /* ms, 0 = none: linger after PLAY_STOP */
    _Atomic int play_ending; /* the guest stopped: the next underrun is the end of the sound */

    /* capture */
    int cap_wanted;
    int in_open;
    struct map_stream_info in_info;
    _Atomic int cap_active;
    struct mau_ring cap_ring; /* device rate */
    int16_t *cap_buf;
    struct mau_reader cap_rd; /* device rate -> guest rate */
    uint32_t cap_chunk;       /* frames per packet at the guest rate */
    int64_t in_retry_at;
    int cap_asked;            /* CAPTURE_WANTED sent for this CAP_START */

    _Atomic int mic_allowed;
    _Atomic int input_preset;
    uint32_t status_flags;

    /* counters */
    _Atomic uint64_t play_frames_in;
    _Atomic uint64_t play_drops;
    _Atomic uint64_t cap_frames_dev;
    _Atomic uint64_t cap_drops_ring;
    uint64_t cap_frames_sent;
    uint64_t cap_drops_sock;
    uint32_t out_errors, in_errors, connections;

    /* events for Java */
    pthread_mutex_t ev_lock;
    pthread_cond_t ev_cond;
    struct {
        int32_t ev, arg;
    } evq[64];
    int ev_head, ev_tail;
};

static struct host g_host = {
    .listen_fd = -1,
    .client_fd = -1,
    .ctl = {-1, -1},
    .cap_efd = -1,
    .ev_lock = PTHREAD_MUTEX_INITIALIZER,
    .ev_cond = PTHREAD_COND_INITIALIZER,
};
static _Atomic int g_running;

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void push_event(struct host *h, int ev, int arg)
{
    pthread_mutex_lock(&h->ev_lock);
    int next = (h->ev_tail + 1) % 64;
    if (next != h->ev_head) {
        h->evq[h->ev_tail].ev = ev;
        h->evq[h->ev_tail].arg = arg;
        h->ev_tail = next;
    }
    pthread_cond_signal(&h->ev_cond);
    pthread_mutex_unlock(&h->ev_lock);
}

static void ctl_send(struct host *h, char c)
{
    if (h->ctl[1] >= 0) {
        ssize_t r = write(h->ctl[1], &c, 1);
        (void)r;
    }
}

/* ------------------------------------------------------- device callbacks */

static void on_output(void *ud, int16_t *out, int32_t frames)
{
    struct host *h = ud;
    if (!atomic_load_explicit(&h->play_active, memory_order_acquire)) {
        memset(out, 0, (size_t)frames * h->play_ch * sizeof(int16_t));
        return;
    }
    uint32_t before = h->play_rd.underruns;
    mau_reader_pull(&h->play_rd, &h->play_ring, out, (uint32_t)frames);
    if (h->play_rd.underruns != before && atomic_exchange_explicit(&h->play_ending, 0, memory_order_acq_rel))
        h->play_rd.underruns = before; /* running dry after the guest stopped is not an underrun */
}

static void on_input(void *ud, const int16_t *in, int32_t frames)
{
    struct host *h = ud;
    if (!atomic_load_explicit(&h->cap_active, memory_order_acquire))
        return;
    atomic_fetch_add_explicit(&h->cap_frames_dev, (uint64_t)frames, memory_order_relaxed);
    if (!mau_ring_write(&h->cap_ring, in, (uint32_t)frames))
        atomic_fetch_add_explicit(&h->cap_drops_ring, (uint64_t)frames, memory_order_relaxed);
    uint64_t one = 1;
    ssize_t r = write(h->cap_efd, &one, sizeof(one));
    (void)r;
}

static void on_error(void *ud, enum map_dir dir, int32_t err)
{
    struct host *h = ud;
    MAH_LOG(LOG_W, "%s stream error %d (%s)", dir == MAP_OUTPUT ? "output" : "input", err, map_error_text(err));
    ctl_send(h, dir == MAP_OUTPUT ? CTL_OUT_ERR : CTL_IN_ERR);
}

/* ------------------------------------------------------------- messages */

static void send_packet(struct host *h, const void *p, size_t len)
{
    if (h->client_fd < 0)
        return;
    if (send(h->client_fd, p, len, MSG_DONTWAIT | MSG_NOSIGNAL) < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
        MAH_LOG(LOG_D, "send: %s", strerror(errno));
}

static uint32_t latency_ms(struct host *h)
{
    if (!h->out_open || !h->rate)
        return 0;
    double ms = (double)h->target_frames * 1000.0 / h->rate;
    if (h->out_info.rate > 0)
        ms += (double)h->out_info.buffer * 1000.0 / h->out_info.rate;
    return (uint32_t)(ms + 0.5);
}

static void send_status(struct host *h)
{
    struct mau_status st = {0};
    st.hdr.type = MAU_STATUS;
    uint32_t f = 0;
    if (atomic_load(&h->mic_allowed))
        f |= MAU_ST_MIC_ALLOWED;
    else if (h->cap_wanted && h->cap_asked)
        f |= MAU_ST_MIC_DENIED;
    if (h->out_retry_at)
        f |= MAU_ST_OUTPUT_ERROR;
    if (h->in_retry_at)
        f |= MAU_ST_INPUT_ERROR;
    if (h->in_open)
        f |= MAU_ST_CAPTURING;
    if (h->out_open)
        f |= MAU_ST_PLAYING;
    st.flags = f;
    st.in_rate = h->rate;
    st.underruns = h->play_rd.underruns;
    st.latency_ms = latency_ms(h);
    h->status_flags = f;
    send_packet(h, &st, sizeof(st));
}

/* ------------------------------------------------------------- streams */

static void close_output(struct host *h)
{
    atomic_store_explicit(&h->play_active, 0, memory_order_release);
    if (h->out_open) {
        map_close(MAP_OUTPUT);
        h->out_open = 0;
    }
}

static void close_input(struct host *h)
{
    atomic_store_explicit(&h->cap_active, 0, memory_order_release);
    if (h->in_open) {
        map_close(MAP_INPUT);
        h->in_open = 0;
    }
}

static int open_output(struct host *h)
{
    if (h->out_open)
        return 0;
    struct map_stream_params p = {
        .rate = (int32_t)h->rate,
        .channels = (int32_t)h->play_ch,
        .exclusive = h->cfg.exclusive,
        .buffer_bursts = h->cfg.buffer_bursts,
    };
    struct map_stream_info info = {0};
    int err = map_open(MAP_OUTPUT, &p, &info);
    if (err < 0 && p.rate) {
        /* Some devices refuse a fixed rate: take theirs and resample here. */
        p.rate = 0;
        err = map_open(MAP_OUTPUT, &p, &info);
    }
    if (err < 0) {
        h->out_errors++;
        MAH_LOG(LOG_W, "could not open the output: %d (%s)", err, map_error_text(err));
        push_event(h, MAH_EV_OUTPUT_ERROR, err);
        h->out_retry_at = now_ms() + RETRY_MS;
        return err;
    }
    h->out_info = info;
    h->out_open = 1;
    h->out_retry_at = 0;
    /* Target: the guest's period plus half (it arrives in bursts of a
     * period), two device bursts (converted to the guest rate) and the margin. */
    double ratio = info.rate > 0 ? (double)h->rate / info.rate : 1.0;
    double target = h->quantum * 1.5 + 2.0 * info.burst * ratio + (double)h->cfg.margin_ms * h->rate / 1000.0;
    h->target_frames = (uint32_t)target;
    mau_ring_drain(&h->play_ring);
    mau_reader_init(&h->play_rd, h->play_ch, h->rate, info.rate > 0 ? (double)info.rate : (double)h->rate, target);
    atomic_store_explicit(&h->play_active, 1, memory_order_release);
    MAH_LOG(LOG_I, "output open: %d Hz, burst %d, buffer %d, %s, target %u frames (%u ms)", info.rate, info.burst,
            info.buffer, info.mmap ? "mmap" : "legacy", h->target_frames, latency_ms(h));
    return 0;
}

static int open_input(struct host *h)
{
    if (h->in_open || !h->cap_ch)
        return 0;
    struct map_stream_params p = {
        .rate = (int32_t)h->rate,
        .channels = (int32_t)h->cap_ch,
        .preset = atomic_load(&h->input_preset),
        .exclusive = 0, /* exclusive capture would lock other apps out of the mic */
    };
    struct map_stream_info info = {0};
    int err = map_open(MAP_INPUT, &p, &info);
    if (err < 0 && p.rate) {
        p.rate = 0;
        err = map_open(MAP_INPUT, &p, &info);
    }
    if (err < 0) {
        h->in_errors++;
        MAH_LOG(LOG_W, "could not open the microphone: %d (%s)", err, map_error_text(err));
        push_event(h, MAH_EV_INPUT_ERROR, err);
        h->in_retry_at = now_ms() + RETRY_MS;
        return err;
    }
    h->in_info = info;
    h->in_open = 1;
    h->in_retry_at = 0;
    int in_rate = info.rate > 0 ? info.rate : (int)h->rate;
    mau_ring_drain(&h->cap_ring);
    /* Plain rate conversion device -> guest, no clock steering here (the
     * guest steers on its side). Ready as soon as one packet's worth is in. */
    mau_reader_init(&h->cap_rd, h->cap_ch, in_rate, h->rate, (double)h->cap_chunk * in_rate / h->rate + 2);
    h->cap_rd.max_adjust = 0;
    atomic_store_explicit(&h->cap_active, 1, memory_order_release);
    MAH_LOG(LOG_I, "microphone open: %d Hz, burst %d, preset %d", info.rate, info.burst, p.preset);
    return 0;
}

static void reset_client_state(struct host *h)
{
    close_output(h);
    close_input(h);
    if (h->play_wanted)
        push_event(h, MAH_EV_PLAYBACK_STOPPED, 0);
    if (h->cap_wanted)
        push_event(h, MAH_EV_CAPTURE_STOPPED, 0);
    h->play_wanted = h->cap_wanted = 0;
    h->out_retry_at = h->in_retry_at = h->out_close_at = 0;
    h->have_hello = 0;
    h->cap_asked = 0;
}

static void drop_client(struct host *h)
{
    if (h->client_fd < 0)
        return;
    reset_client_state(h);
    close(h->client_fd);
    h->client_fd = -1;
    push_event(h, MAH_EV_CLIENT_GONE, 0);
    MAH_LOG(LOG_I, "guest disconnected");
}

static int alloc_rings(struct host *h)
{
    free(h->play_buf);
    free(h->cap_buf);
    h->play_buf = h->cap_buf = NULL;
    /* Room for about a second of playback: far more than the target, so
     * bursts never drop; the reader keeps the fill near the target. */
    uint32_t pcap = mau_pow2_at_least(h->rate > 8000 ? h->rate : 48000);
    h->play_buf = calloc((size_t)pcap * h->play_ch, sizeof(int16_t));
    if (!h->play_buf)
        return -ENOMEM;
    mau_ring_init(&h->play_ring, h->play_buf, pcap, h->play_ch);
    if (h->cap_ch) {
        uint32_t ccap = mau_pow2_at_least(96000); /* device rate may exceed the guest rate */
        h->cap_buf = calloc((size_t)ccap * h->cap_ch, sizeof(int16_t));
        if (!h->cap_buf)
            return -ENOMEM;
        mau_ring_init(&h->cap_ring, h->cap_buf, ccap, h->cap_ch);
    }
    return 0;
}

static void handle_hello(struct host *h, const struct mau_hello *m, size_t len)
{
    if (len < sizeof(*m) || m->magic != MAU_MAGIC || m->version != MAU_VERSION || m->format != MAU_FMT_S16LE ||
        m->play_channels < 1 || m->play_channels > MAU_MAX_CHANNELS || m->cap_channels > MAU_MAX_CHANNELS ||
        m->rate < 8000 || m->rate > 192000) {
        MAH_LOG(LOG_W, "bad hello (len %zu); dropping the guest", len);
        drop_client(h);
        return;
    }
    reset_client_state(h);
    h->rate = m->rate;
    h->play_ch = m->play_channels;
    h->cap_ch = m->cap_channels;
    h->quantum = m->quantum ? m->quantum : 1024;
    if (h->quantum > 8192)
        h->quantum = 8192;
    h->cap_chunk = h->rate / 200; /* 5 ms packets */
    if (alloc_rings(h) < 0) {
        drop_client(h);
        return;
    }
    h->have_hello = 1;
    struct mau_hello_ack ack = {0};
    ack.hdr.type = MAU_HELLO_ACK;
    ack.magic = MAU_MAGIC;
    ack.version = MAU_VERSION;
    ack.out_rate = h->rate;
    ack.in_rate = h->rate;
    ack.cap_chunk = h->cap_chunk;
    ack.target_frames = (uint32_t)(h->quantum * 1.5 + (double)h->cfg.margin_ms * h->rate / 1000.0);
    ack.flags = MAU_ACK_OUTPUT_OK | (atomic_load(&h->mic_allowed) ? MAU_ACK_MIC_ALLOWED : 0);
    send_packet(h, &ack, sizeof(ack));
    MAH_LOG(LOG_I, "guest hello: %u Hz, %u ch out, %u ch in, period %u", h->rate, h->play_ch, h->cap_ch, h->quantum);
}

static void start_capture_if_allowed(struct host *h)
{
    if (!h->cap_wanted || h->in_open)
        return;
    if (!atomic_load(&h->mic_allowed)) {
        if (!h->cap_asked) {
            h->cap_asked = 1;
            push_event(h, MAH_EV_CAPTURE_WANTED, 0);
        }
        return;
    }
    if (open_input(h) == 0)
        push_event(h, MAH_EV_CAPTURE_STARTED, 0);
}

static void handle_packet(struct host *h, const uint8_t *buf, size_t len)
{
    if (len < sizeof(struct mau_hdr))
        return;
    const struct mau_hdr *hdr = (const struct mau_hdr *)buf;
    if (!h->have_hello && hdr->type != MAU_HELLO)
        return;
    switch (hdr->type) {
    case MAU_HELLO:
        handle_hello(h, (const struct mau_hello *)buf, len);
        break;
    case MAU_PLAY_START:
        if (!h->play_wanted) {
            h->play_wanted = 1;
            push_event(h, MAH_EV_PLAYBACK_STARTED, 0);
        }
        h->out_close_at = 0;
        atomic_store(&h->play_ending, 0);
        open_output(h);
        send_status(h);
        break;
    case MAU_PLAY_STOP:
        if (h->play_wanted) {
            h->play_wanted = 0;
            push_event(h, MAH_EV_PLAYBACK_STOPPED, 0);
        }
        h->out_retry_at = 0;
        /* Let the buffered tail play out, and keep the stream for a while. */
        if (h->out_open) {
            atomic_store(&h->play_ending, 1);
            h->out_close_at = now_ms() + OUTPUT_LINGER_MS;
        }
        send_status(h);
        break;
    case MAU_PLAY_DATA: {
        size_t stride = (size_t)h->play_ch * sizeof(int16_t);
        if (len != sizeof(*hdr) + hdr->frames * stride)
            break;
        atomic_fetch_add_explicit(&h->play_frames_in, hdr->frames, memory_order_relaxed);
        if (!h->out_open)
            break; /* nothing plays it; keep the ring empty for the next start */
        if (!mau_ring_write(&h->play_ring, (const int16_t *)(buf + sizeof(*hdr)), hdr->frames))
            atomic_fetch_add_explicit(&h->play_drops, hdr->frames, memory_order_relaxed);
        break;
    }
    case MAU_CAP_START:
        h->cap_wanted = 1;
        h->cap_asked = 0;
        start_capture_if_allowed(h);
        send_status(h);
        break;
    case MAU_CAP_STOP:
        if (h->cap_wanted)
            push_event(h, MAH_EV_CAPTURE_STOPPED, 0);
        h->cap_wanted = 0;
        h->in_retry_at = 0;
        close_input(h);
        send_status(h);
        break;
    default:
        break;
    }
}

static void pump_capture(struct host *h)
{
    if (!h->in_open || h->client_fd < 0)
        return;
    uint8_t pkt[MAU_MAX_PACKET];
    struct mau_hdr *hdr = (struct mau_hdr *)pkt;
    uint32_t chunk = h->cap_chunk;
    size_t stride = (size_t)h->cap_ch * sizeof(int16_t);
    if (sizeof(*hdr) + chunk * stride > sizeof(pkt))
        chunk = (uint32_t)((sizeof(pkt) - sizeof(*hdr)) / stride);
    /* Frames the reader needs for one packet, plus the interpolation frame. */
    uint32_t need = (uint32_t)((double)chunk * h->cap_rd.nominal) + 3;
    while (mau_ring_fill(&h->cap_ring) >= need) {
        mau_reader_pull(&h->cap_rd, &h->cap_ring, (int16_t *)(pkt + sizeof(*hdr)), chunk);
        hdr->type = MAU_CAP_DATA;
        hdr->frames = chunk;
        if (send(h->client_fd, pkt, sizeof(*hdr) + chunk * stride, MSG_DONTWAIT | MSG_NOSIGNAL) < 0)
            h->cap_drops_sock += chunk;
        else
            h->cap_frames_sent += chunk;
    }
}

static void handle_ctl(struct host *h, char c)
{
    switch (c) {
    case CTL_MIC:
        if (atomic_load(&h->mic_allowed)) {
            start_capture_if_allowed(h);
        } else if (h->in_open) {
            close_input(h);
            push_event(h, MAH_EV_CAPTURE_STOPPED, 0);
        }
        send_status(h);
        break;
    case CTL_PRESET:
        if (h->in_open) {
            close_input(h);
            open_input(h);
        }
        break;
    case CTL_OUT_ERR:
        h->out_errors++;
        push_event(h, MAH_EV_OUTPUT_ERROR, -1);
        close_output(h);
        if (h->play_wanted)
            h->out_retry_at = now_ms() + 200; /* route change: reopen on the new device */
        send_status(h);
        break;
    case CTL_IN_ERR:
        h->in_errors++;
        push_event(h, MAH_EV_INPUT_ERROR, -1);
        close_input(h);
        if (h->cap_wanted)
            h->in_retry_at = now_ms() + 200;
        send_status(h);
        break;
    default:
        break;
    }
}

static void *io_thread(void *arg)
{
    struct host *h = arg;
    uint8_t buf[MAU_MAX_PACKET];
    while (atomic_load(&g_running)) {
        struct pollfd pf[4];
        int n = 0;
        pf[n++] = (struct pollfd){.fd = h->ctl[0], .events = POLLIN};
        pf[n++] = (struct pollfd){.fd = h->listen_fd, .events = POLLIN};
        pf[n++] = (struct pollfd){.fd = h->cap_efd, .events = POLLIN};
        int ci = -1;
        if (h->client_fd >= 0) {
            ci = n;
            pf[n++] = (struct pollfd){.fd = h->client_fd, .events = POLLIN};
        }
        int timeout = -1;
        int64_t t = now_ms();
        if (h->out_retry_at) {
            int64_t d = h->out_retry_at - t;
            timeout = d < 0 ? 0 : (int)d;
        }
        if (h->out_close_at) {
            int64_t d = h->out_close_at - t;
            int td = d < 0 ? 0 : (int)d;
            if (timeout < 0 || td < timeout)
                timeout = td;
        }
        if (h->in_retry_at) {
            int64_t d = h->in_retry_at - t;
            int td = d < 0 ? 0 : (int)d;
            if (timeout < 0 || td < timeout)
                timeout = td;
        }
        int r = poll(pf, (nfds_t)n, timeout);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            MAH_LOG(LOG_W, "poll: %s", strerror(errno));
            break;
        }
        if (pf[0].revents & POLLIN) {
            char cmds[32];
            ssize_t k = read(h->ctl[0], cmds, sizeof(cmds));
            int quit = 0;
            for (ssize_t i = 0; i < k; i++) {
                if (cmds[i] == CTL_QUIT)
                    quit = 1;
                else
                    handle_ctl(h, cmds[i]);
            }
            if (quit)
                break;
        }
        if (pf[1].revents & POLLIN) {
            int fd = accept4(h->listen_fd, NULL, NULL, SOCK_CLOEXEC);
            if (fd >= 0) {
                if (h->client_fd >= 0) {
                    MAH_LOG(LOG_I, "a new guest connection replaces the old one");
                    drop_client(h);
                }
                h->client_fd = fd;
                h->connections++;
                push_event(h, MAH_EV_CLIENT_CONNECTED, 0);
                MAH_LOG(LOG_I, "guest connected");
            }
        }
        if (pf[2].revents & POLLIN) {
            uint64_t v;
            ssize_t k = read(h->cap_efd, &v, sizeof(v));
            (void)k;
            pump_capture(h);
        }
        if (ci >= 0 && (pf[ci].revents & (POLLIN | POLLHUP | POLLERR))) {
            /* Drain what is queued, so a burst of packets costs one wakeup. */
            for (int i = 0; i < 64 && h->client_fd >= 0; i++) {
                ssize_t k = recv(h->client_fd, buf, sizeof(buf), MSG_DONTWAIT);
                if (k > 0) {
                    handle_packet(h, buf, (size_t)k);
                    continue;
                }
                if (k == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
                    drop_client(h);
                break;
            }
        }
        t = now_ms();
        if (h->out_retry_at && t >= h->out_retry_at) {
            h->out_retry_at = 0;
            if (h->play_wanted && open_output(h) == 0)
                send_status(h);
        }
        if (h->out_close_at && t >= h->out_close_at) {
            h->out_close_at = 0;
            if (!h->play_wanted) {
                close_output(h);
                MAH_LOG(LOG_I, "output closed after %d s of quiet", OUTPUT_LINGER_MS / 1000);
                send_status(h);
            }
        }
        if (h->in_retry_at && t >= h->in_retry_at) {
            h->in_retry_at = 0;
            if (h->cap_wanted && atomic_load(&h->mic_allowed) && open_input(h) == 0) {
                push_event(h, MAH_EV_CAPTURE_STARTED, 0);
                send_status(h);
            }
        }
    }
    drop_client(h);
    return NULL;
}

/* ------------------------------------------------------------------ API */

int mah_start(const struct mah_config *cfg)
{
    struct host *h = &g_host;
    if (atomic_load(&g_running))
        return 0;
    h->cfg = *cfg;
    if (h->cfg.buffer_bursts < 1)
        h->cfg.buffer_bursts = 2;
    if (h->cfg.margin_ms < 0)
        h->cfg.margin_ms = 0;
    atomic_store(&h->mic_allowed, cfg->mic_allowed ? 1 : 0);
    atomic_store(&h->input_preset, cfg->input_preset);
    h->ev_head = h->ev_tail = 0;

    struct sockaddr_un sa = {.sun_family = AF_UNIX};
    if (strlen(cfg->socket_path) >= sizeof(sa.sun_path))
        return -ENAMETOOLONG;
    strcpy(sa.sun_path, cfg->socket_path);
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -errno;
    unlink(cfg->socket_path);
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(fd, 4) < 0) {
        int e = errno;
        close(fd);
        MAH_LOG(LOG_W, "cannot listen on %s: %s", cfg->socket_path, strerror(e));
        return -e;
    }
    chmod(cfg->socket_path, 0600);
    h->listen_fd = fd;
    if (pipe2(h->ctl, O_CLOEXEC | O_NONBLOCK) < 0 ||
        (h->cap_efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) < 0) {
        int e = errno;
        mah_stop();
        return -e;
    }
    static const struct map_callbacks cbs = {
        .output = on_output,
        .input = on_input,
        .error = on_error,
    };
    map_init(&cbs, h);
    atomic_store(&g_running, 1);
    if (pthread_create(&h->thread, NULL, io_thread, h) != 0) {
        atomic_store(&g_running, 0);
        mah_stop();
        return -EAGAIN;
    }
    h->thread_started = 1;
    MAH_LOG(LOG_I, "listening on %s (margin %d ms, %d bursts, preset %d, mic %s)", cfg->socket_path, h->cfg.margin_ms,
            h->cfg.buffer_bursts, cfg->input_preset, cfg->mic_allowed ? "allowed" : "not allowed");
    return 0;
}

void mah_stop(void)
{
    struct host *h = &g_host;
    if (h->thread_started) {
        atomic_store(&g_running, 0);
        ctl_send(h, CTL_QUIT);
        pthread_join(h->thread, NULL);
        h->thread_started = 0;
    }
    atomic_store(&g_running, 0);
    if (h->listen_fd >= 0) {
        close(h->listen_fd);
        unlink(h->cfg.socket_path);
        h->listen_fd = -1;
    }
    for (int i = 0; i < 2; i++) {
        if (h->ctl[i] >= 0)
            close(h->ctl[i]);
        h->ctl[i] = -1;
    }
    if (h->cap_efd >= 0)
        close(h->cap_efd);
    h->cap_efd = -1;
    free(h->play_buf);
    free(h->cap_buf);
    h->play_buf = h->cap_buf = NULL;
    pthread_mutex_lock(&h->ev_lock);
    pthread_cond_broadcast(&h->ev_cond);
    pthread_mutex_unlock(&h->ev_lock);
}

int mah_running(void)
{
    return atomic_load(&g_running);
}

void mah_set_mic_allowed(int allowed)
{
    atomic_store(&g_host.mic_allowed, allowed ? 1 : 0);
    ctl_send(&g_host, CTL_MIC);
}

void mah_set_input_preset(int preset)
{
    atomic_store(&g_host.input_preset, preset);
    ctl_send(&g_host, CTL_PRESET);
}

int mah_poll_event(int timeout_ms, int32_t *arg)
{
    struct host *h = &g_host;
    int ev = MAH_EV_NONE;
    pthread_mutex_lock(&h->ev_lock);
    if (h->ev_head == h->ev_tail && timeout_ms > 0 && atomic_load(&g_running)) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += timeout_ms / 1000;
        ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&h->ev_cond, &h->ev_lock, &ts);
    }
    if (h->ev_head != h->ev_tail) {
        ev = h->evq[h->ev_head].ev;
        if (arg)
            *arg = h->evq[h->ev_head].arg;
        h->ev_head = (h->ev_head + 1) % 64;
    }
    pthread_mutex_unlock(&h->ev_lock);
    return ev;
}

void mah_stats_json(char *buf, size_t len)
{
    struct host *h = &g_host;
    snprintf(buf, len,
             "{\"running\":%s,\"connected\":%s,\"rate\":%u,\"period\":%u,"
             "\"playing\":%s,\"out_rate\":%d,\"out_burst\":%d,\"out_buffer\":%d,\"out_mmap\":%s,"
             "\"target_frames\":%u,\"fill\":%u,\"latency_ms\":%u,\"adjust_ppm\":%d,"
             "\"underruns\":%u,\"starts\":%u,\"play_frames_in\":%llu,\"play_drops\":%llu,\"out_errors\":%u,"
             "\"capturing\":%s,\"mic_allowed\":%s,\"in_rate\":%d,\"in_burst\":%d,"
             "\"cap_frames_device\":%llu,\"cap_frames_sent\":%llu,\"cap_drops\":%llu,\"in_errors\":%u,"
             "\"connections\":%u}",
             atomic_load(&g_running) ? "true" : "false", h->client_fd >= 0 ? "true" : "false", h->rate, h->quantum,
             h->out_open ? "true" : "false", h->out_info.rate, h->out_info.burst, h->out_info.buffer,
             h->out_info.mmap ? "true" : "false", h->target_frames, h->out_open ? mau_ring_fill(&h->play_ring) : 0,
             latency_ms(h), (int)(h->play_rd.last_adjust * 1e6), h->play_rd.underruns, h->play_rd.primes,
             (unsigned long long)atomic_load(&h->play_frames_in), (unsigned long long)atomic_load(&h->play_drops),
             h->out_errors, h->in_open ? "true" : "false", atomic_load(&h->mic_allowed) ? "true" : "false",
             h->in_info.rate, h->in_info.burst, (unsigned long long)atomic_load(&h->cap_frames_dev),
             (unsigned long long)h->cap_frames_sent,
             (unsigned long long)(atomic_load(&h->cap_drops_ring) + h->cap_drops_sock), h->in_errors, h->connections);
}
