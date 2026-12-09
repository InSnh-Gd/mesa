/*
 * SPDX-License-Identifier: MIT
 *
 * Host unit test of Metal WSI lazy CAMetalDrawable acquisition in
 * wsi_common_metal.c against mocked CAMetalLayer operations and real
 * Mesa cnd_monotonic / c11 thread primitives.
 *
 * Covers:
 *  - Surface capabilities (minImageCount=3, maxImageCount=8 on lazy cpu_present;
 *    maxImageCount=3 on eager opt-out or non-cpu_present).
 *  - Acquiring 4+ swapchain images without calling wsi_metal_layer_acquire_drawable.
 *  - Lazy drawable acquisition inside queue_present after WaitForFences, preserving
 *    VK_EXT_present_timing target_ca_sec and presented-handler feedback.
 *  - Releasing acquired images without presenting frees slots with zero drawable leak.
 *  - VK_NOT_READY (timeout=0), VK_TIMEOUT (finite timeout), and concurrent thread
 *    wakeup when all image_count slots are held.
 *  - Occluded/NULL drawable discarded-frame feedback and WaitForFences error cleanup.
 *  - GARNET_WSI_EAGER_DRAWABLE=1 opt-out and non-cpu_present (direct Metal bind) paths.
 */

#include "vk_instance.h"
#include "vk_physical_device.h"
#include "vk_util.h"
#include "wsi_common_metal_layer.h"
#include "wsi_common_private.h"

#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(c)                                                                                   \
   do {                                                                                            \
      checks++;                                                                                    \
      if (!(c)) {                                                                                  \
         failures++;                                                                               \
         printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                       \
      }                                                                                            \
   } while (0)

enum mock_event {
   EVT_WAIT_FENCE = 1,
   EVT_ACQUIRE_DRAWABLE = 2,
   EVT_ADD_HANDLER = 3,
   EVT_BLIT_AND_PRESENT = 4,
   EVT_LAYER_PRESENT = 5,
};

struct mock_state {
   pthread_mutex_t lock;
   uint32_t layer_w;
   uint32_t layer_h;
   uint32_t last_configured_images;
   double now_ca_sec;

   bool return_null_drawable;
   VkResult wait_fences_result;

   uint32_t acquire_drawable_calls;
   uint32_t release_drawable_calls;
   uint32_t blit_and_present_calls;
   uint32_t layer_present_calls;
   uint32_t wait_blit_pending_calls;
   uint32_t wait_blit_total_calls;
   uint32_t add_handler_calls;
   uint32_t bind_drawable_calls;
   uint32_t cmd_blit_image_calls;
   uint32_t encode_present_calls;
   uint32_t free_cmd_buffers_calls;
   int32_t live_drawables;
   uint64_t next_drawable_token;

   double last_target_ca_sec;

   wsi_metal_presented_handler_t last_handler;
   void *last_handler_info;
   uint64_t last_handler_present_id;
   uint64_t last_handler_serial;
   uint32_t last_handler_image_index;
   bool last_handler_pending;

   uint32_t timing_notify_calls;
   uint64_t last_notify_serial;
   uint64_t last_notify_time_ns;

   enum mock_event events[32];
   uint32_t event_count;
};

static struct mock_state mock;

static void
mock_reset(void)
{
   pthread_mutex_destroy(&mock.lock);
   memset(&mock, 0, sizeof(mock));
   pthread_mutex_init(&mock.lock, NULL);
   mock.layer_w = 1920;
   mock.layer_h = 1080;
   mock.now_ca_sec = 5000.0;
   mock.wait_fences_result = VK_SUCCESS;
   mock.next_drawable_token = 0x1000;
}

static void
mock_record_event_locked(enum mock_event ev)
{
   if (mock.event_count < (uint32_t)(sizeof(mock.events) / sizeof(mock.events[0])))
      mock.events[mock.event_count++] = ev;
}

static uint64_t
now_monotonic_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* --- Minimal Mesa allocator / WSI common stubs --- */

static void *VKAPI_CALL
test_alloc_fn(void *user_data, size_t size, size_t alignment, VkSystemAllocationScope scope)
{
   (void)user_data;
   (void)scope;
   if (alignment < sizeof(void *))
      alignment = sizeof(void *);
   void *ptr = NULL;
   if (posix_memalign(&ptr, alignment, size ? size : 1) != 0)
      return NULL;
   return ptr;
}

static void *VKAPI_CALL
test_realloc_fn(void *user_data, void *orig, size_t size, size_t alignment,
                VkSystemAllocationScope scope)
{
   (void)user_data;
   (void)alignment;
   (void)scope;
   return realloc(orig, size);
}

static void VKAPI_CALL
test_free_fn(void *user_data, void *mem)
{
   (void)user_data;
   free(mem);
}

static const VkAllocationCallbacks test_allocator = {
   .pfnAllocation = test_alloc_fn,
   .pfnReallocation = test_realloc_fn,
   .pfnFree = test_free_fn,
};

const VkAllocationCallbacks *
vk_default_allocator(void)
{
   return &test_allocator;
}

void
mesa_log(enum mesa_log_level level, const char *tag, const char *format, ...)
{
   (void)level;
   (void)tag;
   (void)format;
}

VkImageUsageFlags
wsi_caps_get_image_usage(void)
{
   return VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
          VK_IMAGE_USAGE_TRANSFER_DST_BIT;
}

