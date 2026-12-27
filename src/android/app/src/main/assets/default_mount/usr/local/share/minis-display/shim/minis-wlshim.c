/*
 * libminis-wlshim.so: zero-copy output for a stock wlroots compositor
 * (labwc, sway) running nested inside the OpenMinis Android host.
 *
 * Loaded with LD_PRELOAD and switched on with MINIS_WLSHIM=1, it replaces
 * two wlroots entry points the compositor calls once at start-up:
 *
 *  wlr_renderer_autocreate  -> a GLES2 renderer on an EGL surfaceless
 *                              display (Mesa's Zink on Turnip/KGSL). The
 *                              nested backend has no DRM render node, so
 *                              wlroots would otherwise pick pixman.
 *  wlr_allocator_autocreate -> an allocator whose buffers are Android
 *                              hardware buffers allocated by the host
 *                              (minis_android_buffer_pool_v1). The wayland
 *                              backend hands them back to the host as
 *                              dma-bufs, which the host recognises and puts
 *                              on screen with SurfaceControl, no copy.
 *
 * This takes the place of the wlroots patch in the plan: both functions are
 * public wlroots API, so no rebuilt wlroots package is needed.
 *
 * Sync: wlroots only has explicit sync with a DRM device, so by default
 * glFlush is turned into glFinish (MINIS_WLSHIM_FINISH=0 to turn that off):
 * the frame is complete before the compositor commits it.
 *
 * Full redraws: wlroots redraws only what changed since a buffer was last
 * drawn, trusting the rest of the buffer to still hold that older frame. On
 * the phone some buffers seem to come back without it (black, with only the
 * changed parts drawn: the "old black frame" that flickers with the
 * desktop). So whenever a frame is drawn at all, the whole output is drawn
 * (MINIS_WLSHIM_FULL_REDRAW=0 to turn that off). An idle desktop still draws
 * nothing.
 *
 * Every step logs and falls back to the stock function on failure, so the
 * worst case is the shared-memory path.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/stat.h>
#include <xf86drm.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <drm_fourcc.h>
#include <wayland-client.h>

#include <wlr/backend.h>
#include <wlr/backend/multi.h>
#include <wlr/backend/wayland.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/allocator.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/egl.h>
#include <wlr/render/gles2.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_damage_ring.h>
#include <wlr/types/wlr_linux_dmabuf_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>

#include "minis-android-buffer-pool-v1-client-protocol.h"

#define TAG "minis-wlshim: "

/* The switches are read once at load time, then removed from the
 * environment together with this library's LD_PRELOAD entry: the
 * compositor's children (terminals, apps) must not load wlroots or have
 * their glFlush turned into glFinish. */
static const char *const switch_names[] = { "MINIS_WLSHIM", "MINIS_WLSHIM_GLES", "MINIS_WLSHIM_FINISH",
					    "MINIS_WLSHIM_POOL", "MINIS_WLSHIM_DMABUF", "MINIS_WLSHIM_FULL_REDRAW" };
#define N_SWITCHES (sizeof(switch_names) / sizeof(switch_names[0]))
static char *switch_values[N_SWITCHES];

static void strip_preload(void)
{
	const char *pre = getenv("LD_PRELOAD");
	if (!pre)
		return;
	char *out = calloc(1, strlen(pre) + 1);
	char *copy = strdup(pre), *save = NULL;
	if (!out || !copy) {
		free(out);
		free(copy);
		return;
	}
	for (char *tok = strtok_r(copy, ": ", &save); tok; tok = strtok_r(NULL, ": ", &save)) {
		if (strstr(tok, "libminis-wlshim"))
			continue;
		if (*out)
			strcat(out, ":");
		strcat(out, tok);
	}
	if (*out)
		setenv("LD_PRELOAD", out, 1);
	else
		unsetenv("LD_PRELOAD");
	free(out);
	free(copy);
}

__attribute__((constructor)) static void shim_load(void)
{
	for (size_t i = 0; i < N_SWITCHES; i++) {
		const char *v = getenv(switch_names[i]);
		switch_values[i] = v ? strdup(v) : NULL;
		unsetenv(switch_names[i]);
	}
	strip_preload();
}

