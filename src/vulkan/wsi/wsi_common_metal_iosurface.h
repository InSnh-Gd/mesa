/*
 * Copyright 2026 Garnet Contributors
 * SPDX-License-Identifier: MIT
 *
 * Pure-C11 WSI Metal zero-copy IOSurface policy, validation,
 * 8-slot IOSurfaceID LRU cache, and resize-burst circuit breaker.
 *
 * Guardrails encoded here:
 *  #1 (04840bb): Swapchain VkImage stays OPTIMAL VRAM + GFX12 DCC.
 *  #2 (16091f9): Cache holds CFRetain(surf) ONLY — NEVER IOSurfaceIncrementUseCount;
 *                re-verifies (base_va, alloc_size, bytes_per_row) on every hit.
 *  #3 (8692c83): Evicted entries are detached and freed asynchronously on a
 *                background drain queue; >4 consecutive misses in 100 ms trip
 *                the resize-burst circuit breaker to prevent LRU churn.
 */
#ifndef WSI_COMMON_METAL_IOSURFACE_H
#define WSI_COMMON_METAL_IOSURFACE_H

#include <vulkan/vulkan_core.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WSI_METAL_IOSURF_CACHE_SLOTS          8u
#define WSI_METAL_IOSURF_PAGE_SIZE            4096ull
#define WSI_METAL_IOSURF_MAX_ALLOC_BYTES      (256ull << 20)
#define WSI_METAL_IOSURF_BURST_MISS_THRESHOLD 4u
#define WSI_METAL_IOSURF_BURST_WINDOW_NS      100000000ull /* 100 ms */

enum wsi_metal_present_mode {
   WSI_METAL_PRESENT_MODE_METAL     = 0,
   WSI_METAL_PRESENT_MODE_IOSURFACE = 1,
};

struct wsi_metal_iosurface_info {
   void *iosurface_ref;    /* CFRetain'd IOSurfaceRef ONLY (0 UseCount) */
   uint32_t iosurface_id;
   void *base_va;
   size_t alloc_size;
   uint32_t bytes_per_row;
   uint32_t width;
   uint32_t height;
   uint32_t mtl_format;
};

static inline enum wsi_metal_present_mode
wsi_metal_select_present_mode(const char *present_mode_env,
                              const char *zero_copy_env,
                              bool enable_iosurface)
{
   if (!enable_iosurface)
      return WSI_METAL_PRESENT_MODE_METAL;

   if (zero_copy_env && strcmp(zero_copy_env, "0") == 0)
      return WSI_METAL_PRESENT_MODE_METAL;

   if (present_mode_env && present_mode_env[0] != '\0') {
      if (strcmp(present_mode_env, "metal") == 0)
         return WSI_METAL_PRESENT_MODE_METAL;
      if (strcmp(present_mode_env, "iosurface") == 0)
         return WSI_METAL_PRESENT_MODE_IOSURFACE;
      /* "auto" or unknown -> Tier 1 iosurface. */
   }

   return WSI_METAL_PRESENT_MODE_IOSURFACE;
}

static inline bool
wsi_metal_use_sdma_env(const char *use_sdma_env)
{
   return use_sdma_env && strcmp(use_sdma_env, "1") == 0;
}

static inline uint32_t
wsi_metal_vk_format_bpp(VkFormat format)
{
   switch (format) {
   case VK_FORMAT_B8G8R8A8_SRGB:
   case VK_FORMAT_B8G8R8A8_UNORM:
   case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
   case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
      return 4u;
   case VK_FORMAT_R16G16B16A16_SFLOAT:
      return 8u;
   default:
      return 0u;
   }
}

static inline bool
wsi_metal_iosurface_info_valid(const struct wsi_metal_iosurface_info *info, uint32_t bpp)
{
   if (!info || !info->iosurface_ref || info->iosurface_id == 0 || !info->base_va)
      return false;
   if (bpp == 0 || info->width == 0 || info->height == 0)
      return false;
   if ((((uintptr_t)info->base_va) & (WSI_METAL_IOSURF_PAGE_SIZE - 1u)) != 0)
      return false;
   if (info->alloc_size < WSI_METAL_IOSURF_PAGE_SIZE ||
       info->alloc_size > WSI_METAL_IOSURF_MAX_ALLOC_BYTES)
      return false;
   if ((info->bytes_per_row % bpp) != 0)
      return false;
   if ((uint64_t)info->width > UINT64_MAX / (uint64_t)bpp)
      return false;
   if ((uint64_t)info->bytes_per_row < (uint64_t)info->width * (uint64_t)bpp)
      return false;
   if ((uint64_t)info->bytes_per_row > UINT64_MAX / (uint64_t)info->height)
      return false;
   if ((uint64_t)info->bytes_per_row * (uint64_t)info->height > (uint64_t)info->alloc_size)
      return false;
   return true;
}