VkResult
wsi_configure_image(const struct wsi_swapchain *chain,
                    const VkSwapchainCreateInfoKHR *pCreateInfo,
                    VkExternalMemoryHandleTypeFlags handle_types,
                    struct wsi_image_info *info)
{
   (void)chain;
   (void)handle_types;
   memset(info, 0, sizeof(*info));
   info->create.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
   info->create.extent.width = pCreateInfo->imageExtent.width;
   info->create.extent.height = pCreateInfo->imageExtent.height;
   info->create.extent.depth = 1;
   info->create.format = pCreateInfo->imageFormat;
   info->create.usage = pCreateInfo->imageUsage;
   return VK_SUCCESS;
}

uint32_t
wsi_select_device_memory_type(const struct wsi_device *wsi, uint32_t type_bits)
{
   (void)wsi;
   (void)type_bits;
   return 0;
}

static uint8_t dummy_cpu_backing[64];

VkResult
wsi_create_image(const struct wsi_swapchain *chain,
                 const struct wsi_image_info *info,
                 struct wsi_image *image)
{
   memset(image, 0, sizeof(*image));
   image->image = (VkImage)(uintptr_t)0xA001;
   image->cpu_map = dummy_cpu_backing;
   image->row_pitches[0] = info->create.extent.width * 4;
   if (info->finish_create) {
      VkResult res = info->finish_create(chain, info, image);
      if (res != VK_SUCCESS)
         return res;
   }
   return VK_SUCCESS;
}

void
wsi_destroy_image(const struct wsi_swapchain *chain, struct wsi_image *image)
{
   (void)chain;
   image->image = VK_NULL_HANDLE;
   image->cpu_map = NULL;
}

VkResult
wsi_swapchain_init(const struct wsi_device *wsi,
                   struct wsi_swapchain *chain,
                   VkDevice device,
                   const VkSwapchainCreateInfoKHR *pCreateInfo,
                   const struct wsi_base_image_params *image_params,
                   const VkAllocationCallbacks *pAllocator)
{
   memset(chain, 0, sizeof(*chain));
   chain->wsi = wsi;
   chain->device = device;
   chain->alloc = *pAllocator;
   chain->create_flags = pCreateInfo->flags;
   chain->present_wait_enabled =
      (pCreateInfo->flags & VK_SWAPCHAIN_CREATE_PRESENT_WAIT_2_BIT_KHR) != 0;

   if (image_params->image_type == WSI_IMAGE_TYPE_METAL) {
      chain->blit.type = WSI_SWAPCHAIN_IMAGE_BLIT;
      chain->cmd_pools = calloc(wsi->queue_family_count ? wsi->queue_family_count : 1,
                                sizeof(VkCommandPool));
      if (!chain->cmd_pools)
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      chain->cmd_pools[0] = (VkCommandPool)(uintptr_t)0xC001;
      const struct wsi_metal_image_params *mp =
         container_of(image_params, const struct wsi_metal_image_params, base);
      VkResult res = wsi_metal_configure_image(chain, pCreateInfo, mp, &chain->image_info);
      if (res != VK_SUCCESS) {
         free(chain->cmd_pools);
         chain->cmd_pools = NULL;
         return res;
      }
   } else {
      chain->blit.type = WSI_SWAPCHAIN_BUFFER_BLIT;
      wsi_configure_image(chain, pCreateInfo, 0, &chain->image_info);
   }

   chain->fences = calloc(pCreateInfo->minImageCount, sizeof(VkFence));
   if (!chain->fences) {
      free(chain->cmd_pools);
      chain->cmd_pools = NULL;
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   for (uint32_t i = 0; i < pCreateInfo->minImageCount; i++)
      chain->fences[i] = (VkFence)(uintptr_t)(0xF000u + i + 1u);

   if (pCreateInfo->flags & VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT) {
      chain->present_timing.active = true;
      mtx_init(&chain->present_timing.lock, mtx_plain);
      chain->present_timing.refresh_duration = 16666667ull;
   }

   return VK_SUCCESS;
}

void
wsi_swapchain_finish(struct wsi_swapchain *chain)
{
   if (chain->present_timing.active)
      mtx_destroy(&chain->present_timing.lock);
   free(chain->fences);
   chain->fences = NULL;
   free(chain->cmd_pools);
   chain->cmd_pools = NULL;
}

VkPresentModeKHR
wsi_swapchain_get_present_mode(struct wsi_device *wsi,
                               const VkSwapchainCreateInfoKHR *pCreateInfo)
{
   (void)wsi;
   return pCreateInfo->presentMode;
}

void
wsi_swapchain_present_timing_notify_completion(struct wsi_swapchain *chain,
                                               uint64_t timing_serial,
                                               uint64_t present_time,
                                               struct wsi_image *image)
{
   (void)chain;
   (void)image;
   pthread_mutex_lock(&mock.lock);
   mock.timing_notify_calls++;
   mock.last_notify_serial = timing_serial;
   mock.last_notify_time_ns = present_time;
   pthread_mutex_unlock(&mock.lock);
}

VkResult
wsi_swapchain_wait_for_present_semaphore(const struct wsi_swapchain *chain,
                                         uint64_t present_id,
                                         uint64_t timeout)
{
   (void)chain;
   (void)present_id;
   (void)timeout;
   return VK_SUCCESS;
}

/* --- Mock Vulkan device callbacks used by wsi_common_metal.c --- */

static VkResult VKAPI_CALL
mock_wait_for_fences(VkDevice device, uint32_t count, const VkFence *fences,
                     VkBool32 wait_all, uint64_t timeout)
{
   (void)device;
   (void)count;
   (void)fences;
   (void)wait_all;
   (void)timeout;
   pthread_mutex_lock(&mock.lock);
   mock_record_event_locked(EVT_WAIT_FENCE);
   VkResult r = mock.wait_fences_result;
   pthread_mutex_unlock(&mock.lock);
   return r;
}

static VkResult VKAPI_CALL
mock_create_image(VkDevice device, const VkImageCreateInfo *info,
                  const VkAllocationCallbacks *alloc, VkImage *image)
{
   (void)device;
   (void)info;
   (void)alloc;
   *image = (VkImage)(uintptr_t)0xB001;
   return VK_SUCCESS;
}

static VkResult VKAPI_CALL
mock_allocate_cmd_buffers(VkDevice device, const VkCommandBufferAllocateInfo *info,
                          VkCommandBuffer *out)
{
   (void)device;
   (void)info;
   *out = (VkCommandBuffer)(uintptr_t)0xCB01;
   return VK_SUCCESS;
}

static void VKAPI_CALL
mock_free_cmd_buffers(VkDevice device, VkCommandPool pool, uint32_t count,
                      const VkCommandBuffer *cbs)
{
   (void)device;
   (void)pool;
   (void)count;
   (void)cbs;
   pthread_mutex_lock(&mock.lock);
   if (cbs && cbs[0] != VK_NULL_HANDLE)
      mock.free_cmd_buffers_calls++;
   pthread_mutex_unlock(&mock.lock);
}

static VkResult VKAPI_CALL
mock_begin_cmd_buffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *info)
{
   (void)cb;
   (void)info;
   return VK_SUCCESS;
}

