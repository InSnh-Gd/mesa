/*
 * Copyright © 2026 Garnet Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef AC_NIR_CS_WAVE_POLICY_H
#define AC_NIR_CS_WAVE_POLICY_H

#include <stdbool.h>
#include <stdint.h>

/*
 * Upper bound (bytes) on non-LDS loop scratch variables that trigger
 * GARNET_GFX12_CS_DIVERGENT_WAVE32. Larger >1 KiB private arenas (such as
 * wavefront-sorted path-tracing shading uber-shaders) stay Wave64 on GFX12:
 * Wave64 avoids the Wave32 24-VGPR occupancy cliff (252 vs 240 VGPRs at 192
 * threads/SIMD) and halves SALU/instruction-fetch pressure across coherent
 * shading loops.
 */
#define AC_NIR_CS_DIVERGENT_WAVE32_MAX_SCRATCH_BYTES 1024u

struct ac_nir_cs_wave32_state {
   bool want_wave32;
   bool has_large_non_lds_scratch;
};

static inline void
ac_nir_cs_wave32_observe_loop_var(struct ac_nir_cs_wave32_state *st,
                                  unsigned var_size,
                                  unsigned scratch_threshold,
                                  bool promoted_to_lds,
                                  bool vmem_stack_scratch_wave32,
                                  bool in_vmem_loop)
{
   if (!promoted_to_lds && var_size > AC_NIR_CS_DIVERGENT_WAVE32_MAX_SCRATCH_BYTES) {
      st->has_large_non_lds_scratch = true;
      return;
   }
   if (promoted_to_lds ||
       (var_size > scratch_threshold && var_size <= AC_NIR_CS_DIVERGENT_WAVE32_MAX_SCRATCH_BYTES) ||
       (vmem_stack_scratch_wave32 && in_vmem_loop)) {
      st->want_wave32 = true;
   }
}

static inline bool
ac_nir_cs_wave32_finalize(const struct ac_nir_cs_wave32_state *st)
{
   return st && st->want_wave32 && !st->has_large_non_lds_scratch;
}

static inline unsigned
ac_nir_cs_choose_gfx12_wave_size(bool has_ray_queries,
                                 unsigned rt_wave_size,
                                 unsigned cs_wave_size,
                                 bool divergent_wave32_enabled,
                                 bool subgroup_invariant,
                                 const struct ac_nir_cs_wave32_state *st)
{
   if (has_ray_queries)
      return rt_wave_size;
   if (divergent_wave32_enabled && subgroup_invariant && ac_nir_cs_wave32_finalize(st))
      return 32u;
   return cs_wave_size;
}

#endif /* AC_NIR_CS_WAVE_POLICY_H */
