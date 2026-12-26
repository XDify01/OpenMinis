/*
 * Android platform of the OpenMinis host Wayland server.
 *
 * Copy path: frames from wl_shm (or mapped dma-bufs) are copied into the
 * SurfaceView's ANativeWindow with ANativeWindow_lock; Android copies back
 * whatever we do not redraw, so only the damage is copied. The window's
 * buffer size follows the guest's buffer size and SurfaceFlinger scales.
 *
 * Zero-copy path (API 29+): host buffers are AHardwareBuffers. The guest
 * renders into them and we hand them to SurfaceFlinger with
 * ASurfaceTransaction_setBuffer on a child SurfaceControl of the window,
 * with the guest's sync_file as acquire fence. The release fence of the
 * previous buffer comes back in the transaction's completion callback.
 * The SurfaceControl NDK functions are looked up at runtime (minSdk 26).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#define _GNU_SOURCE
#include "platform_android.h"

#include <android/hardware_buffer.h>
#include <android/native_window.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "comp.h"

/* HAL_PIXEL_FORMAT_BGRA_8888: not in the NDK enum, accepted by gralloc */
#define WINDOW_FORMAT_BGRA_8888 5
#define AHB_FORMAT_B8G8R8A8 5

/* ------------------------------------------------- SurfaceControl via dlsym */

typedef struct ASurfaceControl ASurfaceControl;
typedef struct ASurfaceTransaction ASurfaceTransaction;
typedef struct ASurfaceTransactionStats ASurfaceTransactionStats;
typedef void (*OnComplete)(void *ctx, ASurfaceTransactionStats *stats);
typedef struct {
	int32_t left, top, right, bottom;
} SCRect;

static struct {
	bool ok;
	ASurfaceControl *(*createFromWindow)(ANativeWindow *parent, const char *name);
	void (*release)(ASurfaceControl *sc);
	ASurfaceTransaction *(*txCreate)(void);
	void (*txDelete)(ASurfaceTransaction *t);
	void (*txApply)(ASurfaceTransaction *t);
	void (*txSetOnComplete)(ASurfaceTransaction *t, void *ctx, OnComplete cb);
	void (*txSetBuffer)(ASurfaceTransaction *t, ASurfaceControl *sc, AHardwareBuffer *b, int fence);
	void (*txSetVisibility)(ASurfaceTransaction *t, ASurfaceControl *sc, int8_t vis);
	void (*txSetZOrder)(ASurfaceTransaction *t, ASurfaceControl *sc, int32_t z);
	void (*txSetGeometry)(ASurfaceTransaction *t, ASurfaceControl *sc, const SCRect *src, const SCRect *dst, int32_t transform);
	void (*txSetBufferTransparency)(ASurfaceTransaction *t, ASurfaceControl *sc, int8_t transparency);
	int (*statsGetPreviousReleaseFenceFd)(ASurfaceTransactionStats *s, ASurfaceControl *sc);
	void (*statsGetSurfaceControls)(ASurfaceTransactionStats *s, ASurfaceControl ***out, size_t *count);
	void (*statsReleaseSurfaceControls)(ASurfaceControl **scs);
	void (*txSetFrameRate)(ASurfaceTransaction *t, ASurfaceControl *sc, float rate, int8_t compat);
} sc_api;

static void load_sc_api(void)
{
	static bool tried;
	if (tried)
		return;
	tried = true;
	void *h = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
	if (!h)
		return;
#define SYM(field, name) sc_api.field = dlsym(h, name)
	SYM(createFromWindow, "ASurfaceControl_createFromWindow");
	SYM(release, "ASurfaceControl_release");
	SYM(txCreate, "ASurfaceTransaction_create");
	SYM(txDelete, "ASurfaceTransaction_delete");
	SYM(txApply, "ASurfaceTransaction_apply");
	SYM(txSetOnComplete, "ASurfaceTransaction_setOnComplete");
	SYM(txSetBuffer, "ASurfaceTransaction_setBuffer");
	SYM(txSetVisibility, "ASurfaceTransaction_setVisibility");
	SYM(txSetZOrder, "ASurfaceTransaction_setZOrder");
	SYM(txSetGeometry, "ASurfaceTransaction_setGeometry");
	SYM(txSetBufferTransparency, "ASurfaceTransaction_setBufferTransparency");
	SYM(statsGetPreviousReleaseFenceFd, "ASurfaceTransactionStats_getPreviousReleaseFenceFd");
	SYM(txSetFrameRate, "ASurfaceTransaction_setFrameRate");
	SYM(statsGetSurfaceControls, "ASurfaceTransactionStats_getASurfaceControls");
	SYM(statsReleaseSurfaceControls, "ASurfaceTransactionStats_releaseASurfaceControls");
#undef SYM
	sc_api.ok = sc_api.createFromWindow && sc_api.release && sc_api.txCreate && sc_api.txDelete &&
		sc_api.txApply && sc_api.txSetOnComplete && sc_api.txSetBuffer && sc_api.txSetVisibility &&
		sc_api.txSetGeometry && sc_api.statsGetPreviousReleaseFenceFd && sc_api.statsGetSurfaceControls &&
		sc_api.statsReleaseSurfaceControls;
	wlh_log(WLH_INFO, "SurfaceControl NDK API %s", sc_api.ok ? "available" : "not available (API < 29)");
}

