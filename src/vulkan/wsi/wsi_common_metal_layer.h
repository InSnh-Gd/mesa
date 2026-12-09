/*
 * Copyright 2024 Autodesk, Inc.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef WSI_COMMON_METAL_LAYER_H
#define WSI_COMMON_METAL_LAYER_H

#include <vulkan/vulkan_core.h>
#include <vulkan/vulkan_metal.h>

#include <stdint.h>
#include <stdbool.h>

typedef void CAMetalDrawable;

void
wsi_metal_layer_size(const CAMetalLayer *metal_layer,
   uint32_t *width, uint32_t *height);

void
wsi_metal_layer_set_immediate(const CAMetalLayer *metal_layer,
                              bool enable_immediate);

VkResult
wsi_metal_layer_configure(const CAMetalLayer *metal_layer,
   uint32_t width, uint32_t height, uint32_t image_count,
   VkFormat format, VkColorSpaceKHR color_space,
   bool enable_opaque, bool enable_immediate, bool framebuffer_only);

void
wsi_metal_layer_set_hdr_metadata(const CAMetalLayer *metal_layer,
                                 const VkHdrMetadataEXT *metadata);

CAMetalDrawable *
wsi_metal_layer_acquire_drawable(const CAMetalLayer *metal_layer);

void
wsi_metal_release_drawable(CAMetalDrawable *drawable_ptr);

void
wsi_metal_layer_retain(const CAMetalLayer *metal_layer);

void
wsi_metal_layer_release(const CAMetalLayer *metal_layer);

typedef void (*wsi_metal_presented_handler_t)(void *present_info_ptr,
                                              uint64_t present_id,
                                              uint64_t timing_serial,
                                              uint32_t image_index,
                                              double presented_time_sec);

void
wsi_metal_layer_add_presented_handler(CAMetalDrawable *drawable_ptr,
                                      wsi_metal_presented_handler_t presented_handler,
                                      void *present_info_ptr,
                                      uint64_t present_id,
                                      uint64_t timing_serial,
                                      uint32_t image_index);

double
wsi_metal_layer_current_media_time(void);

uint64_t
wsi_metal_layer_refresh_duration_ns(const CAMetalLayer *metal_layer);

struct wsi_metal_layer_blit_context;

struct wsi_metal_pending_blit {
   void *command_buffer;
   void *staging_buffer;
};

struct wsi_metal_layer_blit_context *
wsi_create_metal_layer_blit_context(const CAMetalLayer *metal_layer, VkResult *result);

struct wsi_metal_layer_blit_context *
wsi_create_metal_layer_blit_context_for_gpu(const CAMetalLayer *metal_layer,
                                            uint32_t vendor_id,
                                            uint32_t device_id,
                                            VkResult *result);

void
wsi_destroy_metal_layer_blit_context(struct wsi_metal_layer_blit_context *context);

void
wsi_metal_layer_wait_blit(struct wsi_metal_pending_blit *pending);

void
wsi_metal_layer_blit_and_present(struct wsi_metal_layer_blit_context *context,
   CAMetalDrawable **drawable_ptr, struct wsi_metal_pending_blit *pending,
   void *buffer, uint32_t width, uint32_t height, uint32_t row_pitch,
   double target_ca_sec);
void
wsi_metal_layer_present(CAMetalDrawable **drawable_ptr, double target_ca_sec);

struct wsi_metal_iosurface_info;

/* Extracts the backing IOSurface metadata from drawable.texture.
 * Retains ONLY CFRetain(surf) — NEVER calls IOSurfaceIncrementUseCount. */
bool
wsi_metal_drawable_get_iosurface_info(CAMetalDrawable *drawable_ptr,
                                      struct wsi_metal_iosurface_info *out);

void
wsi_metal_iosurface_release(void *iosurface_ref);

/* Atomic IOSurface seed bump via IOSurfaceLock/Unlock(kIOSurfaceLockAvoidSync). */
void
wsi_metal_iosurface_bump_seed(void *iosurface_ref);

void
wsi_metal_layer_make_queue_resident(const CAMetalLayer *metal_layer,
   void *mtl4_command_queue);

void
wsi_metal_layer_remove_queue_resident(const CAMetalLayer *metal_layer,
   void *mtl4_command_queue);

#endif // WSI_COMMON_METAL_LAYER_H
