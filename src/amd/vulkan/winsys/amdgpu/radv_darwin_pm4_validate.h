/*
 * Copyright 2026 Garnet Contributors
 * SPDX-License-Identifier: MIT
 *
 * Pure fail-closed validation and wire-mapping helpers for Darwin GFX12
 * compute PM4 shader export and typed GPU timeline PM4 submission.
 * Compiles standalone in C11/C++11 host tests with zero RADV/Mesa internals.
 */
#ifndef RADV_DARWIN_PM4_VALIDATE_H
#define RADV_DARWIN_PM4_VALIDATE_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "radv_darwin_pm4.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RADV_DARWIN_PM4_ACCEPTED_IB_FLAGS \
   (RDNA4N_IB_FLAG_PREAMBLE | RDNA4N_IB_FLAG_PREEMPT | RDNA4N_IB_FLAG_TC_WB_NOT_INVALIDATE)
#define RADV_DARWIN_PM4_MAX_IB_DWORDS      0xFFFFFu
#define RADV_DARWIN_GFX12_RSRC2_SCRATCH_EN (1u << 0)

#ifndef ACD_SEQ_RING_UMQ
#define ACD_SEQ_RING_UMQ (1ull << 59)
#endif

static inline bool
radv_darwin_pm4_va_canonical(uint64_t va)
{
   const uint64_t hi = va >> 47;
   return hi == 0ull || hi == 0x1FFFFull;
}

static inline uint32_t
radv_darwin_pm4_popcount64(uint64_t v)
{
   uint32_t n = 0u;
   while (v != 0ull) {
      v &= (v - 1ull);
      n++;
   }
   return n;
}

static inline uint32_t
radv_darwin_pm4_rsrc2_user_sgprs(uint32_t rsrc2)
{
   return ((rsrc2 >> 1) & 0x1Fu) | (((rsrc2 >> 30) & 0x1u) << 5);
}

static inline bool
radv_darwin_pm4_loc_valid(radv_darwin_user_sgpr_loc_v1 loc, uint32_t max_user_sgprs)
{
   if (loc.sgpr_idx < 0)
      return loc.sgpr_idx == -1 && loc.num_sgprs == 0u;
   if (loc.num_sgprs == 0u)
      return false;
   return (uint32_t)loc.sgpr_idx + (uint32_t)loc.num_sgprs <= max_user_sgprs;
}

static inline uint32_t
radv_darwin_pm4_loc_end(radv_darwin_user_sgpr_loc_v1 loc)
{
   if (loc.sgpr_idx < 0 || loc.num_sgprs == 0u)
      return 0u;
   return (uint32_t)loc.sgpr_idx + (uint32_t)loc.num_sgprs;
}

/*
 * Validates an exported GFX12 compute PM4 descriptor fail-closed before returning
 * it to callers. Rejects scratch shaders, descriptor heaps, non-canonical or
 * unaligned code VAs, out-of-range user SGPRs, and unsupported wave/block sizes.
 */