struct wsi_metal_iosurf_entry {
   bool transient;
   bool pending_drain;
   uint32_t iosurface_id;
   void *iosurface_ref;    /* CFRetain'd ONLY (0 UseCount) */
   void *base_va;
   size_t alloc_size;
   uint32_t bytes_per_row;
   uint64_t lru_tick;
   uint32_t in_flight_refs;
   VkBuffer buffer;
   VkDeviceMemory memory;
   struct wsi_metal_iosurf_entry *drain_next;
};

enum wsi_metal_iosurf_lookup_result {
   WSI_METAL_IOSURF_LOOKUP_HIT          = 0,
   WSI_METAL_IOSURF_LOOKUP_MISS         = 1,
   WSI_METAL_IOSURF_LOOKUP_RESIZE_BURST = 2,
};

struct wsi_metal_iosurf_cache {
   struct wsi_metal_iosurf_entry *slots[WSI_METAL_IOSURF_CACHE_SLOTS];
   uint64_t tick;
   uint64_t miss_window_start_ns;
   uint64_t burst_last_miss_ns;
   uint32_t consecutive_misses;
   bool burst_active;
   uint64_t hits;
   uint64_t misses;
   uint64_t evictions;
   uint64_t burst_skips;
};

static inline void
wsi_metal_iosurf_cache_init(struct wsi_metal_iosurf_cache *cache)
{
   memset(cache, 0, sizeof(*cache));
}

static inline void
wsi_metal_iosurf_drain_push_list(struct wsi_metal_iosurf_entry **head,
                                 struct wsi_metal_iosurf_entry *entry)
{
   if (!head || !entry)
      return;
   entry->drain_next = *head;
   *head = entry;
}

static inline void
wsi_metal_iosurf_detach_slot(struct wsi_metal_iosurf_cache *cache,
                             uint32_t idx,
                             struct wsi_metal_iosurf_entry **evicted_head)
{
   struct wsi_metal_iosurf_entry *e = cache->slots[idx];
   if (!e)
      return;
   cache->slots[idx] = NULL;
   cache->evictions++;
   if (e->in_flight_refs == 0) {
      wsi_metal_iosurf_drain_push_list(evicted_head, e);
   } else {
      e->pending_drain = true;
   }
}

static inline enum wsi_metal_iosurf_lookup_result
wsi_metal_iosurf_cache_lookup(struct wsi_metal_iosurf_cache *cache,
                              const struct wsi_metal_iosurface_info *info,
                              uint64_t now_ns,
                              struct wsi_metal_iosurf_entry **out_entry,
                              struct wsi_metal_iosurf_entry **evicted_head)
{
   if (out_entry)
      *out_entry = NULL;

   /* Re-verify (base_va, alloc_size, bytes_per_row) on every hit. */
   for (uint32_t i = 0; i < WSI_METAL_IOSURF_CACHE_SLOTS; i++) {
      struct wsi_metal_iosurf_entry *e = cache->slots[i];
      if (!e || e->iosurface_id != info->iosurface_id)
         continue;

      if (e->base_va == info->base_va &&
          e->alloc_size == info->alloc_size &&
          e->bytes_per_row == info->bytes_per_row) {
         e->lru_tick = ++cache->tick;
         e->in_flight_refs++;
         cache->consecutive_misses = 0;
         cache->burst_active = false;
         cache->hits++;
         if (out_entry)
            *out_entry = e;
         return WSI_METAL_IOSURF_LOOKUP_HIT;
      }

      /* Stale metadata for recycled IOSurfaceID -> evict asynchronously. */
      wsi_metal_iosurf_detach_slot(cache, i, evicted_head);
      break;
   }

   cache->misses++;

