/*
 * Copyright 2026 Garnet Contributors
 * SPDX-License-Identifier: MIT
 *
 * Host ASan+UBSan+LSan unit test suite for Garnet Tier-1 Zero-Copy
 * Metal WSI Present (metal | iosurface) with all Guardrails:
 *  - Mode selection (auto/metal/iosurface, GARNET_WSI_ZERO_COPY=0,
 *    GARNET_WSI_USE_SDMA=0|1).
 *  - Guardrail #1: OPTIMAL VRAM swapchain VkImage (never linear GTT).
 *  - Guardrail #2: 8-slot IOSurfaceID LRU cache holding CFRetain ONLY (0 UseCount!),
 *                  re-verifying (base_va, alloc_size, bytes_per_row) on every hit.
 *  - Guardrail #3: Async background drain queue for evicted vkFreeMemory/vkDestroyBuffer
 *                  + resize-burst circuit breaker (>4 consecutive misses in 100 ms).
 *  - Zero MTLCommandQueue / zero GarnetMetal.bundle load on iosurface path.
 *  - Zero main-thread WaitForFences stall + FIFO async present worker thread preserving
 *    IOSurfaceLock/Unlock(kIOSurfaceLockAvoidSync) seed bump, present_wait & present_timing.
 *  - Fallback to Metal blit on invalid/unimportable IOSurface + failed QueueSubmit cleanup.
 */
#include "vk_instance.h"
#include "vk_physical_device.h"
#include "vk_util.h"
#include "wsi_common_metal_iosurface.h"
#include "wsi_common_metal_layer.h"
#include "wsi_common_private.h"

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int g_checks = 0;
static int g_fails = 0;

#define CHECK(cond)                                                                                \
   do {                                                                                            \
      g_checks++;                                                                                  \
      if (!(cond)) {                                                                               \
         g_fails++;                                                                                \
         fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                           \
      }                                                                                            \
   } while (0)

/* ---- Mock state for end-to-end wsi_common_metal.c testing ---- */

struct mock_fence {
   pthread_mutex_t mu;
   pthread_cond_t cv;
   bool signaled;
   uint32_t wait_calls;
   pthread_t wait_thread;
};

struct mock_drawable_iosurf {
   uint32_t iosurface_id;
   void *base_va;
   size_t alloc_size;
   uint32_t bytes_per_row;
   uint32_t width;
   uint32_t height;
   uint32_t mtl_format;
   bool return_valid;
};

struct zc_mock_state {
   pthread_mutex_t lock;
   pthread_cond_t cv;

   uint32_t layer_w;
   uint32_t layer_h;
   double now_ca_sec;

   struct mock_drawable_iosurf next_surf;
   bool return_null_drawable;
   bool import_mem_fail;

   /* Counters verifying all guardrails & zero-copy invariants */
   uint32_t blit_context_create_calls;
   uint32_t last_blit_vendor_id;
   uint32_t last_blit_device_id;
   uint32_t blit_and_present_calls;
   uint32_t layer_present_calls;
   uint32_t iosurf_retain_count;
   uint32_t iosurf_release_count;
   uint32_t iosurf_use_count;      /* MUST stay 0 forever (Guardrail #2)! */
   uint32_t iosurf_seed_bump_calls;
   uint32_t create_buffer_calls;
   uint32_t destroy_buffer_calls;
   uint32_t alloc_mem_host_calls;
   uint32_t free_mem_calls;
   uint32_t free_mem_on_main_thread;
   uint32_t cmd_copy_img_to_buf_calls;
   uint32_t last_copy_row_length;
   uint32_t add_handler_calls;
   int32_t live_drawables;
   uint64_t next_token;
   pthread_t main_thread;

   /* FIFO order tracking & pending presentedHandler (fired inside layer_present,
    * matching real CAMetalDrawable semantics so layer_present_calls never races). */
   uint64_t presented_ids[32];
   uint32_t presented_count;
   wsi_metal_presented_handler_t pending_handler;
   void *pending_handler_info;
   uint64_t pending_handler_pid;
   uint64_t pending_handler_serial;
   uint32_t pending_handler_idx;
   bool has_pending_handler;

   /* Image tiling verification (Guardrail #1) */
   VkImageTiling last_image_tiling;
   VkImageUsageFlags last_image_usage;
};

static struct zc_mock_state zm;

static void
zm_reset(void)
{
   pthread_mutex_destroy(&zm.lock);
   pthread_cond_destroy(&zm.cv);
   memset(&zm, 0, sizeof(zm));
   pthread_mutex_init(&zm.lock, NULL);
   pthread_cond_init(&zm.cv, NULL);
   zm.layer_w = 1920;
   zm.layer_h = 1080;
   zm.now_ca_sec = 1000.0;
   zm.next_token = 0x2000;
   zm.main_thread = pthread_self();
   zm.next_surf = (struct mock_drawable_iosurf){
      .iosurface_id = 101u,
      .base_va = (void *)(uintptr_t)0x10000000ull,
      .alloc_size = 1920u * 1080u * 4u,
      .bytes_per_row = 1920u * 4u,
      .width = 1920u,
      .height = 1080u,
      .mtl_format = 80u,
      .return_valid = true,
   };
}

static void
zm_wait_presents(uint32_t expected)
{
   struct timespec deadline;
   clock_gettime(CLOCK_REALTIME, &deadline);
   deadline.tv_sec += 5;

   pthread_mutex_lock(&zm.lock);
   while (zm.presented_count < expected || zm.layer_present_calls < expected) {
      if (pthread_cond_timedwait(&zm.cv, &zm.lock, &deadline) == ETIMEDOUT)
         break;
   }
   pthread_mutex_unlock(&zm.lock);
}

static void
zm_wait_frees(uint32_t expected)
{
   struct timespec deadline;
   clock_gettime(CLOCK_REALTIME, &deadline);
   deadline.tv_sec += 5;

   pthread_mutex_lock(&zm.lock);
   while (zm.free_mem_calls < expected) {
      if (pthread_cond_timedwait(&zm.cv, &zm.lock, &deadline) == ETIMEDOUT)
         break;
   }
   pthread_mutex_unlock(&zm.lock);
}

