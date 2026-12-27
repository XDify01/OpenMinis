/*
 * VK_LAYER_MINIS_wsi: client zero copy for Vulkan apps in the OpenMinis
 * Linux desktop (milestone 6 of the display plan).
 *
 * A Vulkan app on the guest desktop normally presents through Mesa's
 * Wayland WSI. Inside PRoot there is no DRM device, so that WSI falls back
 * to wl_shm and every frame is copied by the CPU, twice (into the
 * compositor, then into the Android host). This layer takes over swapchains
 * on Wayland surfaces instead:
 *
 *  - swapchain images are Android hardware buffers allocated by the host
 *    (minis_android_buffer_pool_v1 on $MINIS_HOST_WAYLAND_DISPLAY), imported
 *    into the app's Vulkan device as dma-buf images;
 *  - they are handed to the guest compositor (labwc with the minis shim) as
 *    zwp_linux_dmabuf_v1 buffers on the app's own wl_surface;
 *  - the compositor composites them with the GPU, or, for a fullscreen
 *    window, passes the very same buffer on to the host, which recognises
 *    its own buffer and shows it with no copy at all.
 *
 * It switches itself off (the driver's own WSI is used) whenever something
 * is missing: the host socket, the pool, the compositor's linux-dmabuf, the
 * device extensions, or a buffer the host could not allocate.
 *
 * Enabled with MINIS_VK_WSI=1 (the desktop session sets it when "client zero
 * copy" is on). MINIS_VK_WSI_DEBUG=1 logs to stderr.
 *
 * Sync: KGSL dma-bufs have no implicit fences and the guest compositor takes
 * no explicit ones, so present waits on the CPU for the app's rendering
 * before committing (like glFinish).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define VK_USE_PLATFORM_WAYLAND_KHR
#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>
#include <wayland-client.h>

#include "linux-dmabuf-v1-client-protocol.h"
#include "minis-android-buffer-pool-v1-client-protocol.h"

#define LAYER_EXPORT __attribute__((visibility("default")))
#define TAG "minis-vk-wsi: "
#define MAX_IMAGES 8

#define DRM_FORMAT_ARGB8888 0x34325241u
#define DRM_FORMAT_XRGB8888 0x34325258u
#define DRM_FORMAT_ABGR8888 0x34324241u
#define DRM_FORMAT_XBGR8888 0x34324258u
#define MOD_LINEAR 0ull
#define MOD_QCOM_COMPRESSED ((0x05ull << 56) | 1ull)

static bool debug;
#define DBG(...) do { if (debug) fprintf(stderr, TAG __VA_ARGS__); } while (0)
#define WARN(...) fprintf(stderr, TAG __VA_ARGS__)

static pthread_mutex_t global_lock = PTHREAD_MUTEX_INITIALIZER;

static void *dispatch_key(const void *handle) { return *(void *const *)handle; }

/* ------------------------------------------------------------ tables */

struct inst {
	struct inst *next;
	void *key;
	VkInstance instance;
	PFN_vkGetInstanceProcAddr gipa;
	PFN_vkDestroyInstance DestroyInstance;
	PFN_vkEnumerateDeviceExtensionProperties EnumerateDeviceExtensionProperties;
	PFN_vkCreateWaylandSurfaceKHR CreateWaylandSurfaceKHR;
	PFN_vkDestroySurfaceKHR DestroySurfaceKHR;
	PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties;
	PFN_vkGetPhysicalDeviceSurfaceFormatsKHR GetPhysicalDeviceSurfaceFormatsKHR;
	PFN_vkGetPhysicalDeviceSurfaceFormats2KHR GetPhysicalDeviceSurfaceFormats2KHR;
};

struct dev {
	struct dev *next;
	void *key;
	VkDevice device;
	VkPhysicalDevice phys;
	struct inst *inst;
	PFN_vkGetDeviceProcAddr gdpa;
	PFN_vkSetDeviceLoaderData set_loader_data;
	bool usable; /* the extensions we need are enabled */
	bool sem_fd, fence_fd;
	VkPhysicalDeviceMemoryProperties memprops;
	VkQueue any_queue;
	pthread_mutex_t lock;
#define F(name) PFN_vk##name name
	F(DestroyDevice);
	F(CreateSwapchainKHR);
	F(DestroySwapchainKHR);
	F(GetSwapchainImagesKHR);
	F(AcquireNextImageKHR);
	F(QueuePresentKHR);
	F(CreateImage);
	F(DestroyImage);
	F(GetImageMemoryRequirements);
	F(AllocateMemory);
	F(FreeMemory);
	F(BindImageMemory);
	F(GetMemoryFdPropertiesKHR);
	F(GetImageSubresourceLayout);
	F(QueueSubmit);
	F(CreateFence);
	F(DestroyFence);
	F(WaitForFences);
	F(ResetFences);
	F(ImportSemaphoreFdKHR);
	F(ImportFenceFdKHR);
	F(DeviceWaitIdle);
	F(GetDeviceQueue);
#undef F
	bool has_modifier_ext;
};

struct surface_rec {
	struct surface_rec *next;
	VkSurfaceKHR surface;
	struct wl_display *display;
	struct wl_surface *wl_surface;
};

static struct inst *instances;
static struct dev *devices;
static struct surface_rec *surfaces;

static struct inst *find_inst(const void *h)
{
	void *k = dispatch_key(h);
	pthread_mutex_lock(&global_lock);
	struct inst *i = instances;
	while (i && i->key != k)
		i = i->next;
	pthread_mutex_unlock(&global_lock);
	return i;
}

static struct dev *find_dev(const void *h)
{
	void *k = dispatch_key(h);
	pthread_mutex_lock(&global_lock);
	struct dev *d = devices;
	while (d && d->key != k)
		d = d->next;
	pthread_mutex_unlock(&global_lock);
	return d;
}

static struct surface_rec *find_surface(VkSurfaceKHR s)
{
	pthread_mutex_lock(&global_lock);
	struct surface_rec *r = surfaces;
	while (r && r->surface != s)
		r = r->next;
	pthread_mutex_unlock(&global_lock);
	return r;
}

/* ------------------------------------------------------------ host pool */

struct host {
	struct wl_display *dpy;
	struct wl_event_queue *queue;
	struct minis_android_buffer_pool_v1 *pool;
	pthread_mutex_t lock;
	bool tried;
};
static struct host host = { .lock = PTHREAD_MUTEX_INITIALIZER };

