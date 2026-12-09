/*
 * Copyright © 2018 Valve Corporation
 * Copyright © 2017 Red Hat
 * SPDX-License-Identifier: MIT
 */

#include "vtn_private.h"
#include "GLSL.ext.AMD.h"

bool
vtn_handle_amd_gcn_shader_instruction(struct vtn_builder *b, SpvOp ext_opcode,
                                      const uint32_t *w, unsigned count)
{
   nir_def *def;
   switch ((enum GcnShaderAMD)ext_opcode) {
   case CubeFaceIndexAMD:
      def = nir_channel(&b->nb, nir_cube_amd(&b->nb, vtn_get_nir_ssa(b, w[5])), 3);
      break;
   case CubeFaceCoordAMD: {
      def = nir_cube_amd(&b->nb, vtn_get_nir_ssa(b, w[5]));
      nir_def *st = nir_swizzle(&b->nb, def, (unsigned[]){1, 0}, 2);
      nir_def *invma = nir_frcp(&b->nb, nir_channel(&b->nb, def, 2));
      def = nir_ffma_weak_imm2(&b->nb, st, invma, 0.5);
      break;
   }
   case TimeAMD: {
      def = nir_pack_64_2x32(&b->nb, nir_shader_clock(&b->nb, SCOPE_SUBGROUP));
      break;
   }
   default:
      UNREACHABLE("Invalid opcode");
   }

   vtn_push_nir_ssa(b, w[2], def);

   return true;
}

bool
vtn_handle_amd_shader_ballot_instruction(struct vtn_builder *b, SpvOp ext_opcode,
                                         const uint32_t *w, unsigned count)
{
   unsigned num_args;
   nir_intrinsic_op op;
   switch ((enum ShaderBallotAMD)ext_opcode) {
   case SwizzleInvocationsAMD:
      num_args = 1;
      op = nir_intrinsic_quad_swizzle_amd;
      break;
   case SwizzleInvocationsMaskedAMD:
      num_args = 1;
      op = nir_intrinsic_masked_swizzle_amd;
      break;
   case WriteInvocationAMD:
      num_args = 3;
      op = nir_intrinsic_write_invocation_amd;
      break;
   case MbcntAMD:
      num_args = 1;
      op = nir_intrinsic_mbcnt_amd;
      break;
   default:
      UNREACHABLE("Invalid opcode");
   }

   const struct glsl_type *dest_type = vtn_get_type(b, w[1])->type;
   nir_intrinsic_instr *intrin = nir_intrinsic_instr_create(b->nb.shader, op);
   nir_def_init_for_type(&intrin->instr, &intrin->def, dest_type);
   if (nir_intrinsic_infos[op].src_components[0] == 0)
      intrin->num_components = intrin->def.num_components;

   for (unsigned i = 0; i < num_args; i++)
      intrin->src[i] = nir_src_for_ssa(vtn_get_nir_ssa(b, w[i + 5]));

   if (intrin->intrinsic == nir_intrinsic_quad_swizzle_amd) {
      struct vtn_value *val = vtn_value(b, w[6], vtn_value_type_constant);
      unsigned mask = val->constant->values[0].u32 |
                      val->constant->values[1].u32 << 2 |
                      val->constant->values[2].u32 << 4 |
                      val->constant->values[3].u32 << 6;
      nir_intrinsic_set_swizzle_mask(intrin, mask);

   } else if (intrin->intrinsic == nir_intrinsic_masked_swizzle_amd) {
      struct vtn_value *val = vtn_value(b, w[6], vtn_value_type_constant);
      unsigned mask = val->constant->values[0].u32 |
                      val->constant->values[1].u32 << 5 |
                      val->constant->values[2].u32 << 10;
      nir_intrinsic_set_swizzle_mask(intrin, mask);
   } else if (intrin->intrinsic == nir_intrinsic_mbcnt_amd) {
      /* The v_mbcnt instruction has an additional source that is added to the result.
       * This is exposed by the NIR intrinsic but not by SPIR-V, so we add zero here.
       */
      intrin->src[1] = nir_src_for_ssa(nir_imm_int(&b->nb, 0));
   }

   nir_builder_instr_insert(&b->nb, &intrin->instr);
   vtn_push_nir_ssa(b, w[2], &intrin->def);

   return true;
}

