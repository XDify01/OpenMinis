/* Spikes S1, S2 and S5 from the display plan.
 *
 *   S1  Vulkan works inside the PRoot guest: a GPU driver (Turnip on KGSL on
 *       Adreno phones) is found and a device can be created.
 *   S2  buffers allocated by the Android host (AHardwareBuffer, handed out as
 *       dma-bufs through minis_android_buffer_pool_v1) import into Vulkan
 *       as images, can be rendered to, and show on screen without a copy.
 *   S5  rendering is fenced with a sync_file exported from Vulkan and passed
 *       to the host, which waits on it in the Android SurfaceControl
 *       transaction instead of on the CPU.
 *
 * With --cpu (or when no usable Vulkan device exists) the buffers are
 * filled by the CPU through mmap instead: that still checks the host pool
 * and the zero-copy present path, just without the GPU.
 *
 * Usage: minis-spike-vk [--frames N] [--size WxH] [--cpu] [--no-fence]
 *                       [--device NAME] [--info]
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "common.h"

#include <fcntl.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "linux-dmabuf-v1-client-protocol.h"
#include "minis-android-buffer-pool-v1-client-protocol.h"

#define DRM_FORMAT_ABGR8888 0x34324241u /* 'AB24': bytes R,G,B,A = VK_FORMAT_R8G8B8A8_UNORM */
#define DRM_FORMAT_MOD_LINEAR 0ull
#define NBUF 3
#define MAX_PLANES 4

/* ------------------------------------------------------------------------ */
/* Vulkan                                                                    */

struct vk {
	VkInstance inst;
	VkPhysicalDevice phys;
	VkDevice dev;
	VkQueue queue;
	uint32_t qfam;
	VkCommandPool cmdpool;
	VkPhysicalDeviceMemoryProperties memprops;
	bool has_modifier_ext, has_dmabuf_ext, has_sem_fd, has_foreign_queue;
	PFN_vkGetMemoryFdPropertiesKHR GetMemoryFdPropertiesKHR;
	PFN_vkGetSemaphoreFdKHR GetSemaphoreFdKHR;
	char name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
	VkDriverId driver_id;
};

static bool has_ext(const VkExtensionProperties *e, uint32_t n, const char *name)
{
	for (uint32_t i = 0; i < n; i++)
		if (!strcmp(e[i].extensionName, name))
			return true;
	return false;
}

static const char *driver_name(VkDriverId id)
{
	switch (id) {
	case VK_DRIVER_ID_MESA_TURNIP: return "turnip";
	case VK_DRIVER_ID_QUALCOMM_PROPRIETARY: return "qualcomm-proprietary";
	case VK_DRIVER_ID_MESA_LLVMPIPE: return "llvmpipe";
	case VK_DRIVER_ID_MESA_VENUS: return "venus";
	case VK_DRIVER_ID_MESA_PANVK: return "panvk";
	case VK_DRIVER_ID_ARM_PROPRIETARY: return "arm-proprietary";
	default: return "other";
	}
}

/* S1: instance, device list, pick a device. Returns false when there is no
 * device worth using (none, or only a CPU device). */
