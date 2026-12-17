/*
 * Copyright 2026 Garnet Contributors
 * SPDX-License-Identifier: MIT
 *
 * Exported GFX12 compute PM4 ACO shader export, UMQ/timeline PM4 submission,
 * and seqno wait entrypoints for libvulkan_radeon on Darwin.
 */

#include "radv_darwin_scanout.h"
#include "radv_darwin_pm4_validate.h"

#include <errno.h>
#include <string.h>

#include "ac_linux_drm.h"
#include "common/darwin/ac_darwin_drm.h"
#include "common/darwin/ac_darwin_kext.h"
#include "radv_amdgpu_cs.h"
#include "radv_amdgpu_winsys.h"
#include "radv_device.h"
#include "radv_image_view.h"
#include "radv_physical_device.h"
#include "radv_pipeline.h"
#include "radv_pipeline_graphics.h"
#include "radv_queue.h"
#include "radv_shader.h"
#include "radv_shader_graphics.h"
#include "util/macros.h"
#include "vk_format.h"

struct acd_kext *ac_drm_darwin_kext(ac_drm_device *dev, uint32_t *abi_minor);

#define API __attribute__((visibility("default")))

static inline radv_darwin_user_sgpr_loc_v1
copy_ud_loc(const struct radv_userdata_info *src)
{
   if (!src || src->sgpr_idx < 0 || src->num_sgprs == 0u) {
      return (radv_darwin_user_sgpr_loc_v1){
         .sgpr_idx = -1,
         .num_sgprs = 0u,
      };
   }
   return (radv_darwin_user_sgpr_loc_v1){
      .sgpr_idx = src->sgpr_idx,
      .num_sgprs = src->num_sgprs,
   };
}

static bool
compute_ud_index_supported(int ud_idx)
{
   switch (ud_idx) {
   case AC_UD_PUSH_CONSTANTS:
   case AC_UD_INLINE_PUSH_CONSTANTS:
   case AC_UD_INDIRECT_DESCRIPTORS:
   case AC_UD_DYNAMIC_DESCRIPTORS:
   case AC_UD_DYNAMIC_DESCRIPTORS_OFFSET_ADDR:
   case AC_UD_CS_GRID_SIZE:
   case AC_UD_CS_STATE:
      return true;
   default:
      return false;
   }
}