static void host_global(void *data, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
	if (!strcmp(iface, minis_android_buffer_pool_v1_interface.name))
		host.pool = wl_registry_bind(r, name, &minis_android_buffer_pool_v1_interface, 1);
}
static void host_global_remove(void *data, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener host_reg_listener = { host_global, host_global_remove };

/* Called with host.lock held. */
static bool host_connect(void)
{
	if (host.pool)
		return true;
	if (host.tried)
		return false;
	host.tried = true;
	const char *path = getenv("MINIS_HOST_WAYLAND_DISPLAY");
	if (!path || !*path) {
		DBG("MINIS_HOST_WAYLAND_DISPLAY not set\n");
		return false;
	}
	host.dpy = wl_display_connect(path);
	if (!host.dpy) {
		WARN("cannot connect to the host at %s: %s\n", path, strerror(errno));
		return false;
	}
	host.queue = wl_display_create_queue(host.dpy);
	struct wl_display *w = wl_proxy_create_wrapper(host.dpy);
	wl_proxy_set_queue((struct wl_proxy *)w, host.queue);
	struct wl_registry *reg = wl_display_get_registry(w);
	wl_proxy_wrapper_destroy(w);
	wl_registry_add_listener(reg, &host_reg_listener, NULL);
	wl_display_roundtrip_queue(host.dpy, host.queue);
	wl_registry_destroy(reg);
	if (!host.pool) {
		WARN("the host has no buffer pool (buffer sharing off in the display settings?)\n");
		return false;
	}
	return true;
}

struct host_buf {
	struct minis_android_buffer_v1 *obj;
	int fd;
	uint32_t offset, stride, width, height, format, n_planes;
	uint64_t modifier;
	bool ready, failed;
};

static void hb_plane(void *data, struct minis_android_buffer_v1 *o, int32_t fd, uint32_t idx, uint32_t offset,
		     uint32_t stride, uint32_t mod_hi, uint32_t mod_lo)
{
	struct host_buf *b = data;
	if (idx != 0) {
		close(fd);
		return;
	}
	b->fd = fd;
	b->offset = offset;
	b->stride = stride;
	b->modifier = ((uint64_t)mod_hi << 32) | mod_lo;
}
static void hb_ready(void *data, struct minis_android_buffer_v1 *o, uint32_t w, uint32_t h, uint32_t format,
		     uint32_t n)
{
	struct host_buf *b = data;
	b->width = w;
	b->height = h;
	b->format = format;
	b->n_planes = n;
	b->ready = true;
}
static void hb_failed(void *data, struct minis_android_buffer_v1 *o, const char *reason)
{
	struct host_buf *b = data;
	WARN("host buffer failed: %s\n", reason);
	b->failed = true;
}
static const struct minis_android_buffer_v1_listener hb_listener = { hb_plane, hb_ready, hb_failed };

static bool host_alloc(struct host_buf *b, uint32_t w, uint32_t h, uint32_t format, bool linear)
{
	memset(b, 0, sizeof(*b));
	b->fd = -1;
	pthread_mutex_lock(&host.lock);
	bool ok = host_connect();
	if (ok) {
		b->obj = minis_android_buffer_pool_v1_allocate(
			host.pool, w, h, format,
			MINIS_ANDROID_BUFFER_POOL_V1_FLAGS_SCANOUT | (linear ? MINIS_ANDROID_BUFFER_POOL_V1_FLAGS_LINEAR : 0));
		minis_android_buffer_v1_add_listener(b->obj, &hb_listener, b);
		while (!b->ready && !b->failed)
			if (wl_display_roundtrip_queue(host.dpy, host.queue) < 0)
				break;
		ok = b->ready && b->n_planes == 1 && b->fd >= 0;
	}
	pthread_mutex_unlock(&host.lock);
	return ok;
}

static void host_free(struct host_buf *b)
{
	if (b->fd >= 0)
		close(b->fd);
	b->fd = -1;
	if (b->obj) {
		pthread_mutex_lock(&host.lock);
		minis_android_buffer_v1_destroy(b->obj);
		wl_display_flush(host.dpy);
		pthread_mutex_unlock(&host.lock);
		b->obj = NULL;
	}
}

/* ------------------------------------------------------------ swapchain */

#define SWAPCHAIN_MAGIC 0x6d73776bu /* 'mswk' */

struct image {
	VkImage image;
	VkDeviceMemory mem;
	struct host_buf hb;
	struct wl_buffer *wlbuf;
	bool busy;     /* the compositor holds it */
	bool acquired; /* the app holds it */
};

struct swapchain {
	uint32_t magic;
	struct dev *dev;
	struct wl_display *dpy;
	struct wl_event_queue *queue;
	struct wl_surface *surface; /* wrapper of the app's surface, on our queue */
	struct zwp_linux_dmabuf_v1 *dmabuf;
	struct wl_callback *frame;
	uint64_t frame_asked_ms; /* when [frame] was requested */
	VkPresentModeKHR mode;
	VkExtent2D extent;
	uint32_t drm_format;
	uint32_t n;
	struct image images[MAX_IMAGES];
	VkFence fence;
	bool retired;
	pthread_mutex_t lock;
	/* compositor formats seen on our linux-dmabuf binding */
	bool fmt_linear, fmt_compressed;
};

#define MAX_SWAPCHAINS 64
static struct swapchain *known_swapchains[MAX_SWAPCHAINS];

/* Handles from the driver are opaque numbers; ours point to our struct.
 * They are kept in a list so a foreign handle is never dereferenced. */
static bool swapchain_known(struct swapchain *sc)
{
	bool found = false;
	pthread_mutex_lock(&global_lock);
	for (int i = 0; i < MAX_SWAPCHAINS; i++)
		if (known_swapchains[i] == sc)
			found = true;
	pthread_mutex_unlock(&global_lock);
	return found && sc->magic == SWAPCHAIN_MAGIC;
}

static struct swapchain *our_swapchain(VkSwapchainKHR h)
{
	struct swapchain *sc = (struct swapchain *)(uintptr_t)h;
	return (h && swapchain_known(sc)) ? sc : NULL;
}

static bool swapchain_register(struct swapchain *sc, bool add)
{
	bool ok = false;
	pthread_mutex_lock(&global_lock);
	for (int i = 0; i < MAX_SWAPCHAINS && !ok; i++) {
		if (add && !known_swapchains[i]) {
			known_swapchains[i] = sc;
			ok = true;
		} else if (!add && known_swapchains[i] == sc) {
			known_swapchains[i] = NULL;
			ok = true;
		}
	}
	pthread_mutex_unlock(&global_lock);
	return ok;
}

/* Dispatch events of our queue, waiting at most timeout_ms (-1 = forever).
 * Safe while the app reads the same display on other threads. */
static int dispatch_queue_timeout(struct wl_display *dpy, struct wl_event_queue *q, int timeout_ms)
{
	if (wl_display_prepare_read_queue(dpy, q) != 0)
		return wl_display_dispatch_queue_pending(dpy, q);
	wl_display_flush(dpy);
	struct pollfd pfd = { .fd = wl_display_get_fd(dpy), .events = POLLIN };
	int r = poll(&pfd, 1, timeout_ms);
	if (r > 0) {
		if (wl_display_read_events(dpy) < 0)
			return -1;
	} else {
		wl_display_cancel_read(dpy);
		if (r < 0 && errno != EINTR)
			return -1;
	}
	return wl_display_dispatch_queue_pending(dpy, q);
}

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void dmabuf_format(void *data, struct zwp_linux_dmabuf_v1 *d, uint32_t format) {}
static void dmabuf_modifier(void *data, struct zwp_linux_dmabuf_v1 *d, uint32_t format, uint32_t hi, uint32_t lo)
{
	struct swapchain *sc = data;
	uint64_t mod = ((uint64_t)hi << 32) | lo;
	if (format != sc->drm_format)
		return;
	if (mod == MOD_LINEAR)
		sc->fmt_linear = true;
	else if (mod == MOD_QCOM_COMPRESSED)
		sc->fmt_compressed = true;
}
static const struct zwp_linux_dmabuf_v1_listener dmabuf_listener = { dmabuf_format, dmabuf_modifier };

static void reg_global(void *data, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
	struct swapchain *sc = data;
	if (!strcmp(iface, zwp_linux_dmabuf_v1_interface.name) && ver >= 3) {
		sc->dmabuf = wl_registry_bind(r, name, &zwp_linux_dmabuf_v1_interface, 3);
		zwp_linux_dmabuf_v1_add_listener(sc->dmabuf, &dmabuf_listener, sc);
	}
}
static void reg_global_remove(void *data, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener reg_listener = { reg_global, reg_global_remove };

static void buffer_release(void *data, struct wl_buffer *b)
{
	((struct image *)data)->busy = false;
}
static const struct wl_buffer_listener buffer_listener = { buffer_release };

static void frame_done(void *data, struct wl_callback *cb, uint32_t t)
{
	struct swapchain *sc = data;
	if (sc->frame == cb)
		sc->frame = NULL;
	wl_callback_destroy(cb);
}
static const struct wl_callback_listener frame_listener = { frame_done };

static uint32_t drm_format_for(VkFormat f, bool opaque, bool *ok)
{
	*ok = true;
	switch (f) {
	case VK_FORMAT_B8G8R8A8_UNORM:
	case VK_FORMAT_B8G8R8A8_SRGB:
		return opaque ? DRM_FORMAT_XRGB8888 : DRM_FORMAT_ARGB8888;
	case VK_FORMAT_R8G8B8A8_UNORM:
	case VK_FORMAT_R8G8B8A8_SRGB:
		return opaque ? DRM_FORMAT_XBGR8888 : DRM_FORMAT_ABGR8888;
	default:
		*ok = false;
		return 0;
	}
}

static int find_memtype(struct dev *d, uint32_t bits)
{
	for (uint32_t i = 0; i < d->memprops.memoryTypeCount; i++)
		if (bits & (1u << i))
			return (int)i;
	return -1;
}

static bool import_image(struct dev *d, const VkSwapchainCreateInfoKHR *ci, struct image *im)
{
	VkSubresourceLayout plane = { .offset = im->hb.offset, .rowPitch = im->hb.stride };
	VkImageDrmFormatModifierExplicitCreateInfoEXT mod = {
		.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
		.drmFormatModifier = im->hb.modifier,
		.drmFormatModifierPlaneCount = 1,
		.pPlaneLayouts = &plane,
	};
	VkExternalMemoryImageCreateInfo ext = {
		.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
		.pNext = d->has_modifier_ext ? &mod : NULL,
		.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
	};
	if (!d->has_modifier_ext && im->hb.modifier != MOD_LINEAR) {
		DBG("modifier 0x%llx without VK_EXT_image_drm_format_modifier\n", (unsigned long long)im->hb.modifier);
		return false;
	}
	VkImageCreateInfo ici = {
		.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
		.pNext = &ext,
		.flags = ci->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0,
		.imageType = VK_IMAGE_TYPE_2D,
		.format = ci->imageFormat,
		.extent = { ci->imageExtent.width, ci->imageExtent.height, 1 },
		.mipLevels = 1,
		.arrayLayers = ci->imageArrayLayers,
		.samples = VK_SAMPLE_COUNT_1_BIT,
		.tiling = d->has_modifier_ext ? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT : VK_IMAGE_TILING_LINEAR,
		.usage = ci->imageUsage,
		.sharingMode = ci->imageSharingMode,
		.queueFamilyIndexCount = ci->queueFamilyIndexCount,
		.pQueueFamilyIndices = ci->pQueueFamilyIndices,
		.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	};
	if (d->CreateImage(d->device, &ici, NULL, &im->image) != VK_SUCCESS) {
		DBG("vkCreateImage failed for modifier 0x%llx\n", (unsigned long long)im->hb.modifier);
		return false;
	}
	if (!d->has_modifier_ext) {
		VkImageSubresource sub = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT };
		VkSubresourceLayout lay;
		d->GetImageSubresourceLayout(d->device, im->image, &sub, &lay);
		if (lay.rowPitch != im->hb.stride || im->hb.offset) {
			DBG("linear row pitch %llu != host stride %u\n", (unsigned long long)lay.rowPitch, im->hb.stride);
			return false;
		}
	}
	VkMemoryFdPropertiesKHR fdp = { .sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR };
	if (d->GetMemoryFdPropertiesKHR(d->device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, im->hb.fd, &fdp) !=
	    VK_SUCCESS) {
		DBG("vkGetMemoryFdPropertiesKHR refused the dma-buf\n");
		return false;
	}
	VkMemoryRequirements req;
	d->GetImageMemoryRequirements(d->device, im->image, &req);
	int mt = find_memtype(d, req.memoryTypeBits & fdp.memoryTypeBits);
	if (mt < 0) {
		DBG("no memory type (image 0x%x, dma-buf 0x%x)\n", req.memoryTypeBits, fdp.memoryTypeBits);
		return false;
	}
	int fd = dup(im->hb.fd);
	VkMemoryDedicatedAllocateInfo ded = { .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = im->image };
	VkImportMemoryFdInfoKHR imp = {
		.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
		.pNext = &ded,
		.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
		.fd = fd,
	};
	off_t size = lseek(im->hb.fd, 0, SEEK_END);
	VkMemoryAllocateInfo mai = {
		.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		.pNext = &imp,
		.allocationSize = size > 0 && (VkDeviceSize)size > req.size ? (VkDeviceSize)size : req.size,
		.memoryTypeIndex = (uint32_t)mt,
	};
	if (d->AllocateMemory(d->device, &mai, NULL, &im->mem) != VK_SUCCESS) {
		DBG("importing the dma-buf memory failed\n");
		close(fd);
		return false;
	}
	return d->BindImageMemory(d->device, im->image, im->mem, 0) == VK_SUCCESS;
}

static void swapchain_free(struct swapchain *sc)
{
	struct dev *d = sc->dev;
	if (d->DeviceWaitIdle)
		d->DeviceWaitIdle(d->device);
	for (uint32_t i = 0; i < MAX_IMAGES; i++) {
		struct image *im = &sc->images[i];
		if (im->wlbuf)
			wl_buffer_destroy(im->wlbuf);
		if (im->image)
			d->DestroyImage(d->device, im->image, NULL);
		if (im->mem)
			d->FreeMemory(d->device, im->mem, NULL);
		host_free(&im->hb);
	}
	if (sc->fence)
		d->DestroyFence(d->device, sc->fence, NULL);
	if (sc->frame)
		wl_callback_destroy(sc->frame);
	if (sc->dmabuf)
		zwp_linux_dmabuf_v1_destroy(sc->dmabuf);
	if (sc->surface)
		wl_proxy_wrapper_destroy(sc->surface);
	if (sc->dpy)
		wl_display_flush(sc->dpy);
	if (sc->queue)
		wl_event_queue_destroy(sc->queue);
	pthread_mutex_destroy(&sc->lock);
	sc->magic = 0;
	free(sc);
}

/* Build our swapchain; NULL means "let the driver do it". */
static struct swapchain *swapchain_create(struct dev *d, const VkSwapchainCreateInfoKHR *ci)
{
	struct surface_rec *rec = find_surface(ci->surface);
	if (!rec || !d->usable)
		return NULL;
	bool fmt_ok;
	bool opaque = ci->compositeAlpha == VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
	uint32_t wl_format = drm_format_for(ci->imageFormat, opaque, &fmt_ok);
	if (!fmt_ok || ci->imageArrayLayers != 1) {
		DBG("format %d / %u layers not handled; driver WSI\n", ci->imageFormat, ci->imageArrayLayers);
		return NULL;
	}
	uint32_t alloc_format = drm_format_for(ci->imageFormat, false, &fmt_ok);

	struct swapchain *sc = calloc(1, sizeof(*sc));
	if (!sc)
		return NULL;
	sc->magic = SWAPCHAIN_MAGIC;
	sc->dev = d;
	sc->dpy = rec->display;
	sc->mode = ci->presentMode;
	sc->extent = ci->imageExtent;
	sc->drm_format = wl_format;
	pthread_mutex_init(&sc->lock, NULL);

	/* Our own queue on the app's display: the compositor's linux-dmabuf,
	 * buffer releases and frame callbacks. */
	sc->queue = wl_display_create_queue(sc->dpy);
	struct wl_display *wdpy = wl_proxy_create_wrapper(sc->dpy);
	wl_proxy_set_queue((struct wl_proxy *)wdpy, sc->queue);
	struct wl_registry *reg = wl_display_get_registry(wdpy);
	wl_proxy_wrapper_destroy(wdpy);
	wl_registry_add_listener(reg, &reg_listener, sc);
	wl_display_roundtrip_queue(sc->dpy, sc->queue);
	if (sc->dmabuf)
		wl_display_roundtrip_queue(sc->dpy, sc->queue); /* format/modifier events */
	wl_registry_destroy(reg);
	if (!sc->dmabuf || (!sc->fmt_linear && !sc->fmt_compressed)) {
		DBG("compositor has no usable linux-dmabuf (bound %d, linear %d); driver WSI\n", !!sc->dmabuf,
		    sc->fmt_linear);
		goto fallback;
	}
	sc->surface = wl_proxy_create_wrapper(rec->wl_surface);
	wl_proxy_set_queue((struct wl_proxy *)sc->surface, sc->queue);

	uint32_t want = ci->minImageCount < 3 ? 3 : ci->minImageCount;
	if (want > MAX_IMAGES)
		want = MAX_IMAGES;
	bool linear = !sc->fmt_compressed || !d->has_modifier_ext;
	for (uint32_t i = 0; i < want; i++) {
		struct image *im = &sc->images[i];
		if (!host_alloc(&im->hb, ci->imageExtent.width, ci->imageExtent.height, alloc_format, linear)) {
			DBG("host allocation failed; driver WSI\n");
			goto fallback;
		}
		if (!import_image(d, ci, im)) {
			WARN("could not import a host buffer (modifier 0x%llx); using the driver's WSI\n",
			     (unsigned long long)im->hb.modifier);
			goto fallback;
		}
		struct zwp_linux_buffer_params_v1 *p = zwp_linux_dmabuf_v1_create_params(sc->dmabuf);
		zwp_linux_buffer_params_v1_add(p, im->hb.fd, 0, im->hb.offset, im->hb.stride,
					       (uint32_t)(im->hb.modifier >> 32), (uint32_t)im->hb.modifier);
		im->wlbuf = zwp_linux_buffer_params_v1_create_immed(p, (int32_t)ci->imageExtent.width,
								    (int32_t)ci->imageExtent.height, wl_format, 0);
		zwp_linux_buffer_params_v1_destroy(p);
		wl_buffer_add_listener(im->wlbuf, &buffer_listener, im);
		sc->n++;
	}
	if (wl_display_roundtrip_queue(sc->dpy, sc->queue) < 0) {
		WARN("protocol error while creating buffers\n");
		goto fallback;
	}
	VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
	d->CreateFence(d->device, &fci, NULL, &sc->fence);
	DBG("swapchain %ux%u, %u host buffers, modifier 0x%llx\n", ci->imageExtent.width, ci->imageExtent.height,
	    sc->n, (unsigned long long)sc->images[0].hb.modifier);
	return sc;

fallback:
	swapchain_free(sc);
	return NULL;
}

/* Signal the app's acquire semaphore/fence without GPU work. */
static VkResult signal_acquire(struct dev *d, VkSemaphore sem, VkFence fence)
{
	bool sem_done = sem == VK_NULL_HANDLE, fence_done = fence == VK_NULL_HANDLE;
	if (!sem_done && d->sem_fd && d->ImportSemaphoreFdKHR) {
		VkImportSemaphoreFdInfoKHR info = {
			.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
			.semaphore = sem,
			.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
			.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
			.fd = -1, /* already signalled */
		};
		sem_done = d->ImportSemaphoreFdKHR(d->device, &info) == VK_SUCCESS;
	}
	if (!fence_done && d->fence_fd && d->ImportFenceFdKHR) {
		VkImportFenceFdInfoKHR info = {
			.sType = VK_STRUCTURE_TYPE_IMPORT_FENCE_FD_INFO_KHR,
			.fence = fence,
			.flags = VK_FENCE_IMPORT_TEMPORARY_BIT,
			.handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT,
			.fd = -1,
		};
		fence_done = d->ImportFenceFdKHR(d->device, &info) == VK_SUCCESS;
	}
	if (sem_done && fence_done)
		return VK_SUCCESS;
	if (!d->any_queue)
		return VK_ERROR_DEVICE_LOST;
	VkSubmitInfo si = {
		.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
		.signalSemaphoreCount = sem_done ? 0 : 1,
		.pSignalSemaphores = sem_done ? NULL : &sem,
	};
	pthread_mutex_lock(&d->lock);
	VkResult r = d->QueueSubmit(d->any_queue, 1, &si, fence_done ? VK_NULL_HANDLE : fence);
	pthread_mutex_unlock(&d->lock);
	return r;
}

/* ------------------------------------------------------------ entry points */

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR *ci,
							     const VkAllocationCallbacks *alloc, VkSwapchainKHR *out)
{
	struct dev *d = find_dev(device);
	struct swapchain *old = our_swapchain(ci->oldSwapchain);
	if (old)
		old->retired = true;
	struct swapchain *sc = swapchain_create(d, ci);
	if (sc && swapchain_register(sc, true)) {
		*out = (VkSwapchainKHR)(uintptr_t)sc;
		return VK_SUCCESS;
	}
	if (sc)
		swapchain_free(sc);
	VkSwapchainCreateInfoKHR copy = *ci;
	if (old)
		copy.oldSwapchain = VK_NULL_HANDLE; /* the driver never saw ours */
	return d->CreateSwapchainKHR(device, &copy, alloc, out);
}