   /* Guardrail #3: Resize-burst circuit breaker (>4 consecutive misses in 100 ms). */
   if (cache->burst_active) {
      if (now_ns >= cache->burst_last_miss_ns &&
          (now_ns - cache->burst_last_miss_ns) > WSI_METAL_IOSURF_BURST_WINDOW_NS) {
         /* Burst settled -> reset window and resume caching. */
         cache->burst_active = false;
         cache->miss_window_start_ns = now_ns;
         cache->consecutive_misses = 1u;
         return WSI_METAL_IOSURF_LOOKUP_MISS;
      }
      cache->burst_last_miss_ns = now_ns;
      cache->burst_skips++;
      return WSI_METAL_IOSURF_LOOKUP_RESIZE_BURST;
   }

   if (cache->consecutive_misses == 0 ||
       now_ns < cache->miss_window_start_ns ||
       (now_ns - cache->miss_window_start_ns) > WSI_METAL_IOSURF_BURST_WINDOW_NS) {
      cache->miss_window_start_ns = now_ns;
      cache->consecutive_misses = 1u;
      return WSI_METAL_IOSURF_LOOKUP_MISS;
   }

   cache->consecutive_misses++;
   if (cache->consecutive_misses > WSI_METAL_IOSURF_BURST_MISS_THRESHOLD) {
      cache->burst_active = true;
      cache->burst_last_miss_ns = now_ns;
      cache->burst_skips++;
      return WSI_METAL_IOSURF_LOOKUP_RESIZE_BURST;
   }

   return WSI_METAL_IOSURF_LOOKUP_MISS;
}

static inline void
wsi_metal_iosurf_cache_insert(struct wsi_metal_iosurf_cache *cache,
                              struct wsi_metal_iosurf_entry *entry,
                              struct wsi_metal_iosurf_entry **evicted_head)
{
   entry->lru_tick = ++cache->tick;
   entry->in_flight_refs = 1u;
   entry->transient = false;
   entry->pending_drain = false;

   /* Prefer an empty slot first. */
   for (uint32_t i = 0; i < WSI_METAL_IOSURF_CACHE_SLOTS; i++) {
      if (!cache->slots[i]) {
         cache->slots[i] = entry;
         return;
      }
   }

   /* Otherwise evict the LRU slot, preferring idle (in_flight_refs == 0) slots. */
   int victim = -1;
   uint64_t best_tick = UINT64_MAX;
   for (uint32_t i = 0; i < WSI_METAL_IOSURF_CACHE_SLOTS; i++) {
      struct wsi_metal_iosurf_entry *e = cache->slots[i];
      if (e->in_flight_refs == 0 && e->lru_tick < best_tick) {
         best_tick = e->lru_tick;
         victim = (int)i;
      }
   }
   if (victim < 0) {
      best_tick = UINT64_MAX;
      for (uint32_t i = 0; i < WSI_METAL_IOSURF_CACHE_SLOTS; i++) {
         struct wsi_metal_iosurf_entry *e = cache->slots[i];
         if (e->lru_tick < best_tick) {
            best_tick = e->lru_tick;
            victim = (int)i;
         }
      }
   }

   wsi_metal_iosurf_detach_slot(cache, (uint32_t)victim, evicted_head);
   cache->slots[victim] = entry;
}

static inline void
wsi_metal_iosurf_cache_invalidate_all(struct wsi_metal_iosurf_cache *cache,
                                      struct wsi_metal_iosurf_entry **evicted_head)
{
   for (uint32_t i = 0; i < WSI_METAL_IOSURF_CACHE_SLOTS; i++) {
      if (cache->slots[i])
         wsi_metal_iosurf_detach_slot(cache, i, evicted_head);
   }
   cache->consecutive_misses = 0;
   cache->burst_active = false;
}

/* Called under cache mutex when a frame finishes using entry.
 * Returns true if caller must push entry onto the async background drain queue. */
static inline bool
wsi_metal_iosurf_entry_release_locked(struct wsi_metal_iosurf_entry *entry)
{
   if (!entry)
      return false;
   if (entry->in_flight_refs > 0)
      entry->in_flight_refs--;
   return (entry->in_flight_refs == 0 && (entry->pending_drain || entry->transient));
}

#ifdef __cplusplus
}
#endif

#endif /* WSI_COMMON_METAL_IOSURFACE_H */