static void VKAPI_CALL
mock_cmd_pipeline_barrier(VkCommandBuffer cb, VkPipelineStageFlags src,
                          VkPipelineStageFlags dst, VkDependencyFlags flags,
                          uint32_t mc, const VkMemoryBarrier *mb,
                          uint32_t bc, const VkBufferMemoryBarrier *bb,
                          uint32_t ic, const VkImageMemoryBarrier *ib)
{
   (void)cb; (void)src; (void)dst; (void)flags;
   (void)mc; (void)mb; (void)bc; (void)bb; (void)ic; (void)ib;
}

static VkResult VKAPI_CALL
mock_end_cmd_buffer(VkCommandBuffer cb)
{
   (void)cb;
   return VK_SUCCESS;
}

static VkResult
mock_bind_drawable_to_vkimage(VkImage image, void *drawable)
{
   (void)image;
   (void)drawable;
   pthread_mutex_lock(&mock.lock);
   mock.bind_drawable_calls++;
   pthread_mutex_unlock(&mock.lock);
   return VK_SUCCESS;
}

static void
mock_cmd_blit_image(VkCommandBuffer cb, const VkBlitImageInfo2 *info, bool opaque)
{
   (void)cb;
   (void)info;
   (void)opaque;
   pthread_mutex_lock(&mock.lock);
   mock.cmd_blit_image_calls++;
   pthread_mutex_unlock(&mock.lock);
}

static void
mock_encode_drawable_present(VkCommandBuffer cb, void *drawable)
{
   (void)cb;
   (void)drawable;
   pthread_mutex_lock(&mock.lock);
   mock.encode_present_calls++;
   pthread_mutex_unlock(&mock.lock);
}

/* --- Mock wsi_metal_layer_* implementation --- */

void
wsi_metal_layer_size(const CAMetalLayer *metal_layer, uint32_t *width, uint32_t *height)
{
   (void)metal_layer;
   pthread_mutex_lock(&mock.lock);
   if (width)
      *width = mock.layer_w;
   if (height)
      *height = mock.layer_h;
   pthread_mutex_unlock(&mock.lock);
}

void
wsi_metal_layer_set_immediate(const CAMetalLayer *metal_layer, bool enable_immediate)
{
   (void)metal_layer;
   (void)enable_immediate;
}

VkResult
wsi_metal_layer_configure(const CAMetalLayer *metal_layer,
                          uint32_t width, uint32_t height, uint32_t image_count,
                          VkFormat format, VkColorSpaceKHR color_space,
                          bool enable_opaque, bool enable_immediate, bool framebuffer_only)
{
   (void)metal_layer; (void)width; (void)height; (void)format;
   (void)color_space; (void)enable_opaque; (void)enable_immediate; (void)framebuffer_only;
   pthread_mutex_lock(&mock.lock);
   mock.last_configured_images = image_count;
   pthread_mutex_unlock(&mock.lock);
   return VK_SUCCESS;
}

void
wsi_metal_layer_set_hdr_metadata(const CAMetalLayer *metal_layer,
                                 const VkHdrMetadataEXT *metadata)
{
   (void)metal_layer;
   (void)metadata;
}

CAMetalDrawable *
wsi_metal_layer_acquire_drawable(const CAMetalLayer *metal_layer)
{
   (void)metal_layer;
   pthread_mutex_lock(&mock.lock);
   mock_record_event_locked(EVT_ACQUIRE_DRAWABLE);
   mock.acquire_drawable_calls++;
   if (mock.return_null_drawable) {
      pthread_mutex_unlock(&mock.lock);
      return NULL;
   }
   mock.live_drawables++;
   CAMetalDrawable *d = (CAMetalDrawable *)(uintptr_t)(++mock.next_drawable_token);
   pthread_mutex_unlock(&mock.lock);
   return d;
}

