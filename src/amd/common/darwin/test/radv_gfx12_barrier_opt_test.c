/*
 * Copyright © 2026 Garnet Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>

#include "radv_gfx12_barrier_opt.h"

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
   const VkPipelineStageFlags2 cs = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
   const VkPipelineStageFlags2 xfer = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
   const VkAccessFlags2 sw = VK_ACCESS_2_SHADER_WRITE_BIT;
   const VkAccessFlags2 ssw = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
   const VkAccessFlags2 sr =
      VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_UNIFORM_READ_BIT;

   /* Positive cases: GFX12 intra-CB GPU->GPU shader-write barriers skip GL2 flush. */
   CHECK(radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                  cs, sw, 0, cs, sr, 0));
   CHECK(radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                  cs, ssw, 0, cs, VK_ACCESS_2_SHADER_STORAGE_READ_BIT, 0));
   CHECK(radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                  cs | xfer, sw, 0, cs, sr, 0));
   CHECK(radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                  cs, sw, 0, xfer,
                                                  VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT, 0));
   CHECK(radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                  cs, sw, 0,
                                                  VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                                                     VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                                  VK_ACCESS_2_SHADER_SAMPLED_READ_BIT |
                                                     VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
                                                  0));
   CHECK(radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                  cs, sw, 0, cs,
                                                  VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT, 0));

   /* Fail-closed guards: hardware, dirty RB, transfer queue, opt-out kill-switch, image, QF transfer. */
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(false, false, false, true, false, false,
                                                   cs, sw, 0, cs, sr, 0));
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, true, false, true, false, false,
                                                   cs, sw, 0, cs, sr, 0));
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, false, true, true, false, false,
                                                   cs, sw, 0, cs, sr, 0));
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, false, false, false,
                                                   cs, sw, 0, cs, sr, 0));
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, true, false,
                                                   cs, sw, 0, cs, sr, 0));
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, true,
                                                   cs, sw, 0, cs, sr, 0));

   /* Fail-closed src access/stage checks. */
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                   0, sw, 0, cs, sr, 0));
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                   cs, 0, 0, cs, sr, 0));
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                   cs, sw | VK_ACCESS_2_TRANSFER_WRITE_BIT, 0, cs, sr, 0));
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                   cs, VK_ACCESS_2_MEMORY_WRITE_BIT, 0, cs, sr, 0));
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                   VK_PIPELINE_STAGE_2_HOST_BIT | cs, sw, 0, cs, sr, 0));
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                   cs, sw, 1, cs, sr, 0));

   /* Fail-closed dst stage/access checks: Host, segment-end, CP/GE system-scope, VCN, wildcards. */
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                   cs, sw, 0,
                                                   cs | xfer | VK_PIPELINE_STAGE_2_HOST_BIT,
                                                   sr | VK_ACCESS_2_HOST_READ_BIT, 0));
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                   cs, sw, 0, VK_PIPELINE_STAGE_2_HOST_BIT,
                                                   VK_ACCESS_2_HOST_READ_BIT, 0));
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                   cs, sw, 0, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, sr, 0));
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                   cs, sw, 0, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, sr, 0));
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                   cs, sw, 0, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, sr, 0));
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                   cs, sw, 0, VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT, sr, 0));
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                   cs, sw, 0, VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
                                                   VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT, 0));
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                   cs, sw, 0, VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT,
                                                   VK_ACCESS_2_INDEX_READ_BIT, 0));
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                   cs, sw, 0, VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT,
                                                   VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT, 0));
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                   cs, sw, 0, VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR,
                                                   VK_ACCESS_2_VIDEO_ENCODE_READ_BIT_KHR, 0));
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                   cs, sw, 0, 0, sr, 0));
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                   cs, sw, 0, cs, 0, 0));
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                   cs, sw, 0, cs, sr | VK_ACCESS_2_HOST_READ_BIT, 0));
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                   cs, sw, 0, cs, sr | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT, 0));
   CHECK(!radv_gfx12_barrier_can_skip_src_l2_flush(true, false, false, true, false, false,
                                                   cs, sw, 0, cs, sr, 1));

   printf("radv_gfx12_barrier_opt_test: %d checks, %d failures\n", g_checks, g_failures);
   return g_failures ? 1 : 0;
}
