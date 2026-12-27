/*
 * Headless platform for Linux tests: frames are copied into memory and can
 * be written as PPM files; host buffers are memfds posing as dma-bufs.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#define _GNU_SOURCE
#include "platform_headless.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "comp.h"

static bool hl_present_copy(void *p, int slot, const void *pixels, int32_t w, int32_t h, int32_t stride,
	uint32_t fmt, const struct wlh_rect *damage, int n_damage)
{
	struct wlh_headless *hl = p;
	if (slot < 0 || slot >= WLH_MAX_SLOTS)
		return false;
	struct wlh_headless_frame *f = &hl->frames[slot];
	if (f->w != w || f->h != h) {
		free(f->rgba);
		f->rgba = calloc((size_t)w * (size_t)h, 4);
		f->w = w;
		f->h = h;
	}
	struct wlh_rect all = { 0, 0, w, h };
	const struct wlh_rect *r = n_damage ? damage : &all;
	for (int y = r->y; y < r->y + r->h; y++) {
		const uint8_t *src = (const uint8_t *)pixels + (size_t)y * (size_t)stride + (size_t)r->x * 4;
		uint8_t *dst = f->rgba + ((size_t)y * (size_t)w + (size_t)r->x) * 4;
		for (int x = 0; x < r->w; x++, src += 4, dst += 4) {
			if (fmt == WLH_DRM_XRGB8888 || fmt == WLH_DRM_ARGB8888) {
				dst[0] = src[2];
				dst[1] = src[1];
				dst[2] = src[0];
			} else {
				dst[0] = src[0];
				dst[1] = src[1];
				dst[2] = src[2];
			}
			dst[3] = 255;
		}
	}
	f->count++;
	f->copied_pixels += (uint64_t)r->w * (uint64_t)r->h;
	return true;
}

static bool hl_present_host(void *p, int slot, void *handle, int32_t w, int32_t h, int fence, void *cookie)
{
	struct wlh_headless *hl = p;
	struct wlh_host_buffer_desc *d = handle;
	if (fence >= 0)
		close(fence);
	void *map = mmap(NULL, (size_t)d->strides[0] * (size_t)h, PROT_READ, MAP_SHARED, d->fds[0], 0);
	if (map != MAP_FAILED) {
		hl_present_copy(p, slot, map, w, h, (int32_t)d->strides[0], d->drm_format, NULL, 0);
		munmap(map, (size_t)d->strides[0] * (size_t)h);
	}
	hl->frames[slot].zero_copy++;
	/* release right away, like a display that latched the buffer */
	struct wlh_cmd *c = wlh_cmd_new(WLH_CMD_BUFFER_RELEASED);
	c->ptr = cookie;
	c->i[0] = -1;
	wlh_comp_post(hl->comp, c);
	return true;
}

static int hl_alloc_host(void *p, int32_t w, int32_t h, uint32_t fmt, uint32_t flags,
	struct wlh_host_buffer_desc *d, char *err, int err_len)
{
	(void)p;
	(void)flags;
	(void)err;
	(void)err_len;
	int fd = (int)syscall(SYS_memfd_create, "hostbuf", 1u);
	if (fd < 0)
		return -errno;
	size_t stride = (size_t)w * 4;
	if (ftruncate(fd, (off_t)(stride * (size_t)h)) < 0) {
		close(fd);
		return -errno;
	}
	memset(d, 0, sizeof(*d));
	d->width = w;
	d->height = h;
	d->drm_format = fmt;
	d->n_planes = 1;
	d->fds[0] = fd;
	d->strides[0] = (uint32_t)stride;
	d->modifier = WLH_MOD_LINEAR;
	d->handle = d; /* headless: the handle is the description itself */
	return 0;
}

static void hl_free_host(void *p, struct wlh_host_buffer_desc *d)
{
	(void)p;
	if (d->fds[0] >= 0)
		close(d->fds[0]);
}

static void hl_toplevel(void *p, int slot, const char *title, const char *app_id, bool mapped)
{
	(void)p;
	fprintf(stderr, "[headless] slot %d toplevel %s title='%s' app_id='%s'\n", slot, mapped ? "mapped" : "unmapped",
		title, app_id);
}

static int hl_dump_host(void *p, const struct wlh_host_buffer_desc *d, const char *path, int step, char *err,
	int err_len)
{
	(void)p;
	size_t size = (size_t)d->strides[0] * (size_t)d->height;
	void *m = mmap(NULL, size, PROT_READ, MAP_SHARED, d->fds[0], 0);
	if (m == MAP_FAILED) {
		snprintf(err, (size_t)err_len, "mmap: %s", strerror(errno));
		return -errno;
	}
	int r = wlh_write_png_scaled(path, m, d->width, d->height, (int32_t)d->strides[0], d->drm_format, step);
	munmap(m, size);
	return r;
}

static void hl_first_frame(void *p, int slot)
{
	(void)p;
	fprintf(stderr, "[headless] slot %d first frame shown\n", slot);
}

static void hl_text_input(void *p, bool en, uint32_t purpose, uint32_t hint)
{
	struct wlh_headless *hl = p;
	hl->text_input = en;
	fprintf(stderr, "[headless] text input %s (purpose %u hint %u)\n", en ? "on" : "off", purpose, hint);
}

static void hl_clipboard(void *p, const char *mime, const char *data, size_t len)
{
	struct wlh_headless *hl = p;
	free(hl->clipboard);
	hl->clipboard = strndup(data, len);
	fprintf(stderr, "[headless] guest clipboard (%s): %.*s\n", mime, (int)(len > 80 ? 80 : len), data);
}

static void hl_pointer_lock(void *p, bool locked)
{
	struct wlh_headless *hl = p;
	fprintf(stderr, "[headless] pointer lock %s\n", locked ? "requested" : "released");
	if (locked)
		wlh_seat_set_lock_active(hl->comp, true);
}

static void hl_clients(void *p, int n)
{
	(void)p;
	fprintf(stderr, "[headless] clients: %d\n", n);
}

static const struct wlh_platform_ops headless_ops = {
	.present_copy = hl_present_copy,
	.present_host = hl_present_host,
	.alloc_host = hl_alloc_host,
	.free_host = hl_free_host,
	.toplevel_changed = hl_toplevel,
	.first_frame = hl_first_frame,
	.dump_host = hl_dump_host,
	.text_input = hl_text_input,
	.guest_clipboard = hl_clipboard,
	.pointer_lock = hl_pointer_lock,
	.clients_changed = hl_clients,
};

void wlh_headless_init(struct wlh_headless *hl, struct wlh_comp *comp)
{
	memset(hl, 0, sizeof(*hl));
	hl->comp = comp;
	hl->platform.ops = &headless_ops;
	hl->platform.data = hl;
}

int wlh_headless_write_ppm(struct wlh_headless *hl, int slot, const char *path)
{
	struct wlh_headless_frame *f = &hl->frames[slot];
	if (!f->rgba)
		return -1;
	FILE *fp = fopen(path, "wb");
	if (!fp)
		return -1;
	fprintf(fp, "P6\n%d %d\n255\n", f->w, f->h);
	for (size_t i = 0; i < (size_t)f->w * (size_t)f->h; i++)
		fwrite(f->rgba + i * 4, 1, 3, fp);
	fclose(fp);
	return 0;
}