static inline int
radv_darwin_validate_compute_pm4_v1(const radv_darwin_compute_pm4_v1 *desc)
{
   if (!desc)
      return -EINVAL;
   if (desc->abi_version != RADV_DARWIN_COMPUTE_PM4_ABI_V1 ||
       desc->struct_size != sizeof(*desc))
      return -EINVAL;
   if (desc->code_va == 0ull || (desc->code_va & 0xFFull) != 0ull ||
       !radv_darwin_pm4_va_canonical(desc->code_va))
      return -EINVAL;
   if (desc->code_size == 0u || (desc->code_size & 3u) != 0u)
      return -EINVAL;
   if (desc->wave_size != 32u && desc->wave_size != 64u)
      return -ENOTSUP;
   if (desc->scratch_bytes_per_wave != 0u ||
       (desc->rsrc2 & RADV_DARWIN_GFX12_RSRC2_SCRATCH_EN) != 0u ||
       (desc->flags & RADV_DARWIN_CS_PM4_F_USES_SCRATCH) != 0u)
      return -ENOTSUP;
   if ((desc->flags & RADV_DARWIN_CS_PM4_F_DESCRIPTOR_HEAP) != 0u)
      return -ENOTSUP;
   if (desc->user_sgpr_locs.cs_sbt_descriptors.sgpr_idx != -1)
      return -ENOTSUP;

   if (desc->cs_local_size[0] == 0u || desc->cs_local_size[1] == 0u || desc->cs_local_size[2] == 0u)
      return -ENOTSUP;
   const uint64_t wg_xy = (uint64_t)desc->cs_local_size[0] * (uint64_t)desc->cs_local_size[1];
   if (wg_xy > 1024ull || wg_xy * (uint64_t)desc->cs_local_size[2] > 1024ull)
      return -ENOTSUP;

   const uint32_t rsrc2_sgprs = radv_darwin_pm4_rsrc2_user_sgprs(desc->rsrc2);
   if (desc->num_user_sgprs > RADV_DARWIN_COMPUTE_MAX_USER_SGPRS ||
       rsrc2_sgprs > RADV_DARWIN_COMPUTE_MAX_USER_SGPRS ||
       desc->num_user_sgprs != rsrc2_sgprs)
      return -ENOTSUP;

   const radv_darwin_compute_user_sgpr_locs_v1 *locs = &desc->user_sgpr_locs;
   uint32_t max_end = 0u;
   for (uint32_t i = 0u; i < RADV_DARWIN_COMPUTE_MAX_SETS; i++) {
      const bool en = (locs->descriptor_sets_enabled & (1u << i)) != 0u;
      if (en) {
         if (locs->descriptor_sets[i].sgpr_idx < 0 ||
             !radv_darwin_pm4_loc_valid(locs->descriptor_sets[i], desc->num_user_sgprs))
            return -ENOTSUP;
         uint32_t end = radv_darwin_pm4_loc_end(locs->descriptor_sets[i]);
         if (end > max_end)
            max_end = end;
      } else if (locs->descriptor_sets[i].sgpr_idx != -1 || locs->descriptor_sets[i].num_sgprs != 0u) {
         return -EINVAL;
      }
   }

   const radv_darwin_user_sgpr_loc_v1 special[7] = {
      locs->indirect_descriptors,
      locs->push_constants,
      locs->inline_push_constants,
      locs->dynamic_descriptors,
      locs->dynamic_descriptors_offset_addr,
      locs->cs_grid_size,
      locs->cs_state,
   };
   for (uint32_t i = 0u; i < 7u; i++) {
      if (!radv_darwin_pm4_loc_valid(special[i], desc->num_user_sgprs))
         return -ENOTSUP;
      uint32_t end = radv_darwin_pm4_loc_end(special[i]);
      if (end > max_end)
         max_end = end;
   }
   if (max_end > desc->num_user_sgprs)
      return -ENOTSUP;

   if (desc->inline_push_constant_mask != 0ull) {
      const uint32_t n_inline = radv_darwin_pm4_popcount64(desc->inline_push_constant_mask);
      if (locs->inline_push_constants.sgpr_idx < 0 ||
          locs->inline_push_constants.num_sgprs != n_inline)
         return -ENOTSUP;
   }
   if ((desc->flags & RADV_DARWIN_CS_PM4_F_USES_GRID_SIZE) != 0u) {
      const uint8_t want_sgprs =
         (desc->flags & RADV_DARWIN_CS_PM4_F_GRID_SIZE_IN_USER_SGPR) ? 3u : 2u;
      if (locs->cs_grid_size.sgpr_idx < 0 || locs->cs_grid_size.num_sgprs != want_sgprs)
         return -ENOTSUP;
   }

   return 0;
}

/*
 * Resolves the target Garnet wire IP (RDNA4N_HW_IP_GFX or RDNA4N_HW_IP_COMPUTE)
 * from queue capability and requested queue_class, failing closed on mismatches.
 */
static inline int
radv_darwin_resolve_pm4_queue_ip_v1(bool queue_is_compute_only,
                                    bool has_async_compute,
                                    uint32_t queue_class,
                                    uint32_t *out_wire_ip)
{
   if (!out_wire_ip)
      return -EINVAL;
   switch (queue_class) {
   case RADV_DARWIN_PM4_QUEUE_DEFAULT:
      if (queue_is_compute_only) {
         if (!has_async_compute)
            return -ENOTSUP;
         *out_wire_ip = RDNA4N_HW_IP_COMPUTE;
      } else {
         *out_wire_ip = RDNA4N_HW_IP_GFX;
      }
      return 0;
   case RADV_DARWIN_PM4_QUEUE_GFX:
      if (queue_is_compute_only)
         return -EINVAL;
      *out_wire_ip = RDNA4N_HW_IP_GFX;
      return 0;
   case RADV_DARWIN_PM4_QUEUE_COMPUTE:
      if (!has_async_compute)
         return -ENOTSUP;
      *out_wire_ip = RDNA4N_HW_IP_COMPUTE;
      return 0;
   default:
      return -EINVAL;
   }
}

