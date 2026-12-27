/*
 * OpenMinis host Wayland server: minis_android_buffer_pool_v1.
 *
 * The zero-copy path. The client asks for buffers, the platform allocates
 * AHardwareBuffers, and each one goes back to the client as dma-buf planes.
 * When the client later wraps those planes in a wl_buffer through
 * zwp_linux_dmabuf_v1, dmabuf.c recognises the dma-buf by its inode and the
 * frame is presented with SurfaceControl, no copy.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#define _GNU_SOURCE
#include "comp.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <unistd.h>

#define POOL_MAX_DIM 8192

static uint64_t fd_identity(int fd)
{
	struct stat st;
	if (fstat(fd, &st) < 0)
		return 0;
	return ((uint64_t)st.st_dev << 32) ^ (uint64_t)st.st_ino;
}

void wlh_pool_buffer_unref(struct wlh_pool_buffer *pb)
{
	if (!pb || --pb->refs > 0)
		return;
	struct wlh_comp *comp = pb->comp;
	wl_link_remove(&pb->link);
	comp->pool_freed++;
	if (comp->platform->ops->free_host)
		comp->platform->ops->free_host(comp->platform->data, &pb->desc);
	free(pb);
}

struct wlh_pool_buffer *wlh_pool_match_dmabuf(struct wlh_comp *comp, int fd)
{
	uint64_t id = fd_identity(fd);
	if (!id)
		return NULL;
	struct wl_link *pos;
	for (pos = comp->pool_buffers.next; pos != &comp->pool_buffers; pos = pos->next) {
		struct wlh_pool_buffer *pb = wl_container_of(pos, struct wlh_pool_buffer, link);
		if (pb->desc.dev_ino[0] == id)
			return pb;
	}
	return NULL;
}

/* ------------------------------------------------- release with a fence */

struct release_wait {
	struct wlh_comp *comp;
	struct wlh_buffer *buffer;
	int fd;
	struct wlh_fd_source *src;
	struct wl_link link;
};

static void release_fence_ready(void *data, int fd, uint32_t events)
{
	(void)fd;
	(void)events;
	struct release_wait *w = data;
	wlh_remove_fd(&w->comp->srv, w->src);
	close(w->fd);
	wl_link_remove(&w->link);
	wlh_buffer_unlock(w->buffer);
	free(w);
}

void wlh_pool_buffer_released(struct wlh_comp *comp, struct wlh_buffer *b, int fence)
{
	if (!b)
		return;
	if (fence < 0) {
		wlh_buffer_unlock(b);
		return;
	}
	struct release_wait *w = calloc(1, sizeof(*w));
	if (!w) {
		close(fence);
		wlh_buffer_unlock(b);
		return;
	}
	w->comp = comp;
	w->buffer = b;
	w->fd = fence;
	w->src = wlh_add_fd(&comp->srv, fence, EPOLLIN, release_fence_ready, w);
	if (!w->src) {
		/* not pollable: treat as signalled */
		close(fence);
		free(w);
		wlh_buffer_unlock(b);
		return;
	}
	wl_link_insert(&comp->pending_releases, &w->link);
}

/* ------------------------------------------------------- buffer object */

static void hostbuf_obj_destroy(struct wl_object *o)
{
	struct wlh_pool_buffer *pb = o->data;
	if (!pb)
		return;
	pb->obj = NULL;
	wlh_pool_buffer_unref(pb);
}

static void hostbuf_destroy_req(struct wl_object *o, union wl_arg *a)
{
	(void)a;
	wl_object_destroy(o);
}

static const wl_handler hostbuf_handlers[] = { hostbuf_destroy_req };

/* ------------------------------------------------------------ pool object */

static void pool_destroy_req(struct wl_object *o, union wl_arg *a)
{
	(void)a;
	wl_object_destroy(o);
}

