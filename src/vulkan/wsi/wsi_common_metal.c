/*
 * Copyright 2024 Autodesk, Inc.
 *
 * SPDX-License-Identifier: MIT
 */

#include "vk_instance.h"
#include "vk_physical_device.h"
#include "vk_util.h"

#include "util/cnd_monotonic.h"
#include "util/timespec.h"
#include "util/u_vector.h"

#include "wsi_common_entrypoints.h"
#include "wsi_common_private.h"
#include "wsi_common_metal_iosurface.h"
#include "wsi_common_metal_layer.h"
#include "wsi_common_metal_timing.h"

#include "vulkan/vulkan_core.h"

#include <assert.h>
#include <stdlib.h>

#define WSI_METAL_LAZY_MAX_IMAGES  8u
#define WSI_METAL_PRESENT_QUEUE_CAP 16u

static enum wsi_metal_present_mode
wsi_metal_active_present_mode(const struct wsi_device *wsi)
{
   if (wsi->sw || wsi->metal.bind_drawable_to_vkimage)
      return WSI_METAL_PRESENT_MODE_METAL;

   return wsi_metal_select_present_mode(getenv("GARNET_WSI_PRESENT_MODE"),
                                        getenv("GARNET_WSI_ZERO_COPY"),
                                        wsi->metal.enable_iosurface_present);
}

static bool
wsi_metal_uses_iosurface(const struct wsi_device *wsi)
{
   return wsi_metal_active_present_mode(wsi) != WSI_METAL_PRESENT_MODE_METAL;
}

static bool
wsi_metal_cpu_present(const struct wsi_device *wsi)
{
   return wsi->sw || (!wsi->metal.bind_drawable_to_vkimage && !wsi_metal_uses_iosurface(wsi));
}

static bool
wsi_metal_lazy_drawable(const struct wsi_device *wsi)
{
   if (wsi_metal_uses_iosurface(wsi))
      return true;
   if (!wsi_metal_cpu_present(wsi))
      return false;

   static int eager = -1;
   int val = p_atomic_read_relaxed(&eager);
   if (val < 0) {
      const char *env = getenv("GARNET_WSI_EAGER_DRAWABLE");
      val = (env && env[0] == '1' && env[1] == '\0') ? 1 : 0;
      p_atomic_set(&eager, val);
   }
   return val == 0;
}

struct wsi_metal {
   struct wsi_interface base;

   struct wsi_device *wsi;

   const VkAllocationCallbacks *alloc;
   VkPhysicalDevice physical_device;
};

static VkResult
wsi_metal_surface_get_support(VkIcdSurfaceBase *surface,
                                 struct wsi_device *wsi_device,
                                 uint32_t queueFamilyIndex,
                                 VkBool32* pSupported)
{
   *pSupported = true;
   return VK_SUCCESS;
}

static const VkPresentModeKHR present_modes[] = {
   VK_PRESENT_MODE_IMMEDIATE_KHR,
   VK_PRESENT_MODE_FIFO_KHR,
};

static VkResult
wsi_metal_surface_get_capabilities(VkIcdSurfaceBase *surface,
                                 struct wsi_device *wsi_device,
                                 VkSurfaceCapabilities2KHR* caps)
{
   VkIcdSurfaceMetal *metal_surface = (VkIcdSurfaceMetal *)surface;
   assert(metal_surface->pLayer);

   wsi_metal_layer_size(metal_surface->pLayer,
      &caps->surfaceCapabilities.currentExtent.width,
      &caps->surfaceCapabilities.currentExtent.height);

   if (!caps->surfaceCapabilities.currentExtent.width && !caps->surfaceCapabilities.currentExtent.height)
      caps->surfaceCapabilities.currentExtent.width = caps->surfaceCapabilities.currentExtent.height = UINT32_MAX;

   /* Keep minImageCount at 3 so OS frame pacing gets triple buffering by
    * default. When drawables are acquired lazily at present time on the
    * CPU-present path, the swapchain can back more images without starving
    * CAMetalLayer's 3-drawable pool. */
   caps->surfaceCapabilities.minImageCount = 3;
   caps->surfaceCapabilities.maxImageCount =
      wsi_metal_lazy_drawable(wsi_device) ? WSI_METAL_LAZY_MAX_IMAGES : 3;

   caps->surfaceCapabilities.minImageExtent = (VkExtent2D) { 1, 1 };
   caps->surfaceCapabilities.maxImageExtent = (VkExtent2D) {
      wsi_device->maxImageDimension2D,
      wsi_device->maxImageDimension2D,
   };

   caps->surfaceCapabilities.supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
   caps->surfaceCapabilities.currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
   caps->surfaceCapabilities.maxImageArrayLayers = 1;

   caps->surfaceCapabilities.supportedCompositeAlpha =
      VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR |
      VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;

   VkImageUsageFlags image_usage = wsi_caps_get_image_usage();

   VK_FROM_HANDLE(vk_physical_device, pdevice, wsi_device->pdevice);
   if (pdevice->supported_extensions.EXT_attachment_feedback_loop_layout)
      image_usage |= VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;

   VkImageUsageFlags2CreateInfoKHR *usage2 =
      vk_find_struct(caps->pNext, IMAGE_USAGE_FLAGS_2_CREATE_INFO_KHR);
   if (usage2) {
      usage2->usage = image_usage;
   } else {
      caps->surfaceCapabilities.supportedUsageFlags = image_usage;
   }

   VkSurfaceCapabilitiesPresentId2KHR *pid2 =
      vk_find_struct(caps->pNext, SURFACE_CAPABILITIES_PRESENT_ID_2_KHR);
   if (pid2)
      pid2->presentId2Supported = VK_TRUE;

   VkSurfaceCapabilitiesPresentWait2KHR *pwait2 =
      vk_find_struct(caps->pNext, SURFACE_CAPABILITIES_PRESENT_WAIT_2_KHR);
   if (pwait2)
      pwait2->presentWait2Supported = VK_TRUE;

   return VK_SUCCESS;
}

static VkResult
wsi_metal_surface_get_capabilities2(VkIcdSurfaceBase *surface,
                                       struct wsi_device *wsi_device,
                                       const void *info_next,
                                       VkSurfaceCapabilities2KHR* caps)
{
   assert(caps->sType == VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR);

   const VkSurfacePresentModeKHR *present_mode =
      (const VkSurfacePresentModeKHR *)vk_find_struct_const(info_next, SURFACE_PRESENT_MODE_KHR);

   VkResult result =
      wsi_metal_surface_get_capabilities(surface, wsi_device,
                                      caps);

   vk_foreach_struct(sType, ext, caps->pNext) {
      switch (sType) {
      case VK_STRUCTURE_TYPE_SURFACE_PROTECTED_CAPABILITIES_KHR: {
         VkSurfaceProtectedCapabilitiesKHR *protected = ext;
         protected->supportsProtected = VK_FALSE;
         break;
      }

      case VK_STRUCTURE_TYPE_SURFACE_PRESENT_SCALING_CAPABILITIES_KHR: {
         /* TODO: support scaling */
         VkSurfacePresentScalingCapabilitiesKHR *scaling = ext;
         scaling->supportedPresentScaling = 0;
         scaling->supportedPresentGravityX = 0;
         scaling->supportedPresentGravityY = 0;
         scaling->minScaledImageExtent = caps->surfaceCapabilities.minImageExtent;
         scaling->maxScaledImageExtent = caps->surfaceCapabilities.maxImageExtent;
         break;
      }

      case VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_COMPATIBILITY_KHR: {
         /* Unsupported, just report the input present mode. */
         VkSurfacePresentModeCompatibilityKHR *compat = ext;
         if (compat->pPresentModes) {
            if (compat->presentModeCount) {
               assert(present_mode);
               compat->pPresentModes[0] = present_mode->presentMode;
               compat->presentModeCount = 1;
            }
         } else {
            if (!present_mode)
               wsi_common_vk_warn_once("Use of VkSurfacePresentModeCompatibilityKHR "
                                       "without a VkSurfacePresentModeKHR set. This is an "
                                       "application bug.\n");
            compat->presentModeCount = 1;
         }
         break;
      }

      case VK_STRUCTURE_TYPE_PRESENT_TIMING_SURFACE_CAPABILITIES_EXT: {
         VkPresentTimingSurfaceCapabilitiesEXT *wait = ext;
         VK_FROM_HANDLE(vk_physical_device, pdevice, wsi_device->pdevice);

         if (pdevice->supported_extensions.EXT_present_timing) {
            wait->presentTimingSupported = VK_TRUE;
            wait->presentAtAbsoluteTimeSupported = VK_TRUE;
            wait->presentAtRelativeTimeSupported = VK_TRUE;
            wait->presentStageQueries =
               VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT;
         } else {
            wait->presentStageQueries = 0;
            wait->presentTimingSupported = VK_FALSE;
            wait->presentAtAbsoluteTimeSupported = VK_FALSE;
            wait->presentAtRelativeTimeSupported = VK_FALSE;
         }
         break;
      }

      case VK_STRUCTURE_TYPE_SWAPCHAIN_FLAGS_SURFACE_CAPABILITIES_EXT: {
         VkSwapchainFlagsSurfaceCapabilitiesEXT *surface_caps = ext;
         VK_FROM_HANDLE(vk_physical_device, pdevice, wsi_device->pdevice);

         if (pdevice->supported_extensions.EXT_multisampled_render_to_swapchain)
            surface_caps->swapchainSupportedFlags |= VK_SWAPCHAIN_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT;
         if (pdevice->supported_extensions.KHR_bind_memory2)
            surface_caps->swapchainSupportedFlags |= VK_SWAPCHAIN_CREATE_SPLIT_INSTANCE_BIND_REGIONS_BIT_KHR;
         if (pdevice->supported_extensions.KHR_present_id2)
            surface_caps->swapchainSupportedFlags |= VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR;
         if (pdevice->supported_extensions.KHR_present_wait2)
            surface_caps->swapchainSupportedFlags |= VK_SWAPCHAIN_CREATE_PRESENT_WAIT_2_BIT_KHR;
         if (pdevice->supported_extensions.KHR_swapchain_mutable_format)
            surface_caps->swapchainSupportedFlags |= VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR;
         if (pdevice->supported_extensions.EXT_present_timing)
            surface_caps->swapchainSupportedFlags |= VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT;
         if (pdevice->supported_extensions.KHR_swapchain_maintenance1 ||
             pdevice->supported_extensions.EXT_swapchain_maintenance1)
            surface_caps->swapchainSupportedFlags |= VK_SWAPCHAIN_CREATE_DEFERRED_MEMORY_ALLOCATION_BIT_EXT;
      }
      break;

      default:
         /* Ignored */
         break;
      }
   }

   return result;
}

static const VkFormat available_surface_formats[] = {
   VK_FORMAT_B8G8R8A8_SRGB,
   VK_FORMAT_B8G8R8A8_UNORM,
   VK_FORMAT_R16G16B16A16_SFLOAT,
   VK_FORMAT_A2R10G10B10_UNORM_PACK32,
   VK_FORMAT_A2B10G10R10_UNORM_PACK32,
};