/*
 * Strictly validates a typed radv_darwin_pm4_submit_v1 request and translates
 * its timeline wait/signal dependencies into kernel wire structs.
 */
static inline int
radv_darwin_validate_pm4_submit_v1(const radv_darwin_pm4_submit_v1 *req,
                                   struct rdna4n_timeline_dep out_waits[RADV_DARWIN_PM4_MAX_DEPS],
                                   struct rdna4n_timeline_dep out_signals[RADV_DARWIN_PM4_MAX_DEPS])
{
   if (!req)
      return -EINVAL;
   if (req->abi_version != RADV_DARWIN_PM4_SUBMIT_ABI_V1 ||
       req->struct_size != sizeof(*req))
      return -EINVAL;
   if (req->flags != 0u || req->reserved[0] != 0ull || req->reserved[1] != 0ull)
      return -EINVAL;
   if (req->ib_va == 0ull || (req->ib_va & 3ull) != 0ull ||
       !radv_darwin_pm4_va_canonical(req->ib_va))
      return -EINVAL;
   if (req->ib_dwords == 0u || req->ib_dwords > RADV_DARWIN_PM4_MAX_IB_DWORDS)
      return -EINVAL;
   if ((req->ib_flags & ~RADV_DARWIN_PM4_ACCEPTED_IB_FLAGS) != 0u)
      return -EINVAL;
   if (req->num_waits > RADV_DARWIN_PM4_MAX_DEPS ||
       req->num_signals > RADV_DARWIN_PM4_MAX_DEPS)
      return -EINVAL;
   if ((req->num_waits > 0u && !req->waits) || (req->num_signals > 0u && !req->signals))
      return -EINVAL;

   for (uint32_t i = 0u; i < req->num_waits; i++) {
      if (req->waits[i].syncobj_handle == 0u || req->waits[i].flags != 0u)
         return -EINVAL;
      if (out_waits) {
         out_waits[i].handle = req->waits[i].syncobj_handle;
         out_waits[i].flags = 0u;
         out_waits[i].value = req->waits[i].value;
      }
   }

   for (uint32_t i = 0u; i < req->num_signals; i++) {
      if (req->signals[i].syncobj_handle == 0u || req->signals[i].flags != 0u ||
          req->signals[i].value == 0ull)
         return -EINVAL;
      if (out_signals) {
         out_signals[i].handle = req->signals[i].syncobj_handle;
         out_signals[i].flags = 0u;
         out_signals[i].value = req->signals[i].value;
      }
   }

   return 0;
}

/*
 * Normalizes a caller seqno + queue_class to the ring-tagged seqno expected by
 * acd_wait_seqno (preserving Same-VMID UMQ GFX/Compute tags without corrupting
 * them, and rejecting mismatched ring tags fail-closed).
 */