API int
radv_darwin_export_compute_pm4_v1(VkDevice device, VkPipeline pipeline,
                                  radv_darwin_compute_pm4_v1 *out)
{
   if (device == VK_NULL_HANDLE || pipeline == VK_NULL_HANDLE || !out)
      return -EINVAL;
   if (out->struct_size != 0u && out->struct_size != sizeof(*out))
      return -EINVAL;

   memset(out, 0, sizeof(*out));

   struct radv_device *dev = radv_device_from_handle(device);
   if (!dev || !dev->ws)
      return -ENODEV;
   const struct radv_physical_device *pdev = radv_device_physical(dev);
   if (!pdev || pdev->info.gfx_level < GFX12)
      return -ENOTSUP;

   struct radv_pipeline *pipe = radv_pipeline_from_handle(pipeline);
   if (!pipe || pipe->type != RADV_PIPELINE_COMPUTE)
      return -EINVAL;

   struct radv_shader *shader = pipe->shaders[MESA_SHADER_COMPUTE];
   if (!shader || shader->info.stage != MESA_SHADER_COMPUTE ||
       shader->info.type != RADV_SHADER_TYPE_DEFAULT)
      return -ENOTSUP;

   if (shader->upload_seq != 0ull) {
      VkResult ur = radv_shader_wait_for_upload(dev, shader->upload_seq);
      if (ur != VK_SUCCESS)
         return -EIO;
   }

   const struct radv_shader_info *info = &shader->info;
   const struct radv_userdata_locations *locs = &info->user_sgprs_locs;

   if (info->descriptor_heap || locs->descriptor_heaps_enabled != 0u)
      return -ENOTSUP;

   for (int i = 0; i < AC_UD_MAX_UD; i++) {
      if (locs->shader_data[i].sgpr_idx != -1 && !compute_ud_index_supported(i))
         return -ENOTSUP;
   }

   radv_darwin_compute_pm4_v1 tmp;
   memset(&tmp, 0, sizeof(tmp));
   tmp.abi_version = RADV_DARWIN_COMPUTE_PM4_ABI_V1;
   tmp.struct_size = sizeof(tmp);
   tmp.code_va = radv_shader_get_va(shader);
   tmp.code_size = shader->code_size;
   tmp.exec_size = shader->exec_size;
   tmp.rsrc1 = shader->config.rsrc1;
   tmp.rsrc2 = shader->config.rsrc2;
   tmp.rsrc3 = shader->config.rsrc3;
   tmp.compute_resource_limits = shader->regs.cs.compute_resource_limits;
   tmp.compute_num_thread[0] = shader->regs.cs.compute_num_thread_x;
   tmp.compute_num_thread[1] = shader->regs.cs.compute_num_thread_y;
   tmp.compute_num_thread[2] = shader->regs.cs.compute_num_thread_z;
   tmp.cs_local_size[0] = info->cs.block_size[0];
   tmp.cs_local_size[1] = info->cs.block_size[1];
   tmp.cs_local_size[2] = info->cs.block_size[2];
   tmp.wave_size = info->wave_size;
   tmp.lds_size_bytes = shader->config.lds_size;
   tmp.scratch_bytes_per_wave = shader->config.scratch_bytes_per_wave;
   tmp.address32_hi = pdev->info.address32_hi;
   tmp.num_user_sgprs = radv_darwin_pm4_rsrc2_user_sgprs(shader->config.rsrc2);
   tmp.push_constant_size = info->push_constant_size;
   tmp.num_sgprs = shader->config.num_sgprs;
   tmp.num_vgprs = shader->config.num_vgprs;
   tmp.inline_push_constant_mask = info->inline_push_constant_mask;
   tmp.pipeline_hash = pipe->pipeline_hash;
   tmp.gc_version = ((uint32_t)pdev->info.ip[AMD_IP_GFX].ver_major << 16) |
                    ((uint32_t)pdev->info.ip[AMD_IP_GFX].ver_minor << 8) |
                    (uint32_t)pdev->info.ip[AMD_IP_GFX].ver_rev;

   uint32_t flags = 0u;
   if (shader->config.scratch_bytes_per_wave > 0u ||
       (shader->config.rsrc2 & RADV_DARWIN_GFX12_RSRC2_SCRATCH_EN) != 0u)
      flags |= RADV_DARWIN_CS_PM4_F_USES_SCRATCH;
   if (radv_shader_need_indirect_descriptors(shader))
      flags |= RADV_DARWIN_CS_PM4_F_USES_INDIRECT_DESC;
   if (info->loads_push_constants)
      flags |= RADV_DARWIN_CS_PM4_F_LOADS_PUSH_CONSTANTS;
   if (info->can_inline_all_push_constants)
      flags |= RADV_DARWIN_CS_PM4_F_CAN_INLINE_ALL_PUSH_CONST;
   if (info->loads_dynamic_offsets)
      flags |= RADV_DARWIN_CS_PM4_F_LOADS_DYNAMIC_OFFSETS;
   if (info->loads_dynamic_descriptors_offset_addr)
      flags |= RADV_DARWIN_CS_PM4_F_LOADS_DYNAMIC_OFFSET_ADDR;
   if (info->cs.uses_grid_size)
      flags |= RADV_DARWIN_CS_PM4_F_USES_GRID_SIZE;
   if (dev->compiler_info.key.load_grid_size_from_user_sgpr)
      flags |= RADV_DARWIN_CS_PM4_F_GRID_SIZE_IN_USER_SGPR;
   if (locs->shader_data[AC_UD_CS_STATE].sgpr_idx != -1)
      flags |= RADV_DARWIN_CS_PM4_F_USES_CS_STATE;
   if (info->uses_sampler)
      flags |= RADV_DARWIN_CS_PM4_F_USES_SAMPLER;
   if (info->descriptor_heap)
      flags |= RADV_DARWIN_CS_PM4_F_DESCRIPTOR_HEAP;
   if (info->wave_size == 32u)
      flags |= RADV_DARWIN_CS_PM4_F_WAVE32;
   if (shader->config.wgp_mode)
      flags |= RADV_DARWIN_CS_PM4_F_WGP_MODE;
   tmp.flags = flags;

   tmp.user_sgpr_locs.descriptor_sets_enabled = locs->descriptor_sets_enabled;
   for (uint32_t i = 0u; i < RADV_DARWIN_COMPUTE_MAX_SETS; i++) {
      if ((locs->descriptor_sets_enabled & (1u << i)) != 0u) {
         tmp.user_sgpr_locs.descriptor_sets[i] = copy_ud_loc(&locs->descriptor_sets[i]);
      } else {
         tmp.user_sgpr_locs.descriptor_sets[i] =
            (radv_darwin_user_sgpr_loc_v1){.sgpr_idx = -1, .num_sgprs = 0u};
      }
   }
   tmp.user_sgpr_locs.indirect_descriptors =
      copy_ud_loc(&locs->shader_data[AC_UD_INDIRECT_DESCRIPTORS]);
   tmp.user_sgpr_locs.push_constants =
      copy_ud_loc(&locs->shader_data[AC_UD_PUSH_CONSTANTS]);
   tmp.user_sgpr_locs.inline_push_constants =
      copy_ud_loc(&locs->shader_data[AC_UD_INLINE_PUSH_CONSTANTS]);
   tmp.user_sgpr_locs.dynamic_descriptors =
      copy_ud_loc(&locs->shader_data[AC_UD_DYNAMIC_DESCRIPTORS]);
   tmp.user_sgpr_locs.dynamic_descriptors_offset_addr =
      copy_ud_loc(&locs->shader_data[AC_UD_DYNAMIC_DESCRIPTORS_OFFSET_ADDR]);
   tmp.user_sgpr_locs.cs_grid_size =
      copy_ud_loc(&locs->shader_data[AC_UD_CS_GRID_SIZE]);
   tmp.user_sgpr_locs.cs_state =
      copy_ud_loc(&locs->shader_data[AC_UD_CS_STATE]);
   tmp.user_sgpr_locs.cs_sbt_descriptors =
      copy_ud_loc(&locs->shader_data[AC_UD_CS_SBT_DESCRIPTORS]);

   int r = radv_darwin_validate_compute_pm4_v1(&tmp);
   if (r != 0)
      return r;

   *out = tmp;
   return 0;
}