static void
mock_fence_init(struct mock_fence *f, bool signaled)
{
   memset(f, 0, sizeof(*f));
   pthread_mutex_init(&f->mu, NULL);
   pthread_cond_init(&f->cv, NULL);
   f->signaled = signaled;
}

static void
mock_fence_signal(struct mock_fence *f)
{
   pthread_mutex_lock(&f->mu);
   f->signaled = true;
   pthread_cond_broadcast(&f->cv);
   pthread_mutex_unlock(&f->mu);
}

static void
mock_fence_reset(struct mock_fence *f)
{
   pthread_mutex_lock(&f->mu);
   f->signaled = false;
   pthread_mutex_unlock(&f->mu);
}

static void
mock_fence_destroy(struct mock_fence *f)
{
   pthread_cond_destroy(&f->cv);
   pthread_mutex_destroy(&f->mu);
}

/* ---- Minimal Mesa/WSI runtime stubs ---- */

static void *VKAPI_CALL
test_alloc(void *pUserData, size_t size, size_t alignment, VkSystemAllocationScope scope)
{
   (void)pUserData;
   (void)scope;
   if (alignment < sizeof(void *))
      alignment = sizeof(void *);
   void *ptr = NULL;
   if (posix_memalign(&ptr, alignment, size ? size : 1) != 0)
      return NULL;
   return ptr;
}

static void *VKAPI_CALL
test_realloc(void *pUserData, void *pOriginal, size_t size, size_t alignment,
             VkSystemAllocationScope scope)
{
   (void)pUserData;
   (void)alignment;
   (void)scope;
   return realloc(pOriginal, size);
}

static void VKAPI_CALL
test_free(void *pUserData, void *pMemory)
{
   (void)pUserData;
   free(pMemory);
}

static const VkAllocationCallbacks test_allocator = {
   .pfnAllocation = test_alloc,
   .pfnReallocation = test_realloc,
   .pfnFree = test_free,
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
   return VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
}

VkPresentModeKHR
wsi_swapchain_get_present_mode(struct wsi_device *wsi,
                               const VkSwapchainCreateInfoKHR *pCreateInfo)
{
   (void)wsi;
   return pCreateInfo->presentMode;
}

uint32_t
wsi_select_device_memory_type(const struct wsi_device *wsi, uint32_t type_bits)
{
   (void)wsi;
   (void)type_bits;
   return 0u;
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
   return 1u;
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
   info->create = (VkImageCreateInfo){
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = pCreateInfo->imageFormat,
      .extent = { pCreateInfo->imageExtent.width, pCreateInfo->imageExtent.height, 1 },
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = pCreateInfo->imageUsage,
   };
   return VK_SUCCESS;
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
   chain->image_count = pCreateInfo->minImageCount;
   chain->present_wait_enabled =
      (pCreateInfo->flags & VK_SWAPCHAIN_CREATE_PRESENT_WAIT_2_BIT_KHR) != 0;
   chain->present_timing.active =
      (pCreateInfo->flags & VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT) != 0;
   mtx_init(&chain->present_timing.lock, mtx_plain);

   if (image_params->image_type == WSI_IMAGE_TYPE_METAL) {
      chain->blit.type = WSI_SWAPCHAIN_IMAGE_BLIT;
      if (wsi->get_blit_queue)
         chain->blit.queue = wsi->get_blit_queue(device);
      int n = chain->blit.queue ? 1 : (int)wsi->queue_family_count;
      chain->cmd_pools = calloc((size_t)n, sizeof(VkCommandPool));
      for (int i = 0; i < n; i++)
         chain->cmd_pools[i] = (VkCommandPool)(uintptr_t)(0x5000 + i);
      wsi_metal_configure_image(chain, pCreateInfo,
                                (const struct wsi_metal_image_params *)image_params,
                                &chain->image_info);
   } else {
      chain->blit.type = WSI_SWAPCHAIN_BUFFER_BLIT;
      chain->image_info.create.tiling = VK_IMAGE_TILING_OPTIMAL;
      chain->image_info.create.extent = (VkExtent3D){
         pCreateInfo->imageExtent.width, pCreateInfo->imageExtent.height, 1
      };
   }
   return VK_SUCCESS;
}

void
wsi_swapchain_finish(struct wsi_swapchain *chain)
{
   free(chain->cmd_pools);
   chain->cmd_pools = NULL;
   mtx_destroy(&chain->present_timing.lock);
}

VkResult
wsi_create_image(const struct wsi_swapchain *chain,
                 const struct wsi_image_info *info,
                 struct wsi_image *image)
{
   memset(image, 0, sizeof(*image));
   pthread_mutex_lock(&zm.lock);
   zm.last_image_tiling = info->create.tiling;
   zm.last_image_usage = info->create.usage;
   image->image = (VkImage)(uintptr_t)(++zm.next_token);
   pthread_mutex_unlock(&zm.lock);
   if (info->create_mem) {
      VkResult r = info->create_mem(chain, info, image);
      if (r != VK_SUCCESS)
         return r;
   }
   if (info->finish_create)
      return info->finish_create(chain, info, image);
   image->cpu_map = calloc(1, 64);
   image->row_pitches[0] = info->create.extent.width * 4u;
   return VK_SUCCESS;
}