static inline int
radv_darwin_normalize_wait_seqno_v1(uint32_t queue_class, uint64_t seqno, uint64_t *out_tagged)
{
   if (!out_tagged)
      return -EINVAL;
   if (queue_class != RADV_DARWIN_PM4_QUEUE_DEFAULT &&
       queue_class != RADV_DARWIN_PM4_QUEUE_GFX &&
       queue_class != RADV_DARWIN_PM4_QUEUE_COMPUTE)
      return -EINVAL;

   if (seqno == 0ull || seqno == RDNA4N_SEQ_LAST) {
      *out_tagged = seqno;
      return 0;
   }

   if ((seqno & ACD_SEQ_RING_UMQ) != 0ull) {
      if ((seqno & (RDNA4N_SEQ_RING_VCN | RDNA4N_SEQ_RING_SDMA)) != 0ull)
         return -EINVAL;
      const bool umq_comp = (seqno & RDNA4N_SEQ_RING_COMPUTE) != 0ull;
      const uint64_t raw = seqno & ~(ACD_SEQ_RING_UMQ | RDNA4N_SEQ_RING_COMPUTE);
      if (raw == 0ull)
         return -EINVAL;
      if (queue_class == RADV_DARWIN_PM4_QUEUE_GFX && umq_comp)
         return -EINVAL;
      if (queue_class == RADV_DARWIN_PM4_QUEUE_COMPUTE && !umq_comp)
         return -EINVAL;
      *out_tagged = seqno;
      return 0;
   }

   const uint64_t ring_tags =
      seqno & (RDNA4N_SEQ_RING_COMPUTE | RDNA4N_SEQ_RING_VCN | RDNA4N_SEQ_RING_SDMA);
   if (queue_class == RADV_DARWIN_PM4_QUEUE_GFX) {
      if (ring_tags != 0ull)
         return -EINVAL;
      *out_tagged = seqno;
      return 0;
   }
   if (queue_class == RADV_DARWIN_PM4_QUEUE_COMPUTE) {
      if (ring_tags != 0ull && ring_tags != RDNA4N_SEQ_RING_COMPUTE)
         return -EINVAL;
      *out_tagged = seqno | RDNA4N_SEQ_RING_COMPUTE;
      return 0;
   }

   /* DEFAULT: allow GFX (untagged) or COMPUTE-tagged seqnos from submit_compute_pm4_v1. */
   if (ring_tags != 0ull && ring_tags != RDNA4N_SEQ_RING_COMPUTE)
      return -EINVAL;
   *out_tagged = seqno;
   return 0;
}

/* GFX12 SPI_SHADER_PGM_RSRC2_{GS,PS}: USER_SGPR=[1:5], USER_SGPR_MSB=[27:27]. */
static inline uint32_t
radv_darwin_pm4_gfx_rsrc2_user_sgprs(uint32_t rsrc2)
{
   return ((rsrc2 >> 1) & 0x1Fu) | (((rsrc2 >> 27) & 0x1u) << 5);
}

static inline int
radv_darwin_validate_gfx3d_stage_sgprs_v1(const radv_darwin_gfx3d_stage_sgprs_v1 *locs,
                                          uint32_t num_user_sgprs,
                                          bool is_vs,
                                          uint64_t inline_push_constant_mask)
{
   if (!locs || num_user_sgprs > RADV_DARWIN_GFX3D_MAX_USER_SGPRS)
      return -ENOTSUP;
   if (locs->reserved0 != 0u ||
       locs->reserved_loc.sgpr_idx != -1 || locs->reserved_loc.num_sgprs != 0u)
      return -EINVAL;

   /* Single-view only in v1; reject multiview shaders fail-closed. */
   if (locs->view_index.sgpr_idx != -1 || locs->view_index.num_sgprs != 0u)
      return -ENOTSUP;

   if (is_vs) {
      if (locs->ps_state.sgpr_idx != -1 || locs->ps_state.num_sgprs != 0u)
         return -EINVAL;
   } else {
      if (locs->vs_vertex_buffers.sgpr_idx != -1 || locs->vs_vertex_buffers.num_sgprs != 0u ||
          locs->vs_base_vertex_start_instance.sgpr_idx != -1 ||
          locs->vs_base_vertex_start_instance.num_sgprs != 0u ||
          locs->ngg_lds_layout.sgpr_idx != -1 || locs->ngg_lds_layout.num_sgprs != 0u ||
          locs->ngg_state.sgpr_idx != -1 || locs->ngg_state.num_sgprs != 0u)
         return -EINVAL;
   }

   uint32_t max_end = 0u;
   for (uint32_t i = 0u; i < RADV_DARWIN_COMPUTE_MAX_SETS; i++) {
      const bool en = (locs->descriptor_sets_enabled & (1u << i)) != 0u;
      if (en) {
         if (locs->descriptor_sets[i].sgpr_idx < 0 ||
             !radv_darwin_pm4_loc_valid(locs->descriptor_sets[i], num_user_sgprs))
            return -ENOTSUP;
         uint32_t end = radv_darwin_pm4_loc_end(locs->descriptor_sets[i]);
         if (end > max_end)
            max_end = end;
      } else if (locs->descriptor_sets[i].sgpr_idx != -1 || locs->descriptor_sets[i].num_sgprs != 0u) {
         return -EINVAL;
      }
   }

   const radv_darwin_user_sgpr_loc_v1 special[10] = {
      locs->indirect_descriptors,
      locs->push_constants,
      locs->inline_push_constants,
      locs->dynamic_descriptors,
      locs->dynamic_descriptors_offset_addr,
      locs->vs_vertex_buffers,
      locs->vs_base_vertex_start_instance,
      locs->ngg_lds_layout,
      locs->ngg_state,
      locs->ps_state,
   };
   for (uint32_t i = 0u; i < 10u; i++) {
      if (!radv_darwin_pm4_loc_valid(special[i], num_user_sgprs))
         return -ENOTSUP;
      uint32_t end = radv_darwin_pm4_loc_end(special[i]);
      if (end > max_end)
         max_end = end;
   }
   if (max_end > num_user_sgprs)
      return -ENOTSUP;

   if (inline_push_constant_mask != 0ull) {
      const uint32_t n_inline = radv_darwin_pm4_popcount64(inline_push_constant_mask);
      if (locs->inline_push_constants.sgpr_idx < 0 ||
          locs->inline_push_constants.num_sgprs != n_inline)
         return -ENOTSUP;
   }

   return 0;
}