bool wlh_android_has_surface_control(void)
{
	load_sc_api();
	return sc_api.ok;
}

/* ---------------------------------------------------------------- slots */

struct complete_ctx {
	struct wlh_android *a;
	int slot;
	void *prev_cookie; /* buffer replaced by this transaction */
};

/* Runs on a binder thread. The SurfaceControl pointers come from the stats
 * themselves: ours may already have been released when the window went. */
static void on_complete(void *vctx, ASurfaceTransactionStats *stats)
{
	struct complete_ctx *ctx = vctx;
	if (ctx->prev_cookie) {
		int fence = -1;
		ASurfaceControl **scs = NULL;
		size_t n = 0;
		sc_api.statsGetSurfaceControls(stats, &scs, &n);
		if (scs && n > 0)
			fence = sc_api.statsGetPreviousReleaseFenceFd(stats, scs[0]);
		if (scs)
			sc_api.statsReleaseSurfaceControls(scs);
		struct wlh_cmd *c = wlh_cmd_new(WLH_CMD_BUFFER_RELEASED);
		if (c) {
			c->ptr = ctx->prev_cookie;
			c->i[0] = fence;
			wlh_comp_post(ctx->a->comp, c);
		} else if (fence >= 0) {
			close(fence);
		}
	}
	free(ctx);
}

static void slot_drop_sc(struct wlh_android *a, int i)
{
	struct wlh_android_slot *s = &a->slots[i];
	if (!s->sc)
		return;
	if (s->cookie) {
		/* the layer goes away with the window: give the buffer back */
		struct wlh_cmd *c = wlh_cmd_new(WLH_CMD_BUFFER_RELEASED);
		if (c) {
			c->ptr = s->cookie;
			c->i[0] = -1;
			wlh_comp_post(a->comp, c);
		}
		s->cookie = NULL;
	}
	sc_api.release(s->sc);
	s->sc = NULL;
	s->sc_visible = false;
}

void wlh_android_set_window(struct wlh_android *a, int i, ANativeWindow *win, int32_t w, int32_t h)
{
	struct wlh_android_slot *s = &a->slots[i];
	if (s->window != win) {
		slot_drop_sc(a, i);
		if (s->window)
			ANativeWindow_release(s->window);
		s->window = win; /* takes the caller's reference */
		s->buf_w = s->buf_h = 0;
		s->buf_fmt = 0;
	} else if (win) {
		ANativeWindow_release(win); /* same window: drop the extra reference */
	}
	s->win_w = w;
	s->win_h = h;
}

/* ------------------------------------------------------------ copy path */

static int window_format_for(struct wlh_android *a, uint32_t drm, bool *swizzle)
{
	*swizzle = false;
	switch (drm) {
	case WLH_DRM_XBGR8888:
		return WINDOW_FORMAT_RGBX_8888;
	case WLH_DRM_ABGR8888:
		return WINDOW_FORMAT_RGBA_8888;
	default: /* XRGB / ARGB: memory order B G R A */
		if (a->cpu_swizzle) {
			*swizzle = true;
			return drm == WLH_DRM_XRGB8888 ? WINDOW_FORMAT_RGBX_8888 : WINDOW_FORMAT_RGBA_8888;
		}
		return WINDOW_FORMAT_BGRA_8888;
	}
}

static void copy_rows(uint8_t *dst, int32_t dst_stride_bytes, const uint8_t *src, int32_t src_stride,
	int32_t x, int32_t y, int32_t w, int32_t h, bool swizzle)
{
	for (int32_t row = y; row < y + h; row++) {
		const uint8_t *sp = src + (size_t)row * (size_t)src_stride + (size_t)x * 4;
		uint8_t *dp = dst + (size_t)row * (size_t)dst_stride_bytes + (size_t)x * 4;
		if (!swizzle) {
			memcpy(dp, sp, (size_t)w * 4);
			continue;
		}
		const uint32_t *s32 = (const uint32_t *)sp;
		uint32_t *d32 = (uint32_t *)dp;
		for (int32_t i = 0; i < w; i++) {
			uint32_t v = s32[i];
			d32[i] = (v & 0xff00ff00u) | ((v & 0xffu) << 16) | ((v >> 16) & 0xffu);
		}
	}
}

