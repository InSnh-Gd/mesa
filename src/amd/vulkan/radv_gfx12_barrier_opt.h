/*
 * Copyright © 2026 Garnet Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef RADV_GFX12_BARRIER_OPT_H
#define RADV_GFX12_BARRIER_OPT_H

#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan_core.h>

/*
 * On GFX12, all graphics/compute shader engines share a unified TC L2 cache
 * (radv_image_is_l2_coherent == true, tcc_rb_non_coherent == false), while CP,
 * GE, SDMA, VCN, and Host access memory via system scope.
 *
 * For an intra-command-buffer memory or buffer barrier on a graphics/compute
 * queue whose source access is strictly GPU shader writes:
 * - If destination stages/accesses are strictly TC-L2-coherent GPU consumers,
 *   the L2 flush can be skipped completely (stage sync + L0 VMEM/SMEM inv suffice).
 * - If destination stages/accesses also include read-only CP/GE system-scope
 *   consumers (DRAW_INDIRECT / INDEX_INPUT), CP/GE need dirty shader writes
 *   written back out of GL2 (AC_BARRIER_WB_L2, GL2_WB=1) without invalidating
 *   clean lines (GL2_INV=0), preserving read-only scene/BVH data in GL2.
 */
enum radv_gfx12_src_l2_action {
   RADV_GFX12_SRC_L2_KEEP_INV = 0,
   RADV_GFX12_SRC_L2_WB_ONLY = 1,
   RADV_GFX12_SRC_L2_SKIP = 2,
};

static inline enum radv_gfx12_src_l2_action
radv_gfx12_barrier_src_l2_action(bool gfx12_l2_coherent,
                                 bool rb_noncoherent_dirty,
                                 bool is_transfer_queue,
                                 bool opt_enabled,
                                 bool indirect_opt_enabled,
                                 bool has_image,
                                 bool has_qf_transfer,
                                 VkPipelineStageFlags2 src_stages,
                                 VkAccessFlags2 src_access,
                                 VkAccessFlags3KHR src3_access,
                                 VkPipelineStageFlags2 dst_stages,
                                 VkAccessFlags2 dst_access,
                                 VkAccessFlags3KHR dst3_access)
{
   if (!gfx12_l2_coherent || rb_noncoherent_dirty || is_transfer_queue || !opt_enabled || has_image || has_qf_transfer)
      return RADV_GFX12_SRC_L2_KEEP_INV;

   if (src3_access != 0 || dst3_access != 0)
      return RADV_GFX12_SRC_L2_KEEP_INV;

   const VkPipelineStageFlags2 non_l2_src_stages =
      VK_PIPELINE_STAGE_2_HOST_BIT | VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR |
      VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR;
   if (!src_stages || (src_stages & non_l2_src_stages) != 0)
      return RADV_GFX12_SRC_L2_KEEP_INV;

   const VkAccessFlags2 allowed_src_access =
      VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_WRITE_BIT;
   if (!src_access || (src_access & ~allowed_src_access) != 0)
      return RADV_GFX12_SRC_L2_KEEP_INV;

   /* Strict allowlist of GFX12 TC-L2-coherent GPU destination stages.
    * Excludes HOST, BOTTOM_OF_PIPE, TOP_OF_PIPE, ALL_COMMANDS, ALL_GRAPHICS,
    * CP/GE system-scope stages (DRAW_INDIRECT, INDEX_INPUT, VERTEX_INPUT,
    * CONDITIONAL_RENDERING, COMMAND_PREPROCESS, COPY_INDIRECT,
    * TRANSFORM_FEEDBACK, ACCELERATION_STRUCTURE_BUILD/COPY), and VCN video.
    */
   const VkPipelineStageFlags2 allowed_dst_stages =
      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
      VK_PIPELINE_STAGE_2_TESSELLATION_CONTROL_SHADER_BIT |
      VK_PIPELINE_STAGE_2_TESSELLATION_EVALUATION_SHADER_BIT | VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT |
      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT |
      VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT | VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR |
      VK_PIPELINE_STAGE_2_PRE_RASTERIZATION_SHADERS_BIT | VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT |
      VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT |
      VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_BLIT_BIT |
      VK_PIPELINE_STAGE_2_RESOLVE_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT;
   const VkAccessFlags2 allowed_dst_access =
      VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
      VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_UNIFORM_READ_BIT |
      VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT |
      VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
      VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
      VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT |
      VK_ACCESS_2_DESCRIPTOR_BUFFER_READ_BIT_EXT | VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR |
      VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;

   if (!dst_stages || !dst_access)
      return RADV_GFX12_SRC_L2_KEEP_INV;

   if ((dst_stages & ~allowed_dst_stages) == 0 && (dst_access & ~allowed_dst_access) == 0)
      return RADV_GFX12_SRC_L2_SKIP;

   if (indirect_opt_enabled) {
      /* On GFX12 (cp_sdma_ge_use_system_memory_scope), CP indirect dispatch/draw and
       * GE index reads bypass GL2 and read from memory/MALL without writing memory.
       * Writeback-only (GL2_WB=1, GL2_INV=0) publishes dirty shader writes to CP/GE
       * while keeping clean lines resident in GL2.
       */
      const VkPipelineStageFlags2 wb_only_dst_stages =
         VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT;
      const VkAccessFlags2 wb_only_dst_access =
         VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT;

      if ((dst_stages & ~(allowed_dst_stages | wb_only_dst_stages)) == 0 &&
          (dst_access & ~(allowed_dst_access | wb_only_dst_access)) == 0) {
         return RADV_GFX12_SRC_L2_WB_ONLY;
      }
   }

   return RADV_GFX12_SRC_L2_KEEP_INV;
}

static inline bool
radv_gfx12_barrier_can_skip_src_l2_flush(bool gfx12_l2_coherent,
                                         bool rb_noncoherent_dirty,
                                         bool is_transfer_queue,
                                         bool opt_enabled,
                                         bool has_image,
                                         bool has_qf_transfer,
                                         VkPipelineStageFlags2 src_stages,
                                         VkAccessFlags2 src_access,
                                         VkAccessFlags3KHR src3_access,
                                         VkPipelineStageFlags2 dst_stages,
                                         VkAccessFlags2 dst_access,
                                         VkAccessFlags3KHR dst3_access)
{
   return radv_gfx12_barrier_src_l2_action(gfx12_l2_coherent, rb_noncoherent_dirty, is_transfer_queue,
                                           opt_enabled, false, has_image, has_qf_transfer, src_stages,
                                           src_access, src3_access, dst_stages, dst_access,
                                           dst3_access) == RADV_GFX12_SRC_L2_SKIP;
}

#endif /* RADV_GFX12_BARRIER_OPT_H */