void
wsi_metal_release_drawable(CAMetalDrawable *drawable_ptr)
{
   assert(drawable_ptr != NULL);
   pthread_mutex_lock(&mock.lock);
   mock.release_drawable_calls++;
   mock.live_drawables--;
   pthread_mutex_unlock(&mock.lock);
}

void
wsi_metal_layer_retain(const CAMetalLayer *metal_layer)
{
   (void)metal_layer;
}

void
wsi_metal_layer_release(const CAMetalLayer *metal_layer)
{
   (void)metal_layer;
}

void
wsi_metal_layer_add_presented_handler(CAMetalDrawable *drawable_ptr,
                                      wsi_metal_presented_handler_t presented_handler,
                                      void *present_info_ptr,
                                      uint64_t present_id,
                                      uint64_t timing_serial,
                                      uint32_t image_index)
{
   assert(drawable_ptr != NULL);
   pthread_mutex_lock(&mock.lock);
   mock_record_event_locked(EVT_ADD_HANDLER);
   mock.add_handler_calls++;
   mock.last_handler = presented_handler;
   mock.last_handler_info = present_info_ptr;
   mock.last_handler_present_id = present_id;
   mock.last_handler_serial = timing_serial;
   mock.last_handler_image_index = image_index;
   mock.last_handler_pending = true;
   pthread_mutex_unlock(&mock.lock);
}

static void
mock_fire_last_handler(double presented_time_sec)
{
   pthread_mutex_lock(&mock.lock);
   wsi_metal_presented_handler_t fn = mock.last_handler;
   void *info = mock.last_handler_info;
   uint64_t pid = mock.last_handler_present_id;
   uint64_t serial = mock.last_handler_serial;
   uint32_t idx = mock.last_handler_image_index;
   bool pending = mock.last_handler_pending;
   mock.last_handler_pending = false;
   pthread_mutex_unlock(&mock.lock);
   if (pending && fn)
      fn(info, pid, serial, idx, presented_time_sec);
}

double
wsi_metal_layer_current_media_time(void)
{
   pthread_mutex_lock(&mock.lock);
   double t = mock.now_ca_sec;
   pthread_mutex_unlock(&mock.lock);
   return t;
}

uint64_t
wsi_metal_layer_refresh_duration_ns(const CAMetalLayer *metal_layer)
{
   (void)metal_layer;
   return 16666667ull;
}

struct wsi_metal_layer_blit_context {
   int dummy;
};

struct wsi_metal_layer_blit_context *
wsi_create_metal_layer_blit_context(const CAMetalLayer *metal_layer, VkResult *result)
{
   (void)metal_layer;
   struct wsi_metal_layer_blit_context *ctx = calloc(1, sizeof(*ctx));
   *result = ctx ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
   return ctx;
}

struct wsi_metal_layer_blit_context *
wsi_create_metal_layer_blit_context_for_gpu(const CAMetalLayer *metal_layer,
                                            uint32_t vendor_id,
                                            uint32_t device_id,
                                            VkResult *result)
{
   (void)vendor_id;
   (void)device_id;
   return wsi_create_metal_layer_blit_context(metal_layer, result);
}

void
wsi_destroy_metal_layer_blit_context(struct wsi_metal_layer_blit_context *context)
{
   free(context);
}

void
wsi_metal_layer_wait_blit(struct wsi_metal_pending_blit *pending)
{
   if (!pending)
      return;
   pthread_mutex_lock(&mock.lock);
   mock.wait_blit_total_calls++;
   if (pending->command_buffer || pending->staging_buffer) {
      mock.wait_blit_pending_calls++;
      pending->command_buffer = NULL;
      pending->staging_buffer = NULL;
   }
   pthread_mutex_unlock(&mock.lock);
}

void
wsi_metal_layer_blit_and_present(struct wsi_metal_layer_blit_context *context,
                                 CAMetalDrawable **drawable_ptr,
                                 struct wsi_metal_pending_blit *pending,
                                 void *buffer, uint32_t width, uint32_t height,
                                 uint32_t row_pitch, double target_ca_sec)
{
   (void)context; (void)buffer; (void)width; (void)height; (void)row_pitch;
   assert(drawable_ptr && *drawable_ptr);
   pthread_mutex_lock(&mock.lock);
   mock_record_event_locked(EVT_BLIT_AND_PRESENT);
   mock.blit_and_present_calls++;
   mock.last_target_ca_sec = target_ca_sec;
   *drawable_ptr = NULL;
   mock.live_drawables--;
   if (pending) {
      pending->command_buffer = (void *)(uintptr_t)0xB117;
      pending->staging_buffer = (void *)(uintptr_t)0x57A6;
   }
   pthread_mutex_unlock(&mock.lock);
}

void
wsi_metal_layer_present(CAMetalDrawable **drawable_ptr, double target_ca_sec)
{
   assert(drawable_ptr && *drawable_ptr);
   pthread_mutex_lock(&mock.lock);
   mock_record_event_locked(EVT_LAYER_PRESENT);
   mock.layer_present_calls++;
   mock.last_target_ca_sec = target_ca_sec;
   *drawable_ptr = NULL;
   mock.live_drawables--;
   pthread_mutex_unlock(&mock.lock);
}