static bool ap_present_copy(void *p, int i, const void *pixels, int32_t w, int32_t h, int32_t stride,
	uint32_t drm, const struct wlh_rect *damage, int n_damage)
{
	struct wlh_android *a = p;
	struct wlh_android_slot *s = &a->slots[i];
	if (!s->window)
		return false;
	bool swizzle;
	int fmt = window_format_for(a, drm, &swizzle);
	if (s->buf_w != w || s->buf_h != h || s->buf_fmt != fmt) {
		int r = ANativeWindow_setBuffersGeometry(s->window, w, h, fmt);
		if (r != 0 && fmt == WINDOW_FORMAT_BGRA_8888) {
			wlh_log(WLH_WARN, "window refuses BGRA_8888 (%d), copying with an R/B swap", r);
			a->cpu_swizzle = true;
			fmt = window_format_for(a, drm, &swizzle);
			r = ANativeWindow_setBuffersGeometry(s->window, w, h, fmt);
		}
		if (r != 0) {
			wlh_log(WLH_ERROR, "ANativeWindow_setBuffersGeometry %dx%d fmt %d: %d", w, h, fmt, r);
			return false;
		}
		s->buf_w = w;
		s->buf_h = h;
		s->buf_fmt = fmt;
	}
	ARect dirty = { 0, 0, w, h };
	if (n_damage > 0) {
		dirty.left = damage[0].x;
		dirty.top = damage[0].y;
		dirty.right = damage[0].x + damage[0].w;
		dirty.bottom = damage[0].y + damage[0].h;
	}
	ANativeWindow_Buffer buf;
	if (ANativeWindow_lock(s->window, &buf, &dirty) != 0) {
		wlh_log(WLH_WARN, "ANativeWindow_lock failed");
		return false;
	}
	/* Android widens dirty when the buffer has no copy-back source */
	int32_t x = dirty.left < 0 ? 0 : dirty.left;
	int32_t y = dirty.top < 0 ? 0 : dirty.top;
	int32_t x2 = dirty.right > w ? w : dirty.right;
	int32_t y2 = dirty.bottom > h ? h : dirty.bottom;
	if (x2 > buf.width)
		x2 = buf.width;
	if (y2 > buf.height)
		y2 = buf.height;
	if (x2 > x && y2 > y)
		copy_rows(buf.bits, buf.stride * 4, pixels, stride, x, y, x2 - x, y2 - y, swizzle);
	ANativeWindow_unlockAndPost(s->window);
	return true;
}

/* ------------------------------------------------------- zero-copy path */

static bool ap_present_host(void *p, int i, void *handle, int32_t w, int32_t h, int fence, void *cookie)
{
	struct wlh_android *a = p;
	struct wlh_android_slot *s = &a->slots[i];
	if (!sc_api.ok || !s->window) {
		if (fence >= 0)
			close(fence);
		return false;
	}
	if (!s->sc) {
		s->sc = sc_api.createFromWindow(s->window, "minis-wayland");
		if (!s->sc) {
			if (fence >= 0)
				close(fence);
			return false;
		}
		s->sc_visible = false;
	}
	ASurfaceTransaction *t = sc_api.txCreate();
	SCRect src = { 0, 0, w, h };
	SCRect dst = { 0, 0, s->win_w > 0 ? s->win_w : w, s->win_h > 0 ? s->win_h : h };
	sc_api.txSetBuffer(t, s->sc, (AHardwareBuffer *)handle, fence);
	sc_api.txSetGeometry(t, s->sc, &src, &dst, 0);
	if (sc_api.txSetBufferTransparency)
		sc_api.txSetBufferTransparency(t, s->sc, 2 /* OPAQUE */);
	if (!s->sc_visible) {
		sc_api.txSetVisibility(t, s->sc, 1);
		if (sc_api.txSetZOrder)
			sc_api.txSetZOrder(t, s->sc, 1);
		s->sc_visible = true;
	}
	struct complete_ctx *ctx = calloc(1, sizeof(*ctx));
	if (ctx) {
		ctx->a = a;
		ctx->slot = i;
		ctx->prev_cookie = s->cookie;
		sc_api.txSetOnComplete(t, ctx, on_complete);
	}
	s->cookie = cookie;
	sc_api.txApply(t);
	sc_api.txDelete(t);
	return true;
}

