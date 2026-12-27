/*
 * Compositor logic of the OpenMinis host Wayland server.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#pragma once

#include <pthread.h>
#include "server.h"
#include "platform.h"

#define WLH_MAX_SLOTS 2
#define WLH_MAX_PLANES 4
#define WLH_DAMAGE_HISTORY 4

struct wlh_rect {
	int32_t x, y, w, h;
};

void wlh_rect_union(struct wlh_rect *a, const struct wlh_rect *b);
bool wlh_rect_empty(const struct wlh_rect *r);
void wlh_rect_clip(struct wlh_rect *r, int32_t w, int32_t h);

struct wlh_comp;
struct wlh_surface;

/* ---------------------------------------------------------------- buffers */

enum wlh_buffer_type { WLH_BUF_SHM, WLH_BUF_DMABUF };

struct wlh_shm_pool {
	int fd;
	void *data;
	size_t size;
	int refs; /* pool object + buffers */
};

/* A buffer the host allocated for a client (zero-copy path), see pool.c. */
struct wlh_pool_buffer {
	struct wlh_host_buffer_desc desc; /* desc.handle is the platform object */
	struct wlh_comp *comp;
	struct wl_object *obj; /* minis_android_buffer_v1, NULL once destroyed */
	int refs; /* the protocol object + wl_buffers wrapping it */
	struct wl_link link; /* comp->pool_buffers */
	/* for minis-display buffers */
	unsigned id; /* 1, 2, ... in allocation order */
	unsigned client; /* client index */
	uint64_t made_at; /* comp->frames_shown when allocated */
	uint64_t shown, last_shown; /* times on screen; comp->frames_shown at the last */
};
void wlh_pool_buffer_unref(struct wlh_pool_buffer *pb);

struct wlh_buffer {
	struct wl_object *obj; /* NULL once the client destroyed the wl_buffer */
	struct wlh_comp *comp;
	enum wlh_buffer_type type;
	int32_t width, height;
	uint32_t format; /* DRM fourcc (shm formats translated) */
	/* shm */
	struct wlh_shm_pool *pool;
	int32_t offset, stride;
	/* dmabuf */
	int n_planes;
	int fds[WLH_MAX_PLANES];
	uint32_t offsets[WLH_MAX_PLANES], strides[WLH_MAX_PLANES];
	uint64_t modifier;
	struct wlh_pool_buffer *host; /* set when the dma-buf is one of ours */
	/* bookkeeping */
	int locks; /* surfaces holding it as current + in-flight presents */
	bool release_pending; /* send release when locks drops to 0 */
};

struct wlh_buffer *wlh_buffer_from_object(struct wl_object *o);
void wlh_buffer_lock(struct wlh_buffer *b);
void wlh_buffer_unlock(struct wlh_buffer *b);
/* Map shm data; returns NULL if the pool shrank under the buffer. */
const void *wlh_buffer_shm_data(struct wlh_buffer *b);

/* ---------------------------------------------------------------- surfaces */

enum wlh_role { WLH_ROLE_NONE, WLH_ROLE_TOPLEVEL, WLH_ROLE_POPUP, WLH_ROLE_CURSOR, WLH_ROLE_SUBSURFACE };

struct wlh_surface_state {
	struct wlh_buffer *buffer;
	bool attached;
	int32_t dx, dy;
	struct wlh_rect damage; /* surface coords */
	struct wlh_rect buffer_damage; /* buffer coords */
	int32_t scale;
	int32_t transform;
	int acquire_fence;
	struct wl_link frames; /* struct wlh_frame_cb */
	struct wl_link feedbacks; /* struct wlh_feedback */
};

struct wlh_xdg_surface;

struct wlh_surface {
	struct wl_object *obj;
	struct wlh_comp *comp;
	struct wlh_surface_state pending;
	struct wlh_surface_state current;
	enum wlh_role role;
	struct wlh_xdg_surface *xdg;
	int slot; /* output slot of a toplevel, -1 otherwise */
	bool entered_output;
	struct wl_object *fractional; /* wp_fractional_scale_v1 */
	struct wl_object *viewport;
	int32_t vp_dst_w, vp_dst_h;
	uint64_t commits;
	struct wl_link link; /* comp->surfaces */
};

struct wlh_frame_cb {
	struct wl_object *obj;
	struct wl_link link;
};

struct wlh_feedback {
	struct wl_object *obj;
	struct wlh_surface *surface;
	struct wl_link link;
};