API int
radv_darwin_submit_compute_pm4_v1(VkDevice device, VkQueue queue,
                                  const radv_darwin_pm4_submit_v1 *req)
{
   if (device == VK_NULL_HANDLE || queue == VK_NULL_HANDLE || !req)
      return -EINVAL;

   struct rdna4n_timeline_dep tl_waits[RADV_DARWIN_PM4_MAX_DEPS];
   struct rdna4n_timeline_dep tl_signals[RADV_DARWIN_PM4_MAX_DEPS];
   int r = radv_darwin_validate_pm4_submit_v1(req, tl_waits, tl_signals);
   if (r != 0)
      return r;

   struct radv_device *dev = radv_device_from_handle(device);
   if (!dev || !dev->ws)
      return -ENODEV;
   struct radv_amdgpu_winsys *ws = radv_amdgpu_winsys(dev->ws);
   if (!ws || !ws->dev)
      return -ENODEV;
   struct acd_kext *k = ac_drm_darwin_kext(ws->dev, NULL);
   if (!k)
      return -ENODEV;

   struct radv_queue *q = radv_queue_from_handle(queue);
   if (!q || radv_queue_device(q) != dev || !q->hw_ctx)
      return -EINVAL;
   if (q->state.qf != RADV_QUEUE_GENERAL && q->state.qf != RADV_QUEUE_COMPUTE)
      return -EINVAL;

   struct radv_amdgpu_ctx *actx = radv_amdgpu_ctx(q->hw_ctx);
   if (!actx || actx->ctx_handle == 0u)
      return -ENODEV;

   const bool has_async_compute = ws->info.ip[AMD_IP_COMPUTE].num_queues > 0u;
   uint32_t wire_ip = 0u;
   r = radv_darwin_resolve_pm4_queue_ip_v1(q->state.qf == RADV_QUEUE_COMPUTE,
                                           has_async_compute,
                                           req->queue_class,
                                           &wire_ip);
   if (r != 0)
      return r;

   struct rdna4n_cs_ib ib = {
      ._pad = 0u,
      .flags = req->ib_flags,
      .va_start = req->ib_va,
      .ib_bytes = req->ib_dwords * 4u,
      .ip_type = wire_ip,
      .ip_instance = 0u,
      .ring = 0u,
   };
   struct acd_cs_plan plan;
   memset(&plan, 0, sizeof(plan));
   plan.ctx_id = actx->ctx_handle;
   plan.ibs = &ib;
   plan.n_ibs = 1u;
   plan.ring_mask = (wire_ip == RDNA4N_HW_IP_COMPUTE) ? (1u << ACD_RING_COMPUTE)
                                                      : (1u << ACD_RING_GFX);

   /* Route through ac_darwin_drm so eligible 0-wait/0-signal submits hit Same-VMID UMQ
    * and timeline-bearing submits maintain UMQ <-> kernel ordering. */
   struct rdna4n_cs_timeline_out tl_out;
   memset(&tl_out, 0, sizeof(tl_out));
   r = ac_drm_darwin_submit_pm4_timeline(ws->dev, &plan,
                                         tl_waits, req->num_waits,
                                         tl_signals, req->num_signals,
                                         req->timeout_ns, &tl_out);
   if (r != 0)
      return r;

   if (req->out_seqno)
      *req->out_seqno = tl_out.seqno;
   if (req->out_flags)
      *req->out_flags = tl_out.flags;
   return 0;
}

API int
radv_darwin_wait_seqno_v1(VkDevice device, uint32_t queue_class,
                          uint64_t seqno, uint64_t timeout_ns)
{
   if (device == VK_NULL_HANDLE)
      return -EINVAL;
   uint64_t tagged_seq = 0ull;
   int r = radv_darwin_normalize_wait_seqno_v1(queue_class, seqno, &tagged_seq);
   if (r != 0)
      return r;
   if (tagged_seq == 0ull)
      return 0;

   struct radv_device *dev = radv_device_from_handle(device);
   if (!dev || !dev->ws)
      return -ENODEV;
   struct radv_amdgpu_winsys *ws = radv_amdgpu_winsys(dev->ws);
   if (!ws || !ws->dev)
      return -ENODEV;

   bool busy = false;
   r = ac_drm_darwin_wait_seqno(ws->dev, tagged_seq, timeout_ns, &busy);
   if (r != 0)
      return r;
   return busy ? -ETIMEDOUT : 0;
}

static bool
gfx3d_vs_ud_index_supported(int ud_idx)
{
   switch (ud_idx) {
   case AC_UD_PUSH_CONSTANTS:
   case AC_UD_INLINE_PUSH_CONSTANTS:
   case AC_UD_INDIRECT_DESCRIPTORS:
   case AC_UD_DYNAMIC_DESCRIPTORS:
   case AC_UD_DYNAMIC_DESCRIPTORS_OFFSET_ADDR:
   case AC_UD_NGG_LDS_LAYOUT:
   case AC_UD_NGG_STATE:
   case AC_UD_VS_VERTEX_BUFFERS:
   case AC_UD_VS_BASE_VERTEX_START_INSTANCE:
      return true;
   default:
      return false;
   }
}

static bool
gfx3d_ps_ud_index_supported(int ud_idx)
{
   switch (ud_idx) {
   case AC_UD_PUSH_CONSTANTS:
   case AC_UD_INLINE_PUSH_CONSTANTS:
   case AC_UD_INDIRECT_DESCRIPTORS:
   case AC_UD_DYNAMIC_DESCRIPTORS:
   case AC_UD_DYNAMIC_DESCRIPTORS_OFFSET_ADDR:
   case AC_UD_PS_STATE:
      return true;
   default:
      return false;
   }
}