static bool env_on(const char *name, bool def)
{
	const char *v = NULL;
	for (size_t i = 0; i < N_SWITCHES; i++)
		if (!strcmp(switch_names[i], name))
			v = switch_values[i];
	if (!v || !*v)
		return def;
	return strcmp(v, "0") != 0;
}

static bool shim_enabled(void) { return env_on("MINIS_WLSHIM", false); }

/* ----------------------------------------------------------- renderer */

typedef struct wlr_renderer *(*renderer_autocreate_fn)(struct wlr_backend *);

/* The renderer made here, so the linux-dmabuf hook below knows its own. */
static struct wlr_renderer *shim_renderer;

static struct wlr_renderer *gles_surfaceless(void)
{
	PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display =
		(PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
	if (!get_platform_display) {
		fprintf(stderr, TAG "no eglGetPlatformDisplayEXT\n");
		return NULL;
	}
	EGLDisplay dpy = get_platform_display(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
	if (dpy == EGL_NO_DISPLAY) {
		fprintf(stderr, TAG "no surfaceless EGL display (is Mesa installed?)\n");
		return NULL;
	}
	EGLint major, minor;
	if (!eglInitialize(dpy, &major, &minor)) {
		fprintf(stderr, TAG "eglInitialize failed: 0x%x\n", eglGetError());
		return NULL;
	}
	const char *vendor = eglQueryString(dpy, EGL_VENDOR);
	const char *exts = eglQueryString(dpy, EGL_EXTENSIONS);
	fprintf(stderr, TAG "EGL %d.%d vendor '%s'\n", major, minor, vendor ? vendor : "?");
	if (!exts || !strstr(exts, "EGL_EXT_image_dma_buf_import")) {
		fprintf(stderr, TAG "EGL cannot import dma-bufs; staying on pixman\n");
		eglTerminate(dpy);
		return NULL;
	}
	if (!eglBindAPI(EGL_OPENGL_ES_API)) {
		eglTerminate(dpy);
		return NULL;
	}
	const EGLint ctx_attribs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	EGLContext ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, ctx_attribs);
	if (ctx == EGL_NO_CONTEXT) {
		fprintf(stderr, TAG "eglCreateContext failed: 0x%x\n", eglGetError());
		eglTerminate(dpy);
		return NULL;
	}
	struct wlr_egl *egl = wlr_egl_create_with_context(dpy, ctx);
	if (!egl) {
		fprintf(stderr, TAG "wlr_egl_create_with_context failed\n");
		eglDestroyContext(dpy, ctx);
		eglTerminate(dpy);
		return NULL;
	}
	struct wlr_renderer *r = wlr_gles2_renderer_create(egl);
	if (!r)
		fprintf(stderr, TAG "wlr_gles2_renderer_create failed\n");
	else
		fprintf(stderr, TAG "GLES2 renderer on surfaceless EGL\n");
	shim_renderer = r;
	return r;
}

struct wlr_renderer *wlr_renderer_autocreate(struct wlr_backend *backend)
{
	renderer_autocreate_fn real = (renderer_autocreate_fn)dlsym(RTLD_NEXT, "wlr_renderer_autocreate");
	if (shim_enabled() && env_on("MINIS_WLSHIM_GLES", true)) {
		struct wlr_renderer *r = gles_surfaceless();
		if (r)
			return r;
		fprintf(stderr, TAG "falling back to the stock renderer\n");
	}
	return real ? real(backend) : NULL;
}

/* ----------------------------------------------- linux-dmabuf for clients */

/*
 * wlroots only creates the linux-dmabuf global for a renderer with a DRM
 * device, and the surfaceless renderer has none, so clients would be left
 * with wl_shm. The default feedback needs some main device: we name
 * /dev/null's device number and answer drmGetDeviceFromDevId for it with a
 * device that has no render node, which makes wlroots skip its own import
 * check (the renderer's import still decides). Clients that open the main
 * device (Mesa's WSI) will not find a GPU there and keep using wl_shm;
 * the minis Vulkan layer does not need it.
 */
static dev_t fake_main_device;

static dev_t fake_device(void)
{
	if (!fake_main_device) {
		struct stat st;
		if (stat("/dev/null", &st) == 0 && S_ISCHR(st.st_mode))
			fake_main_device = st.st_rdev;
	}
	return fake_main_device;
}

int drmGetDeviceFromDevId(dev_t devid, uint32_t flags, drmDevicePtr *device)
{
	static int (*real)(dev_t, uint32_t, drmDevicePtr *);
	if (shim_renderer && devid && devid == fake_main_device && device) {
		/* One block, like libdrm's own: drmFreeDevice() frees it with free(). */
		const char *name = "/dev/null";
		size_t size = sizeof(drmDevice) + sizeof(char *) * DRM_NODE_MAX + strlen(name) + 1;
		drmDevice *d = calloc(1, size);
		if (!d)
			return -ENOMEM;
		d->nodes = (char **)(d + 1);
		char *str = (char *)(d->nodes + DRM_NODE_MAX);
		strcpy(str, name);
		d->nodes[DRM_NODE_PRIMARY] = str;
		d->available_nodes = 1 << DRM_NODE_PRIMARY;
		d->bustype = DRM_BUS_PLATFORM;
		*device = d;
		return 0;
	}
	if (!real)
		real = (int (*)(dev_t, uint32_t, drmDevicePtr *))dlsym(RTLD_NEXT, "drmGetDeviceFromDevId");
	return real ? real(devid, flags, device) : -ENOSYS;
}

typedef struct wlr_linux_dmabuf_v1 *(*dmabuf_create_fn)(struct wl_display *, uint32_t, struct wlr_renderer *);

struct wlr_linux_dmabuf_v1 *wlr_linux_dmabuf_v1_create_with_renderer(struct wl_display *display, uint32_t version,
								     struct wlr_renderer *renderer)
{
	dmabuf_create_fn real = (dmabuf_create_fn)dlsym(RTLD_NEXT, "wlr_linux_dmabuf_v1_create_with_renderer");
	if (!shim_renderer || renderer != shim_renderer || !env_on("MINIS_WLSHIM_DMABUF", true))
		return real ? real(display, version, renderer) : NULL;
	if (wlr_renderer_get_drm_fd(renderer) >= 0 && real)
		return real(display, version, renderer);

