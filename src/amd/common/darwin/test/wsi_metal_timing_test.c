/*
 * SPDX-License-Identifier: MIT
 *
 * Host unit test of Metal WSI VK_EXT_present_timing pure helpers
 * (wsi_common_metal_timing.h): dynamic CLOCK_MONOTONIC <-> CACurrentMediaTime()
 * conversion across sleep/wake clock-offset jumps, past-target clamping,
 * relative/nearest-refresh targeting, and feedback ring wrap/overflow.
 *
 * Build and run:
 *   clang -std=gnu11 -Wall -Wextra -Werror -Wno-unused-parameter \
 *     -I src/vulkan/wsi \
 *     src/amd/common/darwin/test/wsi_metal_timing_test.c -lm -o wsi_metal_timing_test \
 *     && ./wsi_metal_timing_test
 */
#include "wsi_common_metal_timing.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int failures, checks;
#define CHECK(c)                                                                                   \
   do {                                                                                            \
      checks++;                                                                                    \
      if (!(c)) {                                                                                  \
         failures++;                                                                               \
         printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                       \
      }                                                                                            \
   } while (0)

static bool
near_double(double a, double b, double tol)
{
   return fabs(a - b) <= tol;
}

static uint64_t
abs_diff_u64(uint64_t a, uint64_t b)
{
   return a > b ? a - b : b - a;
}

static void
test_dynamic_clock_conversion_and_sleep_jump(void)
{
   const uint64_t sec = UINT64_C(1000000000);
   const uint64_t ms = UINT64_C(1000000);

   /* Pre-sleep baseline: CLOCK_MONOTONIC and CACurrentMediaTime aligned at 1000 s. */
   const uint64_t pre_mono = 1000 * sec;
   const double pre_ca = 1000.0;

   /* Absolute future target (+12.5 ms) converts cleanly to CA seconds. */
   double target_ca = wsi_metal_target_time_to_ca_sec(
      pre_mono + 12 * ms + 500000, false, false, 0, 0, pre_mono, pre_ca);
   CHECK(near_double(target_ca, 1000.0125, 1e-9));

   /* Round-trip: presentedTime back to CLOCK_MONOTONIC recovers original target within 1 ns. */
   uint64_t roundtrip = wsi_metal_presented_time_to_mono_ns(target_ca, pre_ca, pre_mono);
   CHECK(abs_diff_u64(roundtrip, pre_mono + 12 * ms + 500000) <= 1);

   /* Typical callback case: presentedTime slightly in the past (-2.75 ms) and slightly ahead (+0.5 ms). */
   uint64_t past_pres = wsi_metal_presented_time_to_mono_ns(pre_ca - 0.00275, pre_ca, pre_mono);
   CHECK(abs_diff_u64(past_pres, pre_mono - 2750000) <= 1);
   uint64_t ahead_pres = wsi_metal_presented_time_to_mono_ns(pre_ca + 0.0005, pre_ca, pre_mono);
   CHECK(abs_diff_u64(ahead_pres, pre_mono + 500000) <= 1);
   uint64_t exact_pres = wsi_metal_presented_time_to_mono_ns(pre_ca, pre_ca, pre_mono);
   CHECK(exact_pres == pre_mono);

   /* Simulate a 4-hour macOS sleep where CLOCK_MONOTONIC advances by 14400 s while
    * CACurrentMediaTime() (CLOCK_UPTIME_RAW) stays frozen at 1000.0 s. Dynamic
    * per-call sampling must produce zero offset drift in both directions. */
   const uint64_t post_mono = pre_mono + 14400 * sec;
   const double post_ca = 1000.0;

   double post_target = wsi_metal_target_time_to_ca_sec(
      post_mono + 8 * ms, false, false, 0, 0, post_mono, post_ca);
   CHECK(near_double(post_target, 1000.008, 1e-9));

   uint64_t post_pres = wsi_metal_presented_time_to_mono_ns(post_ca - 0.002, post_ca, post_mono);
   CHECK(abs_diff_u64(post_pres, post_mono - 2 * ms) <= 1);

   /* Opposite-sign clock epoch offset (CACurrentMediaTime > CLOCK_MONOTONIC/1e9). */
   const uint64_t small_mono = 50 * sec;
   const double large_ca = 90000.0;
   double opp_target = wsi_metal_target_time_to_ca_sec(
      small_mono + 16666667, false, false, 0, 0, small_mono, large_ca);
   CHECK(near_double(opp_target, 90000.016666667, 1e-8));
   uint64_t opp_pres = wsi_metal_presented_time_to_mono_ns(large_ca - 0.004, large_ca, small_mono);
   CHECK(abs_diff_u64(opp_pres, small_mono - 4 * ms) <= 1);
}

