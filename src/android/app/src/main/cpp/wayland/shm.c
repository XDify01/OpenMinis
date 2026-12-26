/*
 * OpenMinis host Wayland server: wl_shm, wl_shm_pool and shm wl_buffers.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#define _GNU_SOURCE
#include "comp.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

uint32_t wlh_shm_to_drm(uint32_t f)
{
	if (f == WL_SHM_FORMAT_ARGB8888)
		return WLH_DRM_ARGB8888;
	if (f == WL_SHM_FORMAT_XRGB8888)
		return WLH_DRM_XRGB8888;
	return f; /* every other wl_shm format is its DRM fourcc */
}

static bool shm_format_ok(uint32_t drm)
{
	return drm == WLH_DRM_ARGB8888 || drm == WLH_DRM_XRGB8888 ||
		drm == WLH_DRM_ABGR8888 || drm == WLH_DRM_XBGR8888;
}

/* ---------------------------------------------------------------- buffer */

static void buffer_obj_destroy(struct wl_object *o)
{
	struct wlh_buffer *b = o->data;
	b->obj = NULL;
	b->locks++;
	wlh_buffer_unlock(b); /* frees it if nobody holds it */
}

static void buffer_destroy_req(struct wl_object *o, union wl_arg *a)
{
	(void)a;
	wl_object_destroy(o);
}

static const wl_handler buffer_handlers[] = { buffer_destroy_req };

struct wl_object *wlh_buffer_create_object(struct wl_client *c, uint32_t id, struct wlh_buffer *b);
struct wl_object *wlh_buffer_create_object(struct wl_client *c, uint32_t id, struct wlh_buffer *b)
{
	b->obj = id ? wl_object_create(c, id, &wl_buffer_iface, 1, buffer_handlers, b, buffer_obj_destroy)
		    : wl_object_create_server(c, &wl_buffer_iface, 1, buffer_handlers, b, buffer_obj_destroy);
	return b->obj;
}

/* ------------------------------------------------------------------ pool */

static void pool_obj_destroy(struct wl_object *o)
{
	struct wlh_shm_pool *p = o->data;
	if (--p->refs == 0) {
		if (p->data && p->data != MAP_FAILED)
			munmap(p->data, p->size);
		close(p->fd);
		free(p);
	}
}

static void pool_create_buffer(struct wl_object *o, union wl_arg *a)
{
	struct wlh_shm_pool *p = o->data;
	int32_t offset = a[1].i, width = a[2].i, height = a[3].i, stride = a[4].i;
	uint32_t drm = wlh_shm_to_drm(a[5].u);
	if (!shm_format_ok(drm)) {
		wl_post_error(o, WL_SHM_ERROR_INVALID_FORMAT, "format 0x%x", a[5].u);
		return;
	}
	if (offset < 0 || width <= 0 || height <= 0 || stride < width * 4 ||
	    (uint64_t)offset + (uint64_t)stride * (uint64_t)height > p->size) {
		wl_post_error(o, WL_SHM_ERROR_INVALID_STRIDE, "bad geometry %dx%d stride %d offset %d (pool %zu)",
			width, height, stride, offset, p->size);
		return;
	}
	struct wlh_buffer *b = calloc(1, sizeof(*b));
	if (!b) {
		wl_client_post_no_memory(o->client);
		return;
	}
	b->type = WLH_BUF_SHM;
	b->width = width;
	b->height = height;
	b->stride = stride;
	b->offset = offset;
	b->format = drm;
	b->pool = p;
	p->refs++;
	if (!wlh_buffer_create_object(o->client, a[0].n, b)) {
		p->refs--;
		free(b);
	}
}

static void pool_destroy_req(struct wl_object *o, union wl_arg *a)
{
	(void)a;
	wl_object_destroy(o);
}

static void pool_resize(struct wl_object *o, union wl_arg *a)
{
	struct wlh_shm_pool *p = o->data;
	int32_t size = a[0].i;
	if (size <= 0 || (size_t)size < p->size) {
		wl_post_error(o, WL_SHM_ERROR_INVALID_FD, "shrinking pool");
		return;
	}
	void *n = mremap(p->data, p->size, (size_t)size, MREMAP_MAYMOVE);
	if (n == MAP_FAILED) {
		wl_post_error(o, WL_SHM_ERROR_INVALID_FD, "mremap failed: %s", strerror(errno));
		return;
	}
	p->data = n;
	p->size = (size_t)size;
}

static const wl_handler pool_handlers[] = { pool_create_buffer, pool_destroy_req, pool_resize };

/* ------------------------------------------------------------------- shm */

static void shm_create_pool(struct wl_object *o, union wl_arg *a)
{
	int fd = a[1].h;
	int32_t size = a[2].i;
	if (size <= 0) {
		close(fd);
		wl_post_error(o, WL_SHM_ERROR_INVALID_FD, "invalid size %d", size);
		return;
	}
	void *data = mmap(NULL, (size_t)size, PROT_READ, MAP_SHARED, fd, 0);
	if (data == MAP_FAILED) {
		close(fd);
		wl_post_error(o, WL_SHM_ERROR_INVALID_FD, "mmap failed: %s", strerror(errno));
		return;
	}
	struct wlh_shm_pool *p = calloc(1, sizeof(*p));
	if (!p) {
		munmap(data, (size_t)size);
		close(fd);
		wl_client_post_no_memory(o->client);
		return;
	}
	p->fd = fd;
	p->data = data;
	p->size = (size_t)size;
	p->refs = 1;
	if (!wl_object_create(o->client, a[0].n, &wl_shm_pool_iface, 1, pool_handlers, p, pool_obj_destroy)) {
		munmap(data, (size_t)size);
		close(fd);
		free(p);
	}
}

static void shm_release(struct wl_object *o, union wl_arg *a)
{
	(void)a;
	wl_object_destroy(o);
}

static const wl_handler shm_handlers[] = { shm_create_pool, shm_release };

static void bind_shm(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
	struct wl_object *o = wl_object_create(c, id, &wl_shm_iface, version, shm_handlers, data, NULL);
	if (!o)
		return;
	wl_send(o, WL_SHM_EV_FORMAT, (uint32_t)WL_SHM_FORMAT_XRGB8888);
	wl_send(o, WL_SHM_EV_FORMAT, (uint32_t)WL_SHM_FORMAT_ARGB8888);
	wl_send(o, WL_SHM_EV_FORMAT, WLH_DRM_XBGR8888);
	wl_send(o, WL_SHM_EV_FORMAT, WLH_DRM_ABGR8888);
}

void wlh_shm_init(struct wlh_comp *comp)
{
	wl_global_add(&comp->srv, &wl_shm_iface, wl_shm_iface.version, comp, bind_shm);
}