	const struct wlr_drm_format_set *formats = wlr_renderer_get_texture_formats(renderer, WLR_BUFFER_CAP_DMABUF);
	if (!formats || formats->len == 0 || !fake_device()) {
		fprintf(stderr, TAG "renderer imports no dma-buf formats; clients keep wl_shm\n");
		return NULL;
	}
	struct wlr_linux_dmabuf_feedback_v1 feedback = { .main_device = fake_main_device };
	wl_array_init(&feedback.tranches);
	struct wlr_linux_dmabuf_feedback_v1_tranche *t = wlr_linux_dmabuf_feedback_add_tranche(&feedback);
	struct wlr_linux_dmabuf_v1 *dmabuf = NULL;
	if (t) {
		t->target_device = fake_main_device;
		if (wlr_drm_format_set_union(&t->formats, &t->formats, formats))
			dmabuf = wlr_linux_dmabuf_v1_create(display, version, &feedback);
	}
	wlr_linux_dmabuf_feedback_v1_finish(&feedback);
	fprintf(stderr, TAG "linux-dmabuf for clients %s (%zu formats)\n", dmabuf ? "on" : "failed", formats->len);
	return dmabuf;
}

/* -------------------------------------------- glFlush -> glFinish */

void glFlush(void)
{
	static void (*real_flush)(void);
	static void (*real_finish)(void);
	static int finish = -1;
	if (finish < 0) {
		finish = shim_enabled() && env_on("MINIS_WLSHIM_FINISH", true);
		real_flush = (void (*)(void))dlsym(RTLD_NEXT, "glFlush");
		real_finish = (void (*)(void))dlsym(RTLD_NEXT, "glFinish");
		if (shim_enabled())
			fprintf(stderr, TAG "%s\n", finish && real_finish
				? "frames finish on the GPU before they are sent (glFlush runs as glFinish)"
				: "frames are sent without waiting for the GPU (glFlush)");
	}
	if (finish && real_finish)
		real_finish();
	else if (real_flush)
		real_flush();
}

/* ----------------------------------------------------- full redraws */

/* Called by the compositor (labwc calls one or the other) for each output
 * frame. With some damage pending, mark the whole output damaged, so the
 * frame is drawn in full into whatever buffer comes next. Only for outputs
 * of the shim's renderer: that is where buffers can come back stale. */
static bool full_redraw(struct wlr_scene_output *so)
{
	static int on = -1;
	if (on < 0) {
		on = shim_enabled() && env_on("MINIS_WLSHIM_FULL_REDRAW", true);
		if (shim_enabled())
			fprintf(stderr, TAG "%s\n", on ? "whole output drawn on every frame that changes"
				: "only the changed parts of a frame are drawn (MINIS_WLSHIM_FULL_REDRAW=0)");
	}
	if (!on || !so || !shim_renderer || so->output->renderer != shim_renderer)
		return false;
	if (pixman_region32_not_empty(&so->damage_ring.current))
		wlr_damage_ring_add_whole(&so->damage_ring);
	return true;
}

typedef bool (*scene_commit_fn)(struct wlr_scene_output *, const struct wlr_scene_output_state_options *);
typedef bool (*scene_build_fn)(struct wlr_scene_output *, struct wlr_output_state *,
	const struct wlr_scene_output_state_options *);

bool wlr_scene_output_commit(struct wlr_scene_output *so, const struct wlr_scene_output_state_options *options)
{
	static scene_commit_fn real;
	if (!real)
		real = (scene_commit_fn)dlsym(RTLD_NEXT, "wlr_scene_output_commit");
	full_redraw(so);
	return real ? real(so, options) : false;
}

bool wlr_scene_output_build_state(struct wlr_scene_output *so, struct wlr_output_state *state,
	const struct wlr_scene_output_state_options *options)
{
	static scene_build_fn real;
	if (!real)
		real = (scene_build_fn)dlsym(RTLD_NEXT, "wlr_scene_output_build_state");
	full_redraw(so);
	return real ? real(so, state, options) : false;
}

/* ------------------------------------------------------- pool client */

struct pool {
	struct wl_display *remote;
	struct wl_event_queue *queue;
	struct minis_android_buffer_pool_v1 *obj;
};

static void reg_global(void *data, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
	struct pool *p = data;
	(void)ver;
	if (!strcmp(iface, minis_android_buffer_pool_v1_interface.name))
		p->obj = wl_registry_bind(r, name, &minis_android_buffer_pool_v1_interface, 1);
}
static void reg_remove(void *data, struct wl_registry *r, uint32_t name) { (void)data; (void)r; (void)name; }
static const struct wl_registry_listener reg_listener = { reg_global, reg_remove };

static void pool_info(void *d, struct minis_android_buffer_pool_v1 *o, uint32_t w, uint32_t h, uint32_t f)
{
	(void)d; (void)o; (void)w; (void)h; (void)f;
}
static const struct minis_android_buffer_pool_v1_listener pool_listener = { .info = pool_info };

static struct pool *pool_connect(struct wl_display *remote)
{
	struct pool *p = calloc(1, sizeof(*p));
	if (!p)
		return NULL;
	p->remote = remote;
	p->queue = wl_display_create_queue(remote);
	/* our own queue, so wlroots' events are not dispatched from here */
	struct wl_display *wrapped = wl_proxy_create_wrapper(remote);
	wl_proxy_set_queue((struct wl_proxy *)wrapped, p->queue);
	struct wl_registry *reg = wl_display_get_registry(wrapped);
	wl_proxy_wrapper_destroy(wrapped);
	wl_registry_add_listener(reg, &reg_listener, p);
	wl_display_roundtrip_queue(remote, p->queue);
	wl_registry_destroy(reg);
	if (!p->obj) {
		fprintf(stderr, TAG "the host offers no minis_android_buffer_pool_v1\n");
		wl_event_queue_destroy(p->queue);
		free(p);
		return NULL;
	}
	minis_android_buffer_pool_v1_add_listener(p->obj, &pool_listener, p);
	wl_display_roundtrip_queue(remote, p->queue);
	return p;
}

/* ----------------------------------------------------------- buffers */

struct host_buffer {
	struct wlr_buffer base;
	struct minis_android_buffer_v1 *obj;
	struct wlr_dmabuf_attributes attr;
	bool ready, failed;
	char reason[128];
};

static void hb_plane(void *d, struct minis_android_buffer_v1 *o, int32_t fd, uint32_t idx, uint32_t offset,
	uint32_t stride, uint32_t mod_hi, uint32_t mod_lo)
{
	(void)o;
	struct host_buffer *b = d;
	if (idx >= WLR_DMABUF_MAX_PLANES) {
		close(fd);
		return;
	}
	b->attr.fd[idx] = fd;
	b->attr.offset[idx] = offset;
	b->attr.stride[idx] = stride;
	b->attr.modifier = ((uint64_t)mod_hi << 32) | mod_lo;
	if ((int)idx + 1 > b->attr.n_planes)
		b->attr.n_planes = (int)idx + 1;
}
static void hb_ready(void *d, struct minis_android_buffer_v1 *o, uint32_t w, uint32_t h, uint32_t fmt, uint32_t n)
{
	(void)o; (void)n;
	struct host_buffer *b = d;
	b->attr.width = (int32_t)w;
	b->attr.height = (int32_t)h;
	b->attr.format = fmt;
	b->ready = true;
}
static void hb_failed(void *d, struct minis_android_buffer_v1 *o, const char *reason)
{
	(void)o;
	struct host_buffer *b = d;
	snprintf(b->reason, sizeof(b->reason), "%s", reason ? reason : "?");
	b->failed = true;
}
static const struct minis_android_buffer_v1_listener hb_listener = { hb_plane, hb_ready, hb_failed };

static void hb_destroy(struct wlr_buffer *wb)
{
	struct host_buffer *b = wl_container_of(wb, b, base);
	for (int i = 0; i < b->attr.n_planes; i++)
		if (b->attr.fd[i] >= 0)
			close(b->attr.fd[i]);
	if (b->obj)
		minis_android_buffer_v1_destroy(b->obj);
	free(b);
}

static bool hb_get_dmabuf(struct wlr_buffer *wb, struct wlr_dmabuf_attributes *attr)
{
	struct host_buffer *b = wl_container_of(wb, b, base);
	*attr = b->attr;
	return true;
}

static const struct wlr_buffer_impl hb_impl = {
	.destroy = hb_destroy,
	.get_dmabuf = hb_get_dmabuf,
};

/* --------------------------------------------------------- allocator */

struct host_allocator {
	struct wlr_allocator base;
	struct pool *pool;
};

static bool has_modifier(const struct wlr_drm_format *f, uint64_t mod)
{
	for (size_t i = 0; i < f->len; i++)
		if (f->modifiers[i] == mod)
			return true;
	return false;
}

static struct wlr_buffer *ha_create_buffer(struct wlr_allocator *a, int width, int height,
	const struct wlr_drm_format *format)
{
	struct host_allocator *ha = wl_container_of(a, ha, base);
	struct pool *p = ha->pool;
	bool linear = has_modifier(format, DRM_FORMAT_MOD_LINEAR);
	bool qcom = has_modifier(format, fourcc_mod_code(QCOM, 1));
	if (!linear && !qcom && !has_modifier(format, DRM_FORMAT_MOD_INVALID)) {
		fprintf(stderr, TAG "format 0x%08x: no usable modifier (%zu offered)\n", format->format, format->len);
		return NULL;
	}
	struct host_buffer *b = calloc(1, sizeof(*b));
	if (!b)
		return NULL;
	for (int i = 0; i < WLR_DMABUF_MAX_PLANES; i++)
		b->attr.fd[i] = -1;
	uint32_t flags = MINIS_ANDROID_BUFFER_POOL_V1_FLAGS_SCANOUT;
	if (linear && !qcom)
		flags |= MINIS_ANDROID_BUFFER_POOL_V1_FLAGS_LINEAR;
	b->obj = minis_android_buffer_pool_v1_allocate(p->obj, (uint32_t)width, (uint32_t)height, format->format, flags);
	minis_android_buffer_v1_add_listener(b->obj, &hb_listener, b);
	while (!b->ready && !b->failed)
		if (wl_display_roundtrip_queue(p->remote, p->queue) < 0)
			break;
	if (!b->ready || b->attr.n_planes == 0) {
		fprintf(stderr, TAG "host buffer %dx%d 0x%08x failed: %s\n", width, height, format->format,
			b->failed ? b->reason : "connection lost");
		hb_destroy(&b->base);
		return NULL;
	}
	if (!has_modifier(format, b->attr.modifier) && !has_modifier(format, DRM_FORMAT_MOD_INVALID))
		fprintf(stderr, TAG "warning: host returned modifier 0x%llx the renderer did not list\n",
			(unsigned long long)b->attr.modifier);
	wlr_buffer_init(&b->base, &hb_impl, width, height);
	fprintf(stderr, TAG "host buffer %dx%d fourcc 0x%08x modifier 0x%llx stride %u\n", width, height,
		b->attr.format, (unsigned long long)b->attr.modifier, b->attr.stride[0]);
	return &b->base;
}

static void ha_destroy(struct wlr_allocator *a)
{
	struct host_allocator *ha = wl_container_of(a, ha, base);
	if (ha->pool) {
		minis_android_buffer_pool_v1_destroy(ha->pool->obj);
		wl_event_queue_destroy(ha->pool->queue);
		free(ha->pool);
	}
	free(ha);
}

static const struct wlr_allocator_interface ha_impl = {
	.create_buffer = ha_create_buffer,
	.destroy = ha_destroy,
};

struct find_wl {
	struct wlr_backend *wl;
};

static void find_wl_cb(struct wlr_backend *b, void *data)
{
	struct find_wl *f = data;
	if (!f->wl && wlr_backend_is_wl(b))
		f->wl = b;
}

typedef struct wlr_allocator *(*allocator_autocreate_fn)(struct wlr_backend *, struct wlr_renderer *);

struct wlr_allocator *wlr_allocator_autocreate(struct wlr_backend *backend, struct wlr_renderer *renderer)
{
	allocator_autocreate_fn real = (allocator_autocreate_fn)dlsym(RTLD_NEXT, "wlr_allocator_autocreate");
	if (!shim_enabled() || !env_on("MINIS_WLSHIM_POOL", true))
		return real ? real(backend, renderer) : NULL;
	if (!(wlr_renderer_get_texture_formats(renderer, WLR_BUFFER_CAP_DMABUF))) {
		fprintf(stderr, TAG "the renderer cannot use dma-bufs (pixman?); host buffers not used\n");
		return real ? real(backend, renderer) : NULL;
	}
	struct find_wl f = { 0 };
	if (wlr_backend_is_multi(backend))
		wlr_multi_for_each_backend(backend, find_wl_cb, &f);
	else if (wlr_backend_is_wl(backend))
		f.wl = backend;
	if (!f.wl) {
		fprintf(stderr, TAG "no nested wayland backend; host buffers not used\n");
		return real ? real(backend, renderer) : NULL;
	}
	struct pool *p = pool_connect(wlr_wl_backend_get_remote_display(f.wl));
	if (!p)
		return real ? real(backend, renderer) : NULL;
	struct host_allocator *ha = calloc(1, sizeof(*ha));
	if (!ha)
		return real ? real(backend, renderer) : NULL;
	ha->pool = p;
	wlr_allocator_init(&ha->base, &ha_impl, WLR_BUFFER_CAP_DMABUF);
	fprintf(stderr, TAG "allocating output buffers from the Android host (zero copy)\n");
	return &ha->base;
}