bool
wsi_metal_drawable_get_iosurface_info(CAMetalDrawable *drawable_ptr,
                                      struct wsi_metal_iosurface_info *out)
{
   (void)drawable_ptr;
   (void)out;
   return false;
}

void
wsi_metal_iosurface_release(void *iosurface_ref)
{
   (void)iosurface_ref;
}

void
wsi_metal_iosurface_bump_seed(void *iosurface_ref)
{
   (void)iosurface_ref;
}

uint32_t
wsi_select_memory_type(const struct wsi_device *wsi,
                       VkMemoryPropertyFlags req_flags,
                       VkMemoryPropertyFlags deny_flags,
                       uint32_t type_bits)
{
   (void)wsi;
   (void)req_flags;
   (void)deny_flags;
   (void)type_bits;
   return 0u;
}

void
wsi_metal_layer_make_queue_resident(const CAMetalLayer *metal_layer, void *mtl4_command_queue)
{
   (void)metal_layer;
   (void)mtl4_command_queue;
}

void
wsi_metal_layer_remove_queue_resident(const CAMetalLayer *metal_layer, void *mtl4_command_queue)
{
   (void)metal_layer;
   (void)mtl4_command_queue;
}

/* --- Test fixture setup --- */

struct test_env {
   struct vk_physical_device pdev;
   struct wsi_device wsi;
   VkIcdSurfaceMetal surface;
   struct wsi_interface *iface;
};

static void
test_env_init(struct test_env *env, bool direct_metal_bind)
{
   memset(env, 0, sizeof(*env));
   env->pdev.base.type = VK_OBJECT_TYPE_PHYSICAL_DEVICE;
   env->pdev.supported_extensions.EXT_present_timing = true;

   env->wsi.pdevice = vk_physical_device_to_handle(&env->pdev);
   env->wsi.maxImageDimension2D = 16384;
   env->wsi.queue_family_count = 1;
   env->wsi.WaitForFences = mock_wait_for_fences;
   env->wsi.CreateImage = mock_create_image;
   env->wsi.AllocateCommandBuffers = mock_allocate_cmd_buffers;
   env->wsi.FreeCommandBuffers = mock_free_cmd_buffers;
   env->wsi.BeginCommandBuffer = mock_begin_cmd_buffer;
   env->wsi.CmdPipelineBarrier = mock_cmd_pipeline_barrier;
   env->wsi.EndCommandBuffer = mock_end_cmd_buffer;
   if (direct_metal_bind) {
      env->wsi.metal.bind_drawable_to_vkimage = mock_bind_drawable_to_vkimage;
      env->wsi.metal.cmd_blit_image = mock_cmd_blit_image;
      env->wsi.metal.encode_drawable_present = mock_encode_drawable_present;
   }

   env->surface.base.platform = VK_ICD_WSI_PLATFORM_METAL;
   env->surface.pLayer = (const CAMetalLayer *)(uintptr_t)0xCAFE;

   CHECK(wsi_metal_init_wsi(&env->wsi, &test_allocator, env->wsi.pdevice) == VK_SUCCESS);
   env->iface = env->wsi.wsi[VK_ICD_WSI_PLATFORM_METAL];
   CHECK(env->iface != NULL);
}

static void
test_env_finish(struct test_env *env)
{
   wsi_metal_finish_wsi(&env->wsi, &test_allocator);
}

static struct wsi_swapchain *
create_test_swapchain(struct test_env *env, uint32_t image_count, VkSwapchainCreateFlagsKHR flags)
{
   VkSwapchainCreateInfoKHR ci = {
      .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
      .flags = flags,
      .minImageCount = image_count,
      .imageFormat = VK_FORMAT_B8G8R8A8_UNORM,
      .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
      .imageExtent = { 1920, 1080 },
      .imageArrayLayers = 1,
      .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
      .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
      .presentMode = VK_PRESENT_MODE_FIFO_KHR,
   };
   struct wsi_swapchain *chain = NULL;
   VkResult res = env->iface->create_swapchain(&env->surface.base, (VkDevice)(uintptr_t)0xD001,
                                               &env->wsi, &ci, &test_allocator, &chain);
   CHECK(res == VK_SUCCESS && chain != NULL);
   return chain;
}

struct delayed_action {
   struct wsi_swapchain *chain;
   uint32_t image_index;
   bool do_present;
   uint32_t delay_ms;
};

static void *
delayed_worker(void *arg)
{
   struct delayed_action *act = arg;
   struct timespec ts = { .tv_sec = 0, .tv_nsec = (long)act->delay_ms * 1000000L };
   nanosleep(&ts, NULL);
   if (act->do_present) {
      VkResult res = act->chain->queue_present(act->chain, act->image_index, 0, NULL);
      assert(res == VK_SUCCESS);
   } else {
      VkResult res = act->chain->release_images(act->chain, 1, &act->image_index);
      assert(res == VK_SUCCESS);
   }
   return NULL;
}