static void pool_allocate(struct wl_object *o, union wl_arg *a)
{
	struct wlh_comp *comp = o->data;
	uint32_t w = a[1].u, h = a[2].u, fmt = a[3].u, flags = a[4].u;
	struct wl_object *bo = wl_object_create(o->client, a[0].n, &minis_android_buffer_v1_iface, 1,
		hostbuf_handlers, NULL, hostbuf_obj_destroy);
	if (!bo)
		return;
	if (w == 0 || h == 0 || w > POOL_MAX_DIM || h > POOL_MAX_DIM) {
		wl_send(bo, MINIS_ANDROID_BUFFER_V1_EV_FAILED, "bad size");
		return;
	}
	if (comp->cfg.linear_only)
		flags |= MINIS_ANDROID_BUFFER_POOL_V1_FLAGS_LINEAR;
	struct wlh_pool_buffer *pb = calloc(1, sizeof(*pb));
	if (!pb) {
		wl_send(bo, MINIS_ANDROID_BUFFER_V1_EV_FAILED, "out of memory");
		return;
	}
	char err[128] = "";
	int r = comp->platform->ops->alloc_host
		? comp->platform->ops->alloc_host(comp->platform->data, (int32_t)w, (int32_t)h, fmt, flags,
			&pb->desc, err, sizeof(err))
		: -ENOTSUP;
	if (r < 0) {
		free(pb);
		wlh_log(WLH_WARN, "host buffer %ux%u 0x%08x failed: %s", w, h, fmt, err[0] ? err : strerror(-r));
		wl_send(bo, MINIS_ANDROID_BUFFER_V1_EV_FAILED, err[0] ? err : strerror(-r));
		return;
	}
	for (int i = 0; i < pb->desc.n_planes; i++)
		if (!pb->desc.dev_ino[i])
			pb->desc.dev_ino[i] = fd_identity(pb->desc.fds[i]);
	pb->comp = comp;
	pb->obj = bo;
	pb->refs = 1;
	pb->id = ++comp->pool_made;
	pb->client = o->client->index;
	pb->made_at = comp->frames_shown;
	bo->data = pb;
	wl_link_insert(&comp->pool_buffers, &pb->link);
	for (int i = 0; i < pb->desc.n_planes; i++)
		wl_send(bo, MINIS_ANDROID_BUFFER_V1_EV_PLANE, pb->desc.fds[i], (uint32_t)i, pb->desc.offsets[i],
			pb->desc.strides[i], (uint32_t)(pb->desc.modifier >> 32), (uint32_t)(pb->desc.modifier & 0xffffffffu));
	wl_send(bo, MINIS_ANDROID_BUFFER_V1_EV_READY, (uint32_t)pb->desc.width, (uint32_t)pb->desc.height,
		pb->desc.drm_format, (uint32_t)pb->desc.n_planes);
	wlh_log(WLH_INFO, "host buffer %ux%u fourcc 0x%08x modifier 0x%llx stride %u for client %u",
		w, h, pb->desc.drm_format, (unsigned long long)pb->desc.modifier, pb->desc.strides[0], o->client->index);
}

static void pool_set_acquire_fence(struct wl_object *o, union wl_arg *a)
{
	int fd = a[1].h;
	struct wl_object *so = wl_object_get(o, a[0].o, &wl_surface_iface, false);
	if (!so) {
		close(fd);
		return;
	}
	struct wlh_surface *s = so->data;
	if (s->pending.acquire_fence >= 0)
		close(s->pending.acquire_fence);
	s->pending.acquire_fence = fd;
}

static const wl_handler pool_handlers[] = { pool_destroy_req, pool_allocate, pool_set_acquire_fence };

static void bind_pool(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
	struct wl_object *o = wl_object_create(c, id, &minis_android_buffer_pool_v1_iface, version,
		pool_handlers, data, NULL);
	if (o)
		wl_send(o, MINIS_ANDROID_BUFFER_POOL_V1_EV_INFO, (uint32_t)POOL_MAX_DIM, (uint32_t)POOL_MAX_DIM, (uint32_t)0);
}

void wlh_pool_init(struct wlh_comp *comp)
{
	wl_global_add(&comp->srv, &minis_android_buffer_pool_v1_iface, 1, comp, bind_pool);
}