/*
 * Validates an exported GFX12 VS+FS graphics PSO template fail-closed.
 */
static inline int
radv_darwin_validate_gfx3d_pso_v1(const radv_darwin_gfx3d_pso_v1 *pso)
{
   if (!pso)
      return -EINVAL;
   if (pso->abi_version != RADV_DARWIN_GFX3D_PM4_ABI_V1 ||
       pso->struct_size != sizeof(*pso))
      return -EINVAL;
   if ((pso->gc_version >> 16) != 12u)
      return -ENOTSUP;
   if (pso->color_target_count > RADV_DARWIN_GFX3D_MAX_RTS)
      return -ENOTSUP;
   if ((pso->flags & (RADV_DARWIN_GFX3D_F_DUAL_SRC_BLEND |
                      RADV_DARWIN_GFX3D_F_LOGIC_OP |
                      RADV_DARWIN_GFX3D_F_ALPHA_TO_COVERAGE |
                      RADV_DARWIN_GFX3D_F_RASTER_DISCARD)) != 0u)
      return -ENOTSUP;

   if (pso->vs_code_va == 0ull || (pso->vs_code_va & 0xFFull) != 0ull ||
       !radv_darwin_pm4_va_canonical(pso->vs_code_va))
      return -EINVAL;
   if (pso->ps_code_va == 0ull || (pso->ps_code_va & 0xFFull) != 0ull ||
       !radv_darwin_pm4_va_canonical(pso->ps_code_va))
      return -EINVAL;
   if (pso->vs_code_size == 0u || (pso->vs_code_size & 3u) != 0u ||
       pso->ps_code_size == 0u || (pso->ps_code_size & 3u) != 0u)
      return -EINVAL;

   if ((pso->vs_rsrc2 & RADV_DARWIN_GFX12_RSRC2_SCRATCH_EN) != 0u ||
       (pso->ps_rsrc2 & RADV_DARWIN_GFX12_RSRC2_SCRATCH_EN) != 0u)
      return -ENOTSUP;

   const uint32_t vs_rsrc2_sgprs = radv_darwin_pm4_gfx_rsrc2_user_sgprs(pso->vs_rsrc2);
   const uint32_t ps_rsrc2_sgprs = radv_darwin_pm4_gfx_rsrc2_user_sgprs(pso->ps_rsrc2);
   if (pso->vs_num_user_sgprs > RADV_DARWIN_GFX3D_MAX_USER_SGPRS ||
       vs_rsrc2_sgprs > RADV_DARWIN_GFX3D_MAX_USER_SGPRS ||
       pso->vs_num_user_sgprs != vs_rsrc2_sgprs)
      return -ENOTSUP;
   if (pso->ps_num_user_sgprs > RADV_DARWIN_GFX3D_MAX_USER_SGPRS ||
       ps_rsrc2_sgprs > RADV_DARWIN_GFX3D_MAX_USER_SGPRS ||
       pso->ps_num_user_sgprs != ps_rsrc2_sgprs)
      return -ENOTSUP;

   if (pso->ps_num_inputs > RADV_DARWIN_GFX3D_MAX_PS_INPUTS)
      return -ENOTSUP;

   int r = radv_darwin_validate_gfx3d_stage_sgprs_v1(&pso->vs_sgprs, pso->vs_num_user_sgprs, true,
                                                     pso->vs_inline_push_constant_mask);
   if (r != 0)
      return r;
   r = radv_darwin_validate_gfx3d_stage_sgprs_v1(&pso->ps_sgprs, pso->ps_num_user_sgprs, false,
                                                 pso->ps_inline_push_constant_mask);
   if (r != 0)
      return r;

   if ((pso->flags & RADV_DARWIN_GFX3D_F_USES_BASE_INSTANCE) != 0u &&
       (pso->vs_sgprs.vs_base_vertex_start_instance.sgpr_idx < 0 ||
        pso->vs_sgprs.vs_base_vertex_start_instance.num_sgprs < 2u))
      return -ENOTSUP;
   if ((pso->flags & RADV_DARWIN_GFX3D_F_USES_DRAW_ID) != 0u &&
       pso->vs_sgprs.vs_base_vertex_start_instance.sgpr_idx < 0)
      return -ENOTSUP;
   if ((pso->flags & RADV_DARWIN_GFX3D_F_HAS_VERTEX_BUFFERS) != 0u &&
       pso->vs_sgprs.vs_vertex_buffers.sgpr_idx < 0)
      return -ENOTSUP;

   for (uint32_t i = 0u; i < 4u; i++) {
      if (pso->reserved[i] != 0ull)
         return -EINVAL;
   }
   return 0;
}