static void
test_lazy_acquire_present_release_and_timeout(void)
{
   mock_reset();
   struct test_env env;
   test_env_init(&env, false);

   /* 1. Capabilities expose 3..8 images on lazy cpu_present and preserve present timing. */
   VkPresentTimingSurfaceCapabilitiesEXT timing_caps = {
      .sType = VK_STRUCTURE_TYPE_PRESENT_TIMING_SURFACE_CAPABILITIES_EXT,
   };
   VkSurfaceCapabilities2KHR caps = {
      .sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR,
      .pNext = &timing_caps,
   };
   CHECK(env.iface->get_capabilities2(&env.surface.base, &env.wsi, NULL, &caps) == VK_SUCCESS);
   CHECK(caps.surfaceCapabilities.minImageCount == 3);
   CHECK(caps.surfaceCapabilities.maxImageCount == 8);
   CHECK(timing_caps.presentTimingSupported == VK_TRUE);
   CHECK(timing_caps.presentAtAbsoluteTimeSupported == VK_TRUE);
   CHECK(timing_caps.presentAtRelativeTimeSupported == VK_TRUE);

   /* 2. Create a 6-image swapchain and acquire all 6 slots concurrently without
    * touching wsi_metal_layer_acquire_drawable (prevents 3-drawable pool starvation). */
   struct wsi_swapchain *chain = create_test_swapchain(
      &env, 6,
      VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT | VK_SWAPCHAIN_CREATE_PRESENT_WAIT_2_BIT_KHR);
   CHECK(mock.last_configured_images == 6);
   CHECK(chain->image_count == 6);

   bool seen[6] = { false };
   for (uint32_t k = 0; k < 6; k++) {
      VkAcquireNextImageInfoKHR acq = {
         .sType = VK_STRUCTURE_TYPE_ACQUIRE_NEXT_IMAGE_INFO_KHR,
         .timeout = 0,
      };
      uint32_t idx = UINT32_MAX;
      CHECK(chain->acquire_next_image(chain, &acq, &idx) == VK_SUCCESS);
      CHECK(idx < 6 && !seen[idx]);
      seen[idx] = true;
   }
   CHECK(mock.acquire_drawable_calls == 0);
   CHECK(mock.live_drawables == 0);

   /* 3. All 6 slots held: timeout=0 -> VK_NOT_READY; finite timeout -> VK_TIMEOUT. */
   uint32_t blocked_idx = 99;
   VkAcquireNextImageInfoKHR acq_poll = {
      .sType = VK_STRUCTURE_TYPE_ACQUIRE_NEXT_IMAGE_INFO_KHR,
      .timeout = 0,
   };
   CHECK(chain->acquire_next_image(chain, &acq_poll, &blocked_idx) == VK_NOT_READY);
   CHECK(mock.acquire_drawable_calls == 0);

   uint64_t t0 = now_monotonic_ns();
   VkAcquireNextImageInfoKHR acq_wait = {
      .sType = VK_STRUCTURE_TYPE_ACQUIRE_NEXT_IMAGE_INFO_KHR,
      .timeout = 15000000ull, /* 15 ms */
   };
   CHECK(chain->acquire_next_image(chain, &acq_wait, &blocked_idx) == VK_TIMEOUT);
   uint64_t elapsed_ns = now_monotonic_ns() - t0;
   CHECK(elapsed_ns >= 10000000ull);
   CHECK(mock.acquire_drawable_calls == 0);

   /* 4. Present slot 2 out-of-order with a future VK_EXT_present_timing target:
    * fence wait happens before lazy drawable acquire, target_ca_sec is preserved,
    * and presented handler fires back into timing notification. */
   mock.event_count = 0;
   uint64_t target_mono = now_monotonic_ns() + 25000000ull; /* +25 ms */
   struct wsi_image_timing_request req = {
      .serial = 77,
      .time = target_mono,
      .flags = 0,
      .feedback = VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT,
   };
   chain->set_timing_request(chain, &req);
   CHECK(chain->queue_present(chain, 2, 11, NULL) == VK_SUCCESS);

   CHECK(mock.acquire_drawable_calls == 1);
   CHECK(mock.blit_and_present_calls == 1);
   CHECK(mock.add_handler_calls == 1);
   CHECK(mock.live_drawables == 0);
   CHECK(mock.event_count == 4);
   CHECK(mock.events[0] == EVT_WAIT_FENCE);
   CHECK(mock.events[1] == EVT_ACQUIRE_DRAWABLE);
   CHECK(mock.events[2] == EVT_ADD_HANDLER);
   CHECK(mock.events[3] == EVT_BLIT_AND_PRESENT);
   CHECK(fabs((mock.last_target_ca_sec - mock.now_ca_sec) - 0.025) < 0.005);
   CHECK(mock.last_handler != NULL);
   CHECK(mock.last_handler_present_id == 11);
   CHECK(mock.last_handler_serial == 77);
   CHECK(mock.last_handler_image_index == 2);

   /* Fire presented callback and drain via poll_timing_request. */
   mock_fire_last_handler(mock.now_ca_sec + 0.025);
   chain->poll_timing_request(chain);
   CHECK(mock.timing_notify_calls == 1);
   CHECK(mock.last_notify_serial == 77);
   CHECK(mock.last_notify_time_ns > 0);

   /* Re-acquiring picks slot 2, waits on its pending_blit, and still does not acquire a drawable. */
   uint32_t reacquired = UINT32_MAX;
   CHECK(chain->acquire_next_image(chain, &acq_poll, &reacquired) == VK_SUCCESS);
   CHECK(reacquired == 2);
   CHECK(mock.wait_blit_pending_calls == 1);
   CHECK(mock.acquire_drawable_calls == 1);

   /* 5. Releasing images without presenting frees slots cleanly without leaking drawables. */
   const uint32_t rel_indices[2] = { 1, 4 };
   CHECK(chain->release_images(chain, 2, rel_indices) == VK_SUCCESS);
   CHECK(mock.release_drawable_calls == 0);
   CHECK(mock.live_drawables == 0);

   uint32_t a1 = UINT32_MAX, a2 = UINT32_MAX;
   CHECK(chain->acquire_next_image(chain, &acq_poll, &a1) == VK_SUCCESS);
   CHECK(chain->acquire_next_image(chain, &acq_poll, &a2) == VK_SUCCESS);
   CHECK((a1 == 4 && a2 == 1) || (a1 == 1 && a2 == 4));
   CHECK(mock.acquire_drawable_calls == 1);
   CHECK(chain->acquire_next_image(chain, &acq_poll, &blocked_idx) == VK_NOT_READY);

   /* 6. Concurrent waiter wakes up when another thread releases or presents a slot. */
   pthread_t thr;
   struct delayed_action rel_act = {
      .chain = chain,
      .image_index = 5,
      .do_present = false,
      .delay_ms = 15,
   };
   CHECK(pthread_create(&thr, NULL, delayed_worker, &rel_act) == 0);
   VkAcquireNextImageInfoKHR acq_long = {
      .sType = VK_STRUCTURE_TYPE_ACQUIRE_NEXT_IMAGE_INFO_KHR,
      .timeout = 2000000000ull, /* 2 s */
   };
   uint32_t woken_rel = UINT32_MAX;
   CHECK(chain->acquire_next_image(chain, &acq_long, &woken_rel) == VK_SUCCESS);
   CHECK(woken_rel == 5);
   CHECK(pthread_join(thr, NULL) == 0);

   struct delayed_action pres_act = {
      .chain = chain,
      .image_index = 3,
      .do_present = true,
      .delay_ms = 15,
   };
   CHECK(pthread_create(&thr, NULL, delayed_worker, &pres_act) == 0);
   VkAcquireNextImageInfoKHR acq_inf = {
      .sType = VK_STRUCTURE_TYPE_ACQUIRE_NEXT_IMAGE_INFO_KHR,
      .timeout = UINT64_MAX,
   };
   uint32_t woken_pres = UINT32_MAX;
   CHECK(chain->acquire_next_image(chain, &acq_inf, &woken_pres) == VK_SUCCESS);
   CHECK(woken_pres == 3);
   CHECK(pthread_join(thr, NULL) == 0);
   CHECK(mock.wait_blit_pending_calls == 2);
   mock_fire_last_handler(mock.now_ca_sec + 0.030);

   /* 7. Occluded/NULL drawable reports discarded timing feedback (0 ns), wakes present_wait,
    * and releases the slot without hanging. */
   mock.return_null_drawable = true;
   uint32_t blits_before = mock.blit_and_present_calls;
   struct wsi_image_timing_request occ_req = {
      .serial = 88,
      .time = 0,
      .flags = 0,
      .feedback = VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT,
   };
   chain->set_timing_request(chain, &occ_req);
   CHECK(chain->queue_present(chain, 0, 55, NULL) == VK_SUCCESS);
   CHECK(mock.blit_and_present_calls == blits_before);
   CHECK(chain->wait_for_present(chain, 55, 100000000ull) == VK_SUCCESS);
   chain->poll_timing_request(chain);
   CHECK(mock.timing_notify_calls == 2);
   CHECK(mock.last_notify_serial == 88);
   CHECK(mock.last_notify_time_ns == 0);

   /* Re-acquire slot 0, then verify resize reports VK_SUBOPTIMAL_KHR even on NULL drawable. */
   uint32_t slot0 = UINT32_MAX;
   CHECK(chain->acquire_next_image(chain, &acq_poll, &slot0) == VK_SUCCESS);
   CHECK(slot0 == 0);
   mock.layer_w = 1280;
   CHECK(chain->queue_present(chain, 0, 0, NULL) == VK_SUBOPTIMAL_KHR);
   mock.layer_w = 1920;
   mock.return_null_drawable = false;

   /* 8. WaitForFences failure returns error without acquiring a drawable and frees the slot. */
   CHECK(chain->acquire_next_image(chain, &acq_poll, &slot0) == VK_SUCCESS);
   CHECK(slot0 == 0);
   uint32_t acq_before_err = mock.acquire_drawable_calls;
   mock.wait_fences_result = VK_ERROR_DEVICE_LOST;
   CHECK(chain->queue_present(chain, 0, 0, NULL) == VK_ERROR_DEVICE_LOST);
   CHECK(mock.acquire_drawable_calls == acq_before_err);
   mock.wait_fences_result = VK_SUCCESS;
   CHECK(chain->acquire_next_image(chain, &acq_poll, &slot0) == VK_SUCCESS);
   CHECK(slot0 == 0);

   CHECK(chain->destroy(chain, &test_allocator) == VK_SUCCESS);
   /* Fire lingering presented handler after swapchain destroy to verify ref-counted present_info cleanup. */
   mock_fire_last_handler(mock.now_ca_sec + 0.015);
   CHECK(mock.live_drawables == 0);
   test_env_finish(&env);
}

