/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <android/hardware_buffer.h>
#include <android/native_window.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "platform.h"

#define WLH_ANDROID_SLOTS 2

struct wlh_comp;
struct ASurfaceControl;

struct wlh_android_slot {
	ANativeWindow *window;
	int32_t win_w, win_h;
	int32_t buf_w, buf_h, buf_fmt;
	struct ASurfaceControl *sc;
	bool sc_visible;
	void *cookie; /* wlh_buffer shown on sc */
	/* the layer before the last window change, taken off screen with the
	 * first frame on the new one */
	struct ASurfaceControl *old_sc;
	void *old_cookie;
	/* for minis-display-ctl stats */
	int32_t shown_w, shown_h;
	uint64_t layers, windows;
	uint64_t applied, completed; /* transactions; completed on a binder thread */
};

/* Callbacks into the UI (JNI), any thread. */
struct wlh_android_callbacks {
	void *user;
	void (*toplevel)(void *user, int slot, const char *title, const char *app_id, bool mapped);
	void (*text_input)(void *user, bool enabled, uint32_t purpose, uint32_t hint);
	void (*clipboard)(void *user, const char *mime, const char *data, size_t len);
	void (*pointer_lock)(void *user, bool locked);
	void (*clients)(void *user, int count);
	void (*first_frame)(void *user, int slot);
};

struct wlh_android {
	struct wlh_platform platform;
	struct wlh_comp *comp;
	struct wlh_android_slot slots[WLH_ANDROID_SLOTS];
	struct wlh_android_callbacks cb;
	bool cpu_swizzle;
	bool linear_only;
};

struct wlh_ahb_layout {
	uint32_t magic; /* 'GB01' */
	int32_t width, height, stride_px, format;
	int32_t num_fds, num_ints;
	int fds[4];
	int n_fds;
	int32_t ints[64];
	int n_ints_copied;
	bool ubwc;
};

void wlh_android_init(struct wlh_android *a, struct wlh_comp *comp);
void wlh_android_finish(struct wlh_android *a);
/* server thread only; takes ownership of the window reference */
void wlh_android_set_window(struct wlh_android *a, int slot, ANativeWindow *win, int32_t w, int32_t h);
bool wlh_android_has_surface_control(void);
int wlh_android_describe_ahb(AHardwareBuffer *b, struct wlh_ahb_layout *out);