static bool vk_init(struct vk *v, const char *want, bool info_only)
{
	VkApplicationInfo app = {
		.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
		.pApplicationName = "minis-spike-vk",
		.apiVersion = VK_API_VERSION_1_1,
	};
	VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
	VkResult r = vkCreateInstance(&ici, NULL, &v->inst);
	if (r != VK_SUCCESS) {
		spike_result("vk_instance", "error %d", r);
		spike_verdict("S1", "FAIL", "vkCreateInstance failed (%d): no ICD found? Check VK_ICD_FILENAMES", r);
		return false;
	}
	uint32_t n = 0;
	vkEnumeratePhysicalDevices(v->inst, &n, NULL);
	spike_result("vk_devices", "%u", n);
	if (n == 0) {
		spike_verdict("S1", "FAIL", "no Vulkan devices");
		return false;
	}
	VkPhysicalDevice devs[16];
	if (n > 16)
		n = 16;
	vkEnumeratePhysicalDevices(v->inst, &n, devs);

	int pick = -1, pick_score = -1;
	for (uint32_t i = 0; i < n; i++) {
		VkPhysicalDeviceDriverProperties drv = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
		VkPhysicalDeviceProperties2 p2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &drv };
		vkGetPhysicalDeviceProperties2(devs[i], &p2);
		VkPhysicalDeviceProperties *p = &p2.properties;
		printf("INFO device %u: %s, driver %s (%s %s), api %u.%u.%u, type %d\n", i, p->deviceName,
		       driver_name(drv.driverID), drv.driverName, drv.driverInfo, VK_VERSION_MAJOR(p->apiVersion),
		       VK_VERSION_MINOR(p->apiVersion), VK_VERSION_PATCH(p->apiVersion), p->deviceType);
		int score = p->deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ? 0 : 1;
		if (drv.driverID == VK_DRIVER_ID_MESA_TURNIP)
			score = 3;
		if (want && strstr(p->deviceName, want))
			score = 10;
		if (score > pick_score) {
			pick = (int)i;
			pick_score = score;
			v->driver_id = drv.driverID;
			snprintf(v->name, sizeof(v->name), "%s", p->deviceName);
		}
	}
	v->phys = devs[pick];
	spike_result("vk_device", "%s", v->name);
	spike_result("vk_driver", "%s", driver_name(v->driver_id));

	uint32_t ne = 0;
	vkEnumerateDeviceExtensionProperties(v->phys, NULL, &ne, NULL);
	VkExtensionProperties *ext = calloc(ne, sizeof(*ext));
	vkEnumerateDeviceExtensionProperties(v->phys, NULL, &ne, ext);
	v->has_dmabuf_ext = has_ext(ext, ne, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME) &&
			    has_ext(ext, ne, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
	v->has_modifier_ext = has_ext(ext, ne, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
	v->has_sem_fd = has_ext(ext, ne, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME);
	v->has_foreign_queue = has_ext(ext, ne, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
	spike_result("vk_ext_dmabuf", "%d", v->has_dmabuf_ext);
	spike_result("vk_ext_drm_modifier", "%d", v->has_modifier_ext);
	spike_result("vk_ext_semaphore_fd", "%d", v->has_sem_fd);

	if (pick_score == 0) {
		spike_verdict("S1", "FAIL", "only a CPU device (%s): the GPU driver did not load in the guest", v->name);
		free(ext);
		return false;
	}

	uint32_t nq = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(v->phys, &nq, NULL);
	VkQueueFamilyProperties qf[16];
	if (nq > 16)
		nq = 16;
	vkGetPhysicalDeviceQueueFamilyProperties(v->phys, &nq, qf);
	v->qfam = UINT32_MAX;
	for (uint32_t i = 0; i < nq; i++)
		if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
			v->qfam = i;
			break;
		}
	if (v->qfam == UINT32_MAX) {
		spike_verdict("S1", "FAIL", "no graphics queue on %s", v->name);
		free(ext);
		return false;
	}

	const char *want_ext[8];
	uint32_t nwe = 0;
	if (v->has_dmabuf_ext) {
		want_ext[nwe++] = VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME;
		want_ext[nwe++] = VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME;
	}
	if (v->has_modifier_ext) {
		want_ext[nwe++] = VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME;
		if (has_ext(ext, ne, VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME))
			want_ext[nwe++] = VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME;
	}
	if (v->has_sem_fd)
		want_ext[nwe++] = VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME;
	if (v->has_foreign_queue)
		want_ext[nwe++] = VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME;
	free(ext);

	float prio = 1.0f;
	VkDeviceQueueCreateInfo qci = {
		.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
		.queueFamilyIndex = v->qfam,
		.queueCount = 1,
		.pQueuePriorities = &prio,
	};
	VkDeviceCreateInfo dci = {
		.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
		.queueCreateInfoCount = 1,
		.pQueueCreateInfos = &qci,
		.enabledExtensionCount = nwe,
		.ppEnabledExtensionNames = want_ext,
	};
	r = vkCreateDevice(v->phys, &dci, NULL, &v->dev);
	if (r != VK_SUCCESS) {
		spike_verdict("S1", "FAIL", "vkCreateDevice on %s failed (%d)", v->name, r);
		return false;
	}
	vkGetDeviceQueue(v->dev, v->qfam, 0, &v->queue);
	vkGetPhysicalDeviceMemoryProperties(v->phys, &v->memprops);
	v->GetMemoryFdPropertiesKHR =
		(PFN_vkGetMemoryFdPropertiesKHR)vkGetDeviceProcAddr(v->dev, "vkGetMemoryFdPropertiesKHR");
	v->GetSemaphoreFdKHR = (PFN_vkGetSemaphoreFdKHR)vkGetDeviceProcAddr(v->dev, "vkGetSemaphoreFdKHR");
	VkCommandPoolCreateInfo cpi = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
		.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
		.queueFamilyIndex = v->qfam,
	};
	vkCreateCommandPool(v->dev, &cpi, NULL, &v->cmdpool);
	if (v->driver_id == VK_DRIVER_ID_MESA_TURNIP)
		spike_verdict("S1", "PASS", "Turnip runs in the guest on %s", v->name);
	else
		spike_verdict("S1", "PASS", "Vulkan device %s (%s), not Turnip", v->name, driver_name(v->driver_id));
	(void)info_only;
	return true;
}