static void
test_non_cpu_present_path_preserved(void)
{
   mock_reset();
   struct test_env env;
   test_env_init(&env, true /* direct Metal bind */);

   VkSurfaceCapabilities2KHR caps = {
      .sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR,
   };
   CHECK(env.iface->get_capabilities2(&env.surface.base, &env.wsi, NULL, &caps) == VK_SUCCESS);
   CHECK(caps.surfaceCapabilities.minImageCount == 3);
   CHECK(caps.surfaceCapabilities.maxImageCount == 3);

   struct wsi_swapchain *chain =
      create_test_swapchain(&env, 3, VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT);

   VkAcquireNextImageInfoKHR acq = {
      .sType = VK_STRUCTURE_TYPE_ACQUIRE_NEXT_IMAGE_INFO_KHR,
      .timeout = 0,
   };
   uint32_t idx0 = UINT32_MAX, idx1 = UINT32_MAX;
   CHECK(chain->acquire_next_image(chain, &acq, &idx0) == VK_SUCCESS);
   CHECK(idx0 == 0);
   CHECK(mock.acquire_drawable_calls == 1);
   CHECK(mock.bind_drawable_calls == 1);
   CHECK(mock.cmd_blit_image_calls == 1);
   CHECK(mock.encode_present_calls == 1);
   CHECK(mock.live_drawables == 1);

   CHECK(chain->acquire_next_image(chain, &acq, &idx1) == VK_SUCCESS);
   CHECK(idx1 == 1);
   CHECK(mock.acquire_drawable_calls == 2);
   CHECK(mock.live_drawables == 2);

   /* Present slot 0 with a future target time via wsi_metal_layer_present. */
   struct wsi_image_timing_request req = {
      .serial = 5,
      .time = now_monotonic_ns() + 15000000ull,
      .flags = 0,
      .feedback = VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT,
   };
   chain->set_timing_request(chain, &req);
   CHECK(chain->queue_present(chain, idx0, 0, NULL) == VK_SUCCESS);
   CHECK(mock.layer_present_calls == 1);
   CHECK(mock.blit_and_present_calls == 0);
   CHECK(mock.live_drawables == 1);
   CHECK(fabs((mock.last_target_ca_sec - mock.now_ca_sec) - 0.015) < 0.005);

   /* Release slot 1 without presenting frees command buffer + drawable. */
   CHECK(chain->release_images(chain, 1, &idx1) == VK_SUCCESS);
   CHECK(mock.free_cmd_buffers_calls == 1);
   CHECK(mock.release_drawable_calls == 1);
   CHECK(mock.live_drawables == 0);

   CHECK(chain->destroy(chain, &test_allocator) == VK_SUCCESS);
   /* Fire lingering presented handler after swapchain destroy to verify ref-counted present_info cleanup. */
   mock_fire_last_handler(mock.now_ca_sec + 0.015);
   CHECK(mock.live_drawables == 0);
   test_env_finish(&env);
}