static void ap_hide_host(void *p, int i)
{
	struct wlh_android *a = p;
	struct wlh_android_slot *s = &a->slots[i];
	if (!sc_api.ok || !s->sc || !s->sc_visible)
		return;
	ASurfaceTransaction *t = sc_api.txCreate();
	sc_api.txSetVisibility(t, s->sc, 0);
	sc_api.txSetBuffer(t, s->sc, NULL, -1);
	struct complete_ctx *ctx = calloc(1, sizeof(*ctx));
	if (ctx) {
		ctx->a = a;
		ctx->slot = i;
		ctx->prev_cookie = s->cookie;
		sc_api.txSetOnComplete(t, ctx, on_complete);
	}
	s->cookie = NULL;
	s->sc_visible = false;
	sc_api.txApply(t);
	sc_api.txDelete(t);
}

/* -------------------------------------------------------- host buffers */

static uint32_t ahb_format_for(uint32_t drm, uint32_t *actual)
{
	switch (drm) {
	case WLH_DRM_ABGR8888:
		*actual = drm;
		return AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
	case WLH_DRM_XBGR8888:
		*actual = drm;
		return AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM;
	case WLH_DRM_ARGB8888:
	case WLH_DRM_XRGB8888:
		*actual = drm;
		return AHB_FORMAT_B8G8R8A8;
	default:
		*actual = 0;
		return 0;
	}
}

/* Read the native handle of an AHardwareBuffer: dma-buf fd(s) and the
 * GraphicBuffer flattening header ('GB01', width, height, stride, ...). */
int wlh_android_describe_ahb(AHardwareBuffer *b, struct wlh_ahb_layout *out)
{
	memset(out, 0, sizeof(*out));
	for (int i = 0; i < 4; i++)
		out->fds[i] = -1;
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) < 0)
		return -errno;
	int r = AHardwareBuffer_sendHandleToUnixSocket(b, sv[0]);
	if (r != 0) {
		close(sv[0]);
		close(sv[1]);
		return r < 0 ? r : -EIO;
	}
	int32_t data[256];
	char cbuf[CMSG_SPACE(sizeof(int) * 8)];
	struct iovec iov = { data, sizeof(data) };
	struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf) };
	ssize_t n = recvmsg(sv[1], &msg, MSG_CMSG_CLOEXEC);
	close(sv[0]);
	close(sv[1]);
	if (n < 13 * 4)
		return -EPROTO;
	for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
		if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS)
			continue;
		int cnt = (int)((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int));
		int *fds = (int *)CMSG_DATA(cm);
		for (int i = 0; i < cnt; i++) {
			if (out->n_fds < 4)
				out->fds[out->n_fds++] = fds[i];
			else
				close(fds[i]);
		}
	}
	out->magic = (uint32_t)data[0];
	out->width = data[1];
	out->height = data[2];
	out->stride_px = data[3];
	out->format = data[4];
	out->num_fds = data[10];
	out->num_ints = data[11];
	int ints = out->num_ints;
	if (ints > (int)(n / 4) - 13)
		ints = (int)(n / 4) - 13;
	if (ints > 64)
		ints = 64;
	for (int i = 0; i < ints; i++)
		out->ints[i] = data[13 + i];
	out->n_ints_copied = ints;
	/* Qualcomm gralloc private_handle_t: ints start with magic 'gmsm'
	 * then flags; PRIV_FLAGS_UBWC_ALIGNED = 0x08000000 */
	if (ints >= 2 && (uint32_t)out->ints[0] == 0x676d736du && (out->ints[1] & 0x08000000))
		out->ubwc = true;
	return out->n_fds > 0 ? 0 : -EPROTO;
}