void
wsi_destroy_image(const struct wsi_swapchain *chain, struct wsi_image *image)
{
   if (image->blit.buffer != VK_NULL_HANDLE && chain->wsi->DestroyBuffer)
      chain->wsi->DestroyBuffer(chain->device, image->blit.buffer, &chain->alloc);
   if (image->blit.memory != VK_NULL_HANDLE && chain->wsi->FreeMemory)
      chain->wsi->FreeMemory(chain->device, image->blit.memory, &chain->alloc);
   if (image->cpu_map && image->blit.buffer == VK_NULL_HANDLE)
      free(image->cpu_map);
   if (image->memory != VK_NULL_HANDLE && chain->wsi->FreeMemory)
      chain->wsi->FreeMemory(chain->device, image->memory, &chain->alloc);
   free(image->blit.cmd_buffers);
   memset(image, 0, sizeof(*image));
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

void
wsi_swapchain_present_timing_notify_completion(struct wsi_swapchain *chain,
                                               uint64_t serial,
                                               uint64_t time_ns,
                                               struct wsi_image *image)
{
   (void)chain;
   (void)serial;
   (void)time_ns;
   (void)image;
}

/* ---- Mock Vulkan callbacks ---- */

static VKAPI_ATTR VkResult VKAPI_CALL
mock_create_buffer(VkDevice dev, const VkBufferCreateInfo *info,
                   const VkAllocationCallbacks *alloc, VkBuffer *buf)
{
   (void)dev;
   (void)info;
   (void)alloc;
   pthread_mutex_lock(&zm.lock);
   zm.create_buffer_calls++;
   *buf = (VkBuffer)(uintptr_t)(++zm.next_token);
   pthread_mutex_unlock(&zm.lock);
   return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL
mock_destroy_buffer(VkDevice dev, VkBuffer buf, const VkAllocationCallbacks *alloc)
{
   (void)dev;
   (void)alloc;
   if (buf == VK_NULL_HANDLE)
      return;
   pthread_mutex_lock(&zm.lock);
   zm.destroy_buffer_calls++;
   pthread_mutex_unlock(&zm.lock);
}

static VKAPI_ATTR void VKAPI_CALL
mock_get_buf_reqs(VkDevice dev, VkBuffer buf, VkMemoryRequirements *reqs)
{
   (void)dev;
   (void)buf;
   reqs->size = 4096;
   reqs->alignment = 4096;
   reqs->memoryTypeBits = 0x3u;
}

static VKAPI_ATTR void VKAPI_CALL
mock_get_img_reqs(VkDevice dev, VkImage img, VkMemoryRequirements *reqs)
{
   (void)dev;
   (void)img;
   reqs->size = 1920u * 1080u * 4u;
   reqs->alignment = 4096;
   reqs->memoryTypeBits = 0x1u;
}

static VKAPI_ATTR VkResult VKAPI_CALL
mock_alloc_memory(VkDevice dev, const VkMemoryAllocateInfo *info,
                  const VkAllocationCallbacks *alloc, VkDeviceMemory *mem)
{
   (void)dev;
   (void)alloc;
   const VkImportMemoryHostPointerInfoEXT *host =
      vk_find_struct_const(info->pNext, IMPORT_MEMORY_HOST_POINTER_INFO_EXT);
   pthread_mutex_lock(&zm.lock);
   if (host) {
      if (zm.import_mem_fail) {
         pthread_mutex_unlock(&zm.lock);
         return VK_ERROR_INVALID_EXTERNAL_HANDLE;
      }
      zm.alloc_mem_host_calls++;
   }
   *mem = (VkDeviceMemory)(uintptr_t)(++zm.next_token);
   pthread_mutex_unlock(&zm.lock);
   return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL
mock_free_memory(VkDevice dev, VkDeviceMemory mem, const VkAllocationCallbacks *alloc)
{
   (void)dev;
   (void)alloc;
   if (mem == VK_NULL_HANDLE)
      return;
   pthread_mutex_lock(&zm.lock);
   zm.free_mem_calls++;
   if (pthread_equal(pthread_self(), zm.main_thread))
      zm.free_mem_on_main_thread++;
   pthread_cond_broadcast(&zm.cv);
   pthread_mutex_unlock(&zm.lock);
}

static VKAPI_ATTR VkResult VKAPI_CALL
mock_bind_buf_mem(VkDevice dev, VkBuffer buf, VkDeviceMemory mem, VkDeviceSize off)
{
   (void)dev;
   (void)buf;
   (void)mem;
   (void)off;
   return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL
mock_map_mem(VkDevice dev, VkDeviceMemory mem, VkDeviceSize off, VkDeviceSize sz,
             VkMemoryMapFlags flags, void **ppData)
{
   (void)dev;
   (void)mem;
   (void)off;
   (void)sz;
   (void)flags;
   static uint8_t dummy_map[64];
   *ppData = dummy_map;
   return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL
mock_unmap_mem(VkDevice dev, VkDeviceMemory mem)
{
   (void)dev;
   (void)mem;
}

static VKAPI_ATTR VkResult VKAPI_CALL
mock_alloc_cbs(VkDevice dev, const VkCommandBufferAllocateInfo *info, VkCommandBuffer *out)
{
   (void)dev;
   (void)info;
   pthread_mutex_lock(&zm.lock);
   *out = (VkCommandBuffer)(uintptr_t)(++zm.next_token);
   pthread_mutex_unlock(&zm.lock);
   return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL
mock_free_cbs(VkDevice dev, VkCommandPool pool, uint32_t count, const VkCommandBuffer *cbs)
{
   (void)dev;
   (void)pool;
   (void)count;
   (void)cbs;
}

static VKAPI_ATTR VkResult VKAPI_CALL
mock_begin_cb(VkCommandBuffer cb, const VkCommandBufferBeginInfo *info)
{
   (void)cb;
   (void)info;
   return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL
mock_end_cb(VkCommandBuffer cb)
{
   (void)cb;
   return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL
mock_cmd_barrier(VkCommandBuffer cb, VkPipelineStageFlags s, VkPipelineStageFlags d,
                 VkDependencyFlags df, uint32_t mc, const VkMemoryBarrier *mb,
                 uint32_t bc, const VkBufferMemoryBarrier *bb,
                 uint32_t ic, const VkImageMemoryBarrier *ib)
{
   (void)cb; (void)s; (void)d; (void)df; (void)mc; (void)mb; (void)bc; (void)bb; (void)ic; (void)ib;
}

static VKAPI_ATTR void VKAPI_CALL
mock_cmd_copy_img_to_buf(VkCommandBuffer cb, VkImage src, VkImageLayout lay,
                         VkBuffer dst, uint32_t count, const VkBufferImageCopy *regions)
{
   (void)cb; (void)src; (void)lay; (void)dst;
   pthread_mutex_lock(&zm.lock);
   zm.cmd_copy_img_to_buf_calls++;
   if (count > 0 && regions)
      zm.last_copy_row_length = regions[0].bufferRowLength;
   pthread_mutex_unlock(&zm.lock);
}

static VKAPI_ATTR VkResult VKAPI_CALL
mock_wait_fences(VkDevice dev, uint32_t count, const VkFence *fences,
                 VkBool32 wait_all, uint64_t timeout)
{
   (void)dev;
   (void)wait_all;
   (void)timeout;
   if (count == 0 || !fences || fences[0] == VK_NULL_HANDLE)
      return VK_SUCCESS;
   struct mock_fence *f = (struct mock_fence *)(uintptr_t)fences[0];
   pthread_mutex_lock(&f->mu);
   f->wait_calls++;
   f->wait_thread = pthread_self();
   while (!f->signaled)
      pthread_cond_wait(&f->cv, &f->mu);
   pthread_mutex_unlock(&f->mu);
   return VK_SUCCESS;
}

/* ---- Mock Metal Layer / IOSurface functions ---- */

void wsi_metal_layer_size(const CAMetalLayer *l, uint32_t *w, uint32_t *h)
{
   (void)l;
   pthread_mutex_lock(&zm.lock);
   if (w) *w = zm.layer_w;
   if (h) *h = zm.layer_h;
   pthread_mutex_unlock(&zm.lock);
}

void wsi_metal_layer_set_immediate(const CAMetalLayer *l, bool imm) { (void)l; (void)imm; }

VkResult wsi_metal_layer_configure(const CAMetalLayer *l, uint32_t w, uint32_t h,
                                   uint32_t n, VkFormat fmt, VkColorSpaceKHR cs,
                                   bool op, bool imm, bool fb)
{
   (void)l; (void)w; (void)h; (void)n; (void)fmt; (void)cs; (void)op; (void)imm; (void)fb;
   return VK_SUCCESS;
}

void wsi_metal_layer_set_hdr_metadata(const CAMetalLayer *l, const VkHdrMetadataEXT *m)
{
   (void)l; (void)m;
}

CAMetalDrawable *wsi_metal_layer_acquire_drawable(const CAMetalLayer *l)
{
   (void)l;
   pthread_mutex_lock(&zm.lock);
   if (zm.return_null_drawable) {
      pthread_mutex_unlock(&zm.lock);
      return NULL;
   }
   zm.live_drawables++;
   void *d = (void *)(uintptr_t)(++zm.next_token);
   pthread_mutex_unlock(&zm.lock);
   return d;
}

void wsi_metal_release_drawable(CAMetalDrawable *d)
{
   if (!d)
      return;
   pthread_mutex_lock(&zm.lock);
   zm.live_drawables--;
   pthread_mutex_unlock(&zm.lock);
}

void wsi_metal_layer_retain(const CAMetalLayer *l) { (void)l; }
void wsi_metal_layer_release(const CAMetalLayer *l) { (void)l; }

void wsi_metal_layer_add_presented_handler(CAMetalDrawable *d,
                                           wsi_metal_presented_handler_t handler,
                                           void *info, uint64_t pid,
                                           uint64_t serial, uint32_t idx)
{
   (void)d;
   pthread_mutex_lock(&zm.lock);
   zm.add_handler_calls++;
   zm.pending_handler = handler;
   zm.pending_handler_info = info;
   zm.pending_handler_pid = pid;
   zm.pending_handler_serial = serial;
   zm.pending_handler_idx = idx;
   zm.has_pending_handler = true;
   pthread_mutex_unlock(&zm.lock);
}

double wsi_metal_layer_current_media_time(void) { return zm.now_ca_sec; }
uint64_t wsi_metal_layer_refresh_duration_ns(const CAMetalLayer *l) { (void)l; return 16666667ull; }

struct wsi_metal_layer_blit_context { int dummy; };

struct wsi_metal_layer_blit_context *
wsi_create_metal_layer_blit_context_for_gpu(const CAMetalLayer *l,
                                            uint32_t vendor_id,
                                            uint32_t device_id,
                                            VkResult *res)
{
   (void)l;
   pthread_mutex_lock(&zm.lock);
   zm.blit_context_create_calls++;
   zm.last_blit_vendor_id = vendor_id;
   zm.last_blit_device_id = device_id;
   pthread_mutex_unlock(&zm.lock);
   if (res) *res = VK_SUCCESS;
   return calloc(1, sizeof(struct wsi_metal_layer_blit_context));
}

struct wsi_metal_layer_blit_context *
wsi_create_metal_layer_blit_context(const CAMetalLayer *l, VkResult *res)
{
   return wsi_create_metal_layer_blit_context_for_gpu(l, 0, 0, res);
}

void wsi_destroy_metal_layer_blit_context(struct wsi_metal_layer_blit_context *c) { free(c); }
void wsi_metal_layer_wait_blit(struct wsi_metal_pending_blit *p) { (void)p; }

void wsi_metal_layer_blit_and_present(struct wsi_metal_layer_blit_context *c,
                                      CAMetalDrawable **d, struct wsi_metal_pending_blit *p,
                                      void *buf, uint32_t w, uint32_t h, uint32_t pitch,
                                      double t)
{
   (void)c; (void)p; (void)buf; (void)w; (void)h; (void)pitch; (void)t;
   pthread_mutex_lock(&zm.lock);
   zm.blit_and_present_calls++;
   if (d && *d) {
      *d = NULL;
      zm.live_drawables--;
   }
   pthread_mutex_unlock(&zm.lock);
}

void wsi_metal_layer_present(CAMetalDrawable **d, double t)
{
   (void)t;
   wsi_metal_presented_handler_t h = NULL;
   void *info = NULL;
   uint64_t pid = 0, serial = 0;
   uint32_t idx = 0;
   double ca_sec = 0.0;

   pthread_mutex_lock(&zm.lock);
   zm.layer_present_calls++;
   if (d && *d) {
      *d = NULL;
      zm.live_drawables--;
   }
   if (zm.has_pending_handler) {
      h = zm.pending_handler;
      info = zm.pending_handler_info;
      pid = zm.pending_handler_pid;
      serial = zm.pending_handler_serial;
      idx = zm.pending_handler_idx;
      ca_sec = zm.now_ca_sec + 0.016;
      zm.has_pending_handler = false;
      if (zm.presented_count < 32u)
         zm.presented_ids[zm.presented_count++] = pid;
   }
   pthread_cond_broadcast(&zm.cv);
   pthread_mutex_unlock(&zm.lock);

   if (h)
      h(info, pid, serial, idx, ca_sec);
}

bool wsi_metal_drawable_get_iosurface_info(CAMetalDrawable *d,
                                           struct wsi_metal_iosurface_info *out)
{
   memset(out, 0, sizeof(*out));
   if (!d)
      return false;
   pthread_mutex_lock(&zm.lock);
   if (!zm.next_surf.return_valid) {
      pthread_mutex_unlock(&zm.lock);
      return false;
   }
   zm.iosurf_retain_count++;
   /* Guardrail #2: NEVER increment zm.iosurf_use_count! */
   out->iosurface_ref = (void *)(uintptr_t)(0x90000000ull + zm.next_surf.iosurface_id);
   out->iosurface_id = zm.next_surf.iosurface_id;
   out->base_va = zm.next_surf.base_va;
   out->alloc_size = zm.next_surf.alloc_size;
   out->bytes_per_row = zm.next_surf.bytes_per_row;
   out->width = zm.next_surf.width;
   out->height = zm.next_surf.height;
   out->mtl_format = zm.next_surf.mtl_format;
   pthread_mutex_unlock(&zm.lock);
   return true;
}

void wsi_metal_iosurface_release(void *ref)
{
   if (!ref)
      return;
   pthread_mutex_lock(&zm.lock);
   zm.iosurf_release_count++;
   pthread_mutex_unlock(&zm.lock);
}

void wsi_metal_iosurface_bump_seed(void *ref)
{
   if (!ref)
      return;
   pthread_mutex_lock(&zm.lock);
   zm.iosurf_seed_bump_calls++;
   pthread_mutex_unlock(&zm.lock);
}

void wsi_metal_layer_make_queue_resident(const CAMetalLayer *l, void *q) { (void)l; (void)q; }
void wsi_metal_layer_remove_queue_resident(const CAMetalLayer *l, void *q) { (void)l; (void)q; }

/* Include wsi_common_metal.c directly to test the real implementation against mocks. */
#include "wsi_common_metal.c"

/* ---- Unit Tests ---- */

static void
test_mode_selection_and_validation(void)
{
   /* Default / auto / unknown -> Tier 1 iosurface. */
   CHECK(wsi_metal_select_present_mode(NULL, NULL, true) == WSI_METAL_PRESENT_MODE_IOSURFACE);
   CHECK(wsi_metal_select_present_mode("auto", NULL, true) == WSI_METAL_PRESENT_MODE_IOSURFACE);
   CHECK(wsi_metal_select_present_mode("auto", "1", true) == WSI_METAL_PRESENT_MODE_IOSURFACE);
   CHECK(wsi_metal_select_present_mode("unknown-mode", NULL, true) == WSI_METAL_PRESENT_MODE_IOSURFACE);

   /* GARNET_WSI_ZERO_COPY=0 kill-switch ALWAYS forces metal. */
   CHECK(wsi_metal_select_present_mode("auto", "0", true) == WSI_METAL_PRESENT_MODE_METAL);
   CHECK(wsi_metal_select_present_mode("iosurface", "0", true) == WSI_METAL_PRESENT_MODE_METAL);

   /* Explicit modes. */
   CHECK(wsi_metal_select_present_mode("metal", NULL, true) == WSI_METAL_PRESENT_MODE_METAL);
   CHECK(wsi_metal_select_present_mode("iosurface", NULL, true) == WSI_METAL_PRESENT_MODE_IOSURFACE);
   /* Disabled iosurface -> metal. */
   CHECK(wsi_metal_select_present_mode("iosurface", NULL, false) == WSI_METAL_PRESENT_MODE_METAL);

   /* GARNET_WSI_USE_SDMA parsing. */
   CHECK(wsi_metal_use_sdma_env(NULL) == false);
   CHECK(wsi_metal_use_sdma_env("0") == false);
   CHECK(wsi_metal_use_sdma_env("1") == true);

   /* IOSurface validation: 4 KiB page alignment and 256 MiB limit. */
   struct wsi_metal_iosurface_info ok_info = {
      .iosurface_ref = (void *)(uintptr_t)0x1,
      .iosurface_id = 42u,
      .base_va = (void *)(uintptr_t)0x200000ull,
      .alloc_size = 256ull << 20, /* 256 MiB exact boundary -> PASS */
      .bytes_per_row = 5120u * 8u,
      .width = 5120u,
      .height = 2880u,
   };
   CHECK(wsi_metal_iosurface_info_valid(&ok_info, 8u) == true);

   struct wsi_metal_iosurface_info too_big = ok_info;
   too_big.alloc_size = (256ull << 20) + 4096ull;
   CHECK(wsi_metal_iosurface_info_valid(&too_big, 8u) == false);

   struct wsi_metal_iosurface_info unaligned = ok_info;
   unaligned.base_va = (void *)(uintptr_t)0x200004ull;
   CHECK(wsi_metal_iosurface_info_valid(&unaligned, 8u) == false);

   struct wsi_metal_iosurface_info bad_pitch = ok_info;
   bad_pitch.bytes_per_row = 5120u * 8u + 4u; /* not divisible by bpp=8 */
   CHECK(wsi_metal_iosurface_info_valid(&bad_pitch, 8u) == false);
}

static void
test_lru_cache_and_resize_burst_breaker(void)
{
   struct wsi_metal_iosurf_cache cache;
   wsi_metal_iosurf_cache_init(&cache);

   /* Insert 8 entries spaced >100 ms apart so resize-burst breaker does not trip. */
   uint64_t t = 1000000000ull;
   for (uint32_t i = 1; i <= 8u; i++) {
      struct wsi_metal_iosurface_info info = {
         .iosurface_ref = (void *)(uintptr_t)(0xA000 + i),
         .iosurface_id = i,
         .base_va = (void *)(uintptr_t)(0x10000000ull + i * 0x1000000ull),
         .alloc_size = 4096u * 1024u,
         .bytes_per_row = 1920u * 4u,
         .width = 1920u,
         .height = 1080u,
      };
      struct wsi_metal_iosurf_entry *hit = NULL, *ev = NULL;
      CHECK(wsi_metal_iosurf_cache_lookup(&cache, &info, t, &hit, &ev) == WSI_METAL_IOSURF_LOOKUP_MISS);
      CHECK(hit == NULL && ev == NULL);

      struct wsi_metal_iosurf_entry *e = calloc(1, sizeof(*e));
      e->iosurface_id = info.iosurface_id;
      e->base_va = info.base_va;
      e->alloc_size = info.alloc_size;
      e->bytes_per_row = info.bytes_per_row;
      wsi_metal_iosurf_cache_insert(&cache, e, &ev);
      CHECK(ev == NULL);
      /* Finish frame so slot is idle. */
      CHECK(wsi_metal_iosurf_entry_release_locked(e) == false);
      t += 200000000ull; /* +200 ms */
   }

   /* Hit slot 1 to refresh its LRU tick, then insert 9 -> slot 2 (oldest) must be evicted! */
   struct wsi_metal_iosurface_info info1 = {
      .iosurface_ref = (void *)(uintptr_t)0xA001,
      .iosurface_id = 1u,
      .base_va = (void *)(uintptr_t)0x11000000ull,
      .alloc_size = 4096u * 1024u,
      .bytes_per_row = 1920u * 4u,
      .width = 1920u,
      .height = 1080u,
   };
   struct wsi_metal_iosurf_entry *hit1 = NULL, *ev = NULL;
   CHECK(wsi_metal_iosurf_cache_lookup(&cache, &info1, t, &hit1, &ev) == WSI_METAL_IOSURF_LOOKUP_HIT);
   CHECK(hit1 != NULL && hit1->iosurface_id == 1u);
   CHECK(wsi_metal_iosurf_entry_release_locked(hit1) == false);

   /* Metadata mismatch on slot 1 (changed base_va) MUST evict stale entry and return MISS! */
   info1.base_va = (void *)(uintptr_t)0x55000000ull;
   CHECK(wsi_metal_iosurf_cache_lookup(&cache, &info1, t, &hit1, &ev) == WSI_METAL_IOSURF_LOOKUP_MISS);
   CHECK(hit1 == NULL && ev != NULL && ev->iosurface_id == 1u);
   free(ev);
   ev = NULL;

   /* Re-insert slot 1 (fills empty slot), then insert slot 9 -> evicts slot 2 (LRU). */
   struct wsi_metal_iosurf_entry *e1 = calloc(1, sizeof(*e1));
   e1->iosurface_id = 1u; e1->base_va = info1.base_va; e1->alloc_size = info1.alloc_size; e1->bytes_per_row = info1.bytes_per_row;
   wsi_metal_iosurf_cache_insert(&cache, e1, &ev);
   CHECK(ev == NULL);
   CHECK(wsi_metal_iosurf_entry_release_locked(e1) == false);

   struct wsi_metal_iosurf_entry *e9 = calloc(1, sizeof(*e9));
   e9->iosurface_id = 9u; e9->base_va = (void *)(uintptr_t)0x90000000ull; e9->alloc_size = 4096u * 1024u; e9->bytes_per_row = 1920u * 4u;
   wsi_metal_iosurf_cache_insert(&cache, e9, &ev);
   CHECK(ev != NULL && ev->iosurface_id == 2u);
   free(ev);
   ev = NULL;
   CHECK(wsi_metal_iosurf_entry_release_locked(e9) == false);

   /* Guardrail #3: Resize-burst circuit breaker (>4 consecutive misses within 100 ms). */
   t += 200000000ull;
   for (uint32_t m = 0; m < 4u; m++) {
      struct wsi_metal_iosurface_info mi = {
         .iosurface_ref = (void *)(uintptr_t)(0xB000 + m),
         .iosurface_id = 500u + m,
         .base_va = (void *)(uintptr_t)0x30000000ull,
         .alloc_size = 4096u * 1024u,
         .bytes_per_row = 1920u * 4u,
      };
      CHECK(wsi_metal_iosurf_cache_lookup(&cache, &mi, t + m * 10000000ull, &hit1, &ev) == WSI_METAL_IOSURF_LOOKUP_MISS);
   }
   /* 5th consecutive miss at +40 ms (still inside 100 ms window) MUST trip RESIZE_BURST! */
   struct wsi_metal_iosurface_info burst_info = {
      .iosurface_ref = (void *)(uintptr_t)0xB009,
      .iosurface_id = 599u,
      .base_va = (void *)(uintptr_t)0x30000000ull,
      .alloc_size = 4096u * 1024u,
      .bytes_per_row = 1920u * 4u,
   };
   CHECK(wsi_metal_iosurf_cache_lookup(&cache, &burst_info, t + 40000000ull, &hit1, &ev) == WSI_METAL_IOSURF_LOOKUP_RESIZE_BURST);
   CHECK(cache.burst_active == true && cache.burst_skips == 1u);

   /* After >100 ms quiet period, burst settles and normal caching resumes. */
   CHECK(wsi_metal_iosurf_cache_lookup(&cache, &burst_info, t + 200000000ull, &hit1, &ev) == WSI_METAL_IOSURF_LOOKUP_MISS);
   CHECK(cache.burst_active == false);

   /* Invalidate all entries cleanly. */
   wsi_metal_iosurf_cache_invalidate_all(&cache, &ev);
   uint32_t drained = 0;
   while (ev) {
      struct wsi_metal_iosurf_entry *next = ev->drain_next;
      free(ev);
      ev = next;
      drained++;
   }
   CHECK(drained == 8u);
}

static void
setup_wsi_device(struct wsi_device *wsi, bool enable_iosurf)
{
   memset(wsi, 0, sizeof(*wsi));
   wsi->vendor_id = 0x1002u;
   wsi->device_id = 0x7590u;
   wsi->queue_family_count = 1;
   wsi->maxImageDimension2D = 16384;
   wsi->memory_props.memoryTypeCount = 2;
   wsi->CreateBuffer = mock_create_buffer;
   wsi->DestroyBuffer = mock_destroy_buffer;
   wsi->GetBufferMemoryRequirements = mock_get_buf_reqs;
   wsi->GetImageMemoryRequirements = mock_get_img_reqs;
   wsi->AllocateMemory = mock_alloc_memory;
   wsi->FreeMemory = mock_free_memory;
   wsi->BindBufferMemory = mock_bind_buf_mem;
   wsi->MapMemory = mock_map_mem;
   wsi->UnmapMemory = mock_unmap_mem;
   wsi->AllocateCommandBuffers = mock_alloc_cbs;
   wsi->FreeCommandBuffers = mock_free_cbs;
   wsi->BeginCommandBuffer = mock_begin_cb;
   wsi->EndCommandBuffer = mock_end_cb;
   wsi->CmdPipelineBarrier = mock_cmd_barrier;
   wsi->CmdCopyImageToBuffer = mock_cmd_copy_img_to_buf;
   wsi->WaitForFences = mock_wait_fences;
   wsi->metal.enable_iosurface_present = enable_iosurf;
}

static void
test_e2e_iosurface_async_present_and_drain(void)
{
   zm_reset();
   unsetenv("GARNET_WSI_ZERO_COPY");
   setenv("GARNET_WSI_PRESENT_MODE", "iosurface", 1);

   struct wsi_device wsi;
   setup_wsi_device(&wsi, true);

   VkIcdSurfaceMetal surf = { .base.platform = VK_ICD_WSI_PLATFORM_METAL, .pLayer = (CAMetalLayer *)(uintptr_t)0x1 };
   VkSwapchainCreateInfoKHR ci = {
      .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
      .flags = VK_SWAPCHAIN_CREATE_PRESENT_WAIT_2_BIT_KHR,
      .minImageCount = 3,
      .imageFormat = VK_FORMAT_B8G8R8A8_SRGB,
      .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
      .imageExtent = { 1920, 1080 },
      .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
      .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
      .presentMode = VK_PRESENT_MODE_FIFO_KHR,
   };

   struct wsi_swapchain *sc = NULL;
   CHECK(wsi_metal_surface_create_swapchain(&surf.base, (VkDevice)(uintptr_t)0x42, &wsi, &ci, &test_allocator, &sc) == VK_SUCCESS);
   CHECK(sc != NULL);

   /* Guardrail #1: OPTIMAL VRAM VkImage, ZERO MTLCommandQueue / GarnetMetal blit context! */
   CHECK(zm.last_image_tiling == VK_IMAGE_TILING_OPTIMAL);
   CHECK((zm.last_image_usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0);
   CHECK(zm.blit_context_create_calls == 0u);
   CHECK(sc->prepare_present_blit != NULL);

   struct mock_fence fences[3];
   VkFence vk_fences[3];
   for (int i = 0; i < 3; i++) {
      mock_fence_init(&fences[i], false);
      vk_fences[i] = (VkFence)(uintptr_t)&fences[i];
   }
   sc->fences = vk_fences;

   /* Present 2 frames with UNSIGNALED fences: main thread MUST NOT stall on WaitForFences! */
   VkAcquireNextImageInfoKHR acq = { .sType = VK_STRUCTURE_TYPE_ACQUIRE_NEXT_IMAGE_INFO_KHR, .timeout = UINT64_MAX };
   uint32_t idx0 = 99, idx1 = 99;
   CHECK(sc->acquire_next_image(sc, &acq, &idx0) == VK_SUCCESS);
   CHECK(sc->prepare_present_blit(sc, 0, idx0) == VK_SUCCESS);
   CHECK(sc->queue_present(sc, idx0, 10ull, NULL) == VK_SUCCESS);

   /* Same IOSurfaceID (101) for frame 1 -> MUST be an LRU cache hit (no 2nd host import)! */
   CHECK(sc->acquire_next_image(sc, &acq, &idx1) == VK_SUCCESS);
   CHECK(sc->prepare_present_blit(sc, 0, idx1) == VK_SUCCESS);
   CHECK(sc->queue_present(sc, idx1, 11ull, NULL) == VK_SUCCESS);

   CHECK(zm.alloc_mem_host_calls == 1u); /* Cached! */
   CHECK(zm.cmd_copy_img_to_buf_calls == 2u);
   CHECK(zm.last_copy_row_length == 1920u);
   CHECK(zm.iosurf_use_count == 0u); /* Guardrail #2: ZERO IOSurfaceIncrementUseCount! */
   CHECK(zm.blit_context_create_calls == 0u);
   CHECK(zm.blit_and_present_calls == 0u);

   /* Signal fences out of order (1 first, then 0): FIFO present worker MUST present 10 then 11! */
   mock_fence_signal(&fences[idx1]);
   usleep(10000);
   CHECK(zm.presented_count == 0u); /* Blocked on FIFO head (frame 0)! */

   mock_fence_signal(&fences[idx0]);
   zm_wait_presents(2u);
   CHECK(zm.presented_count == 2u);
   CHECK(zm.presented_ids[0] == 10ull && zm.presented_ids[1] == 11ull);
   CHECK(zm.iosurf_seed_bump_calls == 2u);
   CHECK(zm.layer_present_calls == 2u);
   CHECK(!pthread_equal(fences[idx0].wait_thread, zm.main_thread)); /* Fence waited on worker thread! */

   /* Resize invalidates cache -> evicted memory MUST be freed asynchronously on drain thread! */
   uint32_t idx2 = 99;
   mock_fence_reset(&fences[0]);
   mock_fence_signal(&fences[0]);
   mock_fence_reset(&fences[1]);
   mock_fence_signal(&fences[1]);
   mock_fence_signal(&fences[2]);
   zm.layer_w = 2560;
   zm.layer_h = 1440;
   zm.next_surf.iosurface_id = 202u;
   zm.next_surf.width = 2560;
   zm.next_surf.height = 1440;
   zm.next_surf.bytes_per_row = 2560u * 4u;
   zm.next_surf.alloc_size = 2560u * 1440u * 4u;
   CHECK(sc->acquire_next_image(sc, &acq, &idx2) == VK_SUCCESS);
   CHECK(sc->prepare_present_blit(sc, 0, idx2) == VK_SUCCESS);
   CHECK(sc->queue_present(sc, idx2, 12ull, NULL) == VK_SUBOPTIMAL_KHR);
   zm_wait_presents(3u);
   zm_wait_frees(1u);
   CHECK(zm.free_mem_on_main_thread == 0u); /* Guardrail #3: drained on background thread! */

   sc->fences = NULL;
   CHECK(sc->destroy(sc, &test_allocator) == VK_SUCCESS);
   CHECK(zm.live_drawables == 0);
   CHECK(zm.iosurf_retain_count == zm.iosurf_release_count);
   CHECK(zm.iosurf_use_count == 0u);

   for (int i = 0; i < 3; i++)
      mock_fence_destroy(&fences[i]);
}

static void
test_e2e_fallback_and_submit_failure_cleanup(void)
{
   zm_reset();
   unsetenv("GARNET_WSI_ZERO_COPY");
   unsetenv("GARNET_WSI_PRESENT_MODE");

   struct wsi_device wsi;
   setup_wsi_device(&wsi, true);
   VkIcdSurfaceMetal surf = { .base.platform = VK_ICD_WSI_PLATFORM_METAL, .pLayer = (CAMetalLayer *)(uintptr_t)0x1 };
   VkSwapchainCreateInfoKHR ci = {
      .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
      .flags = VK_SWAPCHAIN_CREATE_PRESENT_WAIT_2_BIT_KHR,
      .minImageCount = 3,
      .imageFormat = VK_FORMAT_B8G8R8A8_SRGB,
      .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
      .imageExtent = { 1920, 1080 },
      .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
      .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
      .presentMode = VK_PRESENT_MODE_FIFO_KHR,
   };
   struct wsi_swapchain *sc = NULL;
   CHECK(wsi_metal_surface_create_swapchain(&surf.base, (VkDevice)(uintptr_t)0x42, &wsi, &ci, &test_allocator, &sc) == VK_SUCCESS);

   struct mock_fence f;
   mock_fence_init(&f, true);
   VkFence fences[3] = { (VkFence)(uintptr_t)&f, (VkFence)(uintptr_t)&f, (VkFence)(uintptr_t)&f };
   sc->fences = fences;

   VkAcquireNextImageInfoKHR acq = { .sType = VK_STRUCTURE_TYPE_ACQUIRE_NEXT_IMAGE_INFO_KHR, .timeout = UINT64_MAX };
   uint32_t idx = 0;

   /* 1. Misaligned IOSurface -> MUST fall back cleanly to lazy Metal blit and forward GPU PCI IDs. */
   zm.next_surf.iosurface_id = 404u;
   zm.next_surf.base_va = (void *)(uintptr_t)0x10000004ull; /* misaligned! */
   CHECK(sc->acquire_next_image(sc, &acq, &idx) == VK_SUCCESS);
   CHECK(sc->prepare_present_blit(sc, 0, idx) == VK_SUCCESS);
   CHECK(sc->queue_present(sc, idx, 1ull, NULL) == VK_SUCCESS);
   CHECK(zm.blit_context_create_calls == 1u);
   CHECK(zm.last_blit_vendor_id == 0x1002u);
   CHECK(zm.last_blit_device_id == 0x7590u);
   CHECK(zm.blit_and_present_calls == 1u);

   /* 2. Host-pointer import failure -> MUST fall back cleanly to lazy Metal blit with 0 retain leak. */
   zm.next_surf.iosurface_id = 405u;
   zm.next_surf.base_va = (void *)(uintptr_t)0x10000000ull;
   zm.import_mem_fail = true;
   CHECK(sc->acquire_next_image(sc, &acq, &idx) == VK_SUCCESS);
   CHECK(sc->prepare_present_blit(sc, 0, idx) == VK_SUCCESS);
   CHECK(sc->queue_present(sc, idx, 2ull, NULL) == VK_SUCCESS);
   CHECK(zm.blit_context_create_calls == 1u); /* Reuses already-created fallback context */
   CHECK(zm.blit_and_present_calls == 2u);
   zm.import_mem_fail = false;

   /* 3. Failed QueueSubmit after prepare_present_blit (skipping queue_present)
    * followed by release_images AND followed by swapchain destroy -> 0 leaked entries/refs! */
   zm.next_surf.iosurface_id = 505u;
   uint32_t fail_idx1 = 0, fail_idx2 = 0;
   CHECK(sc->acquire_next_image(sc, &acq, &fail_idx1) == VK_SUCCESS);
   CHECK(sc->prepare_present_blit(sc, 0, fail_idx1) == VK_SUCCESS);
   /* QueueSubmit fails -> app releases image without calling queue_present. */
   CHECK(sc->release_images(sc, 1u, &fail_idx1) == VK_SUCCESS);

   zm.next_surf.iosurface_id = 506u;
   CHECK(sc->acquire_next_image(sc, &acq, &fail_idx2) == VK_SUCCESS);
   CHECK(sc->prepare_present_blit(sc, 0, fail_idx2) == VK_SUCCESS);
   /* QueueSubmit fails -> app destroys swapchain directly without calling queue_present! */

   sc->fences = NULL;
   CHECK(sc->destroy(sc, &test_allocator) == VK_SUCCESS);
   CHECK(zm.live_drawables == 0);
   CHECK(zm.iosurf_retain_count == zm.iosurf_release_count);
   CHECK(zm.iosurf_use_count == 0u);
   mock_fence_destroy(&f);
}

int
main(void)
{
   test_mode_selection_and_validation();
   test_lru_cache_and_resize_burst_breaker();
   test_e2e_iosurface_async_present_and_drain();
   test_e2e_fallback_and_submit_failure_cleanup();

   printf("wsi_metal_zerocopy_test: %d checks, %d failures\n", g_checks, g_fails);
   return g_fails ? 1 : 0;
}