static void
copy_gfx3d_stage_sgprs(const struct radv_userdata_locations *locs,
                       bool is_vs,
                       radv_darwin_gfx3d_stage_sgprs_v1 *dst)
{
   memset(dst, 0, sizeof(*dst));
   dst->descriptor_sets_enabled = locs->descriptor_sets_enabled;
   for (uint32_t i = 0u; i < RADV_DARWIN_COMPUTE_MAX_SETS; i++) {
      if ((locs->descriptor_sets_enabled & (1u << i)) != 0u) {
         dst->descriptor_sets[i] = copy_ud_loc(&locs->descriptor_sets[i]);
      } else {
         dst->descriptor_sets[i] = (radv_darwin_user_sgpr_loc_v1){.sgpr_idx = -1, .num_sgprs = 0u};
      }
   }
   dst->indirect_descriptors = copy_ud_loc(&locs->shader_data[AC_UD_INDIRECT_DESCRIPTORS]);
   dst->push_constants = copy_ud_loc(&locs->shader_data[AC_UD_PUSH_CONSTANTS]);
   dst->inline_push_constants = copy_ud_loc(&locs->shader_data[AC_UD_INLINE_PUSH_CONSTANTS]);
   dst->dynamic_descriptors = copy_ud_loc(&locs->shader_data[AC_UD_DYNAMIC_DESCRIPTORS]);
   dst->dynamic_descriptors_offset_addr =
      copy_ud_loc(&locs->shader_data[AC_UD_DYNAMIC_DESCRIPTORS_OFFSET_ADDR]);
   if (is_vs) {
      dst->vs_vertex_buffers = copy_ud_loc(&locs->shader_data[AC_UD_VS_VERTEX_BUFFERS]);
      dst->vs_base_vertex_start_instance =
         copy_ud_loc(&locs->shader_data[AC_UD_VS_BASE_VERTEX_START_INSTANCE]);
      dst->ngg_lds_layout = copy_ud_loc(&locs->shader_data[AC_UD_NGG_LDS_LAYOUT]);
      dst->ngg_state = copy_ud_loc(&locs->shader_data[AC_UD_NGG_STATE]);
      dst->ps_state = (radv_darwin_user_sgpr_loc_v1){.sgpr_idx = -1, .num_sgprs = 0u};
   } else {
      dst->vs_vertex_buffers = (radv_darwin_user_sgpr_loc_v1){.sgpr_idx = -1, .num_sgprs = 0u};
      dst->vs_base_vertex_start_instance = (radv_darwin_user_sgpr_loc_v1){.sgpr_idx = -1, .num_sgprs = 0u};
      dst->ngg_lds_layout = (radv_darwin_user_sgpr_loc_v1){.sgpr_idx = -1, .num_sgprs = 0u};
      dst->ngg_state = (radv_darwin_user_sgpr_loc_v1){.sgpr_idx = -1, .num_sgprs = 0u};
      dst->ps_state = copy_ud_loc(&locs->shader_data[AC_UD_PS_STATE]);
   }
   dst->view_index = copy_ud_loc(&locs->shader_data[AC_UD_VIEW_INDEX]);
   dst->reserved_loc = (radv_darwin_user_sgpr_loc_v1){.sgpr_idx = -1, .num_sgprs = 0u};
}

static uint32_t
darwin_compact_spi_shader_col_format(uint32_t spi_shader_col_format)
{
   uint32_t value = 0u;
   uint32_t num_mrts = 0u;
   const unsigned num_targets = DIV_ROUND_UP(util_last_bit(spi_shader_col_format), 4);
   for (unsigned i = 0; i < num_targets; i++) {
      const unsigned spi_format = (spi_shader_col_format >> (i * 4u)) & 0xfu;
      if (spi_format) {
         value |= spi_format << (num_mrts * 4u);
         num_mrts++;
      }
   }
   return value;
}

