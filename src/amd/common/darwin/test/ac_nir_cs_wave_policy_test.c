/*
 * Copyright © 2026 Garnet Contributors
 *
 * SPDX-License-Identifier: MIT
 *
 * Host unit tests for GFX12 compute divergent-Wave32 scratch-size cap policy
 * (ac_nir_cs_wave_policy.h).
 */

#include <stdio.h>
#include <stdlib.h>

#include "ac_nir_cs_wave_policy.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(expr)                                                               \
   do {                                                                           \
      g_checks++;                                                                 \
      if (!(expr)) {                                                              \
         fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);          \
         g_failures++;                                                            \
      }                                                                           \
   } while (0)

int
main(void)
{
   const unsigned thresh = 256u;
   const unsigned rt_w = 32u;
   const unsigned cs_w = 64u;

   /* 1. 128 B VGPR-resident VMEM loop (trace_bvh / trace_bvh_shadow): stays Wave64. */
   {
      struct ac_nir_cs_wave32_state st = {0};
      ac_nir_cs_wave32_observe_loop_var(&st, 128u, thresh, false, false, true);
      CHECK(!ac_nir_cs_wave32_finalize(&st));
      CHECK(ac_nir_cs_choose_gfx12_wave_size(false, rt_w, cs_w, true, true, &st) == 64u);
   }

   /* 2. 128 B pure-ALU LDS-promoted loop: selects Wave32. */
   {
      struct ac_nir_cs_wave32_state st = {0};
      ac_nir_cs_wave32_observe_loop_var(&st, 128u, thresh, true, false, false);
      CHECK(ac_nir_cs_wave32_finalize(&st));
      CHECK(ac_nir_cs_choose_gfx12_wave_size(false, rt_w, cs_w, true, true, &st) == 32u);
   }

   /* 3. 512 B loop stack (scratch-backed or LDS-promoted): selects Wave32. */
   {
      struct ac_nir_cs_wave32_state st_scratch = {0};
      ac_nir_cs_wave32_observe_loop_var(&st_scratch, 512u, thresh, false, false, true);
      CHECK(ac_nir_cs_wave32_finalize(&st_scratch));
      CHECK(ac_nir_cs_choose_gfx12_wave_size(false, rt_w, cs_w, true, true, &st_scratch) == 32u);

      struct ac_nir_cs_wave32_state st_lds = {0};
      ac_nir_cs_wave32_observe_loop_var(&st_lds, 512u, thresh, true, false, false);
      CHECK(ac_nir_cs_wave32_finalize(&st_lds));
      CHECK(ac_nir_cs_choose_gfx12_wave_size(false, rt_w, cs_w, true, true, &st_lds) == 32u);
   }

   /* 4. Exact 1024 B ceiling: 1024 B -> Wave32, 1028 B -> Wave64. */
   {
      struct ac_nir_cs_wave32_state st_at = {0};
      ac_nir_cs_wave32_observe_loop_var(&st_at, 1024u, thresh, false, false, true);
      CHECK(ac_nir_cs_wave32_finalize(&st_at));
      CHECK(ac_nir_cs_choose_gfx12_wave_size(false, rt_w, cs_w, true, true, &st_at) == 32u);

      struct ac_nir_cs_wave32_state st_over = {0};
      ac_nir_cs_wave32_observe_loop_var(&st_over, 1028u, thresh, false, false, true);
      CHECK(!ac_nir_cs_wave32_finalize(&st_over));
      CHECK(ac_nir_cs_choose_gfx12_wave_size(false, rt_w, cs_w, true, true, &st_over) == 64u);
   }

   /* 5. 10,048 B non-LDS Cycles integrator_shade_surface arena: stays Wave64. */
   {
      struct ac_nir_cs_wave32_state st = {0};
      ac_nir_cs_wave32_observe_loop_var(&st, 10048u, thresh, false, false, true);
      CHECK(!ac_nir_cs_wave32_finalize(&st));
      CHECK(ac_nir_cs_choose_gfx12_wave_size(false, rt_w, cs_w, true, true, &st) == 64u);
   }

   /* 6. Mixed uber-shader (small 384/512 B array + >1 KiB non-LDS arena, either order): stays Wave64. */
   {
      struct ac_nir_cs_wave32_state st1 = {0};
      ac_nir_cs_wave32_observe_loop_var(&st1, 512u, thresh, false, false, true);
      ac_nir_cs_wave32_observe_loop_var(&st1, 4096u, thresh, false, false, true);
      CHECK(!ac_nir_cs_wave32_finalize(&st1));
      CHECK(ac_nir_cs_choose_gfx12_wave_size(false, rt_w, cs_w, true, true, &st1) == 64u);

      struct ac_nir_cs_wave32_state st2 = {0};
      ac_nir_cs_wave32_observe_loop_var(&st2, 10048u, thresh, false, false, true);
      ac_nir_cs_wave32_observe_loop_var(&st2, 128u, thresh, true, false, false);
      CHECK(!ac_nir_cs_wave32_finalize(&st2));
      CHECK(ac_nir_cs_choose_gfx12_wave_size(false, rt_w, cs_w, true, true, &st2) == 64u);
   }

   /* 7. Hardware ray_queries (integrator_intersect_closest): always Wave32 regardless of arena size. */
   {
      struct ac_nir_cs_wave32_state st = {0};
      ac_nir_cs_wave32_observe_loop_var(&st, 10048u, thresh, false, false, true);
      CHECK(ac_nir_cs_choose_gfx12_wave_size(true, rt_w, cs_w, true, true, &st) == 32u);
      CHECK(ac_nir_cs_choose_gfx12_wave_size(true, rt_w, cs_w, false, false, &st) == 32u);
   }

   /* 8. GARNET_GFX12_CS_DIVERGENT_WAVE32=0 kill-switch & subgroup-variant shaders stay Wave64. */
   {
      struct ac_nir_cs_wave32_state st = {0};
      ac_nir_cs_wave32_observe_loop_var(&st, 512u, thresh, true, false, false);
      CHECK(ac_nir_cs_choose_gfx12_wave_size(false, rt_w, cs_w, false, true, &st) == 64u);
      CHECK(ac_nir_cs_choose_gfx12_wave_size(false, rt_w, cs_w, true, false, &st) == 64u);
   }

   /* 9. Explicit opt-in GARNET_GFX12_CS_VMEM_STACK_SCRATCH=2 on 128 B VMEM loop selects Wave32. */
   {
      struct ac_nir_cs_wave32_state st = {0};
      ac_nir_cs_wave32_observe_loop_var(&st, 128u, thresh, false, true, true);
      CHECK(ac_nir_cs_wave32_finalize(&st));
      CHECK(ac_nir_cs_choose_gfx12_wave_size(false, rt_w, cs_w, true, true, &st) == 32u);
   }

   printf("ac_nir_cs_wave_policy_test: %d checks, %d failures\n", g_checks, g_failures);
   return g_failures ? 1 : 0;
}
