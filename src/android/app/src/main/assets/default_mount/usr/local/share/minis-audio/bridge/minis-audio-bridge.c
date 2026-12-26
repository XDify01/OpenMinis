/*
 * minis-audio-bridge - the sandbox end of OpenMinis' audio.
 *
 * A PipeWire client that adds two nodes to the guest's audio graph:
 *
 *   "Android speaker"     (Audio/Sink, stereo)  -> PCM over the socket -> AAudio output in the app
 *   "Android microphone"  (Audio/Source, mono)  <- PCM over the socket <- AAudio input in the app
 *
 * WirePlumber makes them the default sink and source, so anything that
 * plays through PipeWire, PulseAudio (pipewire-pulse), ALSA (pipewire-alsa)
 * or JACK ends up on the phone's speaker, headphones or Bluetooth device -
 * Android picks the route, as for any other app.
 *
 * The socket is /run/minis/audio/pcm (the app's <filesDir>/audio/pcm,
 * bound into the sandbox). Protocol: minis_audio_proto.h. The graph runs
 * on its own clock (PipeWire's timer driver); the app absorbs the small
 * difference to the phone's audio clock by resampling (mau_ring.h), and
 * this program does the same for the microphone.
 *
 * When the app is not there (not started yet, restarted), the speaker
 * still consumes and drops sound and the microphone records silence, so
 * clients never block; the bridge reconnects every second.
 *
 * Usage: minis-audio-bridge [--socket PATH] [--rate HZ] [--quantum FRAMES]
 *                           [--margin-ms MS] [--no-mic] [--stats SECONDS] [-v]
 *
 * Built in the sandbox by `minis-audio setup`.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#define _GNU_SOURCE
#include <errno.h>
#include <getopt.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/utils/result.h>

#include "mau_ring.h"
#include "minis_audio_proto.h"

#define DEFAULT_SOCKET "/run/minis/audio/" MAU_SOCKET_NAME

static int verbose;

static void logm(const char *fmt, ...)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);
    fprintf(stderr, "%02d:%02d:%02d minis-audio-bridge: ", tm.tm_hour, tm.tm_min, tm.tm_sec);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

struct bridge {
    const char *socket_path;
    uint32_t rate, quantum, margin_ms;
    int mic;

    struct pw_main_loop *main_loop;
    struct pw_loop *loop;
    struct pw_context *context;
    struct pw_core *core;
    struct spa_hook core_listener;

    struct pw_stream *play;
    struct spa_hook play_listener;
    struct pw_stream *cap;
    struct spa_hook cap_listener;
    uint32_t play_stride, cap_stride;
    int play_running, cap_running;

    /* socket: the data thread sends through `fd` while `in_send` > 0 */
    _Atomic int fd;
    _Atomic int in_send;
    _Atomic int acked;
    struct spa_source *io;
    struct spa_source *reconnect;
    int was_connected;

    /* microphone: main thread writes, data thread reads */
    struct mau_ring cap_ring;
    int16_t *cap_buf;
    struct mau_reader cap_rd;
    _Atomic int cap_reset;

    uint32_t last_status;

    /* counters */
    _Atomic uint64_t play_frames, play_drops;
    uint64_t cap_frames_in, cap_ring_drops;
    struct spa_source *stats_timer;
};

/* ---------------------------------------------------------------- socket */

static int send_hdr(struct bridge *b, uint32_t type)
{
    int fd = atomic_load(&b->fd);
    if (fd < 0)
        return -1;
    struct mau_hdr h = {.type = type, .frames = 0};
    return send(fd, &h, sizeof(h), MSG_DONTWAIT | MSG_NOSIGNAL) < 0 ? -1 : 0;
}