static void
test_past_target_clamping_relative_and_nearest(void)
{
   const uint64_t sec = UINT64_C(1000000000);
   const uint64_t ms = UINT64_C(1000000);
   const uint64_t now_mono = 500 * sec;
   const double now_ca = 250.0;

   /* Zero target, equal-to-now target, and past targets must all fall back to immediate (0.0). */
   CHECK(wsi_metal_target_time_to_ca_sec(0, false, false, 0, 0, now_mono, now_ca) == 0.0);
   CHECK(wsi_metal_target_time_to_ca_sec(now_mono, false, false, 0, 0, now_mono, now_ca) == 0.0);
   CHECK(wsi_metal_target_time_to_ca_sec(now_mono - 1, false, false, 0, 0, now_mono, now_ca) == 0.0);
   CHECK(wsi_metal_target_time_to_ca_sec(now_mono - 10 * sec, false, false, 0, 0, now_mono, now_ca) == 0.0);

   /* Invalid/non-positive CA clock samples fail closed to immediate present. */
   CHECK(wsi_metal_target_time_to_ca_sec(now_mono + 10 * ms, false, false, 0, 0, now_mono, 0.0) == 0.0);
   CHECK(wsi_metal_target_time_to_ca_sec(now_mono + 10 * ms, false, false, 0, 0, now_mono, -1.0) == 0.0);
   CHECK(wsi_metal_target_time_to_ca_sec(now_mono + 10 * ms, false, false, 0, 0, now_mono, NAN) == 0.0);
   CHECK(wsi_metal_target_time_to_ca_sec(now_mono + 10 * ms, false, false, 0, 0, now_mono, INFINITY) == 0.0);

   /* Relative target: ignored when swapchain has never presented (last_presented_ns == 0). */
   CHECK(wsi_metal_target_time_to_ca_sec(16 * ms, true, false, 0, 0, now_mono, now_ca) == 0.0);

   /* Relative target: last_presented was 4 ms ago, request +16 ms -> +12 ms from now. */
   uint64_t last_pres = now_mono - 4 * ms;
   double rel_future = wsi_metal_target_time_to_ca_sec(16 * ms, true, false, last_pres, 0, now_mono, now_ca);
   CHECK(near_double(rel_future, now_ca + 0.012, 1e-9));

   /* Relative target already missed (last_presented was 20 ms ago, request +16 ms) -> immediate (0.0). */
   CHECK(wsi_metal_target_time_to_ca_sec(16 * ms, true, false, now_mono - 20 * ms, 0, now_mono, now_ca) == 0.0);

   /* Relative target u64 addition overflow fails closed to immediate (0.0). */
   CHECK(wsi_metal_target_time_to_ca_sec(UINT64_MAX, true, false, last_pres, 0, now_mono, now_ca) == 0.0);

   /* Nearest-refresh cycle adjustment across representative display refresh profiles. */
   const double hz_profiles[] = {60.0, 120.0, 144.0, 240.0};
   const uint64_t expected_ns[] = {16666667, 8333333, 6944444, 4166667};
   for (unsigned i = 0; i < 4; i++) {
      uint64_t period = wsi_metal_refresh_hz_to_ns(hz_profiles[i]);
      CHECK(period == expected_ns[i]);

      /* Target 20 ms ahead with nearest_refresh pulls back by period/2. */
      double nearest = wsi_metal_target_time_to_ca_sec(
         now_mono + 20 * ms, false, true, 0, period, now_mono, now_ca);
      double want = now_ca + (double)(20 * ms - period / 2) * 1e-9;
      CHECK(near_double(nearest, want, 1e-9));

      /* Target closer than period/2 clamps to immediate (0.0) so it hits the nearest refresh. */
      CHECK(wsi_metal_target_time_to_ca_sec(
               now_mono + period / 4, false, true, 0, period, now_mono, now_ca) == 0.0);
   }

   /* Invalid refresh rates fail closed to 0. */
   CHECK(wsi_metal_refresh_hz_to_ns(0.0) == 0);
   CHECK(wsi_metal_refresh_hz_to_ns(-60.0) == 0);
   CHECK(wsi_metal_refresh_hz_to_ns(NAN) == 0);
   CHECK(wsi_metal_refresh_hz_to_ns(INFINITY) == 0);

   /* Discarded / invalid presentedTime values return 0 per Vulkan spec. */
   CHECK(wsi_metal_presented_time_to_mono_ns(0.0, now_ca, now_mono) == 0);
   CHECK(wsi_metal_presented_time_to_mono_ns(-5.0, now_ca, now_mono) == 0);
   CHECK(wsi_metal_presented_time_to_mono_ns(NAN, now_ca, now_mono) == 0);
   CHECK(wsi_metal_presented_time_to_mono_ns(INFINITY, now_ca, now_mono) == 0);
   CHECK(wsi_metal_presented_time_to_mono_ns(now_ca, 0.0, now_mono) == 0);
   /* Underflow guard: presentedTime far earlier than now_mono clamps to 0 instead of wrapping. */
   CHECK(wsi_metal_presented_time_to_mono_ns(1.0, 200.0, 50 * sec) == 0);
}