API int
radv_darwin_export_gfx3d_pm4_v1(VkDevice device, VkPipeline pipeline,
                                radv_darwin_gfx3d_pso_v1 *out)
{
   if (device == VK_NULL_HANDLE || pipeline == VK_NULL_HANDLE || !out)
      return -EINVAL;
   if (out->struct_size != 0u && out->struct_size != sizeof(*out))
      return -EINVAL;

   memset(out, 0, sizeof(*out));

   struct radv_device *dev = radv_device_from_handle(device);
   if (!dev || !dev->ws)
      return -ENODEV;
   const struct radv_physical_device *pdev = radv_device_physical(dev);
   if (!pdev || pdev->info.gfx_level != GFX12)
      return -ENOTSUP;

   struct radv_pipeline *pipe = radv_pipeline_from_handle(pipeline);
   if (!pipe || pipe->type != RADV_PIPELINE_GRAPHICS)
      return -EINVAL;

   struct radv_graphics_pipeline *gp = radv_pipeline_to_graphics(pipe);

   /* Strictly admit linked VS+FS pipelines only; reject Mesh, Task, Tessellation, GS, RT. */
   const VkShaderStageFlags want_stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
   if (gp->active_stages != want_stages)
      return -ENOTSUP;
   if (pipe->shaders[MESA_SHADER_TESS_CTRL] || pipe->shaders[MESA_SHADER_TESS_EVAL] ||
       pipe->shaders[MESA_SHADER_GEOMETRY] || pipe->shaders[MESA_SHADER_MESH] ||
       pipe->shaders[MESA_SHADER_TASK] || pipe->gs_copy_shader)
      return -ENOTSUP;

   struct radv_shader *vs = pipe->shaders[MESA_SHADER_VERTEX];
   struct radv_shader *ps = pipe->shaders[MESA_SHADER_FRAGMENT];
   if (!vs || !ps ||
       vs->info.stage != MESA_SHADER_VERTEX || ps->info.stage != MESA_SHADER_FRAGMENT ||
       vs->info.type != RADV_SHADER_TYPE_DEFAULT || ps->info.type != RADV_SHADER_TYPE_DEFAULT)
      return -ENOTSUP;

   /* Reject unlinked, prolog/epilog, culling, XFB, query, VRS, MSAA, fbfetch, POPS, or scratch pipelines. */
   if (!vs->info.is_ngg || vs->info.merged_shader_compiled_separately ||
       vs->info.vs.has_prolog || vs->info.vs.dynamic_inputs || vs->info.vs.as_es || vs->info.vs.as_ls ||
       vs->info.has_ngg_culling || vs->info.has_prim_query || vs->info.has_xfb_query ||
       vs->info.so.enabled_stream_buffers_mask != 0u || vs->info.uses_view_index ||
       vs->info.descriptor_heap || vs->info.user_sgprs_locs.descriptor_heaps_enabled != 0u ||
       vs->config.scratch_bytes_per_wave > 0u ||
       (vs->config.rsrc2 & RADV_DARWIN_GFX12_RSRC2_SCRATCH_EN) != 0u)
      return -ENOTSUP;

   if (ps->info.ps.has_epilog || ps->info.ps.uses_sample_shading || ps->info.ps.needs_sample_positions ||
       ps->info.ps.uses_fbfetch_output || ps->info.ps.reads_msrtss_inputs || ps->info.ps.pops ||
       ps->info.ps.mrt0_is_dual_src || ps->info.ps.selects_frag_coord_xy_dynamically ||
       ps->info.ps.selects_quad_pos_dynamically || ps->info.ps.selects_sample_mask_in_dynamically ||
       ps->info.ps.selects_front_face_dynamically || ps->info.uses_view_index ||
       ps->info.descriptor_heap || ps->info.user_sgprs_locs.descriptor_heaps_enabled != 0u ||
       ps->config.scratch_bytes_per_wave > 0u ||
       (ps->config.rsrc2 & RADV_DARWIN_GFX12_RSRC2_SCRATCH_EN) != 0u)
      return -ENOTSUP;

   const struct radv_dynamic_state *d = &gp->dynamic_state;
   if (gp->uses_vrs_attachment || gp->custom_blend_mode != 0u ||
       d->vk.ms.rasterization_samples > 1 || d->vk.ms.alpha_to_coverage_enable ||
       d->vk.cb.logic_op_enable || d->blend_eq.mrt0_is_dual_src ||
       d->vk.rs.rasterizer_discard_enable)
      return -ENOTSUP;

   if (vs->upload_seq != 0ull) {
      VkResult ur = radv_shader_wait_for_upload(dev, vs->upload_seq);
      if (ur != VK_SUCCESS)
         return -EIO;
   }
   if (ps->upload_seq != 0ull) {
      VkResult ur = radv_shader_wait_for_upload(dev, ps->upload_seq);
      if (ur != VK_SUCCESS)
         return -EIO;
   }

   for (int i = 0; i < AC_UD_MAX_UD; i++) {
      if (vs->info.user_sgprs_locs.shader_data[i].sgpr_idx != -1 &&
          !gfx3d_vs_ud_index_supported(i))
         return -ENOTSUP;
      if (ps->info.user_sgprs_locs.shader_data[i].sgpr_idx != -1 &&
          !gfx3d_ps_ud_index_supported(i))
         return -ENOTSUP;
   }

   const uint32_t col_format_raw = ps->info.ps.spi_shader_col_format;
   const uint32_t color_targets = DIV_ROUND_UP(util_last_bit(col_format_raw), 4);
   if (color_targets > RADV_DARWIN_GFX3D_MAX_RTS)
      return -ENOTSUP;
   if (ps->regs.ps.inputs.num > RADV_DARWIN_GFX3D_MAX_PS_INPUTS)
      return -ENOTSUP;

   radv_darwin_gfx3d_pso_v1 tmp;
   memset(&tmp, 0, sizeof(tmp));
   tmp.abi_version = RADV_DARWIN_GFX3D_PM4_ABI_V1;
   tmp.struct_size = sizeof(tmp);
   tmp.gc_version = ((uint32_t)pdev->info.ip[AMD_IP_GFX].ver_major << 16) |
                    ((uint32_t)pdev->info.ip[AMD_IP_GFX].ver_minor << 8) |
                    (uint32_t)pdev->info.ip[AMD_IP_GFX].ver_rev;
   tmp.address32_hi = pdev->info.address32_hi;
   tmp.pipeline_hash = pipe->pipeline_hash;
   tmp.color_target_count = color_targets;

   uint32_t flags = 0u;
   if (vs->info.wave_size == 32u)
      flags |= RADV_DARWIN_GFX3D_F_VS_WAVE32;
   if (ps->info.wave_size == 32u)
      flags |= RADV_DARWIN_GFX3D_F_PS_WAVE32;
   if (vs->info.vs.needs_base_instance)
      flags |= RADV_DARWIN_GFX3D_F_USES_BASE_INSTANCE;
   if (vs->info.needs_draw_id)
      flags |= RADV_DARWIN_GFX3D_F_USES_DRAW_ID;
   if (vs->info.vs.vb_desc_usage_mask != 0u)
      flags |= RADV_DARWIN_GFX3D_F_HAS_VERTEX_BUFFERS;
   if (vs->info.is_ngg_passthrough)
      flags |= RADV_DARWIN_GFX3D_F_NGG_PASSTHRU;
   if (radv_shader_need_indirect_descriptors(vs))
      flags |= RADV_DARWIN_GFX3D_F_USES_INDIRECT_DESC_VS;
   if (radv_shader_need_indirect_descriptors(ps))
      flags |= RADV_DARWIN_GFX3D_F_USES_INDIRECT_DESC_PS;
   if (ps->info.ps.can_discard)
      flags |= RADV_DARWIN_GFX3D_F_PS_CAN_DISCARD;
   if (ps->info.ps.early_fragment_test)
      flags |= RADV_DARWIN_GFX3D_F_PS_EARLY_Z;
   if (ps->info.ps.writes_z)
      flags |= RADV_DARWIN_GFX3D_F_PS_WRITES_Z;
   if (ps->info.ps.writes_stencil)
      flags |= RADV_DARWIN_GFX3D_F_PS_WRITES_STENCIL;
   if (ps->info.ps.writes_memory)
      flags |= RADV_DARWIN_GFX3D_F_PS_WRITES_MEMORY;
   if (pdev->info.has_rbplus)
      flags |= RADV_DARWIN_GFX3D_F_HAS_RBPLUS;
   tmp.flags = flags;

   /* VS (GFX12 NGG-VS) */
   tmp.vs_code_va = radv_shader_get_va(vs);
   tmp.vs_code_size = vs->code_size;
   tmp.vs_exec_size = vs->exec_size;
   tmp.vs_rsrc1 = vs->config.rsrc1;
   tmp.vs_rsrc2 = vs->config.rsrc2;
   tmp.vs_rsrc4 = vs->regs.spi_shader_pgm_rsrc4_gs_hs;
   tmp.vs_num_user_sgprs = radv_darwin_pm4_gfx_rsrc2_user_sgprs(vs->config.rsrc2);
   tmp.vs_push_constant_size = vs->info.push_constant_size;
   tmp.vs_ngg_lds_layout_val =
      SET_SGPR_FIELD(NGG_LDS_LAYOUT_GS_OUT_VERTEX_BASE, vs->info.ngg_info.esgs_ring_size);
   tmp.vs_inline_push_constant_mask = vs->info.inline_push_constant_mask;

   /* PS (GFX12 Fragment Shader) */
   tmp.ps_code_va = radv_shader_get_va(ps);
   tmp.ps_code_size = ps->code_size;
   tmp.ps_exec_size = ps->exec_size;
   tmp.ps_rsrc1 = ps->config.rsrc1;
   tmp.ps_rsrc2 = ps->config.rsrc2;
   tmp.ps_rsrc4 = ps->regs.ps.spi_shader_pgm_rsrc4_ps;
   tmp.ps_num_user_sgprs = radv_darwin_pm4_gfx_rsrc2_user_sgprs(ps->config.rsrc2);
   tmp.ps_push_constant_size = ps->info.push_constant_size;
   tmp.ps_num_inputs = ps->regs.ps.inputs.num;
   tmp.ps_inline_push_constant_mask = ps->info.inline_push_constant_mask;

   /* Precomputed RADV GFX12 SH / Context / UConfig register templates */
   tmp.spi_shader_gs_out_config_ps = vs->regs.spi_vs_out_config | ps->regs.ps.spi_gs_out_config_ps;
   tmp.pa_cl_vs_out_cntl = vs->regs.pa_cl_vs_out_cntl;
   tmp.vgt_gs_instance_cnt = vs->regs.vgt_gs_instance_cnt;
   tmp.spi_shader_idx_format = vs->regs.ngg.spi_shader_idx_format;
   tmp.spi_shader_pos_format = vs->regs.spi_shader_pos_format;
   tmp.ge_max_output_per_subgroup = vs->regs.ngg.ge_max_output_per_subgroup;
   tmp.ge_ngg_subgrp_cntl = vs->regs.ngg.ge_ngg_subgrp_cntl;
   tmp.ge_cntl = vs->regs.ngg.ge_cntl;
   tmp.vgt_primitiveid_en = vs->regs.ngg.vgt_primitiveid_en;

   const struct radv_vgt_shader_key vgt_key =
      radv_get_vgt_shader_key(dev, pipe->shaders, pipe->gs_copy_shader);
   tmp.vgt_shader_stages_en = S_028A98_GS_EN(vgt_key.gs) |
                              S_028A98_GS_FAST_LAUNCH(vgt_key.mesh) |
                              S_028A98_GS_W32_EN(vgt_key.gs_wave32) |
                              S_028A98_NGG_WAVE_ID_EN(vgt_key.ngg_wave_id_en) |
                              S_028A98_PRIMGEN_PASSTHRU_NO_MSG(vgt_key.ngg_passthrough);
   tmp.vgt_draw_payload_cntl = S_028A98_EN_VRS_RATE(1) | S_028A98_EN_PRIM_PAYLOAD(0);

   tmp.spi_ps_in_control = ps->regs.ps.spi_ps_in_control;
   tmp.spi_shader_z_format = ps->regs.ps.spi_shader_z_format;
   tmp.spi_shader_col_format = darwin_compact_spi_shader_col_format(col_format_raw);
   tmp.spi_baryc_cntl = S_0286E0_FRONT_FACE_ALL_BITS(0);
   tmp.spi_ps_input_ena = ps->config.spi_ps_input_ena;
   tmp.spi_ps_input_addr = ps->config.spi_ps_input_addr;
   tmp.db_shader_control = ps->regs.ps.db_shader_control;
   tmp.pa_sc_hisz_control = ps->regs.ps.pa_sc_hisz_control | S_028BBC_ROUND(2);

   const uint32_t cb_target_mask = d->color_write_enable & d->color_write_mask;
   tmp.cb_target_mask = cb_target_mask;
   tmp.cb_shader_mask = ps->info.ps.cb_shader_mask;
   tmp.cb_color_control =
      S_028808_ROP3(V_028808_ROP3_COPY) |
      S_028808_MODE((color_targets > 0u && d->color_write_mask != 0u) ? V_028808_CB_NORMAL : V_028808_CB_DISABLE) |
      (pdev->info.has_rbplus ? S_028808_DISABLE_DUAL_QUAD(0) : 0u);

   for (uint32_t i = 0u; i < RADV_DARWIN_GFX3D_MAX_RTS; i++) {
      if ((d->color_blend_enable >> i) & 0x1u) {
         tmp.cb_blend_control[i] = d->blend_eq.att[i].cb_blend_control;
         tmp.sx_mrt_blend_opt[i] = d->blend_eq.att[i].sx_mrt_blend_opt;
      } else {
         tmp.cb_blend_control[i] = 0u;
         tmp.sx_mrt_blend_opt[i] = S_028760_COLOR_COMB_FCN(V_028760_OPT_COMB_BLEND_DISABLED) |
                                   S_028760_ALPHA_COMB_FCN(V_028760_OPT_COMB_BLEND_DISABLED);
      }
   }

   if (!gp->ignore_ds_state) {
      tmp.db_depth_control =
         S_028800_Z_ENABLE(d->vk.ds.depth.test_enable) |
         S_028800_Z_WRITE_ENABLE(d->vk.ds.depth.write_enable) |
         S_028800_ZFUNC(d->vk.ds.depth.compare_op) |
         S_028800_DEPTH_BOUNDS_ENABLE(d->vk.ds.depth.bounds_test.enable) |
         S_028800_STENCIL_ENABLE(d->vk.ds.stencil.test_enable) |
         S_028800_BACKFACE_ENABLE(d->vk.ds.stencil.test_enable) |
         S_028800_STENCILFUNC(d->vk.ds.stencil.front.op.compare) |
         S_028800_STENCILFUNC_BF(d->vk.ds.stencil.back.op.compare);
      tmp.db_stencil_control =
         S_02842C_STENCILFAIL(d->vk.ds.stencil.front.op.fail) |
         S_02842C_STENCILZPASS(d->vk.ds.stencil.front.op.pass) |
         S_02842C_STENCILZFAIL(d->vk.ds.stencil.front.op.depth_fail) |
         S_02842C_STENCILFAIL_BF(d->vk.ds.stencil.back.op.fail) |
         S_02842C_STENCILZPASS_BF(d->vk.ds.stencil.back.op.pass) |
         S_02842C_STENCILZFAIL_BF(d->vk.ds.stencil.back.op.depth_fail);
   }

   const bool depth_clip_en =
      d->vk.rs.depth_clip_enable == VK_MESA_DEPTH_CLIP_ENABLE_TRUE ||
      (d->vk.rs.depth_clip_enable == VK_MESA_DEPTH_CLIP_ENABLE_NOT_CLAMP && !d->vk.rs.depth_clamp_enable);
   tmp.pa_cl_clip_cntl =
      S_028810_DX_RASTERIZATION_KILL(0) |
      S_028810_ZCLIP_NEAR_DISABLE(!depth_clip_en) |
      S_028810_ZCLIP_FAR_DISABLE(!depth_clip_en) |
      S_028810_DX_CLIP_SPACE_DEF(!d->vk.vp.depth_clip_negative_one_to_one) |
      S_028810_DX_LINEAR_ATTR_CLIP_ENA(1);

   tmp.pa_su_sc_mode_cntl =
      S_028814_CULL_FRONT(!!(d->vk.rs.cull_mode & VK_CULL_MODE_FRONT_BIT)) |
      S_028814_CULL_BACK(!!(d->vk.rs.cull_mode & VK_CULL_MODE_BACK_BIT)) |
      S_028814_FACE(d->vk.rs.front_face) |
      S_028814_POLY_OFFSET_FRONT_ENABLE(d->vk.rs.depth_bias.enable) |
      S_028814_POLY_OFFSET_BACK_ENABLE(d->vk.rs.depth_bias.enable) |
      S_028814_POLY_MODE(d->vk.rs.polygon_mode != V_028814_X_DRAW_TRIANGLES) |
      S_028814_POLYMODE_FRONT_PTYPE(d->vk.rs.polygon_mode) |
      S_028814_POLYMODE_BACK_PTYPE(d->vk.rs.polygon_mode) |
      S_028814_PROVOKING_VTX_LAST(d->vk.rs.provoking_vertex == VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT);

   const uint32_t mode1_common =
      S_028A4C_WALK_FENCE_ENABLE(1) |
      S_028A4C_WALK_FENCE_SIZE(pdev->info.num_tile_pipes == 2 ? 2 : 3) |
      S_028A4C_OUT_OF_ORDER_PRIMITIVE_ENABLE(gp->uses_out_of_order_rast) |
      S_028A4C_OUT_OF_ORDER_WATER_MARK(0) |
      S_028A4C_SUPERTILE_WALK_ORDER_ENABLE(1) |
      S_028A4C_TILE_WALK_ORDER_ENABLE(1) |
      S_028A4C_MULTI_SHADER_ENGINE_PRIM_DISCARD_ENABLE(1) |
      S_028A4C_FORCE_EOV_CNTDWN_ENABLE(1) |
      S_028A4C_FORCE_EOV_REZ_ENABLE(1);
   tmp.pa_sc_mode_cntl_1_no_hiz = mode1_common | S_028A4C_WALK_ALIGN8_PRIM_FITS_ST(1);
   tmp.pa_sc_mode_cntl_1_hiz = mode1_common | S_028A4C_WALK_ALIGN8_PRIM_FITS_ST(0);

   /* Link VS -> PS SPI_PS_INPUT_CNTL_0..N exactly as radv_emit_ps_inputs does. */
   const struct radv_vgt_ps_inputs_regs *vgt_in = &vs->regs.ps_inputs;
   const struct radv_ps_inputs_regs *ps_in = &ps->regs.ps.inputs;
   for (unsigned i = 0; i < ps_in->num; i++) {
      const unsigned slot = ps_in->slot[i];
      uint32_t cntl = vgt_in->offset[slot];
      if (vgt_in->exported_mask & BITFIELD64_BIT(slot))
         cntl |= ps_in->cntl[i];
      tmp.spi_ps_input_cntl[i] = cntl;
   }
   if (ps_in->viewport_index != RADV_PS_INPUT_NONE && vgt_in->viewport_per_primitive)
      tmp.spi_ps_input_cntl[ps_in->viewport_index] = vgt_in->viewport_cntl;
   if (ps_in->prim_id_index != RADV_PS_INPUT_NONE && vgt_in->prim_id_per_primitive)
      tmp.spi_ps_input_cntl[ps_in->prim_id_index] = vgt_in->prim_id_cntl;

   copy_gfx3d_stage_sgprs(&vs->info.user_sgprs_locs, true, &tmp.vs_sgprs);
   copy_gfx3d_stage_sgprs(&ps->info.user_sgprs_locs, false, &tmp.ps_sgprs);

   int r = radv_darwin_validate_gfx3d_pso_v1(&tmp);
   if (r != 0)
      return r;

   *out = tmp;
   return 0;
}