/* Data thread. Never blocks: a full socket drops the period. */
static void send_pcm(struct bridge *b, const int16_t *pcm, uint32_t frames)
{
    atomic_fetch_add_explicit(&b->in_send, 1, memory_order_acq_rel);
    int fd = atomic_load_explicit(&b->fd, memory_order_acquire);
    if (fd < 0 || !atomic_load_explicit(&b->acked, memory_order_acquire)) {
        atomic_fetch_sub_explicit(&b->in_send, 1, memory_order_acq_rel);
        return;
    }
    uint32_t max_frames = (uint32_t)((MAU_MAX_PACKET - sizeof(struct mau_hdr)) / b->play_stride);
    while (frames > 0) {
        uint32_t n = frames < max_frames ? frames : max_frames;
        struct mau_hdr h = {.type = MAU_PLAY_DATA, .frames = n};
        struct iovec iov[2] = {
            {.iov_base = &h, .iov_len = sizeof(h)},
            {.iov_base = (void *)pcm, .iov_len = (size_t)n * b->play_stride},
        };
        struct msghdr msg = {.msg_iov = iov, .msg_iovlen = 2};
        if (sendmsg(fd, &msg, MSG_DONTWAIT | MSG_NOSIGNAL) < 0)
            atomic_fetch_add_explicit(&b->play_drops, n, memory_order_relaxed);
        else
            atomic_fetch_add_explicit(&b->play_frames, n, memory_order_relaxed);
        pcm += (size_t)n * (b->play_stride / sizeof(int16_t));
        frames -= n;
    }
    atomic_fetch_sub_explicit(&b->in_send, 1, memory_order_acq_rel);
}

static void schedule_reconnect(struct bridge *b, int ms)
{
    struct timespec t = {.tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L};
    pw_loop_update_timer(b->loop, b->reconnect, &t, NULL, false);
}

static void disconnect(struct bridge *b, const char *why)
{
    int fd = atomic_exchange(&b->fd, -1);
    atomic_store(&b->acked, 0);
    if (b->io) {
        pw_loop_destroy_source(b->loop, b->io);
        b->io = NULL;
    }
    if (fd >= 0) {
        /* Let a send in progress on the data thread finish before the fd goes. */
        while (atomic_load(&b->in_send) > 0)
            sched_yield();
        close(fd);
        if (b->was_connected)
            logm("disconnected from the app (%s); sound is dropped until it is back", why);
        b->was_connected = 0;
    }
    atomic_store(&b->cap_reset, 1);
    schedule_reconnect(b, 1000);
}

static void send_states(struct bridge *b)
{
    send_hdr(b, b->play_running ? MAU_PLAY_START : MAU_PLAY_STOP);
    if (b->mic)
        send_hdr(b, b->cap_running ? MAU_CAP_START : MAU_CAP_STOP);
}

static void handle_status(struct bridge *b, const struct mau_status *st)
{
    uint32_t changed = st->flags ^ b->last_status;
    if ((changed & MAU_ST_MIC_DENIED) && (st->flags & MAU_ST_MIC_DENIED))
        logm("the app has no microphone permission: recordings get silence (allow it when Android asks, "
             "or in the app's settings)");
    if ((changed & MAU_ST_OUTPUT_ERROR) && (st->flags & MAU_ST_OUTPUT_ERROR))
        logm("the app's audio output failed; it is reopening it");
    if (verbose && changed)
        logm("app status: flags 0x%x, latency %u ms, underruns %u", st->flags, st->latency_ms, st->underruns);
    b->last_status = st->flags;
}

static void on_socket_io(void *data, int fd, uint32_t mask)
{
    struct bridge *b = data;
    uint8_t buf[MAU_MAX_PACKET];
    for (int i = 0; i < 64; i++) {
        ssize_t n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
            break;
        if (n <= 0) {
            disconnect(b, n == 0 ? "closed" : strerror(errno));
            return;
        }
        if ((size_t)n < sizeof(struct mau_hdr))
            continue;
        const struct mau_hdr *h = (const struct mau_hdr *)buf;
        switch (h->type) {
        case MAU_HELLO_ACK: {
            const struct mau_hello_ack *ack = (const struct mau_hello_ack *)buf;
            if ((size_t)n < sizeof(*ack) || ack->magic != MAU_MAGIC || ack->version != MAU_VERSION) {
                disconnect(b, "bad reply");
                return;
            }
            atomic_store(&b->acked, 1);
            atomic_store(&b->cap_reset, 1);
            b->was_connected = 1;
            logm("connected to the app (%s, microphone %s)",
                 (ack->flags & MAU_ACK_OUTPUT_OK) ? "output ok" : "no output",
                 (ack->flags & MAU_ACK_MIC_ALLOWED) ? "allowed" : "asks on first use");
            send_states(b);
            break;
        }
        case MAU_CAP_DATA: {
            size_t len = sizeof(*h) + (size_t)h->frames * b->cap_stride;
            if ((size_t)n != len || !b->mic)
                break;
            b->cap_frames_in += h->frames;
            if (!mau_ring_write(&b->cap_ring, (const int16_t *)(buf + sizeof(*h)), h->frames))
                b->cap_ring_drops += h->frames;
            break;
        }
        case MAU_STATUS:
            if ((size_t)n >= sizeof(struct mau_status))
                handle_status(b, (const struct mau_status *)buf);
            break;
        default:
            break;
        }
    }
    if (mask & (SPA_IO_HUP | SPA_IO_ERR))
        disconnect(b, "hangup");
}