static const VkColorSpaceKHR available_surface_color_spaces[] = {
   VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
   VK_COLOR_SPACE_DISPLAY_P3_NONLINEAR_EXT,
   VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT,
   VK_COLOR_SPACE_DISPLAY_P3_LINEAR_EXT,
   VK_COLOR_SPACE_DCI_P3_NONLINEAR_EXT,
   VK_COLOR_SPACE_BT709_NONLINEAR_EXT,
   VK_COLOR_SPACE_BT2020_LINEAR_EXT,
   VK_COLOR_SPACE_HDR10_ST2084_EXT,
   VK_COLOR_SPACE_HDR10_HLG_EXT,
   VK_COLOR_SPACE_ADOBERGB_NONLINEAR_EXT,
   VK_COLOR_SPACE_PASS_THROUGH_EXT,
   VK_COLOR_SPACE_EXTENDED_SRGB_NONLINEAR_EXT,
};

static void
get_sorted_vk_formats(bool force_bgra8_unorm_first, VkFormat *sorted_formats)
{
   for (unsigned i = 0; i < ARRAY_SIZE(available_surface_formats); i++)
      sorted_formats[i] = available_surface_formats[i];

   if (force_bgra8_unorm_first) {
      for (unsigned i = 0; i < ARRAY_SIZE(available_surface_formats); i++) {
         if (sorted_formats[i] == VK_FORMAT_B8G8R8A8_UNORM) {
            sorted_formats[i] = sorted_formats[0];
            sorted_formats[0] = VK_FORMAT_B8G8R8A8_UNORM;
            break;
         }
      }
   }
}

static VkResult
wsi_metal_surface_get_formats(VkIcdSurfaceBase *icd_surface,
                                 struct wsi_device *wsi_device,
                                 uint32_t* pSurfaceFormatCount,
                                 VkSurfaceFormatKHR* pSurfaceFormats)
{
   VK_FROM_HANDLE(vk_physical_device, pdev, wsi_device->pdevice);
   VK_OUTARRAY_MAKE_TYPED(VkSurfaceFormatKHR, out, pSurfaceFormats, pSurfaceFormatCount);

   VkFormat sorted_formats[ARRAY_SIZE(available_surface_formats)];
   get_sorted_vk_formats(wsi_device->force_bgra8_unorm_first, sorted_formats);
   unsigned color_space_count =
      pdev->instance->enabled_extensions.EXT_swapchain_colorspace
         ? ARRAY_SIZE(available_surface_color_spaces)
         : 1u;

   for (unsigned i = 0; i < ARRAY_SIZE(sorted_formats); i++) {
      for (unsigned j = 0; j < color_space_count; j++) {
         vk_outarray_append_typed(VkSurfaceFormatKHR, &out, f) {
            f->format = sorted_formats[i];
            f->colorSpace = available_surface_color_spaces[j];
         }
      }
   }

   return vk_outarray_status(&out);
}

static VkResult
wsi_metal_surface_get_formats2(VkIcdSurfaceBase *icd_surface,
                                  struct wsi_device *wsi_device,
                                  const void *info_next,
                                  uint32_t* pSurfaceFormatCount,
                                  VkSurfaceFormat2KHR* pSurfaceFormats)
{
   VK_FROM_HANDLE(vk_physical_device, pdev, wsi_device->pdevice);
   VK_OUTARRAY_MAKE_TYPED(VkSurfaceFormat2KHR, out, pSurfaceFormats, pSurfaceFormatCount);

   VkFormat sorted_formats[ARRAY_SIZE(available_surface_formats)];
   get_sorted_vk_formats(wsi_device->force_bgra8_unorm_first, sorted_formats);
   unsigned color_space_count =
      pdev->instance->enabled_extensions.EXT_swapchain_colorspace
         ? ARRAY_SIZE(available_surface_color_spaces)
         : 1u;

   for (unsigned i = 0; i < ARRAY_SIZE(sorted_formats); i++) {
      for (unsigned j = 0; j < color_space_count; j++) {
         vk_outarray_append_typed(VkSurfaceFormat2KHR, &out, f) {
            assert(f->sType == VK_STRUCTURE_TYPE_SURFACE_FORMAT_2_KHR);
            f->surfaceFormat.format = sorted_formats[i];
            f->surfaceFormat.colorSpace = available_surface_color_spaces[j];
         }
      }
   }

   return vk_outarray_status(&out);
}

static VkResult
wsi_metal_surface_get_present_modes(VkIcdSurfaceBase *surface,
                                       struct wsi_device *wsi_device,
                                       uint32_t* pPresentModeCount,
                                       VkPresentModeKHR* pPresentModes)
{
   if (pPresentModes == NULL) {
      *pPresentModeCount = ARRAY_SIZE(present_modes);
      return VK_SUCCESS;
   }

   *pPresentModeCount = MIN2(*pPresentModeCount, ARRAY_SIZE(present_modes));
   typed_memcpy(pPresentModes, present_modes, *pPresentModeCount);

   return *pPresentModeCount < ARRAY_SIZE(present_modes) ? VK_INCOMPLETE : VK_SUCCESS;
}

static VkResult
wsi_metal_surface_get_present_rectangles(VkIcdSurfaceBase *surface,
                                            struct wsi_device *wsi_device,
                                            uint32_t* pRectCount,
                                            VkRect2D* pRects)
{
   VK_OUTARRAY_MAKE_TYPED(VkRect2D, out, pRects, pRectCount);

   vk_outarray_append_typed(VkRect2D, &out, rect) {
      /* We don't know a size so just return the usual "I don't know." */
      *rect = (VkRect2D) {
         .offset = { 0, 0 },
         .extent = { UINT32_MAX, UINT32_MAX },
      };
   }

   return vk_outarray_status(&out);
}

struct wsi_metal_image {
   struct wsi_image base;
   CAMetalDrawable *drawable;
   struct wsi_metal_pending_blit pending_blit;
   struct wsi_metal_iosurf_entry *active_cache_entry;
   bool frame_fallback_metal;
   bool acquired;
};

struct wsi_metal_present_job {
   VkFence fence;
   CAMetalDrawable *drawable;
   struct wsi_metal_iosurf_entry *cache_entry;
   double target_ca_sec;
   uint64_t present_id;
   uint64_t timing_serial;
   uint32_t image_index;
   bool want_present_feedback;
   bool is_discarded;
};

struct wsi_metal_present_worker {
   mtx_t lock;
   cnd_t cond;
   thrd_t thread;
   bool initialized;
   bool started;
   bool stopping;
   struct wsi_metal_present_job ring[WSI_METAL_PRESENT_QUEUE_CAP];
   uint32_t head;
   uint32_t tail;
   uint32_t count;
};

struct wsi_metal_drain_queue {
   mtx_t lock;
   cnd_t cond;
   thrd_t thread;
   bool initialized;
   bool started;
   bool stopping;
   struct wsi_metal_iosurf_entry *head;
   struct wsi_metal_iosurf_entry *tail;
};

struct wsi_metal_present_info {
   /* Present info is ref-counted so that, if a lingering present handler is
    * waiting to execute after the swapchain is freed, we can defer freeing it
    * until after we are done. */
   int ref_count;
   mtx_t mutex;

   struct u_cnd_monotonic present_id_cond;
   uint64_t present_id;

   uint64_t last_presented_ns;
   struct wsi_metal_timing_ring timing_ring;
};

struct wsi_metal_swapchain {
   struct wsi_swapchain base;

   VkExtent2D extent;
   VkFormat vk_format;
   enum wsi_metal_present_mode present_mode;
   bool cpu_present;
   bool iosurface_present;
   bool lazy_drawable;

   VkIcdSurfaceMetal *surface;

   struct wsi_metal_layer_blit_context *blit_context;
   struct wsi_metal_present_info *present_info;

   /* Guardrails #2 & #3: 8-slot IOSurfaceID LRU cache, resize-burst breaker,
    * async background drain queue, and FIFO async present worker thread. */
   mtx_t cache_mutex;
   bool cache_mutex_init;
   struct wsi_metal_iosurf_cache iosurf_cache;
   uint32_t last_layer_width;
   uint32_t last_layer_height;
   struct wsi_metal_drain_queue drain_queue;
   struct wsi_metal_present_worker present_worker;

   mtx_t image_mutex;
   struct u_cnd_monotonic image_cond;
   uint32_t current_image_index;

   /* VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR */
   bool opaque_composition;

   struct wsi_image_timing_request timing_request;

   struct wsi_metal_image images[0];
};

VK_DEFINE_NONDISP_HANDLE_CASTS(wsi_metal_swapchain, base.base, VkSwapchainKHR,
                               VK_OBJECT_TYPE_SWAPCHAIN_KHR)