/*
 * Validates an exported GFX12 color or depth/stencil surface descriptor fail-closed.
 */
static inline int
radv_darwin_validate_surface_desc_v1(const radv_darwin_surface_desc_v1 *surf)
{
   if (!surf)
      return -EINVAL;
   if (surf->abi_version != RADV_DARWIN_SURFACE_PM4_ABI_V1 ||
       surf->struct_size != sizeof(*surf))
      return -EINVAL;
   if ((surf->gc_version >> 16) != 12u)
      return -ENOTSUP;
   if (surf->width == 0u || surf->height == 0u ||
       surf->width > 16384u || surf->height > 16384u)
      return -EINVAL;
   if (surf->samples != 1u || surf->layer_count != 1u)
      return -ENOTSUP;
   if (surf->reserved0 != 0u || surf->reserved_cb != 0u || surf->reserved_ds != 0u)
      return -EINVAL;
   for (uint32_t i = 0u; i < 4u; i++) {
      if (surf->reserved[i] != 0ull)
         return -EINVAL;
   }

   if (surf->kind == RADV_DARWIN_SURFACE_COLOR) {
      if (surf->cb_color_base == 0ull || !radv_darwin_pm4_va_canonical(surf->cb_color_base << 8))
         return -EINVAL;
      if ((surf->flags & (RADV_DARWIN_SURF_F_HAS_HIZ |
                          RADV_DARWIN_SURF_F_HAS_DEPTH |
                          RADV_DARWIN_SURF_F_HAS_STENCIL)) != 0u)
         return -EINVAL;
      return 0;
   }
   if (surf->kind == RADV_DARWIN_SURFACE_DEPTH_STENCIL) {
      const bool has_d = (surf->flags & RADV_DARWIN_SURF_F_HAS_DEPTH) != 0u;
      const bool has_s = (surf->flags & RADV_DARWIN_SURF_F_HAS_STENCIL) != 0u;
      if (!has_d && !has_s)
         return -EINVAL;
      if (has_d && (surf->db_z_base == 0ull || !radv_darwin_pm4_va_canonical(surf->db_z_base << 8)))
         return -EINVAL;
      if (has_s && (surf->db_stencil_base == 0ull || !radv_darwin_pm4_va_canonical(surf->db_stencil_base << 8)))
         return -EINVAL;
      if ((surf->flags & RADV_DARWIN_SURF_F_HAS_HIZ) != 0u &&
          (surf->pa_sc_hiz_info == 0u || surf->pa_sc_hiz_base == 0ull ||
           !radv_darwin_pm4_va_canonical(surf->pa_sc_hiz_base << 8)))
         return -EINVAL;
      return 0;
   }
   return -EINVAL;
}

#ifdef __cplusplus
}
#endif

#endif /* RADV_DARWIN_PM4_VALIDATE_H */