static void try_connect(void *data, uint64_t expirations)
{
    struct bridge *b = data;
    if (atomic_load(&b->fd) >= 0)
        return;
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        logm("socket: %s", strerror(errno));
        schedule_reconnect(b, 5000);
        return;
    }
    struct sockaddr_un sa = {.sun_family = AF_UNIX};
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", b->socket_path);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        if (verbose)
            logm("connect %s: %s", b->socket_path, strerror(errno));
        close(fd);
        schedule_reconnect(b, 1000);
        return;
    }
    int sndbuf = 256 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
    struct mau_hello hello = {
        .hdr = {.type = MAU_HELLO},
        .magic = MAU_MAGIC,
        .version = MAU_VERSION,
        .rate = b->rate,
        .format = MAU_FMT_S16LE,
        .play_channels = 2,
        .cap_channels = b->mic ? 1 : 0,
        .quantum = b->quantum,
    };
    if (send(fd, &hello, sizeof(hello), MSG_NOSIGNAL) < 0) {
        close(fd);
        schedule_reconnect(b, 1000);
        return;
    }
    atomic_store(&b->fd, fd);
    b->io = pw_loop_add_io(b->loop, fd, SPA_IO_IN | SPA_IO_HUP | SPA_IO_ERR, false, on_socket_io, b);
}

/* --------------------------------------------------------------- streams */

static void on_play_process(void *data)
{
    struct bridge *b = data;
    struct pw_buffer *pb = pw_stream_dequeue_buffer(b->play);
    if (!pb)
        return;
    struct spa_data *d = &pb->buffer->datas[0];
    if (d->data && d->chunk) {
        uint32_t off = SPA_MIN(d->chunk->offset, d->maxsize);
        uint32_t size = SPA_MIN(d->chunk->size, d->maxsize - off);
        uint32_t frames = size / b->play_stride;
        if (frames)
            send_pcm(b, SPA_PTROFF(d->data, off, const int16_t), frames);
    }
    pw_stream_queue_buffer(b->play, pb);
}

static void on_cap_process(void *data)
{
    struct bridge *b = data;
    struct pw_buffer *pb = pw_stream_dequeue_buffer(b->cap);
    if (!pb)
        return;
    struct spa_data *d = &pb->buffer->datas[0];
    if (!d->data) {
        pw_stream_queue_buffer(b->cap, pb);
        return;
    }
    if (atomic_exchange(&b->cap_reset, 0)) {
        mau_ring_drain(&b->cap_ring);
        mau_reader_reset(&b->cap_rd);
    }
    uint32_t n = pb->requested ? (uint32_t)pb->requested : b->quantum;
    if (n > d->maxsize / b->cap_stride)
        n = d->maxsize / b->cap_stride;
    mau_reader_pull(&b->cap_rd, &b->cap_ring, (int16_t *)d->data, n);
    d->chunk->offset = 0;
    d->chunk->stride = (int32_t)b->cap_stride;
    d->chunk->size = n * b->cap_stride;
    pw_stream_queue_buffer(b->cap, pb);
}

static void on_play_state(void *data, enum pw_stream_state old, enum pw_stream_state state, const char *error)
{
    struct bridge *b = data;
    if (verbose)
        logm("speaker: %s -> %s", pw_stream_state_as_string(old), pw_stream_state_as_string(state));
    if (state == PW_STREAM_STATE_ERROR) {
        logm("speaker node failed: %s", error ? error : "?");
        pw_main_loop_quit(b->main_loop);
        return;
    }
    int running = state == PW_STREAM_STATE_STREAMING;
    if (running != b->play_running) {
        b->play_running = running;
        if (atomic_load(&b->acked))
            send_hdr(b, running ? MAU_PLAY_START : MAU_PLAY_STOP);
    }
}

static void on_cap_state(void *data, enum pw_stream_state old, enum pw_stream_state state, const char *error)
{
    struct bridge *b = data;
    if (verbose)
        logm("microphone: %s -> %s", pw_stream_state_as_string(old), pw_stream_state_as_string(state));
    if (state == PW_STREAM_STATE_ERROR) {
        logm("microphone node failed: %s", error ? error : "?");
        pw_main_loop_quit(b->main_loop);
        return;
    }
    int running = state == PW_STREAM_STATE_STREAMING;
    if (running != b->cap_running) {
        b->cap_running = running;
        atomic_store(&b->cap_reset, 1);
        if (atomic_load(&b->acked))
            send_hdr(b, running ? MAU_CAP_START : MAU_CAP_STOP);
    }
}

