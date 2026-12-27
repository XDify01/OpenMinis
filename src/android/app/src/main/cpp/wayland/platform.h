/*
 * What the compositor core needs from the platform: put pixels on a screen,
 * allocate host buffers, and tell the UI about guest state. Implemented by
 * platform_android.c (ANativeWindow, AHardwareBuffer, ASurfaceControl) and
 * platform_headless.c (Linux tests: frames go to memory / PPM files).
 *
 * All functions are called on the server thread.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct wlh_comp;
struct wlh_rect;
struct wlh_buffer;

/* A host-allocated buffer as the platform describes it. */
struct wlh_host_buffer_desc {
	int32_t width, height;
	uint32_t drm_format;
	int n_planes;
	int fds[4]; /* owned by the platform; the core dups to send */
	uint32_t offsets[4];
	uint32_t strides[4];
	uint64_t modifier;
	uint64_t dev_ino[4]; /* (st_dev << 32) ^ st_ino of each fd, to recognise it later */
	void *handle; /* platform object (AHardwareBuffer*) */
};

struct wlh_platform_ops {
	/* Copy path. Show the buffer contents in a slot. damage is in buffer
	 * coordinates; n_damage == 0 means everything. Returns false if the
	 * slot has no window (nothing shown). */
	bool (*present_copy)(void *p, int slot, const void *pixels, int32_t width, int32_t height,
		int32_t stride, uint32_t drm_format, const struct wlh_rect *damage, int n_damage);

	/* Zero-copy path: show a host buffer. acquire_fence is consumed (-1 for
	 * none). When the platform no longer reads the buffer it must post a
	 * WLH_CMD_BUFFER_RELEASED with ptr = cookie and i[0] = release fence fd
	 * (or -1). Returns false if not shown (the cookie is then not used). */
	bool (*present_host)(void *p, int slot, void *handle, int32_t width, int32_t height,
		int acquire_fence, void *cookie);

	/* Hide the zero-copy layer of a slot (the copy path took over). */
	void (*hide_host)(void *p, int slot);

	/* Allocate a host buffer. flags: MINIS_ANDROID_BUFFER_POOL_V1_FLAGS_*.
	 * Returns 0 or -errno and fills desc. */
	int (*alloc_host)(void *p, int32_t width, int32_t height, uint32_t drm_format,
		uint32_t flags, struct wlh_host_buffer_desc *desc, char *err, int err_len);
	void (*free_host)(void *p, struct wlh_host_buffer_desc *desc);

	/* The UI attached, resized or detached (window == NULL) a slot's window.
	 * Ownership of the window reference passes to the platform. */
	void (*set_window)(void *p, int slot, void *window, int32_t width, int32_t height);

	/* UI notifications (optional) */
	void (*toplevel_changed)(void *p, int slot, const char *title, const char *app_id, bool mapped);
	void (*text_input)(void *p, bool enabled, uint32_t purpose, uint32_t hint);
	void (*guest_clipboard)(void *p, const char *mime, const char *data, size_t len);
	void (*pointer_lock)(void *p, bool locked);
	void (*clients_changed)(void *p, int count);
	void (*first_frame)(void *p, int slot);

	/* Optional: write a small picture (PNG, every step-th pixel) of a host
	 * buffer's current contents. Returns 0 or -errno; err says why not. */
	int (*dump_host)(void *p, const struct wlh_host_buffer_desc *desc, const char *path, int step,
		char *err, int err_len);

	/* Optional: a line about the slot's layers for minis-display-ctl stats. */
	size_t (*stats_text)(void *p, int slot, char *buf, size_t size);
};

struct wlh_platform {
	const struct wlh_platform_ops *ops;
	void *data;
};