static struct wsi_metal_present_info *
wsi_metal_create_present_info()
{
   /* Per spec, we cannot use user-provided allocator callbacks from a thread.
    * Since we may free from a lingering present handler, we need to use the
    * default callbacks instead. */
   const VkAllocationCallbacks *allocator = vk_default_allocator();

   struct wsi_metal_present_info *info =
      vk_zalloc(allocator, sizeof(struct wsi_metal_present_info),
                alignof(struct wsi_metal_present_info),
                VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (info == NULL)
      return NULL;

   int ret = mtx_init(&info->mutex, mtx_plain);
   if (ret != thrd_success) {
      vk_free(allocator, info);
      return NULL;
   }

   ret = u_cnd_monotonic_init(&info->present_id_cond);
   if (ret != thrd_success) {
      mtx_destroy(&info->mutex);
      vk_free(allocator, info);
      return NULL;
   }

   info->ref_count = 1;
   return info;
}

static void
wsi_metal_release_present_info(struct wsi_metal_present_info *info)
{
   int ref_count = p_atomic_dec_return(&info->ref_count);
   assert(ref_count >= 0);

   if (ref_count)
      return;

   mtx_destroy(&info->mutex);
   u_cnd_monotonic_destroy(&info->present_id_cond);

   /* See `wsi_metal_alloc_present_info` */
   vk_free(vk_default_allocator(), info);
}

static void
wsi_metal_retain_present_info(struct wsi_metal_present_info *info)
{
   p_atomic_inc(&info->ref_count);
}

static struct wsi_image *
wsi_metal_swapchain_get_wsi_image(struct wsi_swapchain *wsi_chain,
                                     uint32_t image_index)
{
   struct wsi_metal_swapchain *chain =
      (struct wsi_metal_swapchain *)wsi_chain;
   return &chain->images[image_index].base;
}

static VkResult
wsi_cmd_blit_image_to_image(const struct wsi_swapchain *chain,
                            const struct wsi_image_info *info,
                            struct wsi_image *image)
{
   /* Should only be called from non-software backends */
   assert(!wsi_metal_cpu_present(chain->wsi));
   
   const struct wsi_device *wsi = chain->wsi;
   const struct wsi_metal_swapchain *metal_chain =
      container_of(chain, struct wsi_metal_swapchain, base);
   struct wsi_metal_image *metal_image = container_of(image, struct wsi_metal_image, base);
   VkResult result;
   uint32_t queue_count = chain->blit.queue != NULL ? 1u : (uint32_t)wsi->queue_family_count;

   for (uint32_t i = 0; i < queue_count; i++) {
      if (!chain->cmd_pools[i])
         continue;

      /* We need to cycle command buffers since the MTLTexture backing the presentable
       * VkImage changes every time it's acquired. We only have one command buffer
       * per blit since we only submit to a single queue which is the blit queue. */
      wsi->FreeCommandBuffers(chain->device, chain->cmd_pools[i], 1u,
                              &image->blit.cmd_buffers[i + queue_count]);

      /* Store the command buffer in flight */
      image->blit.cmd_buffers[i + queue_count] = image->blit.cmd_buffers[i];

      const VkCommandBufferAllocateInfo cmd_buffer_info = {
         .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
         .pNext = NULL,
         .commandPool = chain->cmd_pools[i],
         .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
         .commandBufferCount = 1,
      };
      result = wsi->AllocateCommandBuffers(chain->device, &cmd_buffer_info,
                                          &image->blit.cmd_buffers[i]);
      if (result != VK_SUCCESS)
         return result;

      const VkCommandBufferBeginInfo begin_info = {
         .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      };
      wsi->BeginCommandBuffer(image->blit.cmd_buffers[i], &begin_info);

      VkImageMemoryBarrier img_mem_barriers[] = {
         {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = NULL,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image->image,
            .subresourceRange = {
               .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
               .baseMipLevel = 0,
               .levelCount = 1,
               .baseArrayLayer = 0,
               .layerCount = 1,
            },
         },
         {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = NULL,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image->blit.image,
            .subresourceRange = {
               .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
               .baseMipLevel = 0,
               .levelCount = 1,
               .baseArrayLayer = 0,
               .layerCount = 1,
            },
         },
      };
      const uint32_t img_mem_barrier_count = 2;
      wsi->CmdPipelineBarrier(image->blit.cmd_buffers[i],
                              VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0,
                              0, NULL,
                              0, NULL,
                              img_mem_barrier_count, img_mem_barriers);

      const VkImageSubresourceLayers subresource = {
         .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
         .mipLevel = 0,
         .baseArrayLayer = 0,
         .layerCount = 1,
      };

      const VkOffset3D extent = {
         .x = info->create.extent.width,
         .y = info->create.extent.height,
         .z = 1,
      };
      const VkImageBlit2 image_blit = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_BLIT_2,
         .srcSubresource = subresource,
         .srcOffsets = { { .x = 0, .y = 0, .z = 0 }, extent },
         .dstSubresource = subresource,
         .dstOffsets = { { .x = 0, .y = 0, .z = 0 }, extent },
      };
      const VkBlitImageInfo2 blit_info = {
         .sType = VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2,
         .srcImage = image->image,
         .srcImageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
         .dstImage = image->blit.image,
         .dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
         .regionCount = 1,
         .pRegions = &image_blit,
         .filter = VK_FILTER_NEAREST,
      };

      /* The reason we perform a blit instead of a copy is because we dropped
       * the alpha when setting up the Metal layer so we need to work around
       * that. This is due to a Metal bug.
       */
      wsi->metal.cmd_blit_image(image->blit.cmd_buffers[i], &blit_info,
                                metal_chain->opaque_composition);

      img_mem_barriers[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      img_mem_barriers[0].dstAccessMask = 0;
      img_mem_barriers[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
      img_mem_barriers[0].newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
      img_mem_barriers[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      img_mem_barriers[1].dstAccessMask = 0;
      img_mem_barriers[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      img_mem_barriers[1].newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
      wsi->CmdPipelineBarrier(image->blit.cmd_buffers[i],
                              VK_PIPELINE_STAGE_TRANSFER_BIT,
                              VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                              0,
                              0, NULL,
                              0, NULL,
                              img_mem_barrier_count, img_mem_barriers);

      result = wsi->EndCommandBuffer(image->blit.cmd_buffers[i]);

      wsi->metal.encode_drawable_present(image->blit.cmd_buffers[i], metal_image->drawable);
   }

   return result;
}

static VkResult wsi_metal_swapchain_release_images(struct wsi_swapchain *wsi_chain,
                                                    uint32_t count, const uint32_t *indices);

static void
wsi_metal_release_slot(struct wsi_metal_swapchain *chain, uint32_t image_index)
{
   mtx_lock(&chain->image_mutex);
   chain->images[image_index].acquired = false;
   u_cnd_monotonic_broadcast(&chain->image_cond);
   mtx_unlock(&chain->image_mutex);
}

static VkResult
wsi_metal_acquire_slot(struct wsi_metal_swapchain *chain,
                       uint64_t timeout,
                       bool infinite,
                       const struct timespec *end_time,
                       uint32_t *image_index)
{
   if (chain->base.image_count == 0)
      return VK_ERROR_OUT_OF_DATE_KHR;

   mtx_lock(&chain->image_mutex);
   while (1) {
      for (uint32_t offset = 0; offset < chain->base.image_count; offset++) {
         uint32_t candidate = (chain->current_image_index + offset) % chain->base.image_count;
         if (!chain->images[candidate].acquired) {
            chain->images[candidate].acquired = true;
            chain->current_image_index = (candidate + 1) % chain->base.image_count;
            *image_index = candidate;
            mtx_unlock(&chain->image_mutex);
            return VK_SUCCESS;
         }
      }

      if (timeout == 0) {
         mtx_unlock(&chain->image_mutex);
         return VK_NOT_READY;
      }

      int ret;
      if (infinite) {
         ret = u_cnd_monotonic_wait(&chain->image_cond, &chain->image_mutex);
      } else {
         struct timespec now;
         clock_gettime(CLOCK_MONOTONIC, &now);
         if (timespec_after(&now, end_time)) {
            mtx_unlock(&chain->image_mutex);
            return VK_TIMEOUT;
         }
         ret = u_cnd_monotonic_timedwait(&chain->image_cond, &chain->image_mutex, end_time);
      }

      if (ret == thrd_timedout) {
         mtx_unlock(&chain->image_mutex);
         return VK_TIMEOUT;
      }
      if (ret != thrd_success) {
         mtx_unlock(&chain->image_mutex);
         return VK_ERROR_DEVICE_LOST;
      }
   }
}

static VkResult
wsi_metal_swapchain_acquire_next_image(struct wsi_swapchain *wsi_chain,
                                       const VkAcquireNextImageInfoKHR *info,
                                       uint32_t *image_index)
{
   struct wsi_metal_swapchain *chain =
      (struct wsi_metal_swapchain *)wsi_chain;
   struct timespec start_time, end_time = { 0 };
   bool infinite = info->timeout == UINT64_MAX;

   if (!infinite && info->timeout > 0) {
      clock_gettime(CLOCK_MONOTONIC, &start_time);
      if (timespec_add_nsec(&end_time, &start_time, info->timeout))
         infinite = true;
   }

   uint32_t i = 0;
   VkResult result = wsi_metal_acquire_slot(chain, info->timeout, infinite, &end_time, &i);
   if (result != VK_SUCCESS)
      return result;

   struct wsi_metal_image *image = &chain->images[i];

   if (chain->lazy_drawable) {
      /* Wait for any prior async Metal blit on this slot before handing its
       * CPU-visible buffer back to the app; drawable acquisition is deferred
       * to queue_present so concurrent acquired images cannot starve
       * CAMetalLayer's 3-drawable pool. */
      wsi_metal_layer_wait_blit(&image->pending_blit);
      *image_index = i;
      return VK_SUCCESS;
   }

   while (1) {
      /* Try to acquire a drawable. Unfortunately we might block for up to 1 second. */
      CAMetalDrawable *drawable = wsi_metal_layer_acquire_drawable(chain->surface->pLayer);
      if (drawable) {
         if (chain->cpu_present)
            wsi_metal_layer_wait_blit(&image->pending_blit);
         image->drawable = drawable;
         if (!chain->cpu_present) {
            chain->base.wsi->metal.bind_drawable_to_vkimage(image->base.blit.image,
                                                            image->drawable);
            /* Since present images will only be backed by MTLTextures after acquisition,
             * we need to re-record the command buffer so it uses the new drawable. */
            result = wsi_cmd_blit_image_to_image(wsi_chain, &wsi_chain->image_info, &image->base);
            if (result != VK_SUCCESS) {
               (void)wsi_metal_swapchain_release_images(wsi_chain, 1, &i);
               return result;
            }
         }
         *image_index = i;
         return VK_SUCCESS;
      }

      if (info->timeout == 0) {
         wsi_metal_release_slot(chain, i);
         return VK_NOT_READY;
      }

      if (!infinite) {
         struct timespec current_time;
         clock_gettime(CLOCK_MONOTONIC, &current_time);
         if (timespec_after(&current_time, &end_time)) {
            wsi_metal_release_slot(chain, i);
            return VK_TIMEOUT;
         }
      }
   }
}

static void
wsi_metal_drain_push_list(struct wsi_metal_swapchain *chain,
                          struct wsi_metal_iosurf_entry *list);

static void
wsi_metal_release_image_cache_entry(struct wsi_metal_swapchain *chain,
                                    struct wsi_metal_image *image)
{
   struct wsi_metal_iosurf_entry *entry = image->active_cache_entry;
   if (!entry)
      return;
   image->active_cache_entry = NULL;

   if (chain->cache_mutex_init) {
      mtx_lock(&chain->cache_mutex);
      bool need_drain = wsi_metal_iosurf_entry_release_locked(entry);
      mtx_unlock(&chain->cache_mutex);
      if (need_drain) {
         entry->drain_next = NULL;
         wsi_metal_drain_push_list(chain, entry);
      }
   }
}

static VkResult
wsi_metal_swapchain_release_images(struct wsi_swapchain *wsi_chain,
                                   uint32_t count, const uint32_t *indices)
{
   const struct wsi_device *wsi = wsi_chain->wsi;
   struct wsi_metal_swapchain *chain =
      (struct wsi_metal_swapchain *)wsi_chain;
   const uint32_t queue_count = chain->base.blit.queue != NULL ? 1 :
                                wsi->queue_family_count;

   for (uint32_t idx = 0; idx < count; idx++) {
      assert(indices[idx] < chain->base.image_count);
      struct wsi_metal_image *image = &chain->images[indices[idx]];

      if (!chain->cpu_present && !chain->iosurface_present && image->base.blit.cmd_buffers) {
         /* Free the command buffers recording the drawable present, in case
          * they retain any references */
         for (uint32_t queue_idx = 0; queue_idx < queue_count; queue_idx++) {
            if (image->base.blit.cmd_buffers[queue_idx]) {
               wsi->FreeCommandBuffers(
                  chain->base.device, chain->base.cmd_pools[queue_idx], 1u,
                  &image->base.blit.cmd_buffers[queue_idx]);
               image->base.blit.cmd_buffers[queue_idx] = NULL;
            }
         }
      }

      wsi_metal_release_image_cache_entry(chain, image);

      if (image->drawable) {
         wsi_metal_release_drawable(image->drawable);
         image->drawable = NULL;
      }
   }

   if (count > 0) {
      mtx_lock(&chain->image_mutex);
      for (uint32_t idx = 0; idx < count; idx++)
         chain->images[indices[idx]].acquired = false;
      u_cnd_monotonic_broadcast(&chain->image_cond);
      mtx_unlock(&chain->image_mutex);
   }

   return VK_SUCCESS;
}

static void
wsi_metal_swapchain_set_present_mode(struct wsi_swapchain *wsi_chain,
                                     VkPresentModeKHR mode)
{
   struct wsi_metal_swapchain *chain = (struct wsi_metal_swapchain *)wsi_chain;
   const bool immediate_mode = mode == VK_PRESENT_MODE_IMMEDIATE_KHR;
   wsi_metal_layer_set_immediate(chain->surface->pLayer, immediate_mode);
}

static uint64_t
wsi_metal_now_monotonic_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void
wsi_metal_sample_clocks(uint64_t *now_mono_ns, double *now_ca_sec)
{
   uint64_t mono_before = wsi_metal_now_monotonic_ns();
   double ca = wsi_metal_layer_current_media_time();
   uint64_t mono_after = wsi_metal_now_monotonic_ns();
   *now_mono_ns = mono_before + (mono_after - mono_before) / 2;
   *now_ca_sec = ca;
}

static void
wsi_metal_swapchain_set_timing_request(struct wsi_swapchain *wsi_chain,
                                       const struct wsi_image_timing_request *request)
{
   struct wsi_metal_swapchain *chain = (struct wsi_metal_swapchain *)wsi_chain;
   chain->timing_request = *request;
}

static void
wsi_metal_swapchain_poll_timing_request(struct wsi_swapchain *wsi_chain)
{
   struct wsi_metal_swapchain *chain = (struct wsi_metal_swapchain *)wsi_chain;
   struct wsi_metal_present_info *present_info = chain->present_info;

   if (!wsi_chain->present_timing.active)
      return;

   for (uint32_t i = 0; i < WSI_METAL_TIMING_RING_CAP; i++) {
      struct wsi_metal_timing_feedback fb;
      mtx_lock(&present_info->mutex);
      bool has_fb = wsi_metal_timing_ring_pop(&present_info->timing_ring, &fb);
      mtx_unlock(&present_info->mutex);
      if (!has_fb)
         break;

      if (fb.image_index < chain->base.image_count) {
         wsi_swapchain_present_timing_notify_completion(
            &chain->base, fb.timing_serial, fb.presented_ns,
            &chain->images[fb.image_index].base);
      }
   }
}

static uint64_t
wsi_metal_swapchain_poll_early_refresh(struct wsi_swapchain *wsi_chain,
                                       uint64_t *interval)
{
   struct wsi_metal_swapchain *chain = (struct wsi_metal_swapchain *)wsi_chain;
   *interval = 0;
   return wsi_metal_layer_refresh_duration_ns(chain->surface->pLayer);
}

static void
wsi_metal_present_complete(void *present_info_ptr,
                           uint64_t present_id,
                           uint64_t timing_serial,
                           uint32_t image_index,
                           double presented_time_sec)
{
   struct wsi_metal_present_info *present_info = present_info_ptr;
   uint64_t presented_ns = 0;

   if (presented_time_sec > 0.0) {
      uint64_t now_mono_ns = 0;
      double now_ca_sec = 0.0;
      wsi_metal_sample_clocks(&now_mono_ns, &now_ca_sec);
      presented_ns = wsi_metal_presented_time_to_mono_ns(
         presented_time_sec, now_ca_sec, now_mono_ns);
   }

   mtx_lock(&present_info->mutex);
   if (presented_ns > present_info->last_presented_ns)
      present_info->last_presented_ns = presented_ns;

   if (timing_serial) {
      wsi_metal_timing_ring_push(&present_info->timing_ring,
                                 timing_serial, presented_ns, image_index);
   }

   if (present_id > present_info->present_id) {
      present_info->present_id = present_id;
      u_cnd_monotonic_broadcast(&present_info->present_id_cond);
   }
   mtx_unlock(&present_info->mutex);

   wsi_metal_release_present_info(present_info);
}

static void
wsi_metal_drain_destroy_entry(struct wsi_metal_swapchain *chain,
                              struct wsi_metal_iosurf_entry *entry)
{
   const struct wsi_device *wsi = chain->base.wsi;
   VkDevice device = chain->base.device;

   if (entry->buffer != VK_NULL_HANDLE && wsi->DestroyBuffer)
      wsi->DestroyBuffer(device, entry->buffer, &chain->base.alloc);
   if (entry->memory != VK_NULL_HANDLE && wsi->FreeMemory)
      wsi->FreeMemory(device, entry->memory, &chain->base.alloc);

   if (entry->iosurface_ref)
      wsi_metal_iosurface_release(entry->iosurface_ref);

   free(entry);
}

static int
wsi_metal_drain_worker_main(void *arg)
{
   struct wsi_metal_swapchain *chain = (struct wsi_metal_swapchain *)arg;
   struct wsi_metal_drain_queue *dq = &chain->drain_queue;

   for (;;) {
      mtx_lock(&dq->lock);
      while (!dq->head && !dq->stopping)
         cnd_wait(&dq->cond, &dq->lock);

      struct wsi_metal_iosurf_entry *entry = dq->head;
      if (!entry) {
         mtx_unlock(&dq->lock);
         break;
      }
      dq->head = entry->drain_next;
      if (!dq->head)
         dq->tail = NULL;
      entry->drain_next = NULL;
      mtx_unlock(&dq->lock);

      wsi_metal_drain_destroy_entry(chain, entry);
   }

   return 0;
}

static bool
wsi_metal_drain_queue_start(struct wsi_metal_swapchain *chain)
{
   struct wsi_metal_drain_queue *dq = &chain->drain_queue;
   if (mtx_init(&dq->lock, mtx_plain) != thrd_success)
      return false;
   if (cnd_init(&dq->cond) != thrd_success) {
      mtx_destroy(&dq->lock);
      return false;
   }
   dq->initialized = true;
   if (thrd_create(&dq->thread, wsi_metal_drain_worker_main, chain) != thrd_success) {
      cnd_destroy(&dq->cond);
      mtx_destroy(&dq->lock);
      dq->initialized = false;
      return false;
   }
   dq->started = true;
   return true;
}

static void
wsi_metal_drain_push_list(struct wsi_metal_swapchain *chain,
                          struct wsi_metal_iosurf_entry *list)
{
   if (!list)
      return;

   struct wsi_metal_drain_queue *dq = &chain->drain_queue;
   if (!dq->started) {
      while (list) {
         struct wsi_metal_iosurf_entry *next = list->drain_next;
         list->drain_next = NULL;
         wsi_metal_drain_destroy_entry(chain, list);
         list = next;
      }
      return;
   }

   struct wsi_metal_iosurf_entry *tail = list;
   while (tail->drain_next)
      tail = tail->drain_next;

   mtx_lock(&dq->lock);
   if (dq->tail) {
      dq->tail->drain_next = list;
      dq->tail = tail;
   } else {
      dq->head = list;
      dq->tail = tail;
   }
   cnd_signal(&dq->cond);
   mtx_unlock(&dq->lock);
}

static void
wsi_metal_drain_queue_stop(struct wsi_metal_swapchain *chain)
{
   struct wsi_metal_drain_queue *dq = &chain->drain_queue;
   if (dq->started) {
      mtx_lock(&dq->lock);
      dq->stopping = true;
      cnd_broadcast(&dq->cond);
      mtx_unlock(&dq->lock);

      thrd_join(dq->thread, NULL);
      dq->started = false;
   }
   if (dq->initialized) {
      cnd_destroy(&dq->cond);
      mtx_destroy(&dq->lock);
      dq->initialized = false;
   }
}

static int
wsi_metal_present_worker_main(void *arg)
{
   struct wsi_metal_swapchain *chain = (struct wsi_metal_swapchain *)arg;
   struct wsi_metal_present_worker *pw = &chain->present_worker;
   const struct wsi_device *wsi = chain->base.wsi;

   for (;;) {
      mtx_lock(&pw->lock);
      while (pw->count == 0 && !pw->stopping)
         cnd_wait(&pw->cond, &pw->lock);

      if (pw->count == 0 && pw->stopping) {
         mtx_unlock(&pw->lock);
         break;
      }

      struct wsi_metal_present_job job = pw->ring[pw->head];
      pw->head = (pw->head + 1u) % WSI_METAL_PRESENT_QUEUE_CAP;
      pw->count--;
      cnd_signal(&pw->cond);
      mtx_unlock(&pw->lock);

      if (!job.is_discarded && job.drawable) {
         VkResult wait_res = VK_SUCCESS;
         if (job.fence != VK_NULL_HANDLE && wsi->WaitForFences) {
            wait_res = wsi->WaitForFences(chain->base.device, 1, &job.fence,
                                          VK_TRUE, UINT64_MAX);
         }
         if (wait_res == VK_SUCCESS) {
            if (job.cache_entry && job.cache_entry->iosurface_ref) {
               wsi_metal_iosurface_bump_seed(job.cache_entry->iosurface_ref);
            }

            if (job.want_present_feedback) {
               wsi_metal_retain_present_info(chain->present_info);
               wsi_metal_layer_add_presented_handler(
                  job.drawable, wsi_metal_present_complete, chain->present_info,
                  job.present_id, job.timing_serial, job.image_index);
            }

            wsi_metal_layer_present(&job.drawable, job.target_ca_sec);
         } else {
            wsi_metal_release_drawable(job.drawable);
            job.drawable = NULL;
            if (job.want_present_feedback) {
               wsi_metal_retain_present_info(chain->present_info);
               wsi_metal_present_complete(chain->present_info, job.present_id,
                                          job.timing_serial, job.image_index, 0.0);
            }
         }
      } else {
         if (job.drawable) {
            wsi_metal_release_drawable(job.drawable);
            job.drawable = NULL;
         }
         if (job.want_present_feedback) {
            wsi_metal_retain_present_info(chain->present_info);
            wsi_metal_present_complete(chain->present_info, job.present_id,
                                       job.timing_serial, job.image_index, 0.0);
         }
      }

      if (job.cache_entry) {
         mtx_lock(&chain->cache_mutex);
         bool need_drain = wsi_metal_iosurf_entry_release_locked(job.cache_entry);
         mtx_unlock(&chain->cache_mutex);
         if (need_drain) {
            job.cache_entry->drain_next = NULL;
            wsi_metal_drain_push_list(chain, job.cache_entry);
         }
      }

      wsi_metal_release_slot(chain, job.image_index);
   }

   return 0;
}

static bool
wsi_metal_present_worker_start(struct wsi_metal_swapchain *chain)
{
   struct wsi_metal_present_worker *pw = &chain->present_worker;
   if (mtx_init(&pw->lock, mtx_plain) != thrd_success)
      return false;
   if (cnd_init(&pw->cond) != thrd_success) {
      mtx_destroy(&pw->lock);
      return false;
   }
   pw->initialized = true;
   if (thrd_create(&pw->thread, wsi_metal_present_worker_main, chain) != thrd_success) {
      cnd_destroy(&pw->cond);
      mtx_destroy(&pw->lock);
      pw->initialized = false;
      return false;
   }
   pw->started = true;
   return true;
}

static void
wsi_metal_present_worker_enqueue(struct wsi_metal_swapchain *chain,
                                 const struct wsi_metal_present_job *job)
{
   struct wsi_metal_present_worker *pw = &chain->present_worker;
   mtx_lock(&pw->lock);
   while (pw->count >= WSI_METAL_PRESENT_QUEUE_CAP)
      cnd_wait(&pw->cond, &pw->lock);
   pw->ring[pw->tail] = *job;
   pw->tail = (pw->tail + 1u) % WSI_METAL_PRESENT_QUEUE_CAP;
   pw->count++;
   cnd_signal(&pw->cond);
   mtx_unlock(&pw->lock);
}

static void
wsi_metal_present_worker_stop(struct wsi_metal_swapchain *chain)
{
   struct wsi_metal_present_worker *pw = &chain->present_worker;
   if (pw->started) {
      mtx_lock(&pw->lock);
      pw->stopping = true;
      cnd_broadcast(&pw->cond);
      mtx_unlock(&pw->lock);

      thrd_join(pw->thread, NULL);
      pw->started = false;
   }
   if (pw->initialized) {
      cnd_destroy(&pw->cond);
      mtx_destroy(&pw->lock);
      pw->initialized = false;
   }
}

static VkResult
wsi_metal_import_iosurface_buffer(struct wsi_metal_swapchain *chain,
                                  const struct wsi_metal_iosurface_info *info,
                                  VkBuffer *out_buffer,
                                  VkDeviceMemory *out_memory)
{
   const struct wsi_device *wsi = chain->base.wsi;
   VkDevice device = chain->base.device;
   *out_buffer = VK_NULL_HANDLE;
   *out_memory = VK_NULL_HANDLE;

   const VkExternalMemoryBufferCreateInfo ext_buf_info = {
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
      .pNext = NULL,
      .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
   };
   const VkBufferCreateInfo buf_info = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .pNext = &ext_buf_info,
      .flags = 0,
      .size = info->alloc_size,
      .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
   };

   VkBuffer buf = VK_NULL_HANDLE;
   VkResult res = wsi->CreateBuffer(device, &buf_info, &chain->base.alloc, &buf);
   if (res != VK_SUCCESS)
      return res;

   VkMemoryRequirements reqs = { 0 };
   wsi->GetBufferMemoryRequirements(device, buf, &reqs);
   uint32_t mem_type_idx = wsi_select_memory_type(
      wsi, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
      0, reqs.memoryTypeBits);
   if (mem_type_idx >= wsi->memory_props.memoryTypeCount) {
      mem_type_idx = wsi_select_memory_type(
         wsi, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0, reqs.memoryTypeBits);
   }
   if (mem_type_idx >= wsi->memory_props.memoryTypeCount) {
      wsi->DestroyBuffer(device, buf, &chain->base.alloc);
      return VK_ERROR_FEATURE_NOT_PRESENT;
   }

   const VkImportMemoryHostPointerInfoEXT import_info = {
      .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
      .pNext = NULL,
      .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
      .pHostPointer = info->base_va,
   };
   const VkMemoryAllocateInfo alloc_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = &import_info,
      .allocationSize = info->alloc_size,
      .memoryTypeIndex = mem_type_idx,
   };

   VkDeviceMemory mem = VK_NULL_HANDLE;
   res = wsi->AllocateMemory(device, &alloc_info, &chain->base.alloc, &mem);
   if (res != VK_SUCCESS) {
      wsi->DestroyBuffer(device, buf, &chain->base.alloc);
      return res;
   }

   res = wsi->BindBufferMemory(device, buf, mem, 0);
   if (res != VK_SUCCESS) {
      wsi->FreeMemory(device, mem, &chain->base.alloc);
      wsi->DestroyBuffer(device, buf, &chain->base.alloc);
      return res;
   }

   *out_buffer = buf;
   *out_memory = mem;
   return VK_SUCCESS;
}

static VkResult
wsi_metal_ensure_fallback_staging(struct wsi_metal_swapchain *chain,
                                  struct wsi_metal_image *image,
                                  uint32_t bpp)
{
   if (image->base.blit.buffer != VK_NULL_HANDLE && image->base.cpu_map != NULL)
      return VK_SUCCESS;

   const struct wsi_device *wsi = chain->base.wsi;
   VkDevice device = chain->base.device;
   uint32_t row_pitch = chain->extent.width * bpp;
   uint64_t buf_size = (uint64_t)row_pitch * (uint64_t)chain->extent.height;
   if (buf_size == 0)
      return VK_ERROR_OUT_OF_DATE_KHR;

   const VkBufferCreateInfo buf_info = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = buf_size,
      .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
   };
   VkBuffer buf = VK_NULL_HANDLE;
   VkResult res = wsi->CreateBuffer(device, &buf_info, &chain->base.alloc, &buf);
   if (res != VK_SUCCESS)
      return res;

   VkMemoryRequirements reqs = { 0 };
   wsi->GetBufferMemoryRequirements(device, buf, &reqs);
   uint32_t mem_type_idx = wsi_select_memory_type(
      wsi, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
      0, reqs.memoryTypeBits);
   if (mem_type_idx >= wsi->memory_props.memoryTypeCount) {
      mem_type_idx = wsi_select_memory_type(
         wsi, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0, reqs.memoryTypeBits);
   }
   if (mem_type_idx >= wsi->memory_props.memoryTypeCount) {
      wsi->DestroyBuffer(device, buf, &chain->base.alloc);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }

   const VkMemoryAllocateInfo alloc_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = reqs.size,
      .memoryTypeIndex = mem_type_idx,
   };
   VkDeviceMemory mem = VK_NULL_HANDLE;
   res = wsi->AllocateMemory(device, &alloc_info, &chain->base.alloc, &mem);
   if (res != VK_SUCCESS) {
      wsi->DestroyBuffer(device, buf, &chain->base.alloc);
      return res;
   }

   res = wsi->BindBufferMemory(device, buf, mem, 0);
   if (res != VK_SUCCESS) {
      wsi->FreeMemory(device, mem, &chain->base.alloc);
      wsi->DestroyBuffer(device, buf, &chain->base.alloc);
      return res;
   }

   void *mapped = NULL;
   res = wsi->MapMemory(device, mem, 0, VK_WHOLE_SIZE, 0, &mapped);
   if (res != VK_SUCCESS) {
      wsi->FreeMemory(device, mem, &chain->base.alloc);
      wsi->DestroyBuffer(device, buf, &chain->base.alloc);
      return res;
   }

   image->base.blit.buffer = buf;
   image->base.blit.memory = mem;
   image->base.cpu_map = mapped;
   image->base.row_pitches[0] = row_pitch;
   return VK_SUCCESS;
}