/* ------------------------------------------------------------------------ */
/* Wayland                                                                   */

struct buf {
	/* from the host */
	struct minis_android_buffer_v1 *hb;
	int fds[MAX_PLANES];
	uint32_t offsets[MAX_PLANES], strides[MAX_PLANES];
	uint64_t modifier;
	uint32_t n_planes, format, width, height;
	bool ready, failed;
	char reason[128];
	/* client side */
	struct wl_buffer *wlbuf;
	bool busy;
	VkImage image;
	VkDeviceMemory mem;
	VkCommandBuffer cmd;
	VkFence fence;
	VkSemaphore sem;
	bool cmd_pending;
};

struct app {
	struct wl_display *dpy;
	struct wl_compositor *comp;
	struct xdg_wm_base *wm;
	struct zwp_linux_dmabuf_v1 *dmabuf;
	struct minis_android_buffer_pool_v1 *pool;
	uint32_t pool_max_w, pool_max_h;
	struct spike_window win;
	struct buf bufs[NBUF];
	struct vk vk;
	bool gpu;
};

static void reg_global(void *data, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
	struct app *a = data;
	if (!strcmp(iface, wl_compositor_interface.name))
		a->comp = wl_registry_bind(r, name, &wl_compositor_interface, ver < 4 ? ver : 4);
	else if (!strcmp(iface, xdg_wm_base_interface.name))
		a->wm = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
	else if (!strcmp(iface, zwp_linux_dmabuf_v1_interface.name) && ver >= 2)
		a->dmabuf = wl_registry_bind(r, name, &zwp_linux_dmabuf_v1_interface, ver < 3 ? ver : 3);
	else if (!strcmp(iface, minis_android_buffer_pool_v1_interface.name))
		a->pool = wl_registry_bind(r, name, &minis_android_buffer_pool_v1_interface, 1);
}
static void reg_remove(void *data, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener reg_listener = { reg_global, reg_remove };

static void pool_info(void *data, struct minis_android_buffer_pool_v1 *p, uint32_t mw, uint32_t mh, uint32_t flags)
{
	struct app *a = data;
	a->pool_max_w = mw;
	a->pool_max_h = mh;
}
static const struct minis_android_buffer_pool_v1_listener pool_listener = { pool_info };

static void hb_plane(void *data, struct minis_android_buffer_v1 *hb, int32_t fd, uint32_t idx, uint32_t offset,
		     uint32_t stride, uint32_t mod_hi, uint32_t mod_lo)
{
	struct buf *b = data;
	if (idx >= MAX_PLANES) {
		close(fd);
		return;
	}
	b->fds[idx] = fd;
	b->offsets[idx] = offset;
	b->strides[idx] = stride;
	b->modifier = ((uint64_t)mod_hi << 32) | mod_lo;
}
static void hb_ready(void *data, struct minis_android_buffer_v1 *hb, uint32_t w, uint32_t h, uint32_t format,
		     uint32_t n_planes)
{
	struct buf *b = data;
	b->width = w;
	b->height = h;
	b->format = format;
	b->n_planes = n_planes;
	b->ready = true;
}
static void hb_failed(void *data, struct minis_android_buffer_v1 *hb, const char *reason)
{
	struct buf *b = data;
	snprintf(b->reason, sizeof(b->reason), "%s", reason);
	b->failed = true;
}
static const struct minis_android_buffer_v1_listener hb_listener = { hb_plane, hb_ready, hb_failed };

static void wlbuf_release(void *data, struct wl_buffer *wb)
{
	((struct buf *)data)->busy = false;
}
static const struct wl_buffer_listener wlbuf_listener = { wlbuf_release };

/* ------------------------------------------------------------------------ */
/* S2: import                                                                */

static int find_memtype(struct vk *v, uint32_t bits)
{
	for (uint32_t i = 0; i < v->memprops.memoryTypeCount; i++)
		if (bits & (1u << i))
			return (int)i;
	return -1;
}

static bool import_buf(struct app *a, struct buf *b, char *why, size_t why_len)
{
	struct vk *v = &a->vk;
	if (!v->has_dmabuf_ext) {
		snprintf(why, why_len, "driver lacks VK_EXT_external_memory_dma_buf");
		return false;
	}
	if (b->n_planes != 1) {
		snprintf(why, why_len, "%u planes, only 1 supported here", b->n_planes);
		return false;
	}
	VkSubresourceLayout plane = { .offset = b->offsets[0], .rowPitch = b->strides[0] };
	VkImageDrmFormatModifierExplicitCreateInfoEXT mod_info = {
		.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
		.drmFormatModifier = b->modifier,
		.drmFormatModifierPlaneCount = 1,
		.pPlaneLayouts = &plane,
	};
	VkExternalMemoryImageCreateInfo ext_info = {
		.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
		.pNext = v->has_modifier_ext ? &mod_info : NULL,
		.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
	};
	if (!v->has_modifier_ext && b->modifier != DRM_FORMAT_MOD_LINEAR) {
		snprintf(why, why_len, "modifier 0x%llx needs VK_EXT_image_drm_format_modifier",
			 (unsigned long long)b->modifier);
		return false;
	}
	VkImageCreateInfo ici = {
		.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
		.pNext = &ext_info,
		.imageType = VK_IMAGE_TYPE_2D,
		.format = VK_FORMAT_R8G8B8A8_UNORM,
		.extent = { b->width, b->height, 1 },
		.mipLevels = 1,
		.arrayLayers = 1,
		.samples = VK_SAMPLE_COUNT_1_BIT,
		.tiling = v->has_modifier_ext ? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT : VK_IMAGE_TILING_LINEAR,
		.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
		.sharingMode = VK_SHARING_MODE_EXCLUSIVE,
		.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	};
	VkResult r = vkCreateImage(v->dev, &ici, NULL, &b->image);
	if (r != VK_SUCCESS) {
		snprintf(why, why_len, "vkCreateImage with modifier 0x%llx failed (%d)",
			 (unsigned long long)b->modifier, r);
		return false;
	}
	if (!v->has_modifier_ext) {
		VkImageSubresource sub = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT };
		VkSubresourceLayout lay;
		vkGetImageSubresourceLayout(v->dev, b->image, &sub, &lay);
		if (lay.rowPitch != b->strides[0] || b->offsets[0] != 0) {
			snprintf(why, why_len, "linear stride %llu != host stride %u and no modifier extension",
				 (unsigned long long)lay.rowPitch, b->strides[0]);
			return false;
		}
	}
	VkMemoryFdPropertiesKHR fdp = { .sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR };
	if (!v->GetMemoryFdPropertiesKHR ||
	    v->GetMemoryFdPropertiesKHR(v->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, b->fds[0], &fdp) !=
		    VK_SUCCESS) {
		snprintf(why, why_len, "vkGetMemoryFdPropertiesKHR refused the host dma-buf");
		return false;
	}
	VkMemoryRequirements req;
	vkGetImageMemoryRequirements(v->dev, b->image, &req);
	int mt = find_memtype(v, req.memoryTypeBits & fdp.memoryTypeBits);
	if (mt < 0) {
		snprintf(why, why_len, "no memory type fits (image 0x%x, fd 0x%x)", req.memoryTypeBits,
			 fdp.memoryTypeBits);
		return false;
	}
	int fd = dup(b->fds[0]); /* a successful import takes ownership */
	VkMemoryDedicatedAllocateInfo ded = {
		.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
		.image = b->image,
	};
	VkImportMemoryFdInfoKHR imp = {
		.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
		.pNext = &ded,
		.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
		.fd = fd,
	};
	off_t size = lseek(b->fds[0], 0, SEEK_END);
	VkMemoryAllocateInfo mai = {
		.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		.pNext = &imp,
		.allocationSize = size > 0 && (VkDeviceSize)size > req.size ? (VkDeviceSize)size : req.size,
		.memoryTypeIndex = (uint32_t)mt,
	};
	r = vkAllocateMemory(v->dev, &mai, NULL, &b->mem);
	if (r != VK_SUCCESS) {
		close(fd);
		snprintf(why, why_len, "importing the dma-buf failed (%d)", r);
		return false;
	}
	r = vkBindImageMemory(v->dev, b->image, b->mem, 0);
	if (r != VK_SUCCESS) {
		snprintf(why, why_len, "vkBindImageMemory failed (%d)", r);
		return false;
	}

	VkCommandBufferAllocateInfo cai = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		.commandPool = v->cmdpool,
		.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
		.commandBufferCount = 1,
	};
	vkAllocateCommandBuffers(v->dev, &cai, &b->cmd);
	VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
	vkCreateFence(v->dev, &fci, NULL, &b->fence);
	if (v->has_sem_fd) {
		VkExportSemaphoreCreateInfo esci = {
			.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
			.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
		};
		VkSemaphoreCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &esci };
		if (vkCreateSemaphore(v->dev, &sci, NULL, &b->sem) != VK_SUCCESS)
			b->sem = VK_NULL_HANDLE;
	}
	return true;
}