static int ap_alloc_host(void *p, int32_t w, int32_t h, uint32_t drm, uint32_t flags,
	struct wlh_host_buffer_desc *d, char *err, int err_len)
{
	struct wlh_android *a = p;
	uint32_t actual;
	uint32_t ahb_fmt = ahb_format_for(drm, &actual);
	if (!ahb_fmt) {
		snprintf(err, (size_t)err_len, "format 0x%08x not supported", drm);
		return -EINVAL;
	}
	AHardwareBuffer_Desc desc = {
		.width = (uint32_t)w,
		.height = (uint32_t)h,
		.layers = 1,
		.format = ahb_fmt,
		.usage = AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
			AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY,
	};
	/* any CPU usage makes Qualcomm gralloc pick a linear layout */
	if ((flags & MINIS_ANDROID_BUFFER_POOL_V1_FLAGS_LINEAR) || a->linear_only)
		desc.usage |= AHARDWAREBUFFER_USAGE_CPU_READ_RARELY;
	AHardwareBuffer *b = NULL;
	int r = AHardwareBuffer_allocate(&desc, &b);
	if (r != 0 || !b) {
		snprintf(err, (size_t)err_len, "AHardwareBuffer_allocate %dx%d format %u usage 0x%llx: %d", w, h, ahb_fmt,
			(unsigned long long)desc.usage, r);
		return r < 0 ? r : -ENOMEM;
	}
	struct wlh_ahb_layout lay;
	r = wlh_android_describe_ahb(b, &lay);
	if (r < 0) {
		AHardwareBuffer_release(b);
		snprintf(err, (size_t)err_len, "reading the buffer handle failed: %d", r);
		return r;
	}
	AHardwareBuffer_Desc got;
	AHardwareBuffer_describe(b, &got);
	memset(d, 0, sizeof(*d));
	d->width = w;
	d->height = h;
	d->drm_format = actual;
	d->n_planes = 1;
	d->fds[0] = lay.fds[0];
	for (int i = 1; i < lay.n_fds; i++)
		close(lay.fds[i]); /* metadata fd etc: not needed */
	d->offsets[0] = 0;
	d->strides[0] = got.stride * 4;
	d->modifier = lay.ubwc ? WLH_MOD_QCOM_COMPRESSED : WLH_MOD_LINEAR;
	d->handle = b;
	struct stat st;
	if (fstat(d->fds[0], &st) == 0)
		d->dev_ino[0] = ((uint64_t)st.st_dev << 32) ^ (uint64_t)st.st_ino;
	return 0;
}

static void ap_free_host(void *p, struct wlh_host_buffer_desc *d)
{
	(void)p;
	if (d->handle)
		AHardwareBuffer_release((AHardwareBuffer *)d->handle);
	for (int i = 0; i < d->n_planes; i++)
		if (d->fds[i] >= 0)
			close(d->fds[i]);
	d->handle = NULL;
}

/* -------------------------------------------------------- notifications */

static void ap_toplevel(void *p, int slot, const char *title, const char *app_id, bool mapped)
{
	struct wlh_android *a = p;
	if (a->cb.toplevel)
		a->cb.toplevel(a->cb.user, slot, title, app_id, mapped);
}

static void ap_text_input(void *p, bool en, uint32_t purpose, uint32_t hint)
{
	struct wlh_android *a = p;
	if (a->cb.text_input)
		a->cb.text_input(a->cb.user, en, purpose, hint);
}

static void ap_clipboard(void *p, const char *mime, const char *data, size_t len)
{
	struct wlh_android *a = p;
	if (a->cb.clipboard)
		a->cb.clipboard(a->cb.user, mime, data, len);
}

static void ap_pointer_lock(void *p, bool locked)
{
	struct wlh_android *a = p;
	if (a->cb.pointer_lock)
		a->cb.pointer_lock(a->cb.user, locked);
}

static void ap_clients(void *p, int n)
{
	struct wlh_android *a = p;
	if (a->cb.clients)
		a->cb.clients(a->cb.user, n);
}

static void ap_first_frame(void *p, int slot)
{
	struct wlh_android *a = p;
	if (a->cb.first_frame)
		a->cb.first_frame(a->cb.user, slot);
}

static void ap_set_window(void *p, int slot, void *window, int32_t w, int32_t h)
{
	wlh_android_set_window(p, slot, window, w, h);
}

static const struct wlh_platform_ops android_ops = {
	.set_window = ap_set_window,
	.present_copy = ap_present_copy,
	.present_host = ap_present_host,
	.hide_host = ap_hide_host,
	.alloc_host = ap_alloc_host,
	.free_host = ap_free_host,
	.toplevel_changed = ap_toplevel,
	.text_input = ap_text_input,
	.guest_clipboard = ap_clipboard,
	.pointer_lock = ap_pointer_lock,
	.clients_changed = ap_clients,
	.first_frame = ap_first_frame,
};

void wlh_android_init(struct wlh_android *a, struct wlh_comp *comp)
{
	memset(a, 0, sizeof(*a));
	a->comp = comp;
	a->platform.ops = &android_ops;
	a->platform.data = a;
	load_sc_api();
}

void wlh_android_finish(struct wlh_android *a)
{
	for (int i = 0; i < WLH_ANDROID_SLOTS; i++) {
		struct wlh_android_slot *s = &a->slots[i];
		if (s->sc) {
			sc_api.release(s->sc);
			s->sc = NULL;
		}
		if (s->window) {
			ANativeWindow_release(s->window);
			s->window = NULL;
		}
	}
}