static void
test_feedback_ring_wrap_and_overflow(void)
{
   struct wsi_metal_timing_ring ring;
   memset(&ring, 0, sizeof(ring));
   struct wsi_metal_timing_feedback fb;

   CHECK(!wsi_metal_timing_ring_pop(&ring, &fb));
   CHECK(ring.count == 0 && ring.dropped == 0);

   /* Push 10, pop 5, then push 59 to cross the ring wrap boundary without overflow. */
   for (uint32_t i = 1; i <= 10; i++)
      wsi_metal_timing_ring_push(&ring, i, i * 1000ull, i % 3);
   CHECK(ring.count == 10 && ring.dropped == 0);

   for (uint32_t i = 1; i <= 5; i++) {
      CHECK(wsi_metal_timing_ring_pop(&ring, &fb));
      CHECK(fb.timing_serial == i && fb.presented_ns == i * 1000ull && fb.image_index == i % 3);
   }
   CHECK(ring.count == 5 && ring.head == 5);

   for (uint32_t i = 11; i <= 69; i++)
      wsi_metal_timing_ring_push(&ring, i, i * 1000ull, i % 3);
   CHECK(ring.count == WSI_METAL_TIMING_RING_CAP && ring.dropped == 0);

   for (uint32_t i = 6; i <= 69; i++) {
      CHECK(wsi_metal_timing_ring_pop(&ring, &fb));
      CHECK(fb.timing_serial == i && fb.presented_ns == i * 1000ull && fb.image_index == i % 3);
   }
   CHECK(ring.count == 0 && !wsi_metal_timing_ring_pop(&ring, &fb));

   /* Overflow beyond capacity drops oldest entries and preserves newest CAP entries in FIFO order. */
   const uint32_t overflow = 17;
   const uint32_t total = WSI_METAL_TIMING_RING_CAP + overflow;
   for (uint32_t i = 1; i <= total; i++)
      wsi_metal_timing_ring_push(&ring, 1000u + i, (uint64_t)i * 5000ull, i % 3);
   CHECK(ring.count == WSI_METAL_TIMING_RING_CAP);
   CHECK(ring.dropped == overflow);

   for (uint32_t i = overflow + 1; i <= total; i++) {
      CHECK(wsi_metal_timing_ring_pop(&ring, &fb));
      CHECK(fb.timing_serial == 1000u + i);
      CHECK(fb.presented_ns == (uint64_t)i * 5000ull);
      CHECK(fb.image_index == i % 3);
   }
   CHECK(ring.count == 0 && !wsi_metal_timing_ring_pop(&ring, &fb));

   /* Multi-wrap stress: push/pop across 3 full ring rotations. */
   for (uint32_t batch = 0; batch < 12; batch++) {
      for (uint32_t j = 0; j < 19; j++) {
         uint64_t serial = (uint64_t)batch * 100 + j + 1;
         wsi_metal_timing_ring_push(&ring, serial, serial * 10, (uint32_t)(j % 3));
      }
      for (uint32_t j = 0; j < 19; j++) {
         uint64_t serial = (uint64_t)batch * 100 + j + 1;
         CHECK(wsi_metal_timing_ring_pop(&ring, &fb));
         CHECK(fb.timing_serial == serial && fb.presented_ns == serial * 10 && fb.image_index == j % 3);
      }
   }
   CHECK(ring.count == 0 && ring.dropped == overflow);
}

