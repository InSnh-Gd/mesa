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
#include "radv_physical_device.h"
#include "radv_pipeline.h"
#include "radv_queue.h"
#include "radv_shader.h"
#include "util/macros.h"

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