struct wlh_surface *wlh_surface_from_object(struct wl_object *o);

/* ---------------------------------------------------------------- xdg */

struct wlh_xdg_surface {
	struct wl_object *obj;
	struct wlh_surface *surface;
	struct wl_object *toplevel;
	struct wl_object *popup;
	uint32_t pending_serial;
	uint32_t acked_serial;
	bool configured;
	bool mapped;
	char title[128];
	char app_id[64];
	int32_t cfg_w, cfg_h;
	/* configures re-sent because the client kept another size (see comp.c) */
	int resent_configures;
};

/* --------------------------------------------------------------- outputs */

struct wlh_slot {
	int index;
	bool exists; /* has a wl_output global */
	struct wl_global *global;
	struct wl_link resources; /* wl_object.link of wl_output resources */
	/* what Android tells us */
	int32_t width_px, height_px; /* window size in pixels */
	int32_t refresh_mhz;
	int32_t phys_w_mm, phys_h_mm;
	uint32_t scale_120; /* density for fractional-scale, 120 = 1.0 */
	int32_t render_divisor_120; /* 120 = full resolution; 240 = half each axis */
	int32_t transform;
	char name[32];
	char description[96];
	bool has_window;
	bool visible; /* window attached and app in foreground */
	/* the toplevel shown here */
	struct wlh_surface *surface;
	/* frame pacing */
	bool frame_pending; /* a present happened since the last vsync */
	uint64_t last_vsync_ns;
	uint64_t vsync_seq;
	/* presentation stats */
	uint64_t frames_presented, frames_copied, frames_zero_copy, frames_dropped;
	/* times the picture moved between the zero-copy layer and the copy
	 * window; a steady climb means the two alternate (flicker) */
	uint64_t path_switches;
	int last_path; /* 0 none yet, 1 zero copy, 2 copy */
	/* a toplevel was mapped here and none of its frames was shown yet:
	 * the next shown frame tells the UI (its "waiting" overlay goes) */
	bool first_frame_due;
	uint64_t commits; /* frames the toplevel sent */
	uint64_t frames_refused; /* the platform could not show a zero-copy frame */
	uint64_t windows; /* window attach/resize notices from the UI */
	int32_t shown_w, shown_h; /* size of the last buffer shown */
	const struct wlh_pool_buffer *shown_host; /* last host buffer shown (compared only) */
	/* the last frame shown had the size the toplevel was configured with */
	bool shown_fits;
	/* frames of another size kept off screen after a fitting one: the
	 * desktop sometimes sends an old buffer from before its last resize */
	uint64_t frames_wrong_size;
	unsigned wrong_size_run; /* in a row; after a few, the new size is taken */
	int32_t good_w, good_h; /* logical size of the last fitting frame shown */
	int32_t kept_w, kept_h, kept_cfg_w, kept_cfg_h; /* the last frame kept off, and the configure then */
	/* the last commits of the slot's toplevel, for minis-display buffers */
	struct wlh_commit_note {
		unsigned host_id; /* 0: not a host buffer */
		int32_t w, h, cfg_w, cfg_h;
		char what; /* 's' shown, 'k' kept off, 'r' refused/dropped */
	} commit_log[48];
	unsigned commit_log_next;
	/* damage history for the copy path: buffers in the window have
	 * unknown age, so copy the union of the last few damages */
	struct wlh_rect damage_hist[WLH_DAMAGE_HISTORY];
	int damage_idx;
	int full_copies_left;
};

/* One line per slot that has a window: frame counters, for minis-display-ctl stats. */
size_t wlh_comp_stats_text(const struct wlh_comp *comp, char *buf, size_t size);

/* Logical size we configure the toplevel with. */
void wlh_slot_logical_size(const struct wlh_slot *slot, int32_t *w, int32_t *h);

/* ---------------------------------------------------------------- seat */

enum wlh_touch_mode { WLH_TOUCH_DIRECT = 0, WLH_TOUCH_TRACKPAD = 1 };

