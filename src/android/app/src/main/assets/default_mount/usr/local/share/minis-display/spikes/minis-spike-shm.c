/* Spikes S3, S4 and the shared-memory half of S7 from the display plan.
 *
 *   S3  the Wayland unix socket and SCM_RIGHTS fd passing work through PRoot:
 *       round trips, and shm pools created from memfds.
 *   S4  the per-frame syscall path (sendmsg/recvmsg/epoll, ptrace-intercepted
 *       under PRoot) is fast enough: a window is drawn with wl_shm for a few
 *       seconds, paced by frame callbacks, and the frame rate and
 *       commit-to-callback latency are measured.
 *
 * Usage: minis-spike-shm [--seconds N] [--roundtrips N] [--size WxH]
 * Connects to $WAYLAND_DISPLAY (the host socket when run by
 * `minis-display test`, or a nested compositor's socket for comparison).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "common.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 1U
#endif

struct app {
	struct wl_display *dpy;
	struct wl_registry *reg;
	struct wl_compositor *comp;
	struct wl_shm *shm;
	struct xdg_wm_base *wm;
	bool have_xrgb;
};

static void reg_global(void *data, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
	struct app *a = data;
	if (!strcmp(iface, wl_compositor_interface.name))
		a->comp = wl_registry_bind(r, name, &wl_compositor_interface, ver < 4 ? ver : 4);
	else if (!strcmp(iface, wl_shm_interface.name))
		a->shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
	else if (!strcmp(iface, xdg_wm_base_interface.name))
		a->wm = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
}
static void reg_remove(void *data, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener reg_listener = { reg_global, reg_remove };

static void shm_format(void *data, struct wl_shm *s, uint32_t fmt)
{
	if (fmt == WL_SHM_FORMAT_XRGB8888)
		((struct app *)data)->have_xrgb = true;
}
static const struct wl_shm_listener shm_listener = { shm_format };

static int make_memfd(size_t size)
{
	int fd = memfd_create("minis-spike", MFD_CLOEXEC);
	if (fd < 0) {
		/* Older kernels or a filtered syscall: fall back to an unlinked file. */
		char path[] = "/tmp/minis-spike-XXXXXX";
		fd = mkstemp(path);
		if (fd < 0)
			return -1;
		unlink(path);
	}
	if (ftruncate(fd, (off_t)size) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

/* --- S3: round trips and fd passing ------------------------------------ */

static void test_roundtrips(struct app *a, int n)
{
	uint64_t *t = calloc((size_t)n, sizeof(*t));
	for (int i = 0; i < n; i++) {
		uint64_t t0 = spike_now_ns();
		wl_display_roundtrip(a->dpy);
		t[i] = spike_now_ns() - t0;
	}
	uint64_t p50 = spike_percentile(t, (size_t)n, 50), p99 = spike_percentile(t, (size_t)n, 99);
	spike_result("roundtrip_us_p50", "%.1f", p50 / 1000.0);
	spike_result("roundtrip_us_p99", "%.1f", p99 / 1000.0);
	free(t);
}

static bool test_fd_passing(struct app *a, int n)
{
	int ok = 0;
	uint64_t t0 = spike_now_ns();
	for (int i = 0; i < n; i++) {
		int fd = make_memfd(4096 * 4);
		if (fd < 0)
			break;
		struct wl_shm_pool *pool = wl_shm_create_pool(a->shm, fd, 4096 * 4);
		struct wl_buffer *b = wl_shm_pool_create_buffer(pool, 0, 32, 32, 128, WL_SHM_FORMAT_XRGB8888);
		wl_buffer_destroy(b);
		wl_shm_pool_destroy(pool);
		close(fd);
		if (wl_display_roundtrip(a->dpy) < 0)
			break;
		ok++;
	}
	uint64_t dt = spike_now_ns() - t0;
	spike_result("fd_pass_ok", "%d/%d", ok, n);
	if (ok)
		spike_result("fd_pass_us_each", "%.1f", dt / 1000.0 / ok);
	return ok == n && wl_display_get_error(a->dpy) == 0;
}

/* --- S4: frame loop ------------------------------------------------------ */

struct frame_state {
	bool done;
	uint64_t committed_at;
	uint64_t *lat;
	size_t n_lat, cap_lat;
};

static void frame_done(void *data, struct wl_callback *cb, uint32_t time)
{
	struct frame_state *fs = data;
	if (fs->n_lat < fs->cap_lat)
		fs->lat[fs->n_lat++] = spike_now_ns() - fs->committed_at;
	fs->done = true;
	wl_callback_destroy(cb);
}
static const struct wl_callback_listener frame_listener = { frame_done };

struct shm_buf {
	struct wl_buffer *buf;
	uint32_t *pixels;
	bool busy;
};

static void buf_release(void *data, struct wl_buffer *b)
{
	((struct shm_buf *)data)->busy = false;
}
static const struct wl_buffer_listener buf_listener = { buf_release };

static void paint(uint32_t *px, int w, int h, int frame)
{
	/* A moving band, so a glance at the screen shows whether frames advance. */
	int band = (frame * 8) % (w > 0 ? w : 1);
	for (int y = 0; y < h; y++) {
		uint32_t *row = px + (size_t)y * (size_t)w;
		for (int x = 0; x < w; x++)
			row[x] = (x >= band && x < band + 64) ? 0xffffffffu : (0xff000000u | (uint32_t)((y * 255 / h) << 8) | 0x40);
	}
}

static bool test_frames(struct app *a, double seconds, int req_w, int req_h)
{
	struct spike_window win;
	if (spike_window_create(&win, a->dpy, a->comp, a->wm, "minis-spike-shm") < 0)
		return false;
	int w = req_w ? req_w : (win.width ? win.width : 1280);
	int h = req_h ? req_h : (win.height ? win.height : 720);
	size_t stride = (size_t)w * 4, size = stride * (size_t)h;
	spike_result("frame_size", "%dx%d", w, h);

	int fd = make_memfd(size * 2);
	if (fd < 0) {
		spike_verdict("S4", "FAIL", "could not create shared memory: %s", strerror(errno));
		return false;
	}
	uint8_t *map = mmap(NULL, size * 2, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED) {
		close(fd);
		spike_verdict("S4", "FAIL", "mmap failed: %s", strerror(errno));
		return false;
	}
	struct wl_shm_pool *pool = wl_shm_create_pool(a->shm, fd, (int32_t)(size * 2));
	struct shm_buf bufs[2];
	for (int i = 0; i < 2; i++) {
		bufs[i].buf = wl_shm_pool_create_buffer(pool, (int32_t)(size * (size_t)i), w, h, (int32_t)stride,
							WL_SHM_FORMAT_XRGB8888);
		bufs[i].pixels = (uint32_t *)(map + size * (size_t)i);
		bufs[i].busy = false;
		wl_buffer_add_listener(bufs[i].buf, &buf_listener, &bufs[i]);
	}

	struct frame_state fs = { .cap_lat = 100000 };
	fs.lat = calloc(fs.cap_lat, sizeof(*fs.lat));
	uint64_t start = spike_now_ns(), end = start + (uint64_t)(seconds * 1e9);
	int frames = 0, stalls = 0;
	uint64_t paint_ns = 0;
	while (spike_now_ns() < end && !win.closed) {
		struct shm_buf *b = !bufs[0].busy ? &bufs[0] : (!bufs[1].busy ? &bufs[1] : NULL);
		if (!b) {
			stalls++;
			if (wl_display_dispatch(a->dpy) < 0)
				break;
			continue;
		}
		uint64_t p0 = spike_now_ns();
		paint(b->pixels, w, h, frames);
		paint_ns += spike_now_ns() - p0;
		wl_surface_attach(win.surface, b->buf, 0, 0);
		wl_surface_damage_buffer(win.surface, 0, 0, w, h);
		struct wl_callback *cb = wl_surface_frame(win.surface);
		fs.done = false;
		wl_callback_add_listener(cb, &frame_listener, &fs);
		b->busy = true;
		fs.committed_at = spike_now_ns();
		wl_surface_commit(win.surface);
		frames++;
		while (!fs.done && !win.closed && spike_now_ns() < end + 2000000000ull)
			if (wl_display_dispatch(a->dpy) < 0)
				goto out;
	}
out:;
	double dt = (spike_now_ns() - start) / 1e9;
	double fps = frames / dt;
	spike_result("frames", "%d", frames);
	spike_result("fps", "%.1f", fps);
	spike_result("paint_ms_avg", "%.2f", frames ? paint_ns / 1e6 / frames : 0.0);
	spike_result("buffer_stalls", "%d", stalls);
	if (fs.n_lat) {
		spike_result("commit_to_frame_ms_p50", "%.2f", spike_percentile(fs.lat, fs.n_lat, 50) / 1e6);
		spike_result("commit_to_frame_ms_p99", "%.2f", spike_percentile(fs.lat, fs.n_lat, 99) / 1e6);
	}
	spike_result("upload_mb_per_s", "%.0f", fps * (double)size / 1e6);

	for (int i = 0; i < 2; i++)
		wl_buffer_destroy(bufs[i].buf);
	wl_shm_pool_destroy(pool);
	munmap(map, size * 2);
	close(fd);
	free(fs.lat);
	spike_window_destroy(&win);
	wl_display_roundtrip(a->dpy);

	/* 30 fps of full-screen uploads is the plan's bar for the copy path;
	 * below 20 the per-frame syscall cost under PRoot is the suspect. */
	if (fps >= 30)
		spike_verdict("S4", "PASS", "%.1f fps with full-frame shm uploads", fps);
	else if (frames == 0)
		spike_verdict("S4", "FAIL", "no frame callbacks (is the display screen open and visible?)");
	else
		spike_verdict("S4", "FAIL", "only %.1f fps", fps);
	return fps >= 30;
}

int main(int argc, char **argv)
{
	double seconds = 5;
	int roundtrips = 500, w = 0, h = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--seconds") && i + 1 < argc)
			seconds = atof(argv[++i]);
		else if (!strcmp(argv[i], "--roundtrips") && i + 1 < argc)
			roundtrips = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--size") && i + 1 < argc)
			sscanf(argv[++i], "%dx%d", &w, &h);
		else {
			fprintf(stderr, "usage: %s [--seconds N] [--roundtrips N] [--size WxH]\n", argv[0]);
			return 2;
		}
	}

	struct app a = { 0 };
	a.dpy = wl_display_connect(NULL);
	if (!a.dpy) {
		spike_verdict("S3", "FAIL", "cannot connect to WAYLAND_DISPLAY=%s: %s",
			      getenv("WAYLAND_DISPLAY") ? getenv("WAYLAND_DISPLAY") : "(unset)", strerror(errno));
		return 1;
	}
	a.reg = wl_display_get_registry(a.dpy);
	wl_registry_add_listener(a.reg, &reg_listener, &a);
	wl_display_roundtrip(a.dpy);
	if (!a.comp || !a.shm || !a.wm) {
		spike_verdict("S3", "FAIL", "missing globals (compositor %d, shm %d, xdg_wm_base %d)", !!a.comp,
			      !!a.shm, !!a.wm);
		return 1;
	}
	wl_shm_add_listener(a.shm, &shm_listener, &a);
	wl_display_roundtrip(a.dpy);

	test_roundtrips(&a, roundtrips);
	bool s3 = test_fd_passing(&a, 50) && a.have_xrgb;
	if (s3)
		spike_verdict("S3", "PASS", "socket round trips and fd passing work");
	else
		spike_verdict("S3", "FAIL", "fd passing or shm formats failed (xrgb %d, error %d)", a.have_xrgb,
			      wl_display_get_error(a.dpy));

	bool s4 = s3 && test_frames(&a, seconds, w, h);
	if (!s3)
		spike_verdict("S4", "SKIP", "S3 failed");

	wl_display_disconnect(a.dpy);
	return (s3 && s4) ? 0 : 1;
}