bool
vtn_handle_amd_shader_trinary_minmax_instruction(struct vtn_builder *b, SpvOp ext_opcode,
                                                 const uint32_t *w, unsigned count)
{
   struct nir_builder *nb = &b->nb;

   unsigned num_inputs = count - 5;
   assert(num_inputs == 3);
   nir_def *src[3] = { NULL, };
   for (unsigned i = 0; i < num_inputs; i++)
      src[i] = vtn_get_nir_ssa(b, w[i + 5]);

   /* place constants at src[1-2] for easier constant-folding */
   for (unsigned i = 1; i <= 2; i++) {
      if (nir_src_as_const_value(nir_src_for_ssa(src[0]))) {
         nir_def* tmp = src[i];
         src[i] = src[0];
         src[0] = tmp;
      }
   }
   nir_def *def;
   switch ((enum ShaderTrinaryMinMaxAMD)ext_opcode) {
   case FMin3AMD:
      def = nir_fmin(nb, src[0], nir_fmin(nb, src[1], src[2]));
      break;
   case UMin3AMD:
      def = nir_umin(nb, src[0], nir_umin(nb, src[1], src[2]));
      break;
   case SMin3AMD:
      def = nir_imin(nb, src[0], nir_imin(nb, src[1], src[2]));
      break;
   case FMax3AMD:
      def = nir_fmax(nb, src[0], nir_fmax(nb, src[1], src[2]));
      break;
   case UMax3AMD:
      def = nir_umax(nb, src[0], nir_umax(nb, src[1], src[2]));
      break;
   case SMax3AMD:
      def = nir_imax(nb, src[0], nir_imax(nb, src[1], src[2]));
      break;
   case FMid3AMD:
      def = nir_fmin(nb, nir_fmax(nb, src[0], nir_fmin(nb, src[1], src[2])),
                     nir_fmax(nb, src[1], src[2]));
      break;
   case UMid3AMD:
      def = nir_umin(nb, nir_umax(nb, src[0], nir_umin(nb, src[1], src[2])),
                     nir_umax(nb, src[1], src[2]));
      break;
   case SMid3AMD:
      def = nir_imin(nb, nir_imax(nb, src[0], nir_imin(nb, src[1], src[2])),
                     nir_imax(nb, src[1], src[2]));
      break;
   default:
      UNREACHABLE("unknown opcode\n");
      break;
   }

   vtn_push_nir_ssa(b, w[2], def);

   return true;
}

bool
vtn_handle_amd_shader_explicit_vertex_parameter_instruction(struct vtn_builder *b, SpvOp ext_opcode,
                                                            const uint32_t *w, unsigned count)
{
   nir_intrinsic_op op;
   switch ((enum ShaderExplicitVertexParameterAMD)ext_opcode) {
   case InterpolateAtVertexAMD:
      op = nir_intrinsic_interp_deref_at_vertex;
      break;
   default:
      UNREACHABLE("unknown opcode");
   }

   nir_intrinsic_instr *intrin = nir_intrinsic_instr_create(b->nb.shader, op);

   struct vtn_pointer *ptr =
      vtn_value(b, w[5], vtn_value_type_pointer)->pointer;
   nir_deref_instr *deref = vtn_pointer_to_deref(b, ptr);

   /* If the value we are interpolating has an index into a vector then
    * interpolate the vector and index the result of that instead. This is
    * necessary because the index will get generated as a series of nir_bcsel
    * instructions so it would no longer be an input variable.
    */
   const bool vec_array_deref = deref->deref_type == nir_deref_type_array &&
      glsl_type_is_vector(nir_deref_instr_parent(deref)->type);

   nir_deref_instr *vec_deref = NULL;
   if (vec_array_deref) {
      vec_deref = deref;
      deref = nir_deref_instr_parent(deref);
   }
   intrin->src[0] = nir_src_for_ssa(&deref->def);
   intrin->src[1] = nir_src_for_ssa(vtn_get_nir_ssa(b, w[6]));

   intrin->num_components = glsl_get_vector_elements(deref->type);
   nir_def_init(&intrin->instr, &intrin->def,
                glsl_get_vector_elements(deref->type),
                glsl_get_bit_size(deref->type));

   nir_builder_instr_insert(&b->nb, &intrin->instr);

   nir_def *def;
   if (vec_array_deref) {
      assert(vec_deref);
      def = nir_vector_extract(&b->nb, &intrin->def,
                               vec_deref->arr.index.ssa);
   } else {
      def = &intrin->def;
   }
   vtn_push_nir_ssa(b, w[2], def);

   return true;
}

/* SPV_GARNET_rdna4_swmmac:
 *   %res = OpExtInst %ResType %set <op 0..10> %A %B %idx %C [%flags_const]
 *
 * Opcodes 0..10 map 1:1 to GFX12 VOP3P 0x50..0x5a (v_swmmac_*).
 * Flags bitmask:
 *   bit 0 (0x1): index_key (0 = idx[15:0], 1 = idx[31:16]; illegal on Wave32 op 6)
 *   bit 1 (0x2): a_signed  (integer ops 4..6 only -> neg_lo[0])
 *   bit 2 (0x4): b_signed  (integer ops 4..6 only -> neg_lo[1])
 *   bit 3 (0x8): clamp     (integer ops 4..6 only -> saturating i32)
 */