static VkResult
wsi_metal_record_dma_copy_cb(struct wsi_metal_swapchain *chain,
                             uint32_t pool_idx,
                             struct wsi_metal_image *image,
                             VkBuffer dst_buffer,
                             uint32_t copy_w,
                             uint32_t copy_h,
                             uint32_t buffer_row_length,
                             bool flush_to_host)
{
   const struct wsi_device *wsi = chain->base.wsi;
   VkDevice device = chain->base.device;
   VkCommandPool pool = chain->base.cmd_pools[pool_idx];

   if (image->base.blit.cmd_buffers[pool_idx] != VK_NULL_HANDLE) {
      wsi->FreeCommandBuffers(device, pool, 1u, &image->base.blit.cmd_buffers[pool_idx]);
      image->base.blit.cmd_buffers[pool_idx] = VK_NULL_HANDLE;
   }

   const VkCommandBufferAllocateInfo alloc_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = 1u,
   };
   VkCommandBuffer cmd = VK_NULL_HANDLE;
   VkResult res = wsi->AllocateCommandBuffers(device, &alloc_info, &cmd);
   if (res != VK_SUCCESS)
      return res;

   const VkCommandBufferBeginInfo begin_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
   };
   res = wsi->BeginCommandBuffer(cmd, &begin_info);
   if (res != VK_SUCCESS) {
      wsi->FreeCommandBuffers(device, pool, 1u, &cmd);
      return res;
   }

   if (dst_buffer != VK_NULL_HANDLE && copy_w > 0 && copy_h > 0) {
      VkImageMemoryBarrier pre_barrier = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .srcAccessMask = 0,
         .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
         .oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
         .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = image->base.image,
         .subresourceRange = {
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
         },
      };
      wsi->CmdPipelineBarrier(cmd,
                              VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 0, NULL, 0, NULL, 1, &pre_barrier);

      const VkBufferImageCopy region = {
         .bufferOffset = 0,
         .bufferRowLength = buffer_row_length,
         .bufferImageHeight = copy_h,
         .imageSubresource = {
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .mipLevel = 0,
            .baseArrayLayer = 0,
            .layerCount = 1,
         },
         .imageOffset = { 0, 0, 0 },
         .imageExtent = { copy_w, copy_h, 1 },
      };
      wsi->CmdCopyImageToBuffer(cmd,
                                image->base.image,
                                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                dst_buffer,
                                1u, &region);

      VkImageMemoryBarrier post_img_barrier = pre_barrier;
      post_img_barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      post_img_barrier.dstAccessMask = 0;
      post_img_barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
      post_img_barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

      VkBufferMemoryBarrier post_buf_barrier = {
         .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
         .dstAccessMask = flush_to_host ? VK_ACCESS_HOST_READ_BIT : VK_ACCESS_MEMORY_READ_BIT,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .buffer = dst_buffer,
         .offset = 0,
         .size = VK_WHOLE_SIZE,
      };
      wsi->CmdPipelineBarrier(cmd,
                              VK_PIPELINE_STAGE_TRANSFER_BIT,
                              flush_to_host ? VK_PIPELINE_STAGE_HOST_BIT
                                            : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                              0, 0, NULL,
                              1, &post_buf_barrier,
                              1, &post_img_barrier);
   }

   res = wsi->EndCommandBuffer(cmd);
   if (res != VK_SUCCESS) {
      wsi->FreeCommandBuffers(device, pool, 1u, &cmd);
      return res;
   }

   image->base.blit.cmd_buffers[pool_idx] = cmd;
   return VK_SUCCESS;
}

