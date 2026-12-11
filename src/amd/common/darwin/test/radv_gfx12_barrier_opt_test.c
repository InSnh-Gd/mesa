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

   /* GFX12 indirect / index barriers downgrade GL2_WB|GL2_INV to GL2_WB only (no GL2_INV). */
   const VkPipelineStageFlags2 ind = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
   const VkAccessFlags2 ind_r = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
   const VkPipelineStageFlags2 idx = VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT;
   const VkAccessFlags2 idx_r = VK_ACCESS_2_INDEX_READ_BIT;

   /* Pure shader->shader stays SKIP even with indirect_opt enabled. */
   CHECK(radv_gfx12_barrier_src_l2_action(true, false, false, true, true, false, false,
                                          cs, sw, 0, cs, sr, 0) == RADV_GFX12_SRC_L2_SKIP);
   /* Combined CS -> CS|DRAW_INDIRECT global barrier downgrades to WB_ONLY. */
   CHECK(radv_gfx12_barrier_src_l2_action(true, false, false, true, true, false, false,
                                          cs, sw, 0, cs | ind, sr | ind_r, 0) == RADV_GFX12_SRC_L2_WB_ONLY);
   /* Targeted VkBufferMemoryBarrier2: CS -> DRAW_INDIRECT (12 B indirect args) downgrades to WB_ONLY. */
   CHECK(radv_gfx12_barrier_src_l2_action(true, false, false, true, true, false, false,
                                          cs, ssw, 0, ind, ind_r, 0) == RADV_GFX12_SRC_L2_WB_ONLY);
   CHECK(radv_gfx12_barrier_src_l2_action(true, false, false, true, true, false, false,
                                          cs, sw, 0, ind, VK_ACCESS_2_MEMORY_READ_BIT, 0) == RADV_GFX12_SRC_L2_WB_ONLY);
   /* GE index input (INDEX_INPUT / INDEX_READ) also downgrades to WB_ONLY. */
   CHECK(radv_gfx12_barrier_src_l2_action(true, false, false, true, true, false, false,
                                          cs, sw, 0, idx, idx_r, 0) == RADV_GFX12_SRC_L2_WB_ONLY);
   CHECK(radv_gfx12_barrier_src_l2_action(true, false, false, true, true, false, false,
                                          cs, sw, 0, VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | idx | ind,
                                          sr | idx_r | ind_r, 0) == RADV_GFX12_SRC_L2_WB_ONLY);

   /* Kill-switches: GARNET_GFX12_L2_INDIRECT_OPT=0 and GARNET_GFX12_L2_BARRIER_OPT=0 restore KEEP_INV. */
   CHECK(radv_gfx12_barrier_src_l2_action(true, false, false, true, false, false, false,
                                          cs, sw, 0, cs | ind, sr | ind_r, 0) == RADV_GFX12_SRC_L2_KEEP_INV);
   CHECK(radv_gfx12_barrier_src_l2_action(true, false, false, false, true, false, false,
                                          cs, sw, 0, cs | ind, sr | ind_r, 0) == RADV_GFX12_SRC_L2_KEEP_INV);

   /* Fail-closed guards with indirect_opt enabled: non-allowlisted stages/accesses/flags keep KEEP_INV. */
   CHECK(radv_gfx12_barrier_src_l2_action(false, false, false, true, true, false, false,
                                          cs, sw, 0, cs | ind, sr | ind_r, 0) == RADV_GFX12_SRC_L2_KEEP_INV);
   CHECK(radv_gfx12_barrier_src_l2_action(true, true, false, true, true, false, false,
                                          cs, sw, 0, cs | ind, sr | ind_r, 0) == RADV_GFX12_SRC_L2_KEEP_INV);
   CHECK(radv_gfx12_barrier_src_l2_action(true, false, true, true, true, false, false,
                                          cs, sw, 0, cs | ind, sr | ind_r, 0) == RADV_GFX12_SRC_L2_KEEP_INV);
   CHECK(radv_gfx12_barrier_src_l2_action(true, false, false, true, true, true, false,
                                          cs, sw, 0, cs | ind, sr | ind_r, 0) == RADV_GFX12_SRC_L2_KEEP_INV);
   CHECK(radv_gfx12_barrier_src_l2_action(true, false, false, true, true, false, true,
                                          cs, sw, 0, cs | ind, sr | ind_r, 0) == RADV_GFX12_SRC_L2_KEEP_INV);
   CHECK(radv_gfx12_barrier_src_l2_action(true, false, false, true, true, false, false,
                                          cs, sw | VK_ACCESS_2_TRANSFER_WRITE_BIT, 0,
                                          cs | ind, sr | ind_r, 0) == RADV_GFX12_SRC_L2_KEEP_INV);
   CHECK(radv_gfx12_barrier_src_l2_action(true, false, false, true, true, false, false,
                                          cs, sw, 0, ind | VK_PIPELINE_STAGE_2_HOST_BIT,
                                          ind_r | VK_ACCESS_2_HOST_READ_BIT, 0) == RADV_GFX12_SRC_L2_KEEP_INV);
   CHECK(radv_gfx12_barrier_src_l2_action(true, false, false, true, true, false, false,
                                          cs, sw, 0, ind | VK_PIPELINE_STAGE_2_CONDITIONAL_RENDERING_BIT_EXT,
                                          ind_r | VK_ACCESS_2_CONDITIONAL_RENDERING_READ_BIT_EXT, 0) ==
         RADV_GFX12_SRC_L2_KEEP_INV);
   CHECK(radv_gfx12_barrier_src_l2_action(true, false, false, true, true, false, false,
                                          cs, sw, 0, ind | VK_PIPELINE_STAGE_2_COMMAND_PREPROCESS_BIT_EXT,
                                          ind_r, 0) == RADV_GFX12_SRC_L2_KEEP_INV);
   CHECK(radv_gfx12_barrier_src_l2_action(true, false, false, true, true, false, false,
                                          cs, sw, 0, ind | VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                          ind_r, 0) == RADV_GFX12_SRC_L2_KEEP_INV);
   CHECK(radv_gfx12_barrier_src_l2_action(true, false, false, true, true, false, false,
                                          cs, sw, 0, ind | VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT,
                                          ind_r, 0) == RADV_GFX12_SRC_L2_KEEP_INV);
   CHECK(radv_gfx12_barrier_src_l2_action(true, false, false, true, true, false, false,
                                          cs, sw, 0, ind, ind_r | VK_ACCESS_2_HOST_READ_BIT, 0) ==
         RADV_GFX12_SRC_L2_KEEP_INV);
   CHECK(radv_gfx12_barrier_src_l2_action(true, false, false, true, true, false, false,
                                          cs, sw, 1, cs | ind, sr | ind_r, 0) == RADV_GFX12_SRC_L2_KEEP_INV);
   CHECK(radv_gfx12_barrier_src_l2_action(true, false, false, true, true, false, false,
                                          cs, sw, 0, cs | ind, sr | ind_r, 1) == RADV_GFX12_SRC_L2_KEEP_INV);
   /* Host writes / HOST src stage must never skip GL2 invalidation. */
   CHECK(radv_gfx12_barrier_src_l2_action(true, false, false, true, true, false, false,
                                          VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_WRITE_BIT, 0,
                                          cs, sr, 0) == RADV_GFX12_SRC_L2_KEEP_INV);
   CHECK(radv_gfx12_barrier_src_l2_action(true, false, false, true, false, false, false,
                                          VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_WRITE_BIT, 0,
                                          cs, sr, 0) == RADV_GFX12_SRC_L2_KEEP_INV);

   printf("radv_gfx12_barrier_opt_test: %d checks, %d failures\n", g_checks, g_failures);
   return g_failures ? 1 : 0;
}
