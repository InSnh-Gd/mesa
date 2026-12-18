/*
 * Copyright © 2016 Red Hat.
 * Copyright © 2016 Bas Nieuwenhuizen
 * Copyright © 2026 Garnet Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <limits.h>

#include "ac_gpu_info.h"
#include "ac_nir.h"
#include "ac_shader_util.h"
#include "nir.h"
#include "util/macros.h"

unsigned
ac_nir_swmmac_required_wave_size(const nir_shader *nir)
{
   unsigned wave_size = 0;

   nir_foreach_function_impl (impl, nir) {
      nir_foreach_block (block, impl) {
         nir_foreach_instr (instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            const nir_intrinsic_instr *intrin = nir_instr_as_intrinsic(instr);
            if (intrin->intrinsic != nir_intrinsic_swmmac_amd)
               continue;
            const unsigned op = nir_intrinsic_base(intrin);
            const unsigned w32_d = (op == 2 || op == 3) ? 4 : 8;
            const unsigned req = intrin->def.num_components == w32_d ? 32 : 64;
            if (wave_size && wave_size != req)
               return UINT_MAX;
            wave_size = req;
         }
      }
   }

   return wave_size;
}

bool
ac_nir_cs_is_subgroup_invariant(const nir_shader *nir)
{
   if (nir->info.uses_wide_subgroup_intrinsics || nir->info.cs.has_cooperative_matrix ||
       ac_nir_swmmac_required_wave_size(nir) != 0)
      return false;

   static const gl_system_value subgroup_sysvals[] = {
      SYSTEM_VALUE_SUBGROUP_SIZE,     SYSTEM_VALUE_SUBGROUP_INVOCATION, SYSTEM_VALUE_SUBGROUP_ID,
      SYSTEM_VALUE_NUM_SUBGROUPS,     SYSTEM_VALUE_SUBGROUP_EQ_MASK,    SYSTEM_VALUE_SUBGROUP_GE_MASK,
      SYSTEM_VALUE_SUBGROUP_GT_MASK,  SYSTEM_VALUE_SUBGROUP_LE_MASK,    SYSTEM_VALUE_SUBGROUP_LT_MASK,
   };
   for (unsigned i = 0; i < ARRAY_SIZE(subgroup_sysvals); i++) {
      if (BITSET_TEST(nir->info.system_values_read, subgroup_sysvals[i]))
         return false;
   }

   /* Before nir_lower_system_values(), subgroup builtins may still exist as nir_var_system_value vars. */
   nir_foreach_variable_with_modes (var, nir, nir_var_system_value) {
      for (unsigned i = 0; i < ARRAY_SIZE(subgroup_sysvals); i++) {
         if (var->data.location == (int)subgroup_sysvals[i])
            return false;
      }
   }

   return true;
}

unsigned
ac_nir_choose_subgroup_size(nir_shader *nir, const ac_nir_subgroup_size_options *opts)
{
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

   unsigned swmmac_wave_size = 0;
   if (opts->ac->gfx_level == GFX12 && nir->info.stage == MESA_SHADER_COMPUTE)
      swmmac_wave_size = ac_nir_swmmac_required_wave_size(nir);

   unsigned wave_size;

   if (nir->info.min_subgroup_size != 0 && nir->info.min_subgroup_size == nir->info.max_subgroup_size) {
      wave_size = nir->info.min_subgroup_size;
   } else if (swmmac_wave_size == 32 || swmmac_wave_size == 64) {
      wave_size = swmmac_wave_size;
   } else if (mesa_shader_stage_uses_workgroup(nir->info.stage)) {
      const unsigned local_size =
         nir->info.workgroup_size[0] * nir->info.workgroup_size[1] * nir->info.workgroup_size[2];

      unsigned default_wave_size;
      if (nir->info.ray_queries)
         default_wave_size = opts->rt_wave_size;
      else if (nir->info.stage == MESA_SHADER_MESH)
         default_wave_size = opts->ge_wave_size;
      else if (opts->ac->gfx_level >= GFX12 && nir->info.stage == MESA_SHADER_COMPUTE &&
               opts->gfx12_cs_divergent_wave32 && ac_nir_cs_is_subgroup_invariant(nir)) {
         const ac_nir_cs_indirect_derefs_options indirect_opts = {
            .scratch_threshold = 256,
            .max_lds_bytes = MIN2(ac_get_max_lds_size_per_wg(opts->ac->gfx_level, MESA_SHADER_COMPUTE, false), 32768u),
            .promote_to_lds = opts->gfx12_cs_private_stack_opt,
         };
         default_wave_size = ac_nir_cs_should_use_divergent_wave32(nir, opts->ac, &indirect_opts)
                                ? 32
                                : opts->cs_wave_size;
      } else
         default_wave_size = opts->cs_wave_size;

      const unsigned full_subgroup_align = opts->default_subgroup_size ? opts->default_subgroup_size : 64;
      const bool require_full_subgroups =
         (default_wave_size == 32 &&
          (nir->info.uses_wide_subgroup_intrinsics ||
           (nir->info.stage == MESA_SHADER_COMPUTE && nir->info.cs.has_cooperative_matrix)) &&
          local_size > 0 && local_size % full_subgroup_align == 0);

      /* Use wave32 for known small workgroups; variable workgroup sizes stay on default_wave_size. */
      if (!nir->info.workgroup_size_variable && local_size > 0 && local_size <= 32)
         wave_size = 32;
      else if (require_full_subgroups)
         wave_size = 64;
      else
         wave_size = default_wave_size;
   } else if (nir->info.stage == MESA_SHADER_GEOMETRY &&
              (opts->ac->gfx_level >= GFX10 && opts->ac->gfx_level <= GFX10_3)) {
      /* Legacy GS doesn't support wave32. */
      wave_size = 64;
   } else if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      if (nir->info.ray_queries)
         wave_size = opts->rt_wave_size;
      else
         wave_size = opts->ps_wave_size;
   } else if (mesa_shader_stage_is_rt(nir->info.stage)) {
      wave_size = opts->rt_wave_size;
   } else {
      wave_size = opts->ge_wave_size;
   }

   if (nir->info.api_subgroup_size == 0) {
      /* Report real wave_size for allow_varying. */
      nir->info.api_subgroup_size = wave_size;
   }

   nir->info.max_subgroup_size = wave_size;

   /* We might still decide to use ngg later. */
   if (nir->info.stage == MESA_SHADER_GEOMETRY)
      nir->info.min_subgroup_size = opts->ge_wave_size;
   else
      nir->info.min_subgroup_size = wave_size;

   return wave_size;
}