static VkResult
wsi_metal_prepare_present_blit(struct wsi_swapchain *wsi_chain,
                               uint32_t queue_family_index,
                               uint32_t image_index)
{
   struct wsi_metal_swapchain *chain = (struct wsi_metal_swapchain *)wsi_chain;
   const struct wsi_device *wsi = wsi_chain->wsi;

   assert(image_index < chain->base.image_count);
   struct wsi_metal_image *image = &chain->images[image_index];

   uint32_t pool_count = wsi_chain->blit.queue != NULL ? 1u : (uint32_t)wsi->queue_family_count;
   uint32_t pool_idx = wsi_chain->blit.queue != NULL ? 0u : queue_family_index;
   if (pool_idx >= pool_count || !wsi_chain->cmd_pools ||
       wsi_chain->cmd_pools[pool_idx] == VK_NULL_HANDLE)
      return VK_ERROR_DEVICE_LOST;

   /* Invalidate LRU cache asynchronously if layer size changed. */
   uint32_t cur_w = 0, cur_h = 0;
   wsi_metal_layer_size(chain->surface->pLayer, &cur_w, &cur_h);
   if ((cur_w != chain->last_layer_width || cur_h != chain->last_layer_height) &&
       (chain->last_layer_width != 0 || chain->last_layer_height != 0)) {
      struct wsi_metal_iosurf_entry *evicted = NULL;
      mtx_lock(&chain->cache_mutex);
      wsi_metal_iosurf_cache_invalidate_all(&chain->iosurf_cache, &evicted);
      mtx_unlock(&chain->cache_mutex);
      wsi_metal_drain_push_list(chain, evicted);
   }
   chain->last_layer_width = cur_w;
   chain->last_layer_height = cur_h;

   /* Release any lingering cache entry if a previous submit failed after prepare_present_blit. */
   wsi_metal_release_image_cache_entry(chain, image);
   image->frame_fallback_metal = false;

   if (!image->drawable)
      image->drawable = wsi_metal_layer_acquire_drawable(chain->surface->pLayer);

   if (!image->drawable) {
      /* Occluded/unavailable drawable: record an empty CB so fences still signal. */
      return wsi_metal_record_dma_copy_cb(chain, pool_idx, image, VK_NULL_HANDLE, 0, 0, 0, false);
   }

   uint32_t bpp = wsi_metal_vk_format_bpp(chain->vk_format);
   struct wsi_metal_iosurface_info surf_info;
   memset(&surf_info, 0, sizeof(surf_info));
   bool surf_ok = wsi_metal_drawable_get_iosurface_info(image->drawable, &surf_info) &&
                  wsi_metal_iosurface_info_valid(&surf_info, bpp);

   if (!surf_ok) {
      if (surf_info.iosurface_ref)
         wsi_metal_iosurface_release(surf_info.iosurface_ref);
      goto fallback_metal;
   }

   struct wsi_metal_iosurf_entry *entry = NULL;
   struct wsi_metal_iosurf_entry *evicted = NULL;
   uint64_t now_ns = wsi_metal_now_monotonic_ns();

   mtx_lock(&chain->cache_mutex);
   enum wsi_metal_iosurf_lookup_result lr =
      wsi_metal_iosurf_cache_lookup(&chain->iosurf_cache, &surf_info,
                                    now_ns, &entry, &evicted);
   mtx_unlock(&chain->cache_mutex);
   if (evicted)
      wsi_metal_drain_push_list(chain, evicted);

   if (lr == WSI_METAL_IOSURF_LOOKUP_HIT && entry) {
      /* Cache entry already holds CFRetain(surf); drop duplicate retain. */
      wsi_metal_iosurface_release(surf_info.iosurface_ref);
   } else {
      struct wsi_metal_iosurf_entry *new_entry = calloc(1, sizeof(*new_entry));
      if (!new_entry) {
         wsi_metal_iosurface_release(surf_info.iosurface_ref);
         goto fallback_metal;
      }

      VkBuffer dst_buf = VK_NULL_HANDLE;
      VkDeviceMemory dst_mem = VK_NULL_HANDLE;
      VkResult ires = wsi_metal_import_iosurface_buffer(chain, &surf_info, &dst_buf, &dst_mem);
      if (ires != VK_SUCCESS) {
         free(new_entry);
         wsi_metal_iosurface_release(surf_info.iosurface_ref);
         goto fallback_metal;
      }

      new_entry->iosurface_id = surf_info.iosurface_id;
      new_entry->iosurface_ref = surf_info.iosurface_ref; /* owns CFRetain */
      new_entry->base_va = surf_info.base_va;
      new_entry->alloc_size = surf_info.alloc_size;
      new_entry->bytes_per_row = surf_info.bytes_per_row;
      new_entry->buffer = dst_buf;
      new_entry->memory = dst_mem;

      if (lr == WSI_METAL_IOSURF_LOOKUP_RESIZE_BURST) {
         /* Guardrail #3: Skip LRU cache churn during resize bursts; drain async after fence. */
         new_entry->transient = true;
         new_entry->in_flight_refs = 1u;
      } else {
         struct wsi_metal_iosurf_entry *ins_evicted = NULL;
         mtx_lock(&chain->cache_mutex);
         wsi_metal_iosurf_cache_insert(&chain->iosurf_cache, new_entry, &ins_evicted);
         mtx_unlock(&chain->cache_mutex);
         if (ins_evicted)
            wsi_metal_drain_push_list(chain, ins_evicted);
      }
      entry = new_entry;
   }

   uint32_t copy_w = MIN2(chain->extent.width, surf_info.width);
   uint32_t copy_h = MIN2(chain->extent.height, surf_info.height);
   uint32_t row_len = surf_info.bytes_per_row / bpp;
   VkResult rec_res = wsi_metal_record_dma_copy_cb(chain, pool_idx, image,
                                                   entry->buffer, copy_w, copy_h, row_len,
                                                   true);
   if (rec_res != VK_SUCCESS) {
      mtx_lock(&chain->cache_mutex);
      bool need_drain = wsi_metal_iosurf_entry_release_locked(entry);
      mtx_unlock(&chain->cache_mutex);
      if (need_drain) {
         entry->drain_next = NULL;
         wsi_metal_drain_push_list(chain, entry);
      }
      return rec_res;
   }

   image->active_cache_entry = entry;
   return VK_SUCCESS;

fallback_metal:
   image->frame_fallback_metal = true;
   VkResult fb_res = wsi_metal_ensure_fallback_staging(chain, image, bpp ? bpp : 4u);
   if (fb_res != VK_SUCCESS)
      return fb_res;
   return wsi_metal_record_dma_copy_cb(chain, pool_idx, image,
                                       image->base.blit.buffer,
                                       chain->extent.width, chain->extent.height,
                                       chain->extent.width, true);
}

