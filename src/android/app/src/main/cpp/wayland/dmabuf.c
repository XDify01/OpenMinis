/*
 * OpenMinis host Wayland server: zwp_linux_dmabuf_v1 (version 3).
 *
 * Version 3 on purpose: it lists formats and modifiers without a feedback
 * "main device". The guest has no DRM render node (Turnip talks to KGSL
 * directly), and a main device would make wlroots try to open one.
 *
 * A dma-buf that is one of our host buffers (see pool.c) is presented
 * without a copy. Any other dma-buf goes through the CPU copy fallback,
 * when that is switched on.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#define _GNU_SOURCE
#include "comp.h"

#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct wl_object *wlh_buffer_create_object(struct wl_client *c, uint32_t id, struct wlh_buffer *b);

struct params {
	int fds[WLH_MAX_PLANES];
	uint32_t offsets[WLH_MAX_PLANES], strides[WLH_MAX_PLANES];
	uint64_t modifier;
	int n;
	bool used;
};

static const uint32_t formats[] = { WLH_DRM_XRGB8888, WLH_DRM_ARGB8888, WLH_DRM_XBGR8888, WLH_DRM_ABGR8888 };

static void params_free(struct wl_object *o)
{
	struct params *p = o->data;
	for (int i = 0; i < WLH_MAX_PLANES; i++)
		if (p->fds[i] >= 0)
			close(p->fds[i]);
	free(p);
}

static void params_destroy_req(struct wl_object *o, union wl_arg *a)
{
	(void)a;
	wl_object_destroy(o);
}

static void params_add(struct wl_object *o, union wl_arg *a)
{
	struct params *p = o->data;
	int fd = a[0].h;
	uint32_t idx = a[1].u;
	if (p->used) {
		close(fd);
		wl_post_error(o, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED, "params already used");
		return;
	}
	if (idx >= WLH_MAX_PLANES) {
		close(fd);
		wl_post_error(o, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX, "plane %u", idx);
		return;
	}
	if (p->fds[idx] >= 0) {
		close(fd);
		wl_post_error(o, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET, "plane %u set twice", idx);
		return;
	}
	p->fds[idx] = fd;
	p->offsets[idx] = a[2].u;
	p->strides[idx] = a[3].u;
	p->modifier = ((uint64_t)a[4].u << 32) | a[5].u;
	if ((int)idx + 1 > p->n)
		p->n = (int)idx + 1;
}

static bool format_ok(uint32_t f)
{
	for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); i++)
		if (formats[i] == f)
			return true;
	return false;
}

static void create_common(struct wl_object *o, uint32_t new_id, int32_t w, int32_t h, uint32_t fmt, uint32_t flags)
{
	struct params *p = o->data;
	struct wlh_comp *comp = o->client->srv->comp;
	if (p->used) {
		wl_post_error(o, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED, "params already used");
		return;
	}
	p->used = true;
	bool ok = true;
	if (p->n == 0) {
		wl_post_error(o, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE, "no planes");
		return;
	}
	for (int i = 0; i < p->n; i++)
		if (p->fds[i] < 0) {
			wl_post_error(o, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE, "missing plane %d", i);
			return;
		}
	if (w <= 0 || h <= 0) {
		wl_post_error(o, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DIMENSIONS, "%dx%d", w, h);
		return;
	}
	if (!format_ok(fmt) || flags != 0)
		ok = false;
	struct wlh_pool_buffer *host = ok ? wlh_pool_match_dmabuf(comp, p->fds[0]) : NULL;
	if (ok && !host && !comp->cfg.dmabuf_copy_fallback)
		ok = false; /* we could only drop its frames */
	if (!ok) {
		if (new_id) {
			/* create_immed: protocol says post an error or mark it invalid; be lenient */
			wl_post_error(o, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER,
				"unsupported dma-buf (format 0x%08x, flags %u)", fmt, flags);
		} else {
			wl_send(o, ZWP_LINUX_BUFFER_PARAMS_V1_EV_FAILED);
		}
		return;
	}
	struct wlh_buffer *b = calloc(1, sizeof(*b));
	if (!b) {
		wl_client_post_no_memory(o->client);
		return;
	}
	b->type = WLH_BUF_DMABUF;
	b->width = w;
	b->height = h;
	b->format = fmt;
	b->n_planes = p->n;
	b->modifier = p->modifier;
	for (int i = 0; i < WLH_MAX_PLANES; i++) {
		b->fds[i] = p->fds[i];
		b->offsets[i] = p->offsets[i];
		b->strides[i] = p->strides[i];
		p->fds[i] = -1;
	}
	if (host) {
		b->host = host;
		host->refs++;
	}
	if (!wlh_buffer_create_object(o->client, new_id, b)) {
		if (b->host)
			wlh_pool_buffer_unref(b->host);
		for (int i = 0; i < b->n_planes; i++)
			close(b->fds[i]);
		free(b);
		return;
	}
	if (!new_id)
		wl_send(o, ZWP_LINUX_BUFFER_PARAMS_V1_EV_CREATED, b->obj);
}

static void params_create(struct wl_object *o, union wl_arg *a)
{
	create_common(o, 0, a[0].i, a[1].i, a[2].u, a[3].u);
}

static void params_create_immed(struct wl_object *o, union wl_arg *a)
{
	create_common(o, a[0].n, a[1].i, a[2].i, a[3].u, a[4].u);
}

static const wl_handler params_handlers[] = { params_destroy_req, params_add, params_create, params_create_immed };

static void dmabuf_destroy_req(struct wl_object *o, union wl_arg *a)
{
	(void)a;
	wl_object_destroy(o);
}

static void dmabuf_create_params(struct wl_object *o, union wl_arg *a)
{
	struct params *p = calloc(1, sizeof(*p));
	if (!p) {
		wl_client_post_no_memory(o->client);
		return;
	}
	for (int i = 0; i < WLH_MAX_PLANES; i++)
		p->fds[i] = -1;
	if (!wl_object_create(o->client, a[0].n, &zwp_linux_buffer_params_v1_iface, o->version,
		params_handlers, p, params_free))
		free(p);
}

static const wl_handler dmabuf_handlers[] = { dmabuf_destroy_req, dmabuf_create_params, NULL, NULL };

static void bind_dmabuf(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
	struct wl_object *o = wl_object_create(c, id, &zwp_linux_dmabuf_v1_iface, version, dmabuf_handlers, data, NULL);
	if (!o)
		return;
	for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
		if (version < 3) {
			wl_send(o, ZWP_LINUX_DMABUF_V1_EV_FORMAT, formats[i]);
			continue;
		}
		wl_send(o, ZWP_LINUX_DMABUF_V1_EV_MODIFIER, formats[i], (uint32_t)(WLH_MOD_LINEAR >> 32),
			(uint32_t)(WLH_MOD_LINEAR & 0xffffffffu));
		struct wlh_comp *comp = c->srv->comp;
		if (comp->cfg.zero_copy && !comp->cfg.linear_only)
			wl_send(o, ZWP_LINUX_DMABUF_V1_EV_MODIFIER, formats[i], (uint32_t)(WLH_MOD_QCOM_COMPRESSED >> 32),
				(uint32_t)(WLH_MOD_QCOM_COMPRESSED & 0xffffffffu));
	}
}

void wlh_dmabuf_init(struct wlh_comp *comp)
{
	wl_global_add(&comp->srv, &zwp_linux_dmabuf_v1_iface, 3, comp, bind_dmabuf);
}