struct wlh_seat {
	struct wl_global *global;
	struct wl_link seats; /* wl_seat resources */
	struct wl_link pointers;
	struct wl_link keyboards;
	struct wl_link touches;
	struct wl_link relative; /* zwp_relative_pointer_v1 */
	struct wl_link tablet_seats;
	struct wlh_surface *pointer_focus;
	struct wlh_surface *keyboard_focus;
	struct wlh_surface *touch_focus;
	double px, py; /* pointer position, surface-local logical */
	uint32_t buttons_down;
	uint32_t keys[64];
	int n_keys;
	uint32_t mods_depressed, mods_latched, mods_locked, group;
	int keymap_fd;
	uint32_t keymap_size;
	int32_t repeat_rate, repeat_delay;
	struct wl_object *lock; /* active zwp_locked_pointer_v1 / confined */
	bool lock_active;
	int touch_ids[16];
	int n_touch;
};

/* --------------------------------------------------------- compositor */

struct wlh_config {
	char socket_path[256];
	char keymap_path[512];
	bool zero_copy; /* advertise the host buffer pool */
	bool dmabuf; /* advertise zwp_linux_dmabuf_v1 at all */
	bool dmabuf_copy_fallback; /* map and copy foreign dma-bufs */
	bool cpu_swizzle; /* window is RGBA, swap R/B while copying */
	bool linear_only;
	int log_level;
};

/* Commands posted from other threads (JNI, binder callbacks). */
enum wlh_cmd_type {
	WLH_CMD_STOP,
	WLH_CMD_WINDOW, /* slot window attached/detached/resized */
	WLH_CMD_OUTPUT_INFO,
	WLH_CMD_VISIBLE,
	WLH_CMD_VSYNC,
	WLH_CMD_TOUCH,
	WLH_CMD_POINTER_MOTION,
	WLH_CMD_POINTER_RELATIVE,
	WLH_CMD_POINTER_BUTTON,
	WLH_CMD_POINTER_AXIS,
	WLH_CMD_POINTER_FRAME,
	WLH_CMD_POINTER_LEAVE,
	WLH_CMD_KEY,
	WLH_CMD_KEYBOARD_FOCUS,
	WLH_CMD_TABLET_TOOL,
	WLH_CMD_IME_COMMIT,
	WLH_CMD_IME_PREEDIT,
	WLH_CMD_IME_DELETE,
	WLH_CMD_HOST_CLIPBOARD,
	WLH_CMD_BUFFER_RELEASED, /* from the platform: present finished with a buffer */
	WLH_CMD_SET_SLOT_EXISTS,
	WLH_CMD_KEYMAP_RELOAD,
	WLH_CMD_DUMP_STATS,
	WLH_CMD_POINTER_LOCK_ACTIVE,
	WLH_CMD_DUMP_BUFFERS, /* text = directory: buffers.txt and a picture of each host buffer */
};

struct wlh_cmd {
	enum wlh_cmd_type type;
	int slot;
	int32_t i[6];
	double d[6];
	uint64_t t_ns;
	void *ptr; /* platform window, buffer, ... */
	char *text; /* owned, freed after processing */
	struct wlh_cmd *next;
};

struct wlh_helper;

struct wlh_comp {
	struct wlh_server srv;
	struct wlh_config cfg;
	struct wlh_platform *platform;
	struct wlh_slot slots[WLH_MAX_SLOTS];
	struct wlh_seat seat;
	struct wl_link surfaces;
	struct wl_link helpers; /* minis_display_helper_v1 resources */
	struct wl_link pool_buffers; /* struct wlh_pool_buffer */
	struct wl_link pending_releases; /* struct wlh_release_wait */
	/* command queue */
	pthread_mutex_t lock;
	struct wlh_cmd *cmd_head, *cmd_tail;
	int toplevel_count;
	uint64_t start_ns;
	/* host buffers: allocated / freed so far, frames shown from them */
	unsigned pool_made, pool_freed;
	uint64_t frames_shown;
	bool text_input_active;
};

/* lifecycle (server thread unless noted) */
int wlh_comp_init(struct wlh_comp *comp, const struct wlh_config *cfg, struct wlh_platform *platform);
void wlh_comp_run(struct wlh_comp *comp); /* blocks until STOP */
void wlh_comp_finish(struct wlh_comp *comp);
/* any thread */
void wlh_comp_post(struct wlh_comp *comp, struct wlh_cmd *cmd);
struct wlh_cmd *wlh_cmd_new(enum wlh_cmd_type type);