static const struct pw_stream_events play_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_play_state,
    .process = on_play_process,
};

static const struct pw_stream_events cap_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_cap_state,
    .process = on_cap_process,
};

static void on_core_error(void *data, uint32_t id, int seq, int res, const char *message)
{
    struct bridge *b = data;
    logm("PipeWire error on %u: %s (%s)", id, message, spa_strerror(res));
    if (id == PW_ID_CORE && res == -EPIPE)
        pw_main_loop_quit(b->main_loop);
}

static const struct pw_core_events core_events = {
    PW_VERSION_CORE_EVENTS,
    .error = on_core_error,
};

static struct pw_stream *make_stream(struct bridge *b, int sink)
{
    char latency[32], rate[16];
    snprintf(latency, sizeof(latency), "%u/%u", b->quantum, b->rate);
    snprintf(rate, sizeof(rate), "1/%u", b->rate);
    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio",
        PW_KEY_MEDIA_CLASS, sink ? "Audio/Sink" : "Audio/Source",
        PW_KEY_NODE_NAME, sink ? "minis_speaker" : "minis_mic",
        PW_KEY_NODE_DESCRIPTION, sink ? "Android speaker" : "Android microphone",
        PW_KEY_NODE_NICK, sink ? "Android speaker" : "Android microphone",
        PW_KEY_DEVICE_ICON_NAME, sink ? "audio-speakers" : "audio-input-microphone",
        PW_KEY_NODE_LATENCY, latency,
        PW_KEY_NODE_RATE, rate,
        "node.want-driver", "true",
        "priority.session", sink ? "2000" : "2000",
        "audio.position", sink ? "FL,FR" : "MONO",
        NULL);
    return pw_stream_new(b->core, sink ? "minis-speaker" : "minis-mic", props);
}

static int connect_stream(struct bridge *b, struct pw_stream *s, int sink)
{
    uint8_t buffer[1024];
    struct spa_pod_builder pb = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    struct spa_audio_info_raw info;
    memset(&info, 0, sizeof(info));
    info.format = SPA_AUDIO_FORMAT_S16_LE;
    info.rate = b->rate;
    if (sink) {
        info.channels = 2;
        info.position[0] = SPA_AUDIO_CHANNEL_FL;
        info.position[1] = SPA_AUDIO_CHANNEL_FR;
    } else {
        info.channels = 1;
        info.position[0] = SPA_AUDIO_CHANNEL_MONO;
    }
    const struct spa_pod *params[1];
    params[0] = spa_format_audio_raw_build(&pb, SPA_PARAM_EnumFormat, &info);
    return pw_stream_connect(s, sink ? PW_DIRECTION_INPUT : PW_DIRECTION_OUTPUT, PW_ID_ANY,
                             PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS, params, 1);
}

static void on_stats(void *data, uint64_t expirations)
{
    struct bridge *b = data;
    logm("stats: connected %d, speaker %s, sent %llu frames, dropped %llu; mic %s, received %llu, ring drops %llu, "
         "underruns %u, fill %u",
         atomic_load(&b->acked), b->play_running ? "running" : "idle",
         (unsigned long long)atomic_load(&b->play_frames), (unsigned long long)atomic_load(&b->play_drops),
         b->cap_running ? "running" : "idle", (unsigned long long)b->cap_frames_in,
         (unsigned long long)b->cap_ring_drops, b->cap_rd.underruns, mau_ring_fill(&b->cap_ring));
}

static void on_signal(void *data, int sig)
{
    struct bridge *b = data;
    pw_main_loop_quit(b->main_loop);
}

static void usage(void)
{
    fprintf(stderr, "usage: minis-audio-bridge [--socket PATH] [--rate HZ] [--quantum FRAMES] [--margin-ms MS]\n"
                    "                          [--no-mic] [--stats SECONDS] [-v]\n");
}