static void
test_multidisplay_selection_and_refresh_fallback(void)
{
   /* Mixed-refresh 3-display layout in Quartz top-left coordinates:
    *   Display 101 (main):  (0, 0, 1920, 1080)       @ 60 Hz
    *   Display 202 (right): (1920, 0, 2560, 1440)    @ 144 Hz
    *   Display 303 (left):  (-3840, -540, 3840, 2160) @ 120 Hz
    */
   const struct wsi_metal_display_candidate displays[3] = {
      {.display_id = 101u, .bounds = {0.0, 0.0, 1920.0, 1080.0}},
      {.display_id = 202u, .bounds = {1920.0, 0.0, 2560.0, 1440.0}},
      {.display_id = 303u, .bounds = {-3840.0, -540.0, 3840.0, 2160.0}},
   };
   const uint32_t main_id = 101u;

   /* Direct NSScreenNumber wins over bounds and main display. */
   struct wsi_metal_display_rect on_main = {100.0, 100.0, 800.0, 600.0};
   CHECK(wsi_metal_select_display_id(202u, &on_main, displays, 3, main_id) == 202u);

   /* Window straddling main (200x600 = 120k px^2) and right display (600x600 = 360k px^2)
    * selects the display with the larger overlap area. */
   struct wsi_metal_display_rect straddle = {1720.0, 200.0, 800.0, 600.0};
   CHECK(wsi_metal_select_display_id(0u, &straddle, displays, 3, main_id) == 202u);

   /* Window wholly on negative-X left display converts cleanly from Cocoa bottom-left coords. */
   struct wsi_metal_display_rect cocoa_left = {-2000.0, 100.0, 1280.0, 720.0};
   struct wsi_metal_display_rect cg_left = wsi_metal_cocoa_rect_to_cg_rect(cocoa_left, 1080.0);
   CHECK(near_double(cg_left.x, -2000.0, 1e-9));
   CHECK(near_double(cg_left.y, 260.0, 1e-9));
   CHECK(near_double(cg_left.width, 1280.0, 1e-9));
   CHECK(near_double(cg_left.height, 720.0, 1e-9));
   CHECK(wsi_metal_select_display_id(0u, &cg_left, displays, 3, main_id) == 303u);

   /* Cocoa-to-CG conversion rejects invalid main height or non-finite inputs cleanly. */
   struct wsi_metal_display_rect bad_cg = wsi_metal_cocoa_rect_to_cg_rect(cocoa_left, 0.0);
   CHECK(bad_cg.width == 0.0 && bad_cg.height == 0.0);
   struct wsi_metal_display_rect nan_rect = {NAN, 0.0, 800.0, 600.0};
   struct wsi_metal_display_rect nan_cg = wsi_metal_cocoa_rect_to_cg_rect(nan_rect, 1080.0);
   CHECK(nan_cg.width == 0.0 && nan_cg.height == 0.0);

   /* Offscreen, zero-area, NULL rect, or empty display list falls back cleanly to main display. */
   struct wsi_metal_display_rect offscreen = {9000.0, 9000.0, 800.0, 600.0};
   struct wsi_metal_display_rect zero_rect = {2000.0, 200.0, 0.0, 600.0};
   CHECK(wsi_metal_select_display_id(0u, NULL, displays, 3, main_id) == main_id);
   CHECK(wsi_metal_select_display_id(0u, &offscreen, displays, 3, main_id) == main_id);
   CHECK(wsi_metal_select_display_id(0u, &zero_rect, displays, 3, main_id) == main_id);
   CHECK(wsi_metal_select_display_id(0u, &straddle, NULL, 0, main_id) == main_id);

   /* Invalid candidate entry with display_id == 0 is ignored. */
   const struct wsi_metal_display_candidate zero_id_list[1] = {
      {.display_id = 0u, .bounds = {1920.0, 0.0, 2560.0, 1440.0}},
   };
   CHECK(wsi_metal_select_display_id(0u, &straddle, zero_id_list, 1, main_id) == main_id);

   /* Refresh rate selection: prefer positive CGDisplayMode rate, fall back to NSScreen max FPS. */
   CHECK(wsi_metal_select_refresh_duration_ns(144.0, 120.0) == 6944444);
   CHECK(wsi_metal_select_refresh_duration_ns(0.0, 120.0) == 8333333);
   CHECK(wsi_metal_select_refresh_duration_ns(NAN, 240.0) == 4166667);
   CHECK(wsi_metal_select_refresh_duration_ns(0.0, 0.0) == 0);
   CHECK(wsi_metal_select_refresh_duration_ns(-60.0, -120.0) == 0);
}

int
main(void)
{
   test_dynamic_clock_conversion_and_sleep_jump();
   test_past_target_clamping_relative_and_nearest();
   test_feedback_ring_wrap_and_overflow();
   test_multidisplay_selection_and_refresh_fallback();

   printf("wsi_metal_timing_test: %d checks, %d failures\n", checks, failures);
   return failures != 0;
}