static VkResult
wsi_metal_swapchain_queue_present(struct wsi_swapchain *wsi_chain,
                                     uint32_t image_index,
                                     uint64_t present_id,
                                     const VkPresentRegionKHR *damage)
{
   struct wsi_metal_swapchain *chain =
      (struct wsi_metal_swapchain *)wsi_chain;

   assert(image_index < chain->base.image_count);

   struct wsi_metal_image *image = &chain->images[image_index];
   struct wsi_image_timing_request timing_request = chain->timing_request;
   memset(&chain->timing_request, 0, sizeof(chain->timing_request));

   if (wsi_chain->present_timing.active)
      wsi_metal_swapchain_poll_timing_request(wsi_chain);

   const bool want_present_feedback =
      (present_id && wsi_chain->present_wait_enabled) ||
      wsi_chain->present_timing.active;

   /* Tier 1 (iosurface): zero main-thread WaitForFences stall!
    * Hand off fence wait, seed bump, presentedHandler, and [drawable present] to the
    * per-swapchain FIFO async present worker thread. */
   if (chain->iosurface_present && !image->frame_fallback_metal) {
      double target_ca_sec = 0.0;
      if (image->drawable && timing_request.time != 0) {
         uint64_t last_presented_ns = 0;
         uint64_t refresh_duration_ns = 0;
         uint64_t now_mono_ns = 0;
         double now_ca_sec = 0.0;

         mtx_lock(&chain->present_info->mutex);
         last_presented_ns = chain->present_info->last_presented_ns;
         mtx_unlock(&chain->present_info->mutex);

         if (wsi_chain->present_timing.active) {
            mtx_lock(&wsi_chain->present_timing.lock);
            refresh_duration_ns = wsi_chain->present_timing.refresh_duration;
            mtx_unlock(&wsi_chain->present_timing.lock);
         }

         wsi_metal_sample_clocks(&now_mono_ns, &now_ca_sec);
         target_ca_sec = wsi_metal_target_time_to_ca_sec(
            timing_request.time,
            (timing_request.flags & VK_PRESENT_TIMING_INFO_PRESENT_AT_RELATIVE_TIME_BIT_EXT) != 0,
            (timing_request.flags & VK_PRESENT_TIMING_INFO_PRESENT_AT_NEAREST_REFRESH_CYCLE_BIT_EXT) != 0,
            last_presented_ns, refresh_duration_ns,
            now_mono_ns, now_ca_sec);
      }

      struct wsi_metal_present_job job = {
         .fence = wsi_chain->fences ? wsi_chain->fences[image_index] : VK_NULL_HANDLE,
         .drawable = image->drawable,
         .cache_entry = image->active_cache_entry,
         .target_ca_sec = target_ca_sec,
         .present_id = present_id,
         .timing_serial = timing_request.serial,
         .image_index = image_index,
         .want_present_feedback = want_present_feedback,
         .is_discarded = (image->drawable == NULL),
      };
      image->drawable = NULL;
      image->active_cache_entry = NULL;

      wsi_metal_present_worker_enqueue(chain, &job);

      uint32_t width = 0u, height = 0u;
      wsi_metal_layer_size(chain->surface->pLayer, &width, &height);
      bool is_optimal = (width == chain->extent.width && height == chain->extent.height);
      return is_optimal ? VK_SUCCESS : VK_SUBOPTIMAL_KHR;
   }

   const bool use_metal_blit_fallback = chain->cpu_present || image->frame_fallback_metal;

   if (use_metal_blit_fallback && !wsi_chain->wsi->sw) {
      if (!wsi_chain->wsi->WaitForFences ||
          wsi_chain->fences[image_index] == VK_NULL_HANDLE) {
         if (image->drawable) {
            wsi_metal_release_drawable(image->drawable);
            image->drawable = NULL;
         }
         wsi_metal_release_slot(chain, image_index);
         return VK_ERROR_DEVICE_LOST;
      }
      VkResult result = wsi_chain->wsi->WaitForFences(
         wsi_chain->device, 1, &wsi_chain->fences[image_index], VK_TRUE, UINT64_MAX);
      if (result != VK_SUCCESS) {
         if (image->drawable) {
            wsi_metal_release_drawable(image->drawable);
            image->drawable = NULL;
         }
         wsi_metal_release_slot(chain, image_index);
         return result;
      }
   }

   if (chain->lazy_drawable && !image->drawable)
      image->drawable = wsi_metal_layer_acquire_drawable(chain->surface->pLayer);

   if (image->drawable) {
      double target_ca_sec = 0.0;
      if (timing_request.time != 0) {
         uint64_t last_presented_ns = 0;
         uint64_t refresh_duration_ns = 0;
         uint64_t now_mono_ns = 0;
         double now_ca_sec = 0.0;

         mtx_lock(&chain->present_info->mutex);
         last_presented_ns = chain->present_info->last_presented_ns;
         mtx_unlock(&chain->present_info->mutex);

         if (wsi_chain->present_timing.active) {
            mtx_lock(&wsi_chain->present_timing.lock);
            refresh_duration_ns = wsi_chain->present_timing.refresh_duration;
            mtx_unlock(&wsi_chain->present_timing.lock);
         }

         wsi_metal_sample_clocks(&now_mono_ns, &now_ca_sec);
         target_ca_sec = wsi_metal_target_time_to_ca_sec(
            timing_request.time,
            (timing_request.flags & VK_PRESENT_TIMING_INFO_PRESENT_AT_RELATIVE_TIME_BIT_EXT) != 0,
            (timing_request.flags & VK_PRESENT_TIMING_INFO_PRESENT_AT_NEAREST_REFRESH_CYCLE_BIT_EXT) != 0,
            last_presented_ns, refresh_duration_ns,
            now_mono_ns, now_ca_sec);
      }

      if (want_present_feedback) {
         wsi_metal_retain_present_info(chain->present_info);
         wsi_metal_layer_add_presented_handler(
            image->drawable, wsi_metal_present_complete, chain->present_info,
            present_id, timing_request.serial, image_index);
      }

      if (use_metal_blit_fallback) {
         if (!chain->blit_context) {
            VkResult blit_res = VK_SUCCESS;
            chain->blit_context = wsi_create_metal_layer_blit_context_for_gpu(
               chain->surface->pLayer,
               chain->base.wsi->vendor_id,
               chain->base.wsi->device_id,
               &blit_res);
         }
         if (chain->blit_context) {
            wsi_metal_layer_blit_and_present(chain->blit_context,
               &image->drawable,
               &image->pending_blit,
               image->base.cpu_map,
               chain->extent.width, chain->extent.height,
               image->base.row_pitches[0],
               target_ca_sec);
         } else {
            wsi_metal_layer_present(&image->drawable, target_ca_sec);
         }
      } else {
         /* Blit is already recorded, just present now */
         wsi_metal_layer_present(&image->drawable, target_ca_sec);
      }
   } else if (want_present_feedback) {
      /* Drawable unavailable (e.g. occluded layer): report discarded
       * presentation (presentedTime = 0) so present_wait and present_timing
       * never hang or leak a timing slot. */
      wsi_metal_retain_present_info(chain->present_info);
      wsi_metal_present_complete(chain->present_info, present_id,
                                 timing_request.serial, image_index, 0.0);
   }

   if (image->drawable) {
      wsi_metal_release_drawable(image->drawable);
      image->drawable = NULL;
   }

   wsi_metal_release_slot(chain, image_index);

   uint32_t width = 0u, height = 0u;
   wsi_metal_layer_size(chain->surface->pLayer, &width, &height);
   bool is_optimal = (width == chain->extent.width && height == chain->extent.height);
   return is_optimal ? VK_SUCCESS : VK_SUBOPTIMAL_KHR;
}