int main(int argc, char **argv)
{
    struct bridge b;
    memset(&b, 0, sizeof(b));
    b.socket_path = DEFAULT_SOCKET;
    b.rate = 48000;
    b.quantum = 512;
    b.margin_ms = 10;
    b.mic = 1;
    atomic_store(&b.fd, -1);
    int stats_s = 0;

    static const struct option opts[] = {
        {"socket", required_argument, NULL, 's'},  {"rate", required_argument, NULL, 'r'},
        {"quantum", required_argument, NULL, 'q'}, {"margin-ms", required_argument, NULL, 'm'},
        {"no-mic", no_argument, NULL, 'n'},        {"stats", required_argument, NULL, 'S'},
        {"verbose", no_argument, NULL, 'v'},       {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0},
    };
    int c;
    while ((c = getopt_long(argc, argv, "s:r:q:m:nS:vh", opts, NULL)) != -1) {
        switch (c) {
        case 's': b.socket_path = optarg; break;
        case 'r': b.rate = (uint32_t)atoi(optarg); break;
        case 'q': b.quantum = (uint32_t)atoi(optarg); break;
        case 'm': b.margin_ms = (uint32_t)atoi(optarg); break;
        case 'n': b.mic = 0; break;
        case 'S': stats_s = atoi(optarg); break;
        case 'v': verbose = 1; break;
        default: usage(); return c == 'h' ? 0 : 2;
        }
    }
    if (b.rate < 8000 || b.rate > 192000 || b.quantum < 16 || b.quantum > 8192) {
        usage();
        return 2;
    }
    b.play_stride = 2 * sizeof(int16_t);
    b.cap_stride = sizeof(int16_t);

    /* Microphone buffer: a second of room; the reader holds it near the
     * target of one period plus two packets plus the margin. */
    uint32_t cap_cap = mau_pow2_at_least(b.rate);
    b.cap_buf = calloc(cap_cap, sizeof(int16_t));
    if (!b.cap_buf)
        return 1;
    mau_ring_init(&b.cap_ring, b.cap_buf, cap_cap, 1);
    double cap_target = b.quantum + 2.0 * (b.rate / 200) + (double)b.margin_ms * b.rate / 1000.0;
    mau_reader_init(&b.cap_rd, 1, b.rate, b.rate, cap_target);

    pw_init(&argc, &argv);
    b.main_loop = pw_main_loop_new(NULL);
    if (!b.main_loop) {
        logm("cannot create the main loop");
        return 1;
    }
    b.loop = pw_main_loop_get_loop(b.main_loop);
    pw_loop_add_signal(b.loop, SIGINT, on_signal, &b);
    pw_loop_add_signal(b.loop, SIGTERM, on_signal, &b);
    b.context = pw_context_new(b.loop, NULL, 0);
    if (!b.context) {
        logm("cannot create a PipeWire context");
        return 1;
    }
    b.core = pw_context_connect(b.context, NULL, 0);
    if (!b.core) {
        logm("cannot connect to PipeWire (is the daemon running? PIPEWIRE_RUNTIME_DIR=%s): %s",
             getenv("PIPEWIRE_RUNTIME_DIR") ? getenv("PIPEWIRE_RUNTIME_DIR") : "(unset)", strerror(errno));
        return 1;
    }
    pw_core_add_listener(b.core, &b.core_listener, &core_events, &b);

    b.play = make_stream(&b, 1);
    pw_stream_add_listener(b.play, &b.play_listener, &play_events, &b);
    int res = connect_stream(&b, b.play, 1);
    if (res < 0) {
        logm("cannot add the speaker node: %s", spa_strerror(res));
        return 1;
    }
    if (b.mic) {
        b.cap = make_stream(&b, 0);
        pw_stream_add_listener(b.cap, &b.cap_listener, &cap_events, &b);
        res = connect_stream(&b, b.cap, 0);
        if (res < 0) {
            logm("cannot add the microphone node: %s", spa_strerror(res));
            return 1;
        }
    }

    b.reconnect = pw_loop_add_timer(b.loop, try_connect, &b);
    schedule_reconnect(&b, 1);
    if (stats_s > 0) {
        b.stats_timer = pw_loop_add_timer(b.loop, on_stats, &b);
        struct timespec t = {.tv_sec = stats_s};
        pw_loop_update_timer(b.loop, b.stats_timer, &t, &t, false);
    }
    logm("speaker and microphone nodes added (%u Hz, period %u, socket %s)", b.rate, b.quantum, b.socket_path);

    pw_main_loop_run(b.main_loop);

    disconnect(&b, "exiting");
    if (b.cap)
        pw_stream_destroy(b.cap);
    pw_stream_destroy(b.play);
    pw_core_disconnect(b.core);
    pw_context_destroy(b.context);
    pw_main_loop_destroy(b.main_loop);
    pw_deinit();
    free(b.cap_buf);
    return 0;
}