static VKAPI_ATTR void VKAPI_CALL layer_DestroySwapchainKHR(VkDevice device, VkSwapchainKHR h,
							  const VkAllocationCallbacks *alloc)
{
	struct dev *d = find_dev(device);
	struct swapchain *sc = our_swapchain(h);
	if (sc) {
		swapchain_register(sc, false);
		swapchain_free(sc);
		return;
	}
	d->DestroySwapchainKHR(device, h, alloc);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_GetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR h, uint32_t *count,
								VkImage *images)
{
	struct dev *d = find_dev(device);
	struct swapchain *sc = our_swapchain(h);
	if (!sc)
		return d->GetSwapchainImagesKHR(device, h, count, images);
	if (!images) {
		*count = sc->n;
		return VK_SUCCESS;
	}
	uint32_t n = *count < sc->n ? *count : sc->n;
	for (uint32_t i = 0; i < n; i++)
		images[i] = sc->images[i].image;
	*count = n;
	return n < sc->n ? VK_INCOMPLETE : VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_AcquireNextImageKHR(VkDevice device, VkSwapchainKHR h, uint64_t timeout,
							      VkSemaphore sem, VkFence fence, uint32_t *index)
{
	struct dev *d = find_dev(device);
	struct swapchain *sc = our_swapchain(h);
	if (!sc)
		return d->AcquireNextImageKHR(device, h, timeout, sem, fence, index);
	if (sc->retired)
		return VK_ERROR_OUT_OF_DATE_KHR;
	uint64_t deadline = timeout == UINT64_MAX ? UINT64_MAX : now_ms() + timeout / 1000000;
	pthread_mutex_lock(&sc->lock);
	for (;;) {
		for (uint32_t i = 0; i < sc->n; i++) {
			struct image *im = &sc->images[i];
			if (!im->busy && !im->acquired) {
				im->acquired = true;
				*index = i;
				pthread_mutex_unlock(&sc->lock);
				return signal_acquire(d, sem, fence);
			}
		}
		uint64_t t = now_ms();
		if (deadline != UINT64_MAX && t >= deadline) {
			pthread_mutex_unlock(&sc->lock);
			return timeout == 0 ? VK_NOT_READY : VK_TIMEOUT;
		}
		int wait = deadline == UINT64_MAX ? 100 : (int)(deadline - t);
		if (dispatch_queue_timeout(sc->dpy, sc->queue, wait > 100 ? 100 : wait) < 0) {
			pthread_mutex_unlock(&sc->lock);
			return VK_ERROR_SURFACE_LOST_KHR;
		}
	}
}

static VkResult present_one(struct dev *d, VkQueue queue, struct swapchain *sc, uint32_t index,
			    const VkPresentInfoKHR *pi, bool *waited)
{
	if (index >= sc->n || !sc->images[index].acquired)
		return VK_ERROR_OUT_OF_DATE_KHR;
	/* Wait for the app's rendering: an empty batch that waits on its
	 * semaphores and signals our fence, then a CPU wait (once per present). */
	if (!*waited) {
		VkPipelineStageFlags stages[16];
		uint32_t nw = pi->waitSemaphoreCount < 16 ? pi->waitSemaphoreCount : 16;
		for (uint32_t i = 0; i < nw; i++)
			stages[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
		VkSubmitInfo si = {
			.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
			.waitSemaphoreCount = nw,
			.pWaitSemaphores = pi->pWaitSemaphores,
			.pWaitDstStageMask = stages,
		};
		VkResult r = d->QueueSubmit(queue, 1, &si, sc->fence);
		if (r != VK_SUCCESS)
			return r;
		d->WaitForFences(d->device, 1, &sc->fence, VK_TRUE, UINT64_MAX);
		d->ResetFences(d->device, 1, &sc->fence);
		*waited = true;
	}
	pthread_mutex_lock(&sc->lock);
	/* FIFO: one frame per compositor frame callback, bounded so a hidden
	 * window does not freeze the app. The host holds frame callbacks while
	 * the desktop is not on screen; a callback outstanding for over 100 ms
	 * means that, and then every mode waits up to a second, so a game or
	 * vkcube left running behind another screen draws about one frame a
	 * second instead of ten (or as fast as it can, in MAILBOX/IMMEDIATE),
	 * which kept the GPU and the CPU busy in the background. */
	if (sc->frame) {
		bool fifo = sc->mode == VK_PRESENT_MODE_FIFO_KHR || sc->mode == VK_PRESENT_MODE_FIFO_RELAXED_KHR;
		uint64_t now = now_ms();
		bool hidden = now - sc->frame_asked_ms >= 100;
		if (fifo || hidden) {
			uint64_t until = now + (hidden ? 1000 : 100);
			for (uint64_t t = now; sc->frame && t < until; t = now_ms())
				if (dispatch_queue_timeout(sc->dpy, sc->queue, (int)(until - t)) < 0)
					break;
		}
	}
	struct image *im = &sc->images[index];
	im->acquired = false;
	im->busy = true;
	wl_surface_attach(sc->surface, im->wlbuf, 0, 0);
	wl_surface_damage_buffer(sc->surface, 0, 0, INT32_MAX, INT32_MAX);
	if (!sc->frame) {
		sc->frame = wl_surface_frame(sc->surface);
		sc->frame_asked_ms = now_ms();
		wl_callback_add_listener(sc->frame, &frame_listener, sc);
	}
	wl_surface_commit(sc->surface);
	wl_display_flush(sc->dpy);
	pthread_mutex_unlock(&sc->lock);
	return sc->retired ? VK_SUBOPTIMAL_KHR : VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR *pi)
{
	struct dev *d = find_dev(queue);
	bool any_ours = false;
	for (uint32_t i = 0; i < pi->swapchainCount; i++)
		if (our_swapchain(pi->pSwapchains[i]))
			any_ours = true;
	if (!any_ours)
		return d->QueuePresentKHR(queue, pi);

	VkResult final = VK_SUCCESS;
	bool waited = false;
	for (uint32_t i = 0; i < pi->swapchainCount; i++) {
		struct swapchain *sc = our_swapchain(pi->pSwapchains[i]);
		VkResult r;
		if (sc) {
			r = present_one(d, queue, sc, pi->pImageIndices[i], pi, &waited);
		} else {
			/* Mixed present: the driver's swapchain gets its own call. */
			VkPresentInfoKHR one = *pi;
			one.swapchainCount = 1;
			one.pSwapchains = &pi->pSwapchains[i];
			one.pImageIndices = &pi->pImageIndices[i];
			one.pResults = NULL;
			if (waited) {
				one.waitSemaphoreCount = 0;
				one.pWaitSemaphores = NULL;
			}
			r = d->QueuePresentKHR(queue, &one);
			waited = true;
		}
		if (pi->pResults)
			pi->pResults[i] = r;
		if (r < 0 || (final == VK_SUCCESS && r != VK_SUCCESS))
			final = r;
	}
	return final;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateWaylandSurfaceKHR(VkInstance instance,
								  const VkWaylandSurfaceCreateInfoKHR *ci,
								  const VkAllocationCallbacks *alloc,
								  VkSurfaceKHR *out)
{
	struct inst *in = find_inst(instance);
	VkResult r = in->CreateWaylandSurfaceKHR(instance, ci, alloc, out);
	if (r == VK_SUCCESS) {
		struct surface_rec *rec = calloc(1, sizeof(*rec));
		if (rec) {
			rec->surface = *out;
			rec->display = ci->display;
			rec->wl_surface = ci->surface;
			pthread_mutex_lock(&global_lock);
			rec->next = surfaces;
			surfaces = rec;
			pthread_mutex_unlock(&global_lock);
		}
	}
	return r;
}

static VKAPI_ATTR void VKAPI_CALL layer_DestroySurfaceKHR(VkInstance instance, VkSurfaceKHR s,
							const VkAllocationCallbacks *alloc)
{
	struct inst *in = find_inst(instance);
	pthread_mutex_lock(&global_lock);
	for (struct surface_rec **p = &surfaces; *p; p = &(*p)->next)
		if ((*p)->surface == s) {
			struct surface_rec *dead = *p;
			*p = dead->next;
			free(dead);
			break;
		}
	pthread_mutex_unlock(&global_lock);
	if (in->DestroySurfaceKHR)
		in->DestroySurfaceKHR(instance, s, alloc);
}

/*
 * Surface formats. The driver lists what the compositor takes, which can
 * put formats first that our swapchains cannot make (vkcube picks the
 * first it likes, and with labwc that is R16G16B16A16_SFLOAT). On a Wayland
 * surface we know, only the 8-bit RGBA/BGRA formats are listed, so the
 * app picks one this layer handles. If the driver lists none of them, its
 * own list is returned unchanged.
 */
static bool format_handled(VkFormat f)
{
	bool ok;
	drm_format_for(f, false, &ok);
	return ok;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_GetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice phys,
									     VkSurfaceKHR surface, uint32_t *count,
									     VkSurfaceFormatKHR *out)
{
	struct inst *in = find_inst(phys);
	if (!in || !in->GetPhysicalDeviceSurfaceFormatsKHR)
		return VK_ERROR_INITIALIZATION_FAILED;
	if (!find_surface(surface))
		return in->GetPhysicalDeviceSurfaceFormatsKHR(phys, surface, count, out);
	uint32_t n = 0;
	VkResult r = in->GetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &n, NULL);
	if (r < 0 || n == 0)
		return in->GetPhysicalDeviceSurfaceFormatsKHR(phys, surface, count, out);
	VkSurfaceFormatKHR *all = calloc(n, sizeof(*all));
	if (!all)
		return VK_ERROR_OUT_OF_HOST_MEMORY;
	r = in->GetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &n, all);
	if (r < 0) {
		free(all);
		return r;
	}
	uint32_t kept = 0;
	for (uint32_t i = 0; i < n; i++)
		if (format_handled(all[i].format))
			all[kept++] = all[i];
	if (kept == 0) {
		free(all);
		return in->GetPhysicalDeviceSurfaceFormatsKHR(phys, surface, count, out);
	}
	if (kept < n)
		DBG("surface formats: %u of %u listed (the ones host buffers can hold)\n", kept, n);
	if (!out) {
		*count = kept;
		free(all);
		return VK_SUCCESS;
	}
	uint32_t w = *count < kept ? *count : kept;
	memcpy(out, all, w * sizeof(*out));
	*count = w;
	free(all);
	return w < kept ? VK_INCOMPLETE : VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_GetPhysicalDeviceSurfaceFormats2KHR(
	VkPhysicalDevice phys, const VkPhysicalDeviceSurfaceInfo2KHR *info, uint32_t *count, VkSurfaceFormat2KHR *out)
{
	struct inst *in = find_inst(phys);
	if (!in || !in->GetPhysicalDeviceSurfaceFormats2KHR)
		return VK_ERROR_INITIALIZATION_FAILED;
	/* only plain queries; anything chained on the surface info goes to the driver as it is */
	if (!info || info->pNext || !find_surface(info->surface))
		return in->GetPhysicalDeviceSurfaceFormats2KHR(phys, info, count, out);
	uint32_t n = 0;
	VkResult r = in->GetPhysicalDeviceSurfaceFormats2KHR(phys, info, &n, NULL);
	if (r < 0 || n == 0)
		return in->GetPhysicalDeviceSurfaceFormats2KHR(phys, info, count, out);
	VkSurfaceFormat2KHR *all = calloc(n, sizeof(*all));
	if (!all)
		return VK_ERROR_OUT_OF_HOST_MEMORY;
	for (uint32_t i = 0; i < n; i++)
		all[i].sType = VK_STRUCTURE_TYPE_SURFACE_FORMAT_2_KHR;
	r = in->GetPhysicalDeviceSurfaceFormats2KHR(phys, info, &n, all);
	if (r < 0) {
		free(all);
		return r;
	}
	uint32_t kept = 0;
	for (uint32_t i = 0; i < n; i++)
		if (format_handled(all[i].surfaceFormat.format))
			all[kept++] = all[i];
	if (kept == 0) {
		free(all);
		return in->GetPhysicalDeviceSurfaceFormats2KHR(phys, info, count, out);
	}
	if (!out) {
		*count = kept;
		free(all);
		return VK_SUCCESS;
	}
	uint32_t w = *count < kept ? *count : kept;
	for (uint32_t i = 0; i < w; i++)
		out[i].surfaceFormat = all[i].surfaceFormat; /* keep the app's sType and pNext */
	*count = w;
	free(all);
	return w < kept ? VK_INCOMPLETE : VK_SUCCESS;
}

/* ------------------------------------------------------------ instance and device */

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateInstance(const VkInstanceCreateInfo *ci,
							 const VkAllocationCallbacks *alloc, VkInstance *out)
{
	VkLayerInstanceCreateInfo *link = (VkLayerInstanceCreateInfo *)ci->pNext;
	while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO &&
			 link->function == VK_LAYER_LINK_INFO))
		link = (VkLayerInstanceCreateInfo *)link->pNext;
	if (!link)
		return VK_ERROR_INITIALIZATION_FAILED;
	PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
	link->u.pLayerInfo = link->u.pLayerInfo->pNext;
	PFN_vkCreateInstance create = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
	VkResult r = create(ci, alloc, out);
	if (r != VK_SUCCESS)
		return r;
	debug = getenv("MINIS_VK_WSI_DEBUG") && !strcmp(getenv("MINIS_VK_WSI_DEBUG"), "1");
	struct inst *in = calloc(1, sizeof(*in));
	in->key = dispatch_key(*out);
	in->instance = *out;
	in->gipa = gipa;
	in->DestroyInstance = (PFN_vkDestroyInstance)gipa(*out, "vkDestroyInstance");
	in->EnumerateDeviceExtensionProperties =
		(PFN_vkEnumerateDeviceExtensionProperties)gipa(*out, "vkEnumerateDeviceExtensionProperties");
	in->CreateWaylandSurfaceKHR = (PFN_vkCreateWaylandSurfaceKHR)gipa(*out, "vkCreateWaylandSurfaceKHR");
	in->DestroySurfaceKHR = (PFN_vkDestroySurfaceKHR)gipa(*out, "vkDestroySurfaceKHR");
	in->GetPhysicalDeviceMemoryProperties =
		(PFN_vkGetPhysicalDeviceMemoryProperties)gipa(*out, "vkGetPhysicalDeviceMemoryProperties");
	in->GetPhysicalDeviceSurfaceFormatsKHR =
		(PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)gipa(*out, "vkGetPhysicalDeviceSurfaceFormatsKHR");
	in->GetPhysicalDeviceSurfaceFormats2KHR =
		(PFN_vkGetPhysicalDeviceSurfaceFormats2KHR)gipa(*out, "vkGetPhysicalDeviceSurfaceFormats2KHR");
	pthread_mutex_lock(&global_lock);
	in->next = instances;
	instances = in;
	pthread_mutex_unlock(&global_lock);
	DBG("active on instance %p\n", (void *)*out);
	return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL layer_DestroyInstance(VkInstance instance, const VkAllocationCallbacks *alloc)
{
	struct inst *in = find_inst(instance);
	if (!in)
		return;
	PFN_vkDestroyInstance destroy = in->DestroyInstance;
	pthread_mutex_lock(&global_lock);
	for (struct inst **p = &instances; *p; p = &(*p)->next)
		if (*p == in) {
			*p = in->next;
			break;
		}
	pthread_mutex_unlock(&global_lock);
	free(in);
	destroy(instance, alloc);
}

static bool ext_supported(const VkExtensionProperties *e, uint32_t n, const char *name)
{
	for (uint32_t i = 0; i < n; i++)
		if (!strcmp(e[i].extensionName, name))
			return true;
	return false;
}

static bool ext_requested(const VkDeviceCreateInfo *ci, const char *name)
{
	for (uint32_t i = 0; i < ci->enabledExtensionCount; i++)
		if (!strcmp(ci->ppEnabledExtensionNames[i], name))
			return true;
	return false;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo *ci,
						       const VkAllocationCallbacks *alloc, VkDevice *out)
{
	struct inst *in = find_inst(phys);
	VkLayerDeviceCreateInfo *link = (VkLayerDeviceCreateInfo *)ci->pNext;
	while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && link->function == VK_LAYER_LINK_INFO))
		link = (VkLayerDeviceCreateInfo *)link->pNext;
	if (!link || !in)
		return VK_ERROR_INITIALIZATION_FAILED;
	PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
	PFN_vkGetDeviceProcAddr gdpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
	link->u.pLayerInfo = link->u.pLayerInfo->pNext;
	PFN_vkCreateDevice create = (PFN_vkCreateDevice)gipa(in->instance, "vkCreateDevice");
	PFN_vkSetDeviceLoaderData set_loader_data = NULL;
	for (VkLayerDeviceCreateInfo *c = (VkLayerDeviceCreateInfo *)ci->pNext; c; c = (VkLayerDeviceCreateInfo *)c->pNext)
		if (c->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && c->function == VK_LOADER_DATA_CALLBACK)
			set_loader_data = c->u.pfnSetDeviceLoaderData;

	/* Add the extensions the layer needs, when the device has them and the
	 * app uses swapchains at all. */
	uint32_t ne = 0;
	in->EnumerateDeviceExtensionProperties(phys, NULL, &ne, NULL);
	VkExtensionProperties *ext = calloc(ne ? ne : 1, sizeof(*ext));
	in->EnumerateDeviceExtensionProperties(phys, NULL, &ne, ext);
	static const char *const needed[] = {
		VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
		VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
	};
	static const char *const optional[] = {
		VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
		VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME,
		VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
		VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME,
	};
	bool wants_swapchain = ext_requested(ci, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
	bool usable = wants_swapchain;
	for (size_t i = 0; i < sizeof(needed) / sizeof(*needed); i++)
		usable = usable && ext_supported(ext, ne, needed[i]);
	const char **names = calloc(ci->enabledExtensionCount + 8, sizeof(*names));
	uint32_t nn = 0;
	for (uint32_t i = 0; i < ci->enabledExtensionCount; i++)
		names[nn++] = ci->ppEnabledExtensionNames[i];
	bool enabled_opt[4] = { 0 };
	if (usable) {
		for (size_t i = 0; i < sizeof(needed) / sizeof(*needed); i++)
			if (!ext_requested(ci, needed[i]))
				names[nn++] = needed[i];
		for (size_t i = 0; i < sizeof(optional) / sizeof(*optional); i++) {
			if (!ext_supported(ext, ne, optional[i]))
				continue;
			enabled_opt[i] = true;
			if (!ext_requested(ci, optional[i]))
				names[nn++] = optional[i];
		}
	}
	free(ext);
	VkDeviceCreateInfo copy = *ci;
	copy.enabledExtensionCount = nn;
	copy.ppEnabledExtensionNames = names;
	VkResult r = create(phys, &copy, alloc, out);
	if (r != VK_SUCCESS && usable) {
		/* Never break an app: retry exactly as it asked. */
		usable = false;
		r = create(phys, ci, alloc, out);
	}
	free(names);
	if (r != VK_SUCCESS)
		return r;

	struct dev *d = calloc(1, sizeof(*d));
	d->key = dispatch_key(*out);
	d->device = *out;
	d->phys = phys;
	d->inst = in;
	d->gdpa = gdpa;
	d->set_loader_data = set_loader_data;
	d->usable = usable;
	d->has_modifier_ext = usable && enabled_opt[0];
	d->sem_fd = usable && enabled_opt[2];
	d->fence_fd = usable && enabled_opt[3];
	pthread_mutex_init(&d->lock, NULL);
#define L(name) d->name = (PFN_vk##name)gdpa(*out, "vk" #name)
	L(DestroyDevice);
	L(CreateSwapchainKHR);
	L(DestroySwapchainKHR);
	L(GetSwapchainImagesKHR);
	L(AcquireNextImageKHR);
	L(QueuePresentKHR);
	L(CreateImage);
	L(DestroyImage);
	L(GetImageMemoryRequirements);
	L(AllocateMemory);
	L(FreeMemory);
	L(BindImageMemory);
	L(GetMemoryFdPropertiesKHR);
	L(GetImageSubresourceLayout);
	L(QueueSubmit);
	L(CreateFence);
	L(DestroyFence);
	L(WaitForFences);
	L(ResetFences);
	L(ImportSemaphoreFdKHR);
	L(ImportFenceFdKHR);
	L(DeviceWaitIdle);
	L(GetDeviceQueue);
#undef L
	if (!d->GetMemoryFdPropertiesKHR)
		d->usable = false;
	in->GetPhysicalDeviceMemoryProperties(phys, &d->memprops);
	if (ci->queueCreateInfoCount > 0 && d->GetDeviceQueue) {
		d->GetDeviceQueue(*out, ci->pQueueCreateInfos[0].queueFamilyIndex, 0, &d->any_queue);
		/* A queue fetched below the loader needs the loader's dispatch data,
		 * as the loader sets it for queues the app gets. */
		if (d->any_queue && (!set_loader_data || set_loader_data(*out, d->any_queue) != VK_SUCCESS))
			d->any_queue = VK_NULL_HANDLE;
	}
	pthread_mutex_lock(&global_lock);
	d->next = devices;
	devices = d;
	pthread_mutex_unlock(&global_lock);
	DBG("device %p: %s\n", (void *)*out, d->usable ? "host-buffer swapchains on" : "passthrough");
	return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL layer_DestroyDevice(VkDevice device, const VkAllocationCallbacks *alloc)
{
	struct dev *d = find_dev(device);
	if (!d)
		return;
	PFN_vkDestroyDevice destroy = d->DestroyDevice;
	pthread_mutex_lock(&global_lock);
	for (struct dev **p = &devices; *p; p = &(*p)->next)
		if (*p == d) {
			*p = d->next;
			break;
		}
	pthread_mutex_unlock(&global_lock);
	pthread_mutex_destroy(&d->lock);
	free(d);
	destroy(device, alloc);
}

/* ------------------------------------------------------------ proc addr */

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL layer_GetDeviceProcAddr(VkDevice device, const char *name);

static PFN_vkVoidFunction device_intercept(const char *name)
{
#define I(fn) if (!strcmp(name, "vk" #fn)) return (PFN_vkVoidFunction)layer_##fn
	I(GetDeviceProcAddr);
	I(DestroyDevice);
	I(CreateSwapchainKHR);
	I(DestroySwapchainKHR);
	I(GetSwapchainImagesKHR);
	I(AcquireNextImageKHR);
	I(QueuePresentKHR);
#undef I
	return NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL layer_GetDeviceProcAddr(VkDevice device, const char *name)
{
	PFN_vkVoidFunction f = device_intercept(name);
	if (f)
		return f;
	struct dev *d = find_dev(device);
	return d ? d->gdpa(device, name) : NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL layer_GetInstanceProcAddr(VkInstance instance, const char *name)
{
#define I(fn) if (!strcmp(name, "vk" #fn)) return (PFN_vkVoidFunction)layer_##fn
	I(GetInstanceProcAddr);
	I(CreateInstance);
	I(DestroyInstance);
	I(CreateDevice);
	I(CreateWaylandSurfaceKHR);
	I(DestroySurfaceKHR);
	I(GetPhysicalDeviceSurfaceFormatsKHR);
	I(GetPhysicalDeviceSurfaceFormats2KHR);
#undef I
	PFN_vkVoidFunction f = device_intercept(name);
	if (f)
		return f;
	if (!instance)
		return NULL;
	struct inst *in = find_inst(instance);
	return in ? in->gipa(instance, name) : NULL;
}

LAYER_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *v)
{
	if (v->loaderLayerInterfaceVersion < 2)
		return VK_ERROR_INITIALIZATION_FAILED;
	v->loaderLayerInterfaceVersion = 2;
	v->pfnGetInstanceProcAddr = layer_GetInstanceProcAddr;
	v->pfnGetDeviceProcAddr = layer_GetDeviceProcAddr;
	v->pfnGetPhysicalDeviceProcAddr = NULL;
	return VK_SUCCESS;
}

LAYER_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char *name)
{
	return layer_GetInstanceProcAddr(instance, name);
}

LAYER_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char *name)
{
	return layer_GetDeviceProcAddr(device, name);
}