/* Clear the image to a color; returns a sync_file fd (or -1 after a CPU wait). */
static int gpu_draw(struct app *a, struct buf *b, const float rgba[4], bool use_fence, bool *fence_ok)
{
	struct vk *v = &a->vk;
	if (b->cmd_pending) {
		vkWaitForFences(v->dev, 1, &b->fence, VK_TRUE, UINT64_MAX);
		vkResetFences(v->dev, 1, &b->fence);
		b->cmd_pending = false;
	}
	vkResetCommandBuffer(b->cmd, 0);
	VkCommandBufferBeginInfo bi = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
		.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	vkBeginCommandBuffer(b->cmd, &bi);
	uint32_t foreign = v->has_foreign_queue ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_EXTERNAL;
	VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	VkImageMemoryBarrier to_dst = {
		.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		.srcAccessMask = 0,
		.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
		.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
		.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		.srcQueueFamilyIndex = foreign,
		.dstQueueFamilyIndex = v->qfam,
		.image = b->image,
		.subresourceRange = range,
	};
	vkCmdPipelineBarrier(b->cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0,
			     NULL, 1, &to_dst);
	VkClearColorValue cv = { .float32 = { rgba[0], rgba[1], rgba[2], rgba[3] } };
	vkCmdClearColorImage(b->cmd, b->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &range);
	VkImageMemoryBarrier to_ext = {
		.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
		.dstAccessMask = 0,
		.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		.newLayout = VK_IMAGE_LAYOUT_GENERAL,
		.srcQueueFamilyIndex = v->qfam,
		.dstQueueFamilyIndex = foreign,
		.image = b->image,
		.subresourceRange = range,
	};
	vkCmdPipelineBarrier(b->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL,
			     0, NULL, 1, &to_ext);
	vkEndCommandBuffer(b->cmd);

	bool sem = use_fence && b->sem != VK_NULL_HANDLE && v->GetSemaphoreFdKHR;
	VkSubmitInfo si = {
		.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
		.commandBufferCount = 1,
		.pCommandBuffers = &b->cmd,
		.signalSemaphoreCount = sem ? 1 : 0,
		.pSignalSemaphores = sem ? &b->sem : NULL,
	};
	if (vkQueueSubmit(v->queue, 1, &si, b->fence) != VK_SUCCESS)
		return -2;
	b->cmd_pending = true;
	if (sem) {
		VkSemaphoreGetFdInfoKHR gi = {
			.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
			.semaphore = b->sem,
			.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
		};
		int fd = -1;
		if (v->GetSemaphoreFdKHR(v->dev, &gi, &fd) == VK_SUCCESS) {
			*fence_ok = true;
			return fd; /* -1 is valid too: already signalled */
		}
	}
	*fence_ok = false;
	vkWaitForFences(v->dev, 1, &b->fence, VK_TRUE, UINT64_MAX);
	vkResetFences(v->dev, 1, &b->fence);
	b->cmd_pending = false;
	return -1;
}

