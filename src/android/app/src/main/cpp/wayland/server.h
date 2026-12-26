/*
 * OpenMinis host Wayland server.
 *
 * A small, single-threaded Wayland compositor that speaks the wire protocol
 * itself (no libwayland-server, so no libffi on bionic). It is meant for one
 * kind of client: a stock desktop compositor (labwc, sway, Weston) running
 * nested inside the PRoot guest, which flattens the whole desktop into one
 * fullscreen xdg_toplevel per output. Everything here is plain POSIX; the
 * Android parts (windows, hardware buffers, SurfaceControl) sit behind
 * platform.h so the core can be built and tested on a Linux desktop.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#pragma once

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "protocol/protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ lists */

struct wl_link {
	struct wl_link *prev, *next;
};

void wl_link_init(struct wl_link *l);
void wl_link_insert(struct wl_link *head, struct wl_link *l); /* at tail */
void wl_link_remove(struct wl_link *l);
bool wl_link_empty(const struct wl_link *head);

#define wl_container_of(ptr, type, member) \
	((type *)((char *)(ptr) - offsetof(type, member)))
#define wl_for_each_safe(pos, tmp, head) \
	for (pos = (head)->next, tmp = pos->next; pos != (head); pos = tmp, tmp = pos->next)

/* ----------------------------------------------------------------- logging */

enum wl_log_level { WLH_DEBUG, WLH_INFO, WLH_WARN, WLH_ERROR };
void wlh_log(enum wl_log_level level, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));
extern int wlh_log_threshold;

/* ------------------------------------------------------------------- wire */

#define WLH_MAX_FDS_IN 32
#define WLH_MAX_ARGS 20
#define WLH_IN_BUF (64 * 1024)
#define WLH_MAX_MSG (64 * 1024)
#define WLH_SERVER_ID_START 0xff000000u

typedef int32_t wl_fixed;
static inline wl_fixed wl_fixed_from_double(double d) { return (wl_fixed)(d * 256.0); }
static inline double wl_fixed_to_double(wl_fixed f) { return f / 256.0; }

struct wl_array_arg {
	uint32_t size;
	const void *data;
};

union wl_arg {
	int32_t i;
	uint32_t u;
	wl_fixed f;
	const char *s;
	uint32_t o; /* object id, 0 for null */
	uint32_t n; /* new object id */
	struct wl_array_arg a;
	int h; /* fd, owned by the handler (close it or keep it) */
};

struct wl_client;
struct wl_object;
struct wlh_server;

typedef void (*wl_handler)(struct wl_object *obj, union wl_arg *args);

struct wl_object {
	uint32_t id;
	const struct wl_iface *iface;
	uint32_t version;
	const wl_handler *handlers; /* indexed by request opcode; NULL entry = ignored */
	void *data;
	struct wl_client *client;
	/* called once when the object goes away (destructor request, client exit) */
	void (*destroy)(struct wl_object *obj);
	/* optional list membership for the owner (e.g. all wl_output resources) */
	struct wl_link link;
	bool zombie;
};

struct wl_client {
	struct wlh_server *srv;
	int fd;
	pid_t pid;
	uint32_t index;

	uint8_t in[WLH_IN_BUF];
	size_t in_len;
	int in_fds[WLH_MAX_FDS_IN];
	int n_in_fds;

	uint8_t *out;
	size_t out_len, out_cap;
	int *out_fds;
	int n_out_fds, cap_out_fds;
	bool want_write;

	struct wl_object **objs; /* client-allocated ids, index = id */
	uint32_t n_objs;
	struct wl_object **sobjs; /* server-allocated ids, index = id - start */
	uint32_t n_sobjs;
	uint32_t next_server_id;

	bool dead;
	bool posted_error;
	struct wl_link link;
	void *user; /* per-client state of the compositor logic */
};

/* Create an object with a client-chosen id (from a new_id argument). */
struct wl_object *wl_object_create(struct wl_client *c, uint32_t id,
	const struct wl_iface *iface, uint32_t version,
	const wl_handler *handlers, void *data, void (*destroy)(struct wl_object *));