API int
radv_darwin_export_surface_pm4_v1(VkDevice device, VkImageView image_view,
                                  uint32_t aspect_flags,
                                  radv_darwin_surface_desc_v1 *out)
{
   if (device == VK_NULL_HANDLE || image_view == VK_NULL_HANDLE || !out)
      return -EINVAL;
   if (out->struct_size != 0u && out->struct_size != sizeof(*out))
      return -EINVAL;

   memset(out, 0, sizeof(*out));

   struct radv_device *dev = radv_device_from_handle(device);
   if (!dev || !dev->ws)
      return -ENODEV;
   const struct radv_physical_device *pdev = radv_device_physical(dev);
   if (!pdev || pdev->info.gfx_level != GFX12)
      return -ENOTSUP;

   struct radv_image_view *iview = radv_image_view_from_handle(image_view);
   if (!iview || !iview->image)
      return -EINVAL;
   struct radv_image *img = iview->image;

   /* Single-layer, single-sample, single-plane 2D attachments only in v1. */
   if (img->vk.image_type != VK_IMAGE_TYPE_2D ||
       img->vk.samples != VK_SAMPLE_COUNT_1_BIT ||
       iview->vk.layer_count != 1u ||
       vk_format_get_plane_count(img->vk.format) != 1u)
      return -ENOTSUP;

   radv_darwin_surface_desc_v1 tmp;
   memset(&tmp, 0, sizeof(tmp));
   tmp.abi_version = RADV_DARWIN_SURFACE_PM4_ABI_V1;
   tmp.struct_size = sizeof(tmp);
   tmp.gc_version = ((uint32_t)pdev->info.ip[AMD_IP_GFX].ver_major << 16) |
                    ((uint32_t)pdev->info.ip[AMD_IP_GFX].ver_minor << 8) |
                    (uint32_t)pdev->info.ip[AMD_IP_GFX].ver_rev;
   tmp.vk_format = (uint32_t)iview->vk.format;
   tmp.width = u_minify(img->vk.extent.width, iview->vk.base_mip_level);
   tmp.height = u_minify(img->vk.extent.height, iview->vk.base_mip_level);
   tmp.samples = (uint32_t)img->vk.samples;
   tmp.layer_count = iview->vk.layer_count;
   tmp.mip_level = iview->vk.base_mip_level;

   const VkImageAspectFlags eff_aspects =
      aspect_flags ? (VkImageAspectFlags)aspect_flags : iview->vk.aspects;
   const bool is_color = (eff_aspects & VK_IMAGE_ASPECT_COLOR_BIT) != 0u;
   const bool is_depth = (eff_aspects & VK_IMAGE_ASPECT_DEPTH_BIT) != 0u;
   const bool is_stencil = (eff_aspects & VK_IMAGE_ASPECT_STENCIL_BIT) != 0u;

   if (is_color && (is_depth || is_stencil))
      return -EINVAL;

   if (is_color) {
      if ((iview->vk.usage & VK_IMAGE_USAGE_2_COLOR_ATTACHMENT_BIT_KHR) == 0u)
         return -ENOTSUP;
      const struct radv_color_buffer_info *cb = &iview->color_desc;
      tmp.kind = RADV_DARWIN_SURFACE_COLOR;
      tmp.cb_color_base = cb->ac.cb_color_base;
      tmp.cb_color_view = cb->ac.cb_color_view;
      tmp.cb_color_view2 = cb->ac.cb_color_view2;
      tmp.cb_color_attrib = cb->ac.cb_color_attrib;
      tmp.cb_color_fdcc_control = cb->ac.cb_dcc_control;
      tmp.cb_color_attrib2 = cb->ac.cb_color_attrib2;
      tmp.cb_color_attrib3 = cb->ac.cb_color_attrib3;
      tmp.cb_color_info = cb->ac.cb_color_info;
      if (radv_dcc_enabled(img, iview->vk.base_mip_level))
         tmp.flags |= RADV_DARWIN_SURF_F_HAS_DCC;
      if (img->planes[iview->plane_id].surface.is_linear)
         tmp.flags |= RADV_DARWIN_SURF_F_LINEAR;
   } else if (is_depth || is_stencil) {
      if ((iview->vk.usage & VK_IMAGE_USAGE_2_DEPTH_STENCIL_ATTACHMENT_BIT_KHR) == 0u)
         return -ENOTSUP;
      const bool fmt_has_d = vk_format_has_depth(img->vk.format);
      const bool fmt_has_s = vk_format_has_stencil(img->vk.format);
      const bool want_d = is_depth && fmt_has_d;
      const bool want_s = is_stencil && fmt_has_s;
      if (!want_d && !want_s)
         return -EINVAL;

      const struct radv_ds_buffer_info *ds = NULL;
      if (want_d && want_s)
         ds = &iview->depth_stencil_desc;
      else if (want_d)
         ds = &iview->depth_only_desc;
      else
         ds = &iview->stencil_only_desc;

      tmp.kind = RADV_DARWIN_SURFACE_DEPTH_STENCIL;
      tmp.db_z_base = ds->ac.db_depth_base;
      tmp.db_stencil_base = ds->ac.db_stencil_base;
      tmp.pa_sc_hiz_base = ds->ac.u.gfx12.hiz_base;
      tmp.db_depth_view = ds->ac.db_depth_view;
      tmp.db_depth_view1 = ds->ac.u.gfx12.db_depth_view1;
      tmp.db_render_override2 = ds->db_render_override2;
      tmp.db_render_control = ds->db_render_control;
      tmp.db_depth_size_xy = ds->ac.db_depth_size;
      tmp.db_z_info = ds->ac.db_z_info;
      tmp.db_stencil_info = ds->ac.db_stencil_info;
      tmp.pa_sc_hiz_info = ds->ac.u.gfx12.hiz_info;
      tmp.pa_sc_hiz_size_xy = ds->ac.u.gfx12.hiz_size_xy;

      if (want_d)
         tmp.flags |= RADV_DARWIN_SURF_F_HAS_DEPTH;
      if (want_s)
         tmp.flags |= RADV_DARWIN_SURF_F_HAS_STENCIL;
      if (ds->ac.u.gfx12.hiz_info != 0u) {
         tmp.flags |= RADV_DARWIN_SURF_F_HAS_HIZ;
         if (pdev->gfx12_hiz_wa == RADV_GFX12_HIZ_WA_PARTIAL)
            tmp.flags |= RADV_DARWIN_SURF_F_HIZ_WA_PARTIAL;
      }
      if (img->planes[0].surface.is_linear)
         tmp.flags |= RADV_DARWIN_SURF_F_LINEAR;
   } else {
      return -EINVAL;
   }

   int r = radv_darwin_validate_surface_desc_v1(&tmp);
   if (r != 0)
      return r;

   *out = tmp;
   return 0;
}
