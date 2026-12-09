/*
 * SPDX-License-Identifier: MIT
 *
 * Pure clock-domain conversion and feedback-ring helpers for Metal WSI
 * VK_EXT_present_timing support.
 *
 * CAMetalDrawable.presentedTime and presentAtTime: use CACurrentMediaTime()
 * (CLOCK_UPTIME_RAW seconds, which pauses across macOS sleep), whereas Vulkan
 * WSI present timing uses CLOCK_MONOTONIC nanoseconds. Converting dynamically
 * from a live (now_mono_ns, now_ca_sec) pair per present/callback avoids
 * clock-offset drift across sleep/wake cycles.
 */

#ifndef WSI_COMMON_METAL_TIMING_H
#define WSI_COMMON_METAL_TIMING_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#define WSI_METAL_TIMING_RING_CAP 64u

struct wsi_metal_timing_feedback {
   uint64_t timing_serial;
   uint64_t presented_ns;
   uint32_t image_index;
};

struct wsi_metal_timing_ring {
   struct wsi_metal_timing_feedback entries[WSI_METAL_TIMING_RING_CAP];
   uint32_t head;
   uint32_t count;
   uint64_t dropped;
};

struct wsi_metal_display_rect {
   double x;
   double y;
   double width;
   double height;
};

struct wsi_metal_display_candidate {
   uint32_t display_id;
   struct wsi_metal_display_rect bounds;
};

static inline uint64_t
wsi_metal_refresh_hz_to_ns(double hz)
{
   if (!isfinite(hz) || hz <= 0.0)
      return 0;

   double ns = 1e9 / hz;
   if (!isfinite(ns) || ns >= (double)(UINT64_C(1) << 62))
      return 0;

   return (uint64_t)(ns + 0.5);
}

static inline uint64_t
wsi_metal_select_refresh_duration_ns(double mode_hz, double screen_max_fps)
{
   uint64_t ns = wsi_metal_refresh_hz_to_ns(mode_hz);
   if (ns != 0)
      return ns;

   return wsi_metal_refresh_hz_to_ns(screen_max_fps);
}

static inline struct wsi_metal_display_rect
wsi_metal_cocoa_rect_to_cg_rect(struct wsi_metal_display_rect cocoa_rect,
                                double main_display_height)
{
   struct wsi_metal_display_rect empty = {0.0, 0.0, 0.0, 0.0};
   if (!isfinite(main_display_height) || main_display_height <= 0.0 ||
       !isfinite(cocoa_rect.x) || !isfinite(cocoa_rect.y) ||
       !isfinite(cocoa_rect.width) || !isfinite(cocoa_rect.height) ||
       cocoa_rect.width <= 0.0 || cocoa_rect.height <= 0.0)
      return empty;

   return (struct wsi_metal_display_rect){
      .x = cocoa_rect.x,
      .y = main_display_height - (cocoa_rect.y + cocoa_rect.height),
      .width = cocoa_rect.width,
      .height = cocoa_rect.height,
   };
}

static inline uint32_t
wsi_metal_select_display_id(uint32_t screen_display_id,
                            const struct wsi_metal_display_rect *window_cg_rect,
                            const struct wsi_metal_display_candidate *displays,
                            uint32_t display_count,
                            uint32_t main_display_id)
{
   if (screen_display_id != 0)
      return screen_display_id;

   if (!window_cg_rect || !displays || display_count == 0 ||
       !isfinite(window_cg_rect->x) || !isfinite(window_cg_rect->y) ||
       !isfinite(window_cg_rect->width) || !isfinite(window_cg_rect->height) ||
       window_cg_rect->width <= 0.0 || window_cg_rect->height <= 0.0)
      return main_display_id;

   const double wx0 = window_cg_rect->x;
   const double wy0 = window_cg_rect->y;
   const double wx1 = wx0 + window_cg_rect->width;
   const double wy1 = wy0 + window_cg_rect->height;

   uint32_t best_id = main_display_id;
   double best_area = 0.0;
   for (uint32_t i = 0; i < display_count; i++) {
      if (displays[i].display_id == 0)
         continue;
      const struct wsi_metal_display_rect *b = &displays[i].bounds;
      if (!isfinite(b->x) || !isfinite(b->y) ||
          !isfinite(b->width) || !isfinite(b->height) ||
          b->width <= 0.0 || b->height <= 0.0)
         continue;

      double x0 = wx0 > b->x ? wx0 : b->x;
      double y0 = wy0 > b->y ? wy0 : b->y;
      double x1 = wx1 < (b->x + b->width) ? wx1 : (b->x + b->width);
      double y1 = wy1 < (b->y + b->height) ? wy1 : (b->y + b->height);
      if (x1 > x0 && y1 > y0) {
         double area = (x1 - x0) * (y1 - y0);
         if (area > best_area) {
            best_area = area;
            best_id = displays[i].display_id;
         }
      }
   }

   return best_id;
}

