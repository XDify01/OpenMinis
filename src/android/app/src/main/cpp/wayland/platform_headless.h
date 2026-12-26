/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include <stdint.h>
#include "platform.h"

struct wlh_comp;

struct wlh_headless_frame {
	int32_t w, h;
	uint8_t *rgba;
	uint64_t count, zero_copy, copied_pixels;
};

struct wlh_headless {
	struct wlh_platform platform;
	struct wlh_comp *comp;
	struct wlh_headless_frame frames[2];
	bool text_input;
	char *clipboard;
};

void wlh_headless_init(struct wlh_headless *hl, struct wlh_comp *comp);
int wlh_headless_write_ppm(struct wlh_headless *hl, int slot, const char *path);