static VkResult
wsi_metal_swapchain_wait_for_present(struct wsi_swapchain *wsi_chain,
                                     uint64_t waitValue,
                                     uint64_t timeout)
{
   struct wsi_metal_swapchain *chain = (struct wsi_metal_swapchain *)wsi_chain;
   struct wsi_metal_present_info *present_info = chain->present_info;

   struct timespec abs_timespec;
   uint64_t abs_timeout = 0;

   if (timeout != 0)
      abs_timeout = os_time_get_absolute_timeout(timeout);

   /* Need to observe that the swapchain semaphore has been unsignalled,
    * as this is guaranteed when a present is complete. */
   VkResult result = wsi_swapchain_wait_for_present_semaphore(
      &chain->base, waitValue, timeout);
   if (result != VK_SUCCESS)
      return result;

   timespec_from_nsec(&abs_timespec, abs_timeout);

   mtx_lock(&present_info->mutex);
   while (present_info->present_id < waitValue) {
      int ret = u_cnd_monotonic_timedwait(&present_info->present_id_cond,
                                          &present_info->mutex,
                                          &abs_timespec);
      if (ret == thrd_timedout) {
         result = VK_TIMEOUT;
         break;
      }
      if (ret != thrd_success) {
         result = VK_ERROR_DEVICE_LOST;
         break;
      }
   }

   mtx_unlock(&present_info->mutex);
   return result;
}

static void
wsi_metal_swapchain_set_hdr_metadata(struct wsi_swapchain *wsi_chain,
                                     const VkHdrMetadataEXT* pMetadata)
{
   struct wsi_metal_swapchain *chain =
      (struct wsi_metal_swapchain *)wsi_chain;
   wsi_metal_layer_set_hdr_metadata(chain->surface->pLayer, pMetadata);
}

static void
wsi_metal_destroy_image(const struct wsi_metal_swapchain *metal_chain,
                        struct wsi_metal_image *metal_image)
{
   const struct wsi_swapchain *chain = &metal_chain->base;
   const struct wsi_device *wsi = chain->wsi;
   struct wsi_image *image = &metal_image->base;

   /* Software backends can just call common and return */
   if (metal_chain->cpu_present) {
      wsi_destroy_image(chain, image);
      return;
   }

   /* Required since we allocate 2 per queue, stored with the following layout:
    * cmd_pool 0: 0, queue_count
    * cmd_pool 1: 1, 1 + queue_count
    * ...
    */
   if (image->blit.cmd_buffers) {
      uint32_t queue_count =
         chain->blit.queue != NULL ? 1u : (uint32_t)wsi->queue_family_count;

      for (uint32_t i = 0; i < queue_count; i++) {
         if (!chain->cmd_pools || !chain->cmd_pools[i])
            continue;
         if (image->blit.cmd_buffers[i]) {
            wsi->FreeCommandBuffers(chain->device, chain->cmd_pools[i],
                                    1, &image->blit.cmd_buffers[i]);
         }
         if (image->blit.cmd_buffers[i + queue_count]) {
            wsi->FreeCommandBuffers(chain->device, chain->cmd_pools[i],
                                    1, &image->blit.cmd_buffers[i + queue_count]);
         }
      }
      vk_free(&chain->alloc, image->blit.cmd_buffers);
      image->blit.cmd_buffers = NULL;
   }

   wsi_destroy_image(chain, image);
}

static VkResult
wsi_metal_create_image(const struct wsi_metal_swapchain *metal_chain,
                       const struct wsi_image_info *info,
                       struct wsi_metal_image *metal_image)
{
   const struct wsi_swapchain *chain = &metal_chain->base;
   const struct wsi_device *wsi = chain->wsi;
   struct wsi_image *image = &metal_image->base;

   VkResult result = wsi_create_image(chain, info, image);

   /* Software and direct-IOSurface backends skip KosmicKrisp's extra VkImage. */
   if (metal_chain->cpu_present || metal_chain->iosurface_present || result != VK_SUCCESS)
      return result;

   /* We perform blit through rendering */
   VkImageCreateInfo blit_create = chain->image_info.create;
   blit_create.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

   result = wsi->CreateImage(chain->device, &blit_create,
                             &chain->alloc, &image->blit.image);
   if (result != VK_SUCCESS)
      wsi_metal_destroy_image(metal_chain, metal_image);

   return result;
}

static VkResult
wsi_metal_swapchain_destroy(struct wsi_swapchain *wsi_chain,
                               const VkAllocationCallbacks *pAllocator)
{
   struct wsi_metal_swapchain *chain =
      (struct wsi_metal_swapchain *)wsi_chain;

   /* 1. Drain and join the FIFO async present worker BEFORE freeing cache or images. */
   wsi_metal_present_worker_stop(chain);

   /* 2. Release any lingering active_cache_entry (e.g. if a QueueSubmit failed after
    * prepare_present_blit and skipped queue_present) before invalidating the LRU cache. */
   for (uint32_t i = 0; i < chain->base.image_count; i++)
      wsi_metal_release_image_cache_entry(chain, &chain->images[i]);

   /* 3. Invalidate all cached IOSurface imports into the async drain queue and join it. */
   if (chain->cache_mutex_init) {
      struct wsi_metal_iosurf_entry *evicted = NULL;
      mtx_lock(&chain->cache_mutex);
      wsi_metal_iosurf_cache_invalidate_all(&chain->iosurf_cache, &evicted);
      mtx_unlock(&chain->cache_mutex);
      wsi_metal_drain_push_list(chain, evicted);
   }
   wsi_metal_drain_queue_stop(chain);
   if (chain->cache_mutex_init) {
      mtx_destroy(&chain->cache_mutex);
      chain->cache_mutex_init = false;
   }

   for (uint32_t i = 0; i < chain->base.image_count; i++) {
      struct wsi_metal_image *image = &chain->images[i];
      if (chain->cpu_present || chain->blit_context)
         wsi_metal_layer_wait_blit(&image->pending_blit);
      if (image->drawable) {
         wsi_metal_release_drawable(image->drawable);
         image->drawable = NULL;
      }

      if (image != VK_NULL_HANDLE)
         wsi_metal_destroy_image(chain, image);
   }

   if (chain->blit_context) {
      wsi_destroy_metal_layer_blit_context(chain->blit_context);
      chain->blit_context = NULL;
   }

   wsi_metal_release_present_info(chain->present_info);
   u_cnd_monotonic_destroy(&chain->image_cond);
   mtx_destroy(&chain->image_mutex);

   if (chain->base.wsi->metal.get_mtl4_command_queue) {
      void *mtl4_queue = chain->base.wsi->metal.get_mtl4_command_queue(chain->base.device);
      if (mtl4_queue)
         wsi_metal_layer_remove_queue_resident(chain->surface->pLayer, mtl4_queue);
   }

   wsi_swapchain_finish(&chain->base);

   vk_free(pAllocator, chain);

   return VK_SUCCESS;
}

static VkResult
wsi_metal_surface_create_swapchain(VkIcdSurfaceBase *icd_surface,
                                      VkDevice device,
                                      struct wsi_device *wsi_device,
                                      const VkSwapchainCreateInfoKHR* pCreateInfo,
                                      const VkAllocationCallbacks* pAllocator,
                                      struct wsi_swapchain **swapchain_out)
{
   VkIcdSurfaceMetal *metal_surface = (VkIcdSurfaceMetal *)icd_surface;
   assert(metal_surface->pLayer);

   assert(pCreateInfo->sType == VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR);

   const uint32_t num_images = pCreateInfo->minImageCount;
   const bool opaque_composition =
      pCreateInfo->compositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
   const bool immediate_mode =
      pCreateInfo->presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR;

   /* Non-software implementations need to work around a Metal bug
    * when presenting through Metal4. This is accomplished through
    * setting the layer's opaque value to false. And since we will
    * be blitting to the drawable, which means rendering, we can
    * set the framebuffer only usage.
    */
   const enum wsi_metal_present_mode present_mode = wsi_metal_active_present_mode(wsi_device);
   const bool iosurface_present = (present_mode != WSI_METAL_PRESENT_MODE_METAL);
   const bool cpu_present = wsi_metal_cpu_present(wsi_device);
   const bool lazy_drawable = wsi_metal_lazy_drawable(wsi_device);
   const bool layer_opaque = opaque_composition && (cpu_present || iosurface_present);
   const bool framebuffer_only = !cpu_present && !iosurface_present;

   VkResult result = wsi_metal_layer_configure(metal_surface->pLayer,
      pCreateInfo->imageExtent.width, pCreateInfo->imageExtent.height,
      num_images, pCreateInfo->imageFormat, pCreateInfo->imageColorSpace,
      layer_opaque, immediate_mode, framebuffer_only);
   if (result != VK_SUCCESS)
      return result;