/* Create an object with a server-chosen id (for new_id event args). */
struct wl_object *wl_object_create_server(struct wl_client *c,
	const struct wl_iface *iface, uint32_t version,
	const wl_handler *handlers, void *data, void (*destroy)(struct wl_object *));
struct wl_object *wl_object_lookup(struct wl_client *c, uint32_t id);
/* Lookup that also checks the interface; posts an error and returns NULL on mismatch. */
struct wl_object *wl_object_get(struct wl_object *caller, uint32_t id,
	const struct wl_iface *iface, bool nullable);
/* Remove the object, run its destroy hook and send delete_id for client ids. */
void wl_object_destroy(struct wl_object *obj);

/* Queue an event. Varargs follow the event signature:
 * i,u,f -> int32_t/uint32_t; s -> const char *; o,n -> struct wl_object *;
 * a -> const struct wl_array_arg *; h -> int fd (duplicated, caller keeps it). */
void wl_send(struct wl_object *obj, uint32_t opcode, ...);
void wl_vsend(struct wl_object *obj, uint32_t opcode, va_list ap);

void wl_client_post_error(struct wl_client *c, uint32_t obj_id, uint32_t code,
	const char *fmt, ...) __attribute__((format(printf, 4, 5)));
void wl_post_error(struct wl_object *obj, uint32_t code, const char *fmt, ...)
	__attribute__((format(printf, 3, 4)));
void wl_client_post_no_memory(struct wl_client *c);
void wl_client_flush(struct wl_client *c);
void wl_client_kill(struct wl_client *c);

/* --------------------------------------------------------------- globals */

typedef void (*wl_bind_fn)(struct wl_client *c, void *data, uint32_t version, uint32_t id);

struct wl_global {
	uint32_t name;
	const struct wl_iface *iface;
	uint32_t version;
	wl_bind_fn bind;
	void *data;
	bool removed;
	struct wl_link link;
};

struct wl_global *wl_global_add(struct wlh_server *s, const struct wl_iface *iface,
	uint32_t version, void *data, wl_bind_fn bind);
void wl_global_remove(struct wlh_server *s, struct wl_global *g);

/* ------------------------------------------------------------ event loop */

typedef void (*wlh_fd_cb)(void *data, int fd, uint32_t events);

struct wlh_fd_source;
struct wlh_fd_source *wlh_add_fd(struct wlh_server *s, int fd, uint32_t events,
	wlh_fd_cb cb, void *data);
void wlh_update_fd(struct wlh_server *s, struct wlh_fd_source *src, uint32_t events);
void wlh_remove_fd(struct wlh_server *s, struct wlh_fd_source *src);

/* ---------------------------------------------------------------- server */

struct wlh_comp; /* compositor logic, see comp.h */

struct wlh_server {
	int epfd;
	int listen_fd;
	char socket_path[256];
	char lock_path[264];
	int lock_fd;
	int wake_fd; /* eventfd: commands from other threads */
	bool running;
	uint32_t next_global_name;
	uint32_t next_client_index;
	uint32_t serial;
	struct wl_link clients;
	struct wl_link globals;
	struct wl_link fd_sources;
	struct wlh_comp *comp;
	/* called on the server thread when wake_fd fires */
	void (*on_wake)(struct wlh_server *s);
	void (*on_client_destroy)(struct wl_client *c);
	void (*on_client_create)(struct wl_client *c);
};

uint32_t wlh_next_serial(struct wlh_server *s);

/* Listen on socket_path. Returns 0 or -errno. */
int wlh_server_init(struct wlh_server *s, const char *socket_path);
/* Run one iteration (timeout in ms, -1 = forever). Returns false once stopped. */
bool wlh_server_dispatch(struct wlh_server *s, int timeout_ms);
void wlh_server_flush_clients(struct wlh_server *s);
void wlh_server_wake(struct wlh_server *s);
void wlh_server_finish(struct wlh_server *s);
/* Accept a pre-connected fd as a client (WAYLAND_SOCKET style). */
struct wl_client *wlh_client_create(struct wlh_server *s, int fd);

uint64_t wlh_now_ns(void);

#ifdef __cplusplus
}
#endif