static void
test_eager_opt_out_env_in_child(void)
{
   fflush(stdout);
   pid_t pid = fork();
   CHECK(pid >= 0);
   if (pid == 0) {
      failures = 0;
      checks = 0;
      setenv("GARNET_WSI_EAGER_DRAWABLE", "1", 1);
      mock_reset();

      struct test_env env;
      test_env_init(&env, false);

      VkSurfaceCapabilities2KHR caps = {
         .sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR,
      };
      CHECK(env.iface->get_capabilities2(&env.surface.base, &env.wsi, NULL, &caps) == VK_SUCCESS);
      CHECK(caps.surfaceCapabilities.minImageCount == 3);
      CHECK(caps.surfaceCapabilities.maxImageCount == 3);

      struct wsi_swapchain *chain = create_test_swapchain(&env, 3, 0);
      VkAcquireNextImageInfoKHR acq = {
         .sType = VK_STRUCTURE_TYPE_ACQUIRE_NEXT_IMAGE_INFO_KHR,
         .timeout = 0,
      };
      uint32_t i0 = UINT32_MAX, i1 = UINT32_MAX;
      CHECK(chain->acquire_next_image(chain, &acq, &i0) == VK_SUCCESS);
      CHECK(chain->acquire_next_image(chain, &acq, &i1) == VK_SUCCESS);
      CHECK(mock.acquire_drawable_calls == 2);
      CHECK(mock.live_drawables == 2);

      /* Releasing slot 1 releases its eagerly acquired drawable. */
      CHECK(chain->release_images(chain, 1, &i1) == VK_SUCCESS);
      CHECK(mock.release_drawable_calls == 1);
      CHECK(mock.live_drawables == 1);

      /* Presenting slot 0 uses its eagerly acquired drawable (no extra acquire). */
      CHECK(chain->queue_present(chain, i0, 0, NULL) == VK_SUCCESS);
      CHECK(mock.acquire_drawable_calls == 2);
      CHECK(mock.blit_and_present_calls == 1);
      CHECK(mock.live_drawables == 0);

      CHECK(chain->destroy(chain, &test_allocator) == VK_SUCCESS);
      test_env_finish(&env);
      _exit(failures != 0 ? 1 : 0);
   }

   int status = 0;
   CHECK(waitpid(pid, &status, 0) == pid);
   CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int
main(void)
{
   /* Run eager opt-out fork first before parent caches env var as lazy. */
   test_eager_opt_out_env_in_child();
   test_lazy_acquire_present_release_and_timeout();
   test_non_cpu_present_path_preserved();

   printf("wsi_metal_lazy_drawable_test: %d checks, %d failures\n", checks, failures);
   return failures != 0;
}