static void dmabuf_sync(int fd, uint64_t flags)
{
	struct dma_buf_sync s = { .flags = flags };
	while (ioctl(fd, DMA_BUF_IOCTL_SYNC, &s) < 0 && (errno == EINTR || errno == EAGAIN))
		;
}

/* The CPU path, and the read-back that checks S2's import really wrote the
 * host buffer: map plane 0 of a linear buffer. */
static void *map_buf(struct buf *b, int prot, size_t *len)
{
	if (b->modifier != DRM_FORMAT_MOD_LINEAR || b->n_planes != 1)
		return NULL;
	*len = (size_t)b->offsets[0] + (size_t)b->strides[0] * b->height;
	void *p = mmap(NULL, *len, prot, MAP_SHARED, b->fds[0], 0);
	return p == MAP_FAILED ? NULL : p;
}

static bool cpu_draw(struct buf *b, uint32_t abgr)
{
	size_t len;
	uint8_t *p = map_buf(b, PROT_READ | PROT_WRITE, &len);
	if (!p)
		return false;
	dmabuf_sync(b->fds[0], DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
	for (uint32_t y = 0; y < b->height; y++) {
		uint32_t *row = (uint32_t *)(p + b->offsets[0] + (size_t)y * b->strides[0]);
		for (uint32_t x = 0; x < b->width; x++)
			row[x] = abgr;
	}
	dmabuf_sync(b->fds[0], DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
	munmap(p, len);
	return true;
}

static int readback_check(struct buf *b, uint32_t expect)
{
	size_t len;
	uint8_t *p = map_buf(b, PROT_READ, &len);
	if (!p)
		return -1; /* cannot check (tiled or compressed) */
	dmabuf_sync(b->fds[0], DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
	uint32_t got = *(uint32_t *)(p + b->offsets[0] + (size_t)(b->height / 2) * b->strides[0] + (b->width / 2) * 4);
	dmabuf_sync(b->fds[0], DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
	munmap(p, len);
	spike_result("readback_pixel", "0x%08x (expected 0x%08x)", got, expect);
	return got == expect;
}

/* ------------------------------------------------------------------------ */

struct frame_wait {
	bool done;
};
static void frame_done(void *data, struct wl_callback *cb, uint32_t t)
{
	((struct frame_wait *)data)->done = true;
	wl_callback_destroy(cb);
}
static const struct wl_callback_listener frame_listener = { frame_done };

static uint32_t pack_abgr(const float c[4])
{
	return ((uint32_t)(c[3] * 255.0f + 0.5f) << 24) | ((uint32_t)(c[2] * 255.0f + 0.5f) << 16) |
	       ((uint32_t)(c[1] * 255.0f + 0.5f) << 8) | (uint32_t)(c[0] * 255.0f + 0.5f);
}

int main(int argc, char **argv)
{
	int frames = 180, w = 0, h = 0;
	bool force_cpu = false, use_fence = true, info_only = false;
	const char *want = NULL;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--frames") && i + 1 < argc)
			frames = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--size") && i + 1 < argc)
			sscanf(argv[++i], "%dx%d", &w, &h);
		else if (!strcmp(argv[i], "--cpu"))
			force_cpu = true;
		else if (!strcmp(argv[i], "--no-fence"))
			use_fence = false;
		else if (!strcmp(argv[i], "--device") && i + 1 < argc)
			want = argv[++i];
		else if (!strcmp(argv[i], "--info"))
			info_only = true;
		else {
			fprintf(stderr, "usage: %s [--frames N] [--size WxH] [--cpu] [--no-fence] [--device NAME] [--info]\n",
				argv[0]);
			return 2;
		}
	}

	struct app a = { 0 };
	a.gpu = !force_cpu && vk_init(&a.vk, want, info_only);
	if (force_cpu)
		spike_verdict("S1", "SKIP", "--cpu given");
	if (info_only)
		return a.gpu ? 0 : 1;

	a.dpy = wl_display_connect(NULL);
	if (!a.dpy) {
		spike_verdict("S2", "FAIL", "cannot connect to the Wayland socket: %s", strerror(errno));
		return 1;
	}
	struct wl_registry *reg = wl_display_get_registry(a.dpy);
	wl_registry_add_listener(reg, &reg_listener, &a);
	wl_display_roundtrip(a.dpy);
	if (!a.comp || !a.wm || !a.dmabuf || !a.pool) {
		spike_verdict("S2", "FAIL",
			      "missing globals (dmabuf %d, buffer pool %d): run against the host socket, with buffer "
			      "sharing on in the display settings",
			      !!a.dmabuf, !!a.pool);
		spike_verdict("S5", "SKIP", "S2 failed");
		return 1;
	}
	minis_android_buffer_pool_v1_add_listener(a.pool, &pool_listener, &a);
	wl_display_roundtrip(a.dpy);
	spike_result("pool_max", "%ux%u", a.pool_max_w, a.pool_max_h);

	if (spike_window_create(&a.win, a.dpy, a.comp, a.wm, "minis-spike-vk") < 0)
		return 1;
	if (!w)
		w = a.win.width ? a.win.width : 1280;
	if (!h)
		h = a.win.height ? a.win.height : 720;

	/* Allocate. */
	for (int i = 0; i < NBUF; i++) {
		struct buf *b = &a.bufs[i];
		for (int p = 0; p < MAX_PLANES; p++)
			b->fds[p] = -1;
		b->hb = minis_android_buffer_pool_v1_allocate(a.pool, (uint32_t)w, (uint32_t)h, DRM_FORMAT_ABGR8888,
							      MINIS_ANDROID_BUFFER_POOL_V1_FLAGS_SCANOUT |
								      (a.gpu ? 0 : MINIS_ANDROID_BUFFER_POOL_V1_FLAGS_LINEAR));
		minis_android_buffer_v1_add_listener(b->hb, &hb_listener, b);
	}
	for (int i = 0; i < NBUF; i++)
		while (!a.bufs[i].ready && !a.bufs[i].failed)
			if (wl_display_dispatch(a.dpy) < 0)
				goto proto_err;
	for (int i = 0; i < NBUF; i++) {
		struct buf *b = &a.bufs[i];
		if (b->failed) {
			spike_verdict("S2", "FAIL", "host could not allocate a %dx%d buffer: %s", w, h, b->reason);
			spike_verdict("S5", "SKIP", "S2 failed");
			return 1;
		}
		spike_result("host_buffer", "%d: %ux%u fourcc 0x%08x modifier 0x%016llx stride %u planes %u", i,
			     b->width, b->height, b->format, (unsigned long long)b->modifier, b->strides[0], b->n_planes);
	}

	/* Import (S2) or fall back to the CPU. */
	char why[256] = "";
	bool imported = a.gpu;
	for (int i = 0; imported && i < NBUF; i++)
		imported = import_buf(&a, &a.bufs[i], why, sizeof(why));
	if (a.gpu && !imported)
		spike_result("import_error", "%s", why);

	/* wl_buffers through linux-dmabuf. */
	for (int i = 0; i < NBUF; i++) {
		struct buf *b = &a.bufs[i];
		struct zwp_linux_buffer_params_v1 *params = zwp_linux_dmabuf_v1_create_params(a.dmabuf);
		for (uint32_t p = 0; p < b->n_planes; p++)
			zwp_linux_buffer_params_v1_add(params, b->fds[p], p, b->offsets[p], b->strides[p],
						       (uint32_t)(b->modifier >> 32), (uint32_t)b->modifier);
		b->wlbuf = zwp_linux_buffer_params_v1_create_immed(params, (int32_t)b->width, (int32_t)b->height,
								   b->format, 0);
		zwp_linux_buffer_params_v1_destroy(params);
		wl_buffer_add_listener(b->wlbuf, &wlbuf_listener, b);
	}
	if (wl_display_roundtrip(a.dpy) < 0)
		goto proto_err;

	/* Frame loop. */
	static const float colors[3][4] = { { 0.85f, 0.2f, 0.2f, 1 }, { 0.2f, 0.7f, 0.3f, 1 }, { 0.2f, 0.35f, 0.9f, 1 } };
	int shown = 0, fences = 0, cpu_waits = 0, readback = -1, stalls = 0;
	uint64_t start = spike_now_ns(), draw_ns = 0;
	for (int f = 0; f < frames && !a.win.closed; f++) {
		struct buf *b = NULL;
		for (int i = 0; i < NBUF && !b; i++)
			if (!a.bufs[(f + i) % NBUF].busy)
				b = &a.bufs[(f + i) % NBUF];
		if (!b) {
			stalls++;
			f--;
			if (wl_display_dispatch(a.dpy) < 0)
				goto proto_err;
			continue;
		}
		const float *c = colors[f % 3];
		uint64_t d0 = spike_now_ns();
		int fence = -1;
		if (imported) {
			bool fence_ok = false;
			fence = gpu_draw(&a, b, c, use_fence, &fence_ok);
			if (fence == -2) {
				spike_result("submit_error", "vkQueueSubmit failed");
				break;
			}
			if (fence_ok)
				fences++;
			else
				cpu_waits++;
			if (f == 0) {
				/* Wait once so the read-back sees the result. */
				if (b->cmd_pending) {
					vkWaitForFences(a.vk.dev, 1, &b->fence, VK_TRUE, UINT64_MAX);
					vkResetFences(a.vk.dev, 1, &b->fence);
					b->cmd_pending = false;
				}
				readback = readback_check(b, pack_abgr(c));
			}
		} else if (!cpu_draw(b, pack_abgr(c))) {
			spike_result("cpu_draw", "cannot map a non-linear buffer (modifier 0x%llx)",
				     (unsigned long long)b->modifier);
			break;
		}
		draw_ns += spike_now_ns() - d0;
		if (fence >= 0) {
			minis_android_buffer_pool_v1_set_acquire_fence(a.pool, a.win.surface, fence);
			close(fence);
		}
		wl_surface_attach(a.win.surface, b->wlbuf, 0, 0);
		wl_surface_damage_buffer(a.win.surface, 0, 0, (int32_t)b->width, (int32_t)b->height);
		struct frame_wait fw = { 0 };
		struct wl_callback *cb = wl_surface_frame(a.win.surface);
		wl_callback_add_listener(cb, &frame_listener, &fw);
		b->busy = true;
		wl_surface_commit(a.win.surface);
		uint64_t deadline = spike_now_ns() + 2000000000ull;
		while (!fw.done && !a.win.closed) {
			struct pollfd pfd = { .fd = wl_display_get_fd(a.dpy), .events = POLLIN };
			wl_display_flush(a.dpy);
			if (spike_now_ns() > deadline)
				break;
			if (poll(&pfd, 1, 100) > 0 && wl_display_dispatch(a.dpy) < 0)
				goto proto_err;
			wl_display_dispatch_pending(a.dpy);
		}
		if (!fw.done) {
			spike_result("frame_timeout", "frame %d", f);
			break;
		}
		shown++;
	}
	double dt = (spike_now_ns() - start) / 1e9;
	spike_result("frames_shown", "%d/%d", shown, frames);
	spike_result("fps", "%.1f", shown / dt);
	spike_result("draw_ms_avg", "%.2f", shown ? draw_ns / 1e6 / shown : 0.0);
	spike_result("buffer_stalls", "%d", stalls);
	spike_result("fence_mode", "%s", fences ? "sync_fd" : "cpu_wait");

	if (a.gpu && imported && shown > 0 && readback != 0)
		spike_verdict("S2", "PASS", "host buffers import into %s and show on screen (%s)", a.vk.name,
			      readback == 1 ? "read-back matched" : "tiled buffer, read-back skipped");
	else if (a.gpu && imported && readback == 0)
		spike_verdict("S2", "FAIL", "imported, but the GPU write did not reach the host buffer");
	else if (a.gpu && !imported)
		spike_verdict("S2", "FAIL", "%s; the copy fallback (dmabufCopyFallback) is the way on this phone",
			      why);
	else if (shown > 0)
		spike_verdict("S2", "SKIP", "no GPU: the host pool and zero-copy present work with CPU drawing (%d frames)",
			      shown);
	else
		spike_verdict("S2", "FAIL", "no frames shown (is the display screen open?)");

	if (!a.gpu || !imported)
		spike_verdict("S5", "SKIP", "needs S2");
	else if (!use_fence)
		spike_verdict("S5", "SKIP", "--no-fence given");
	else if (fences > 0 && shown > 0)
		spike_verdict("S5", "PASS", "%d frames fenced with sync_file", fences);
	else
		spike_verdict("S5", "FAIL", "could not export a sync_file (VK_KHR_external_semaphore_fd %d); CPU waits used",
			      a.vk.has_sem_fd);

	wl_display_disconnect(a.dpy);
	return shown > 0 ? 0 : 1;

proto_err:
	spike_verdict("S2", "FAIL", "Wayland protocol error %d", wl_display_get_error(a.dpy));
	return 1;
}