bool
vtn_handle_garnet_rdna4_swmmac_instruction(struct vtn_builder *b, SpvOp ext_opcode,
                                           const uint32_t *w, unsigned count)
{
   static const struct {
      uint8_t w32_d, w32_a, w32_b;
      uint8_t w64_d, w64_a, w64_b;
      bool is_int;
   } swmmac_specs[11] = {
      /* 0: f32_16x16x32_f16     */ {8, 4, 8, 4, 2, 4, false},
      /* 1: f32_16x16x32_bf16    */ {8, 4, 8, 4, 2, 4, false},
      /* 2: f16_16x16x32_f16     */ {4, 4, 8, 2, 2, 4, false},
      /* 3: bf16_16x16x32_bf16   */ {4, 4, 8, 2, 2, 4, false},
      /* 4: i32_16x16x32_iu8     */ {8, 2, 4, 4, 1, 2, true},
      /* 5: i32_16x16x32_iu4     */ {8, 1, 2, 4, 1, 1, true},
      /* 6: i32_16x16x64_iu4     */ {8, 2, 4, 4, 1, 2, true},
      /* 7: f32_16x16x32_fp8_fp8 */ {8, 2, 4, 4, 1, 2, false},
      /* 8: f32_16x16x32_fp8_bf8 */ {8, 2, 4, 4, 1, 2, false},
      /* 9: f32_16x16x32_bf8_fp8 */ {8, 2, 4, 4, 1, 2, false},
      /* 10: f32_16x16x32_bf8_bf8*/ {8, 2, 4, 4, 1, 2, false},
   };

   const uint32_t op = (uint32_t)ext_opcode;
   vtn_fail_if(op >= ARRAY_SIZE(swmmac_specs),
               "SPV_GARNET_rdna4_swmmac: invalid opcode %u (expected 0..10)", op);
   vtn_fail_if(count != 9 && count != 10,
               "SPV_GARNET_rdna4_swmmac: expected 4 or 5 operands (A, B, idx, C[, flags])");

   const uint32_t flags = count == 10 ? vtn_constant_uint(b, w[9]) : 0u;
   const uint32_t allowed_flags = swmmac_specs[op].is_int ? 0xfu : 0x1u;
   vtn_fail_if(flags & ~allowed_flags,
               "SPV_GARNET_rdna4_swmmac: invalid flags 0x%x for opcode %u", flags, op);

   const struct glsl_type *dest_type = vtn_get_type(b, w[1])->type;
   vtn_fail_if(!glsl_type_is_vector_or_scalar(dest_type) || glsl_get_bit_size(dest_type) != 32,
               "SPV_GARNET_rdna4_swmmac: result type must be a 32-bit vector");

   nir_def *a = vtn_get_nir_ssa(b, w[5]);
   nir_def *b_src = vtn_get_nir_ssa(b, w[6]);
   nir_def *idx = vtn_get_nir_ssa(b, w[7]);
   nir_def *c = vtn_get_nir_ssa(b, w[8]);

   vtn_fail_if(a->bit_size != 32 || b_src->bit_size != 32 ||
               idx->bit_size != 32 || c->bit_size != 32,
               "SPV_GARNET_rdna4_swmmac: all operands must have 32-bit components");
   vtn_fail_if(idx->num_components != 1,
               "SPV_GARNET_rdna4_swmmac: idx operand must be a 32-bit scalar");

   const unsigned d_comps = glsl_get_vector_elements(dest_type);
   vtn_fail_if(c->num_components != d_comps,
               "SPV_GARNET_rdna4_swmmac: C operand component count must match result");

   const bool match_w32 = d_comps == swmmac_specs[op].w32_d &&
                          a->num_components == swmmac_specs[op].w32_a &&
                          b_src->num_components == swmmac_specs[op].w32_b;
   const bool match_w64 = d_comps == swmmac_specs[op].w64_d &&
                          a->num_components == swmmac_specs[op].w64_a &&
                          b_src->num_components == swmmac_specs[op].w64_b;
   vtn_fail_if(!match_w32 && !match_w64,
               "SPV_GARNET_rdna4_swmmac: operand counts (%u,%u,%u) do not match Wave32 or Wave64 layout for op %u",
               d_comps, a->num_components, b_src->num_components, op);
   const uint8_t op_wave_size = match_w32 ? 32 : 64;
   vtn_fail_if(b->swmmac_wave_size && b->swmmac_wave_size != op_wave_size,
               "SPV_GARNET_rdna4_swmmac: cannot mix Wave32 and Wave64 layouts in one shader");
   b->swmmac_wave_size = op_wave_size;
   vtn_fail_if(match_w32 && op == 6 && (flags & 0x1u),
               "SPV_GARNET_rdna4_swmmac: index_key:1 is illegal for Wave32 v_swmmac_i32_16x16x64_iu4");

   nir_intrinsic_instr *intrin = nir_intrinsic_instr_create(b->nb.shader, nir_intrinsic_swmmac_amd);
   intrin->num_components = d_comps;
   nir_def_init(&intrin->instr, &intrin->def, d_comps, 32);
   intrin->src[0] = nir_src_for_ssa(a);
   intrin->src[1] = nir_src_for_ssa(b_src);
   intrin->src[2] = nir_src_for_ssa(idx);
   intrin->src[3] = nir_src_for_ssa(c);
   nir_intrinsic_set_base(intrin, op);
   nir_intrinsic_set_flags(intrin, flags);

   nir_builder_instr_insert(&b->nb, &intrin->instr);
   vtn_push_nir_ssa(b, w[2], &intrin->def);

   return true;
}