/* helpers used across files */
uint32_t wlh_now_ms(struct wlh_comp *comp);
struct wlh_slot *wlh_slot_for_surface(struct wlh_comp *comp, struct wlh_surface *s);
void wlh_comp_surface_committed(struct wlh_comp *comp, struct wlh_surface *s);
void wlh_comp_toplevel_mapped(struct wlh_comp *comp, struct wlh_surface *s);
void wlh_comp_toplevel_unmapped(struct wlh_comp *comp, struct wlh_surface *s);
void wlh_comp_configure_slot(struct wlh_comp *comp, int slot);
void wlh_comp_send_fractional(struct wlh_comp *comp, struct wlh_surface *s);
void wlh_surface_enter_slot(struct wlh_surface *s, struct wlh_slot *slot);

/* global registration per protocol file */
void wlh_core_init(struct wlh_comp *comp);   /* compositor, subcompositor, viewporter, presentation, fractional */
void wlh_output_init(struct wlh_comp *comp);
void wlh_output_update(struct wlh_comp *comp, int slot);
void wlh_shm_init(struct wlh_comp *comp);
void wlh_dmabuf_init(struct wlh_comp *comp);
void wlh_pool_init(struct wlh_comp *comp);
void wlh_xdg_init(struct wlh_comp *comp);
void wlh_seat_init(struct wlh_comp *comp);
void wlh_helper_init(struct wlh_comp *comp);

/* seat entry points (server thread) */
void wlh_seat_touch(struct wlh_comp *comp, int action, int id, double x, double y, uint32_t t);
void wlh_seat_pointer_motion(struct wlh_comp *comp, double x, double y, uint32_t t);
void wlh_seat_pointer_relative(struct wlh_comp *comp, double dx, double dy, double udx, double udy, uint64_t t_us);
void wlh_seat_pointer_button(struct wlh_comp *comp, uint32_t button, bool pressed, uint32_t t);
void wlh_seat_pointer_axis(struct wlh_comp *comp, int axis, double value, int discrete120, uint32_t t);
void wlh_seat_pointer_frame(struct wlh_comp *comp);
void wlh_seat_pointer_leave(struct wlh_comp *comp);
void wlh_seat_key(struct wlh_comp *comp, uint32_t evdev, bool pressed, uint32_t t);
void wlh_seat_keyboard_focus(struct wlh_comp *comp, struct wlh_surface *s);
void wlh_seat_surface_gone(struct wlh_comp *comp, struct wlh_surface *s);
void wlh_seat_load_keymap(struct wlh_comp *comp);
void wlh_seat_tablet_tool(struct wlh_comp *comp, int tool, int action, double x, double y,
	double pressure, double tilt_x, double tilt_y, uint32_t buttons, uint32_t t);
void wlh_seat_set_lock_active(struct wlh_comp *comp, bool active);

/* helper entry points */
void wlh_helper_commit(struct wlh_comp *comp, const char *text);
void wlh_helper_preedit(struct wlh_comp *comp, const char *text, int begin, int end);
void wlh_helper_delete(struct wlh_comp *comp, uint32_t before, uint32_t after);
void wlh_helper_host_clipboard(struct wlh_comp *comp, const char *text);
void wlh_helper_output_scale(struct wlh_comp *comp, uint32_t scale_120);

/* pool / zero copy */
struct wlh_pool_buffer *wlh_pool_match_dmabuf(struct wlh_comp *comp, int fd);
void wlh_pool_buffer_released(struct wlh_comp *comp, struct wlh_buffer *b, int release_fence);

/* formats */
#define WLH_FOURCC(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define WLH_DRM_XRGB8888 WLH_FOURCC('X', 'R', '2', '4')
#define WLH_DRM_ARGB8888 WLH_FOURCC('A', 'R', '2', '4')
#define WLH_DRM_XBGR8888 WLH_FOURCC('X', 'B', '2', '4')
#define WLH_DRM_ABGR8888 WLH_FOURCC('A', 'B', '2', '4')

/* Write every step-th pixel of a 32-bit picture as a PNG. */
int wlh_write_png_scaled(const char *path, const void *pixels, int32_t width, int32_t height,
	int32_t stride_bytes, uint32_t drm_format, int step);
#define WLH_DRM_RGB565 WLH_FOURCC('R', 'G', '1', '6')
#define WLH_MOD_LINEAR 0ull
#define WLH_MOD_INVALID 0x00ffffffffffffffull
/* fourcc_mod_code(QCOM, 1): Adreno UBWC */
#define WLH_MOD_QCOM_COMPRESSED ((0x05ull << 56) | 1ull)
uint32_t wlh_shm_to_drm(uint32_t shm_format);