   struct wsi_metal_swapchain *chain;
   size_t size = sizeof(*chain) + (size_t)num_images * sizeof(chain->images[0]);
   chain = vk_zalloc(pAllocator, size, 8, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (chain == NULL)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   /* Guardrail #1 (04840bb): Direct IOSurface uses WSI_IMAGE_TYPE_METAL
    * so swapchain VkImages ALWAYS stay OPTIMAL VRAM + GFX12 DCC (never linear GTT). */
   struct wsi_cpu_image_params cpu_params = {
      .base.image_type = WSI_IMAGE_TYPE_CPU,
   };
   struct wsi_base_image_params metal_params = {
      .image_type = WSI_IMAGE_TYPE_METAL,
   };
   struct wsi_base_image_params *params = cpu_present ? &cpu_params.base : &metal_params;

   result = wsi_swapchain_init(wsi_device, &chain->base, device,
                               pCreateInfo, params, pAllocator);
   if (result != VK_SUCCESS)
      goto fail_chain_alloc;

   chain->base.destroy = wsi_metal_swapchain_destroy;
   chain->base.get_wsi_image = wsi_metal_swapchain_get_wsi_image;
   chain->base.acquire_next_image = wsi_metal_swapchain_acquire_next_image;
   chain->base.release_images = wsi_metal_swapchain_release_images;
   chain->base.set_present_mode = wsi_metal_swapchain_set_present_mode;
   chain->base.prepare_present_blit = iosurface_present ? wsi_metal_prepare_present_blit : NULL;
   chain->base.queue_present = wsi_metal_swapchain_queue_present;
   chain->base.wait_for_present = wsi_metal_swapchain_wait_for_present;
   chain->base.wait_for_present2 = wsi_metal_swapchain_wait_for_present;
   chain->base.set_hdr_metadata = wsi_metal_swapchain_set_hdr_metadata;
   chain->base.set_timing_request = wsi_metal_swapchain_set_timing_request;
   chain->base.poll_timing_request = wsi_metal_swapchain_poll_timing_request;
   chain->base.poll_early_refresh = wsi_metal_swapchain_poll_early_refresh;
   chain->base.present_timing.time_domain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
   chain->base.present_mode = wsi_swapchain_get_present_mode(wsi_device, pCreateInfo);
   chain->base.image_count = num_images;
   chain->extent = pCreateInfo->imageExtent;
   chain->vk_format = pCreateInfo->imageFormat;
   chain->surface = metal_surface;
   chain->present_mode = present_mode;
   chain->cpu_present = cpu_present;
   chain->iosurface_present = iosurface_present;
   chain->lazy_drawable = lazy_drawable;
   chain->current_image_index = 0;
   chain->opaque_composition = opaque_composition;
   chain->last_layer_width = pCreateInfo->imageExtent.width;
   chain->last_layer_height = pCreateInfo->imageExtent.height;

   if (mtx_init(&chain->image_mutex, mtx_plain) != thrd_success) {
      result = VK_ERROR_OUT_OF_HOST_MEMORY;
      goto fail_image_mutex;
   }

   if (u_cnd_monotonic_init(&chain->image_cond) != thrd_success) {
      result = VK_ERROR_OUT_OF_HOST_MEMORY;
      goto fail_image_cond;
   }

   chain->present_info = wsi_metal_create_present_info();
   if (chain->present_info == NULL) {
      result = VK_ERROR_OUT_OF_HOST_MEMORY;
      goto fail_present_info;
   }

   if (iosurface_present) {
      wsi_metal_iosurf_cache_init(&chain->iosurf_cache);
      if (mtx_init(&chain->cache_mutex, mtx_plain) != thrd_success) {
         result = VK_ERROR_OUT_OF_HOST_MEMORY;
         goto fail_iosurf_workers;
      }
      chain->cache_mutex_init = true;
      if (!wsi_metal_drain_queue_start(chain) ||
          !wsi_metal_present_worker_start(chain)) {
         result = VK_ERROR_OUT_OF_HOST_MEMORY;
         goto fail_iosurf_workers;
      }
   }

   if (wsi_device->metal.get_mtl4_command_queue) {
      void *mtl4_queue = wsi_device->metal.get_mtl4_command_queue(chain->base.device);
      if (mtl4_queue)
         wsi_metal_layer_make_queue_resident(metal_surface->pLayer, mtl4_queue);
   }

   uint32_t created_image_count = 0;
   for (uint32_t i = 0; i < chain->base.image_count; i++) {
      result = wsi_metal_create_image(chain, &chain->base.image_info,
                                      &chain->images[i]);
      if (result != VK_SUCCESS)
         goto fail_init_images;

      chain->images[i].drawable = NULL;
      created_image_count++;
   }

   /* Only create the legacy Metal blit context (MTLCommandQueue) in metal mode.
    * Direct IOSurface NEVER creates an MTLCommandQueue or loads GarnetMetal! */
   if (cpu_present) {
      result = VK_SUCCESS;
      chain->blit_context = wsi_create_metal_layer_blit_context_for_gpu(
         metal_surface->pLayer,
         chain->base.wsi->vendor_id,
         chain->base.wsi->device_id,
         &result);
      if (!chain->blit_context)
         goto fail_init_images;
   }

   *swapchain_out = &chain->base;

   return VK_SUCCESS;

fail_init_images:
   for (uint32_t i = 0; i < created_image_count; i++)
      wsi_metal_destroy_image(chain, &chain->images[i]);

   if (chain->base.wsi->metal.get_mtl4_command_queue) {
      void *mtl4_queue = chain->base.wsi->metal.get_mtl4_command_queue(chain->base.device);
      if (mtl4_queue)
         wsi_metal_layer_remove_queue_resident(metal_surface->pLayer, mtl4_queue);
   }

fail_iosurf_workers:
   wsi_metal_present_worker_stop(chain);
   wsi_metal_drain_queue_stop(chain);
   if (chain->cache_mutex_init) {
      mtx_destroy(&chain->cache_mutex);
      chain->cache_mutex_init = false;
   }
   wsi_metal_release_present_info(chain->present_info);

fail_present_info:
   u_cnd_monotonic_destroy(&chain->image_cond);

fail_image_cond:
   mtx_destroy(&chain->image_mutex);

fail_image_mutex:
   wsi_swapchain_finish(&chain->base);

fail_chain_alloc:
   vk_free(pAllocator, chain);

   return result;
}

VkResult
wsi_metal_init_wsi(struct wsi_device *wsi_device,
                    const VkAllocationCallbacks *alloc,
                    VkPhysicalDevice physical_device)
{
   struct wsi_metal *wsi;
   VkResult result;

   wsi = vk_alloc(alloc, sizeof(*wsi), 8,
                   VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
   if (!wsi) {
      result = VK_ERROR_OUT_OF_HOST_MEMORY;
      goto fail;
   }

   wsi->physical_device = physical_device;
   wsi->alloc = alloc;
   wsi->wsi = wsi_device;

   wsi->base.get_support = wsi_metal_surface_get_support;
   wsi->base.get_capabilities2 = wsi_metal_surface_get_capabilities2;
   wsi->base.get_formats = wsi_metal_surface_get_formats;
   wsi->base.get_formats2 = wsi_metal_surface_get_formats2;
   wsi->base.get_present_modes = wsi_metal_surface_get_present_modes;
   wsi->base.get_present_rectangles = wsi_metal_surface_get_present_rectangles;
   wsi->base.create_swapchain = wsi_metal_surface_create_swapchain;

   wsi_device->wsi[VK_ICD_WSI_PLATFORM_METAL] = &wsi->base;

   return VK_SUCCESS;

fail:
   wsi_device->wsi[VK_ICD_WSI_PLATFORM_METAL] = NULL;

   return result;
}

void
wsi_metal_finish_wsi(struct wsi_device *wsi_device,
                    const VkAllocationCallbacks *alloc)
{
   struct wsi_metal *wsi =
      (struct wsi_metal *)wsi_device->wsi[VK_ICD_WSI_PLATFORM_METAL];
   if (!wsi)
      return;

   vk_free(alloc, wsi);
}

VKAPI_ATTR VkResult VKAPI_CALL
wsi_CreateMetalSurfaceEXT(
   VkInstance _instance,
   const VkMetalSurfaceCreateInfoEXT* pCreateInfo,
   const VkAllocationCallbacks* pAllocator,
   VkSurfaceKHR* pSurface)
{
   VK_FROM_HANDLE(vk_instance, instance, _instance);
   VkIcdSurfaceMetal *surface;

   surface = vk_alloc2(&instance->alloc, pAllocator, sizeof *surface, 8,
                       VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (surface == NULL)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   surface->base.platform = VK_ICD_WSI_PLATFORM_METAL;
   surface->pLayer = pCreateInfo->pLayer;
   if (pCreateInfo->sType != VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT ||
       pCreateInfo->flags || !surface->pLayer) {
      vk_free2(&instance->alloc, pAllocator, surface);
      return VK_ERROR_INITIALIZATION_FAILED;
   }
   wsi_metal_layer_retain(surface->pLayer);

   *pSurface = VkIcdSurfaceBase_to_handle(&surface->base);
   return VK_SUCCESS;
}

static VkResult
wsi_metal_create_mem(const struct wsi_swapchain *chain,
                     const struct wsi_image_info *info,
                     struct wsi_image *image)
{
   assert(chain->blit.type == WSI_SWAPCHAIN_IMAGE_BLIT);

   const struct wsi_device *wsi = chain->wsi;

   VkMemoryRequirements requirements;
   wsi->GetImageMemoryRequirements(chain->device, image->image, &requirements);

   struct wsi_memory_allocate_info memory_wsi_info = {
      .sType = VK_STRUCTURE_TYPE_WSI_MEMORY_ALLOCATE_INFO_MESA,
      .pNext = NULL,
      .implicit_sync = false,
   };
   VkMemoryDedicatedAllocateInfo image_mem_dedicated_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
      .pNext = &memory_wsi_info,
      .image = image->image,
      .buffer = VK_NULL_HANDLE,
   };
   VkMemoryAllocateInfo image_mem_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = &image_mem_dedicated_info,
      .allocationSize = requirements.size,
      .memoryTypeIndex = wsi_select_device_memory_type(wsi, requirements.memoryTypeBits),
   };

   return wsi->AllocateMemory(chain->device, &image_mem_info,
                              &chain->alloc, &image->memory);
}

static VkResult
wsi_metal_allocate_command_buffer(const struct wsi_swapchain *chain,
                                  const struct wsi_image_info *info,
                                  struct wsi_image *image)
{
   const struct wsi_device *wsi = chain->wsi;
   /* We need to create 2 command buffers per queue to be able to ping pong the blit.
    * The first queue_family_count will store the next blit command,
    * and the remaining will store the ones in flight. */
   int cmd_buffer_count =
      chain->blit.queue != NULL ? 2 : wsi->queue_family_count * 2;
   image->blit.cmd_buffers =
      vk_zalloc(&chain->alloc,
                sizeof(VkCommandBuffer) * cmd_buffer_count, 8,
                VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);

   return image->blit.cmd_buffers ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
}

/* Common utilities required by wsi_common.c */
VkResult
wsi_metal_configure_image(const struct wsi_swapchain *chain,
                          const VkSwapchainCreateInfoKHR *pCreateInfo,
                          const struct wsi_metal_image_params *params,
                          struct wsi_image_info *info)
{
   VkResult result =
      wsi_configure_image(chain, pCreateInfo, 0, info);
   if (result != VK_SUCCESS)
      return result;

   if (chain->blit.type != WSI_SWAPCHAIN_NO_BLIT) {
      info->create.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
      info->usage2.usage |= VK_IMAGE_USAGE_2_TRANSFER_SRC_BIT_KHR;
      info->wsi.blit_src = true;
      info->finish_create = wsi_metal_allocate_command_buffer;
      info->select_image_memory_type = wsi_select_device_memory_type;
      info->create_mem = wsi_metal_create_mem;
   }

   return VK_SUCCESS;
}