/* Convert a Vulkan CLOCK_MONOTONIC target time (absolute or relative to
 * last_presented_ns) into a CACurrentMediaTime() timestamp in seconds.
 * Returns 0.0 when no timed present should be scheduled (zero target, missing
 * relative baseline, past target, or invalid clock input), signaling immediate
 * presentation. */
static inline double
wsi_metal_target_time_to_ca_sec(uint64_t target_time_ns,
                                bool is_relative,
                                bool nearest_refresh,
                                uint64_t last_presented_ns,
                                uint64_t refresh_duration_ns,
                                uint64_t now_mono_ns,
                                double now_ca_sec)
{
   if (target_time_ns == 0 || !isfinite(now_ca_sec) || now_ca_sec <= 0.0)
      return 0.0;

   uint64_t abs_target_ns;
   if (is_relative) {
      if (last_presented_ns == 0 || target_time_ns > UINT64_MAX - last_presented_ns)
         return 0.0;
      abs_target_ns = last_presented_ns + target_time_ns;
   } else {
      abs_target_ns = target_time_ns;
   }

   if (nearest_refresh && refresh_duration_ns > 0) {
      uint64_t half_refresh = refresh_duration_ns / 2;
      abs_target_ns = abs_target_ns > half_refresh ? abs_target_ns - half_refresh : 0;
   }

   if (abs_target_ns <= now_mono_ns)
      return 0.0;

   double target_ca = now_ca_sec + (double)(abs_target_ns - now_mono_ns) * 1e-9;
   if (!isfinite(target_ca) || target_ca <= now_ca_sec)
      return 0.0;

   return target_ca;
}

/* Convert a CAMetalDrawable.presentedTime (CACurrentMediaTime seconds) into
 * CLOCK_MONOTONIC nanoseconds using a live (now_ca_sec, now_mono_ns) pair.
 * Returns 0 when presented_time_sec <= 0.0 (discarded/unavailable) or on
 * invalid/underflowing inputs. */
static inline uint64_t
wsi_metal_presented_time_to_mono_ns(double presented_time_sec,
                                    double now_ca_sec,
                                    uint64_t now_mono_ns)
{
   if (!isfinite(presented_time_sec) || presented_time_sec <= 0.0 ||
       !isfinite(now_ca_sec) || now_ca_sec <= 0.0)
      return 0;

   const double max_delta_ns = (double)(UINT64_C(1) << 62);
   double delta_ns = (presented_time_sec - now_ca_sec) * 1e9;
   if (!isfinite(delta_ns))
      return 0;

   if (delta_ns >= 0.0) {
      if (delta_ns >= max_delta_ns)
         return 0;
      uint64_t add_ns = (uint64_t)(delta_ns + 0.5);
      if (add_ns > UINT64_MAX - now_mono_ns)
         return UINT64_MAX;
      return now_mono_ns + add_ns;
   }

   double mag_ns = -delta_ns;
   if (mag_ns >= max_delta_ns)
      return 0;
   uint64_t sub_ns = (uint64_t)(mag_ns + 0.5);
   return sub_ns >= now_mono_ns ? 0 : now_mono_ns - sub_ns;
}

static inline void
wsi_metal_timing_ring_push(struct wsi_metal_timing_ring *ring,
                           uint64_t timing_serial,
                           uint64_t presented_ns,
                           uint32_t image_index)
{
   uint32_t slot;
   if (ring->count == WSI_METAL_TIMING_RING_CAP) {
      slot = ring->head;
      ring->head = (ring->head + 1u) % WSI_METAL_TIMING_RING_CAP;
      ring->dropped++;
   } else {
      slot = (ring->head + ring->count) % WSI_METAL_TIMING_RING_CAP;
      ring->count++;
   }

   ring->entries[slot] = (struct wsi_metal_timing_feedback){
      .timing_serial = timing_serial,
      .presented_ns = presented_ns,
      .image_index = image_index,
   };
}

static inline bool
wsi_metal_timing_ring_pop(struct wsi_metal_timing_ring *ring,
                          struct wsi_metal_timing_feedback *out)
{
   if (ring->count == 0)
      return false;

   *out = ring->entries[ring->head];
   ring->head = (ring->head + 1u) % WSI_METAL_TIMING_RING_CAP;
   ring->count--;
   return true;
}

#endif /* WSI_COMMON_METAL_TIMING_H */
