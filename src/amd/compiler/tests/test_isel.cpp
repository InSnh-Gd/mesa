/*
 * Copyright © 2020 Valve Corporation
 *
 * SPDX-License-Identifier: MIT
 */
#include "nir_builder.h"

#include <llvm/Config/llvm-config.h>

#include "helpers.h"
#include "test_isel-spirv.h"

using namespace aco;

BEGIN_TEST(isel.interp.simple)
   QoShaderModuleCreateInfo vs = qoShaderModuleCreateInfoGLSL(VERTEX,
      layout(location = 0) in vec4 in_color;
      layout(location = 0) out vec4 out_color;
      void main() { out_color = in_color;
      }
   );
   QoShaderModuleCreateInfo fs = qoShaderModuleCreateInfoGLSL(FRAGMENT,
      layout(location = 0) in vec4 in_color;
      layout(location = 0) out vec4 out_color;
      void main() {
         //>> v1: %a_tmp = v_interp_p1_f32 %bx, %pm:m0 attr0.w
         //! v1: %a = v_interp_p2_f32 %by, %pm:m0, (kill)%a_tmp attr0.w
         //! v1: %r_tmp = v_interp_p1_f32 %bx, %pm:m0 attr0.x
         //! v1: %r = v_interp_p2_f32 %by, %pm:m0, (kill)%r_tmp attr0.x
         //! v1: %g_tmp = v_interp_p1_f32 %bx, %pm:m0 attr0.y
         //! v1: %g = v_interp_p2_f32 %by, %pm:m0, (kill)%g_tmp attr0.y
         //! v1: %b_tmp = v_interp_p1_f32 (kill)%bx, %pm:m0 attr0.z
         //! v1: %b = v_interp_p2_f32 (kill)%by, (kill)%pm:m0, (kill)%b_tmp attr0.z
         //! exp (kill)%r, (kill)%g, (kill)%b, (kill)%a mrt0
         out_color = in_color;
      }
   );

   PipelineBuilder pbld(get_vk_device(GFX9));
   pbld.add_vsfs(vs, fs);
   pbld.print_ir(VK_SHADER_STAGE_FRAGMENT_BIT, "ACO IR");
END_TEST

BEGIN_TEST(isel.compute.simple)
   for (unsigned i = GFX7; i <= GFX8; i++) {
      if (!set_variant((amd_gfx_level)i))
         continue;

      QoShaderModuleCreateInfo cs = qoShaderModuleCreateInfoGLSL(COMPUTE,
         layout(local_size_x=1) in;
         layout(binding=0) buffer Buf {
            uint res;
         };
         void main() {
            //>> v1: %data = p_parallelcopy 42
            //! buffer_store_dword (kill)%_, v1: undef, 0, (kill)%data storage:buffer
            res = 42;
         }
      );

      PipelineBuilder pbld(get_vk_device((amd_gfx_level)i));
      pbld.add_cs(cs);
      pbld.print_ir(VK_SHADER_STAGE_COMPUTE_BIT, "ACO IR", true);
   }
END_TEST

BEGIN_TEST(isel.gs.no_outputs)
   for (unsigned i = GFX8; i <= GFX10; i++) {
      if (!set_variant((amd_gfx_level)i))
         continue;

      QoShaderModuleCreateInfo vs = qoShaderModuleCreateInfoGLSL(VERTEX,
         void main() {}
      );

      QoShaderModuleCreateInfo gs = qoShaderModuleCreateInfoGLSL(GEOMETRY,
         layout(points) in;
         layout(points, max_vertices = 1) out;

         void main() {
            EmitVertex();
            EndPrimitive();
         }
      );

      PipelineBuilder pbld(get_vk_device((amd_gfx_level)i));
      pbld.add_stage(VK_SHADER_STAGE_VERTEX_BIT, vs);
      pbld.add_stage(VK_SHADER_STAGE_GEOMETRY_BIT, gs);
      pbld.create_pipeline();

      //! success
      fprintf(output, "success\n");
   }
END_TEST

BEGIN_TEST(isel.gs.no_verts)
   for (unsigned i = GFX8; i <= GFX10; i++) {
      if (!set_variant((amd_gfx_level)i))
         continue;

      QoShaderModuleCreateInfo vs = qoShaderModuleCreateInfoGLSL(VERTEX,
         void main() {}
      );

      QoShaderModuleCreateInfo gs =
         qoShaderModuleCreateInfoGLSL(GEOMETRY,
         layout(points) in;
         layout(points, max_vertices = 0) out;

         void main() {}
      );

      PipelineBuilder pbld(get_vk_device((amd_gfx_level)i));
      pbld.add_stage(VK_SHADER_STAGE_VERTEX_BIT, vs);
      pbld.add_stage(VK_SHADER_STAGE_GEOMETRY_BIT, gs);
      pbld.create_pipeline();

      //! success
      fprintf(output, "success\n");
   }
END_TEST

BEGIN_TEST(isel.sparse.clause)
   for (unsigned i = GFX10_3; i <= GFX10_3; i++) {
      if (!set_variant((amd_gfx_level)i))
         continue;

      QoShaderModuleCreateInfo cs = qoShaderModuleCreateInfoGLSL(COMPUTE,
         QO_EXTENSION GL_ARB_sparse_texture2 : require
         layout(local_size_x=1) in;
         layout(binding=0) uniform sampler2D tex;
         layout(binding=1) buffer Buf {
            vec4 res[4];
            uint code[4];
         };
         void main() {
            //>> v5: (noCSE)%zero0 = p_create_vector 0, 0, 0, 0, 0
            //>> v5: %_ = image_sample_lz_o %_, %_, (kill)%zero0, (kill)%_, %_ dmask:xyzw 2d tfe a16
            //>> v5: (noCSE)%zero1 = p_create_vector 0, 0, 0, 0, 0
            //>> v5: %_ = image_sample_lz_o %_, %_, (kill)%zero1, (kill)%_, %_ dmask:xyzw 2d tfe a16
            //>> v5: (noCSE)%zero2 = p_create_vector 0, 0, 0, 0, 0
            //>> v5: %_ = image_sample_lz_o %_, %_, (kill)%zero2, (kill)%_, %_ dmask:xyzw 2d tfe a16
            //>> v5: (noCSE)%zero3 = p_create_vector 0, 0, 0, 0, 0
            //>> v5: %_ = image_sample_lz_o (kill)%_, (kill)%_, (kill)%zero3, (kill)%_, (kill)%_ dmask:xyzw 2d tfe a16
            //>> s_clause 0x3
            //! image_sample_lz_o v[#_:#_], v[#_:#_], @s256(img), @s128(samp) dmask:0xf dim:SQ_RSRC_IMG_2D a16 tfe
            //! image_sample_lz_o v[#_:#_], [v#_, v#_], @s256(img), @s128(samp) dmask:0xf dim:SQ_RSRC_IMG_2D a16 tfe
            //! image_sample_lz_o v[#_:#_], [v#_, v#_], @s256(img), @s128(samp) dmask:0xf dim:SQ_RSRC_IMG_2D a16 tfe
            //! image_sample_lz_o v[#_:#_], [v#_, v#_], @s256(img), @s128(samp) dmask:0xf dim:SQ_RSRC_IMG_2D a16 tfe
            code[0] = sparseTextureLodOffsetARB(tex, vec2(0.5), 0, ivec2(1, 0), res[0]);
            code[1] = sparseTextureLodOffsetARB(tex, vec2(0.5), 0, ivec2(2, 0), res[1]);
            code[2] = sparseTextureLodOffsetARB(tex, vec2(0.5), 0, ivec2(3, 0), res[2]);
            code[3] = sparseTextureLodOffsetARB(tex, vec2(0.5), 0, ivec2(4, 0), res[3]);
         }
      );

      PipelineBuilder pbld(get_vk_device((amd_gfx_level)i));
      pbld.add_cs(cs);
      pbld.print_ir(VK_SHADER_STAGE_COMPUTE_BIT, "ACO IR", true);
      pbld.print_ir(VK_SHADER_STAGE_COMPUTE_BIT, "Assembly", true);
   }
END_TEST

BEGIN_TEST(isel.image_buffer.coherent_load)
   QoShaderModuleCreateInfo cs = qoShaderModuleCreateInfoGLSL(COMPUTE,
      layout(local_size_x=1) in;
      layout(binding=0, r32f) coherent uniform imageBuffer img;
      void main() {
         //>> v1: %_ = buffer_load_format_x %_, (kill)%_, 0 idxen glc storage:image
         imageStore(img, 0, imageLoad(img, 1));
      }
   );

   PipelineBuilder pbld(get_vk_device(GFX11));
   pbld.add_cs(cs);
   pbld.print_ir(VK_SHADER_STAGE_COMPUTE_BIT, "ACO IR");
END_TEST

BEGIN_TEST(isel.image_buffer.volatile_load)
   QoShaderModuleCreateInfo cs = qoShaderModuleCreateInfoGLSL(COMPUTE,
      layout(local_size_x=1) in;
      layout(binding=0, r32f) volatile uniform imageBuffer img;
      void main() {
         //>> v1: %_ = buffer_load_format_x %_, (kill)%_, 0 idxen glc storage:image semantics:volatile
         imageStore(img, 0, imageLoad(img, 1));
      }
   );

   PipelineBuilder pbld(get_vk_device(GFX11));
   pbld.add_cs(cs);
   pbld.print_ir(VK_SHADER_STAGE_COMPUTE_BIT, "ACO IR");
END_TEST

BEGIN_TEST(isel.discard_early_exit.mrtz)
   QoShaderModuleCreateInfo vs = qoShaderModuleCreateInfoGLSL(VERTEX,
      void main() {}
   );
   QoShaderModuleCreateInfo fs = qoShaderModuleCreateInfoGLSL(FRAGMENT,
      void main() {
         if (gl_FragCoord.w > 0.5)
            discard;
         gl_FragDepth = 1.0 / gl_FragCoord.z;
      }
   );

   //! mrtz: @match_func(mrtz)
   fprintf(output, "mrtz: mrtz%s\n", LLVM_VERSION_MAJOR >= 23 ? "," : "");

   /* On GFX11, the discard early exit must use mrtz if the shader exports only depth. */
   //>> exp @mrtz v#_, off, off, off done   ; $_ $_
   //! s_endpgm                             ; $_
   //! BB1:
   //! exp @mrtz off, off, off, off done    ; $_ $_
   //! s_endpgm                             ; $_

   PipelineBuilder pbld(get_vk_device(GFX11));
   pbld.ds_output = VK_FORMAT_D32_SFLOAT;
   pbld.add_vsfs(vs, fs);
   pbld.print_ir(VK_SHADER_STAGE_FRAGMENT_BIT, "Assembly");
END_TEST

BEGIN_TEST(isel.discard_early_exit.mrt0)
   QoShaderModuleCreateInfo vs = qoShaderModuleCreateInfoGLSL(VERTEX,
      void main() {}
   );
   QoShaderModuleCreateInfo fs = qoShaderModuleCreateInfoGLSL(FRAGMENT,
      layout(location = 0) out vec4 out_color;
      void main() {
         if (gl_FragCoord.w > 0.5)
            discard;
         out_color = vec4(1.0 / gl_FragCoord.z);
      }
   );

   //! mrt0: @match_func(mrt0)
   fprintf(output, "mrt0: mrt0%s\n", LLVM_VERSION_MAJOR >= 23 ? "," : "");

   /* On GFX11, the discard early exit must use mrt0 if the shader exports color. */
   //>> exp @mrt0 v#x, v#x, v#x, v#x done   ; $_ $_
   //! s_endpgm                             ; $_
   //! BB1:
   //! exp @mrt0 off, off, off, off done    ; $_ $_
   //! s_endpgm                             ; $_

   PipelineBuilder pbld(get_vk_device(GFX11));
   pbld.add_vsfs(vs, fs);
   pbld.print_ir(VK_SHADER_STAGE_FRAGMENT_BIT, "Assembly");
END_TEST

BEGIN_TEST(isel.s_bfe_mask_bits)
   QoShaderModuleCreateInfo cs = qoShaderModuleCreateInfoGLSL(COMPUTE,
      layout(local_size_x=1) in;
      layout(binding=0) buffer Buf {
         int res;
      };
      void main() {
         //>> s1: %bits, s1: (kill)%_:scc = s_and_b32 (kill)%_, 31
         //! s1: %src1 = s_pack_ll_b32_b16 0, (kill)%bits
         //! s1: %_, s1: (kill)%_:scc = s_bfe_i32 0xdeadbeef, (kill)%src1
         res = bitfieldExtract(0xdeadbeef, 0, res & 0x1f);
      }
   );

   PipelineBuilder pbld(get_vk_device(GFX10_3));
   pbld.add_cs(cs);
   pbld.print_ir(VK_SHADER_STAGE_COMPUTE_BIT, "ACO IR", true);
END_TEST

/**
 * Test that deeply nested control flow doesn't crash the compiler.
 * Each level checks if a divergent value is greater than the depth level.
 */
#if 0
BEGIN_TEST(isel.cf.deep_traversal)
   if (!setup_nir_cs(GFX11))
      return;

   nir_def *input = nir_unit_test_divergent_input(nb, 1, 32, .base = 0);

   auto depth = 10000;

   for (int i = 0; i < depth; i++) {
      nir_def *threshold = nir_imm_int(nb, i);
      nir_def *cond = nir_ilt(nb, threshold, input);
      nir_push_if(nb, cond);
   }

   nir_def *val = nir_imm_int(nb, 0);
   nir_unit_test_output(nb, val, .base = 2);

   for (int i = 0; i < depth; i++) {
      nir_pop_if(nb, NULL);
   }

   finish_isel_test();

   //>> s_endpgm
END_TEST
#endif

/**
 * loop {
 *   if (uniform) {
 *     break;
 *   } else {
 *     break;
 *   }
 *   // unreachable continue
 * }
 */
BEGIN_TEST(isel.cf.unreachable_continue.uniform_break)
   if (!setup_nir_cs(GFX11))
      return;

   //>> s1: %init0 = p_unit_test 0
   //>> v1: %init1 = p_unit_test 1
   nir_def* init0 = nir_unit_test_uniform_input(nb, 1, 32, .base = 0);
   nir_def* init1 = nir_unit_test_divergent_input(nb, 1, 32, .base = 1);
   nir_phi_instr* phi[2];

   nir_loop* loop = nir_push_loop(nb);
   {
      //>> BB1
      //! /* logical preds: BB0, / linear preds: BB0, / kind: uniform, loop-header, */
      //! v1: %_ = p_phi %init1
      //! s1: %_ = p_linear_phi %init0
      phi[0] = nir_phi_instr_create(nb->shader);
      phi[1] = nir_phi_instr_create(nb->shader);
      nir_def_init(&phi[0]->instr, &phi[0]->def, 1, 32);
      nir_def_init(&phi[1]->instr, &phi[1]->def, 1, 32);
      nir_phi_instr_add_src(phi[0], nir_def_block(init0), init0);
      nir_phi_instr_add_src(phi[1], nir_def_block(init1), init1);

      nir_push_if(nb, nir_unit_test_uniform_input(nb, 1, 1, .base = 4));
      {
         //>> BB2
         //! /* logical preds: BB1, / linear preds: BB1, / kind: uniform, break, */
         nir_jump(nb, nir_jump_break);
      }
      nir_push_else(nb, NULL);
      {
         /* The contents of this branch is moved to the merge block. */
         //>> BB3
         //! /* logical preds: BB1, / linear preds: BB1, / kind: uniform, break, */
         //! p_logical_start
         //! s1: %_ = p_unit_test 5
         //! p_logical_end
         nir_unit_test_uniform_input(nb, 1, 32, .base = 5);
         nir_jump(nb, nir_jump_break);
      }
      nir_pop_if(nb, NULL);

      nir_def* cont0 = nir_unit_test_uniform_input(nb, 1, 32, .base = 2);
      nir_def* cont1 = nir_unit_test_divergent_input(nb, 1, 32, .base = 3);

      nir_phi_instr_add_src(phi[0], nir_loop_last_block(loop), cont0);
      nir_phi_instr_add_src(phi[1], nir_loop_last_block(loop), cont1);
   }
   nir_pop_loop(nb, NULL);

   nb->cursor = nir_after_phis(nir_loop_first_block(loop));
   nir_builder_instr_insert(nb, &phi[0]->instr);
   nir_builder_instr_insert(nb, &phi[1]->instr);
   nir_unit_test_output(nb, &phi[0]->def);
   nir_unit_test_output(nb, &phi[1]->def);

   finish_isel_test();
END_TEST

/**
 * loop {
 *   if (divergent) {
 *     break;
 *   } else {
 *     break;
 *   }
 *   // unreachable continue
 * }
 */
BEGIN_TEST(isel.cf.unreachable_continue.divergent_break)
   if (!setup_nir_cs(GFX11))
      return;

   //>> s1: %init0 = p_unit_test 0
   //>> v1: %init1 = p_unit_test 1
   nir_def* init0 = nir_unit_test_uniform_input(nb, 1, 32, .base = 0);
   nir_def* init1 = nir_unit_test_divergent_input(nb, 1, 32, .base = 1);
   nir_phi_instr* phi[2];

   nir_loop* loop = nir_push_loop(nb);
   {
      //>> BB1
      //! /* logical preds: BB0, / linear preds: BB0, / kind: loop-header, branch, */
      //! v1: %_ = p_phi %init1
      //! s1: %_ = p_linear_phi %init0
      phi[0] = nir_phi_instr_create(nb->shader);
      phi[1] = nir_phi_instr_create(nb->shader);
      nir_def_init(&phi[0]->instr, &phi[0]->def, 1, 32);
      nir_def_init(&phi[1]->instr, &phi[1]->def, 1, 32);
      nir_phi_instr_add_src(phi[0], nir_def_block(init0), init0);
      nir_phi_instr_add_src(phi[1], nir_def_block(init1), init1);

      nir_push_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 4));
      {
         //>> BB2
         //! /* logical preds: BB1, / linear preds: BB1, / kind: break, */
         nir_jump(nb, nir_jump_break);
      }
      nir_push_else(nb, NULL);
      {
         /* The contents of this branch is moved to the merge block. */
         //>> BB6
         //! /* logical preds: BB1, / linear preds: BB4, BB5, / kind: uniform, break, merge, */
         //! p_logical_start
         //! s1: %_ = p_unit_test 5
         //! p_logical_end
         nir_unit_test_uniform_input(nb, 1, 32, .base = 5);
         nir_jump(nb, nir_jump_break);
      }
      nir_pop_if(nb, NULL);

      nir_def* cont0 = nir_unit_test_uniform_input(nb, 1, 32, .base = 2);
      nir_def* cont1 = nir_unit_test_divergent_input(nb, 1, 32, .base = 3);

      nir_phi_instr_add_src(phi[0], nir_loop_last_block(loop), cont0);
      nir_phi_instr_add_src(phi[1], nir_loop_last_block(loop), cont1);
   }
   nir_pop_loop(nb, NULL);

   nb->cursor = nir_after_phis(nir_loop_first_block(loop));
   nir_builder_instr_insert(nb, &phi[0]->instr);
   nir_builder_instr_insert(nb, &phi[1]->instr);
   nir_unit_test_output(nb, &phi[0]->def);
   nir_unit_test_output(nb, &phi[1]->def);

   finish_isel_test();
END_TEST

/**
 * loop {
 *   if (uniform) {
 *     continue;
 *   } else {
 *     continue;
 *   }
 *   // unreachable block
 *   break;
 * }
 *
 * after nir_lower_continue_constructs() and sanitize_if():
 *
 * loop {
 *   if (uniform) {
 *     cont = true;
 *   } else {
 *     cont = true;
 *   }
 *   if (false) {
 *     break;
 *   }
 * }
 */
BEGIN_TEST(isel.cf.unreachable_break.uniform_continue)
   if (!setup_nir_cs(GFX11))
      return;

   nir_def* val0;
   nir_def* val1;

   /* These are undefs. */
   //>> s3: %val1 = p_create_vector 0, 0, 0
   //>> s1: %val0 = p_parallelcopy 0

   nir_loop* loop = nir_push_loop(nb);
   nir_loop_add_continue_construct(loop);
   {
      //>> BB1
      //! /* logical preds: BB0, BB6, / linear preds: BB0, BB6, / kind: uniform, loop-header, */
      nir_push_if(nb, nir_unit_test_uniform_input(nb, 1, 1, .base = 2));
      {
         //>> BB2
         //! /* logical preds: BB1, / linear preds: BB1, / kind: uniform, */
         nir_jump(nb, nir_jump_continue);
      }
      nir_push_else(nb, NULL);
      {
         //>> BB3
         //! /* logical preds: BB1, / linear preds: BB1, / kind: uniform, */
         //! p_logical_start
         //! s1: %_ = p_unit_test 5
         nir_unit_test_uniform_input(nb, 1, 32, .base = 5);
         nir_jump(nb, nir_jump_continue);
      }
      nir_pop_if(nb, NULL);
      /* The unreachable break is removed when lowering the continues. However,
       * a dummy break is inserted, so that the loop has an exit.
       */
      //>> BB4
      //! /* logical preds: BB2, BB3, / linear preds: BB2, BB3, / kind: uniform, */
      //! p_logical_start
      //! s2: %zero = p_parallelcopy 0
      //! s2: %_, s1: %cond:scc = s_and_b64 %zero, %0:exec
      //! p_logical_end
      //! p_cbranch_z %cond:scc
      //! BB5
      //! /* logical preds: BB4, / linear preds: BB4, / kind: uniform, break, */
      //>> BB6
      //! /* logical preds: BB4, / linear preds: BB4, / kind: uniform, */
      val0 = nir_imm_zero(nb, 1, 32);
      val1 = nir_load_local_invocation_id(nb);

      nir_jump(nb, nir_jump_break);
   }
   nir_pop_loop(nb, loop);
   //>> BB7
   //! /* logical preds: BB5, / linear preds: BB5, / kind: uniform, top-level, loop-exit, */

   //>> p_unit_test 0, %val0
   //! p_unit_test 1, %val1
   nir_unit_test_output(nb, val0, .base = 0);
   nir_unit_test_output(nb, val1, .base = 1);

   finish_isel_test();
END_TEST

/**
 * loop {
 *   if (uniform) {
 *     break;
 *   } else {
 *     if (divergent) {
 *       break;
 *     } else {
 *       break;
 *     }
 *   }
 *   // unreachable continue
 * }
 */
BEGIN_TEST(isel.cf.unreachable_continue.mixed_break)
   if (!setup_nir_cs(GFX11))
      return;

   //>> s1: %init0 = p_unit_test 0
   //>> v1: %init1 = p_unit_test 1
   nir_def* init0 = nir_unit_test_uniform_input(nb, 1, 32, .base = 0);
   nir_def* init1 = nir_unit_test_divergent_input(nb, 1, 32, .base = 1);
   nir_phi_instr* phi[2];

   nir_loop* loop = nir_push_loop(nb);
   {
      //>> BB1
      //! /* logical preds: BB0, / linear preds: BB0, / kind: uniform, loop-header, */
      //! v1: %_ = p_phi %init1
      //! s1: %_ = p_linear_phi %init0
      phi[0] = nir_phi_instr_create(nb->shader);
      phi[1] = nir_phi_instr_create(nb->shader);
      nir_def_init(&phi[0]->instr, &phi[0]->def, 1, 32);
      nir_def_init(&phi[1]->instr, &phi[1]->def, 1, 32);
      nir_phi_instr_add_src(phi[0], nir_def_block(init0), init0);
      nir_phi_instr_add_src(phi[1], nir_def_block(init1), init1);

      nir_push_if(nb, nir_unit_test_uniform_input(nb, 1, 1, .base = 4));
      {
         //>> BB2
         //! /* logical preds: BB1, / linear preds: BB1, / kind: uniform, break, */
         nir_jump(nb, nir_jump_break);
      }
      nir_push_else(nb, NULL);
      {
         /* The contents of this branch is moved to the merge block. */
         //>> BB3
         //! /* logical preds: BB1, / linear preds: BB1, / kind: branch, */
         //! p_logical_start
         //! s2: %cond = p_unit_test 5
         //! p_logical_end
         //! p_cbranch_z %cond
         nir_push_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 5));
         {
            //>> BB4
            //! /* logical preds: BB3, / linear preds: BB3, / kind: break, */
            nir_jump(nb, nir_jump_break);
         }
         nir_push_else(nb, NULL);
         {
            /* The contents of this branch is moved to the merge block. */
            //>> BB8
            //! /* logical preds: BB3, / linear preds: BB6, BB7, / kind: uniform, break, merge, */
            //! p_logical_start
            //! s1: %_ = p_unit_test 6
            nir_unit_test_uniform_input(nb, 1, 32, .base = 6);
            nir_jump(nb, nir_jump_break);
         }
         nir_pop_if(nb, NULL);
      }
      nir_pop_if(nb, NULL);

      nir_def* cont0 = nir_unit_test_uniform_input(nb, 1, 32, .base = 2);
      nir_def* cont1 = nir_unit_test_divergent_input(nb, 1, 32, .base = 3);

      nir_phi_instr_add_src(phi[0], nir_loop_last_block(loop), cont0);
      nir_phi_instr_add_src(phi[1], nir_loop_last_block(loop), cont1);
   }
   nir_pop_loop(nb, NULL);
   //>> BB9
   //! /* logical preds: BB2, BB4, BB8, / linear preds: BB2, BB5, BB8, / kind: uniform, top-level, loop-exit, */

   nb->cursor = nir_after_phis(nir_loop_first_block(loop));
   nir_builder_instr_insert(nb, &phi[0]->instr);
   nir_builder_instr_insert(nb, &phi[1]->instr);
   nir_unit_test_output(nb, &phi[0]->def);
   nir_unit_test_output(nb, &phi[1]->def);

   finish_isel_test();
END_TEST

/**
 * loop {
 *   if (uniform) {
 *     break;
 *   } else {
 *     if (uniform) {
 *       break;
 *     } else {
 *       if (divergent) {
 *         break;
 *       } else {
 *         break;
 *       }
 *     }
 *   }
 *   // unreachable continue
 * }
 */
BEGIN_TEST(isel.cf.unreachable_continue.nested_mixed_break)
   if (!setup_nir_cs(GFX11))
      return;

   //>> s1: %init0 = p_unit_test 0
   //>> v1: %init1 = p_unit_test 1
   nir_def* init0 = nir_unit_test_uniform_input(nb, 1, 32, .base = 0);
   nir_def* init1 = nir_unit_test_divergent_input(nb, 1, 32, .base = 1);
   nir_phi_instr* phi[2];

   nir_loop* loop = nir_push_loop(nb);
   {
      //>> BB1
      //! /* logical preds: BB0, / linear preds: BB0, / kind: uniform, loop-header, */
      //! v1: %_ = p_phi %init1
      //! s1: %_ = p_linear_phi %init0
      phi[0] = nir_phi_instr_create(nb->shader);
      phi[1] = nir_phi_instr_create(nb->shader);
      nir_def_init(&phi[0]->instr, &phi[0]->def, 1, 32);
      nir_def_init(&phi[1]->instr, &phi[1]->def, 1, 32);
      nir_phi_instr_add_src(phi[0], nir_def_block(init0), init0);
      nir_phi_instr_add_src(phi[1], nir_def_block(init1), init1);

      nir_push_if(nb, nir_unit_test_uniform_input(nb, 1, 1, .base = 4));
      {
         //>> BB2
         //! /* logical preds: BB1, / linear preds: BB1, / kind: uniform, break, */
         nir_jump(nb, nir_jump_break);
      }
      nir_push_else(nb, NULL);
      {
         /* The contents of this branch is moved to the merge block. */
         //>> BB3
         //! /* logical preds: BB1, / linear preds: BB1, / kind: uniform, */
         //! p_logical_start
         //! s2: %cond1 = p_unit_test 4
         //! s2: %_,  s1: %_:scc = s_and_b64 %cond1, %0:exec
         //! p_logical_end
         //! p_cbranch_z %_:scc
         nir_push_if(nb, nir_unit_test_uniform_input(nb, 1, 1, .base = 4));
         {
            //>> BB4
            //! /* logical preds: BB3, / linear preds: BB3, / kind: uniform, break, */
            nir_jump(nb, nir_jump_break);
         }
         nir_push_else(nb, NULL);
         {
            /* The contents of this branch is moved to the merge block. */
            //>> BB5
            //! /* logical preds: BB3, / linear preds: BB3, / kind: branch, */
            //! p_logical_start
            //! s2: %cond2 = p_unit_test 5
            //! p_logical_end
            //! p_cbranch_z %cond2
            nir_push_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 5));
            {
               //>> BB6
               //! /* logical preds: BB5, / linear preds: BB5, / kind: break, */
               nir_jump(nb, nir_jump_break);
            }
            nir_push_else(nb, NULL);
            {
               /* The contents of this branch is moved to the merge block. */
               //>> BB10
               //! /* logical preds: BB5, / linear preds: BB8, BB9, / kind: uniform, break, merge, */
               nir_jump(nb, nir_jump_break);
            }
            nir_pop_if(nb, NULL);
         }
         nir_pop_if(nb, NULL);
      }
      nir_pop_if(nb, NULL);

      nir_def* cont0 = nir_unit_test_uniform_input(nb, 1, 32, .base = 2);
      nir_def* cont1 = nir_unit_test_divergent_input(nb, 1, 32, .base = 3);

      nir_phi_instr_add_src(phi[0], nir_loop_last_block(loop), cont0);
      nir_phi_instr_add_src(phi[1], nir_loop_last_block(loop), cont1);
   }
   nir_pop_loop(nb, NULL);

   nb->cursor = nir_after_phis(nir_loop_first_block(loop));
   nir_builder_instr_insert(nb, &phi[0]->instr);
   nir_builder_instr_insert(nb, &phi[1]->instr);
   nir_unit_test_output(nb, &phi[0]->def);
   nir_unit_test_output(nb, &phi[1]->def);

   finish_isel_test();
END_TEST

/**
 * loop {
 *   continue;
 * }
 */
BEGIN_TEST(isel.cf.unreachable_loop_exit)
   if (!setup_nir_cs(GFX11))
      return;

   nir_loop* loop = nir_push_loop(nb);
   nir_loop_add_continue_construct(loop);
   {
      /* A dummy break is inserted before the continue so that the loop has an exit. */
      //>> BB1
      //! /* logical preds: BB0, BB3, / linear preds: BB0, BB3, / kind: uniform, loop-header, */
      //>> s1: %_ = p_unit_test 0
      //>> s2: %zero = p_parallelcopy 0
      //>> s2: %_,  s1: %cond:scc = s_and_b64 %zero, %0:exec
      //>> p_cbranch_z %cond:scc
      //! BB2
      //! /* logical preds: BB1, / linear preds: BB1, / kind: uniform, break, */
      //>> BB3
      //! /* logical preds: BB1, / linear preds: BB1, / kind: uniform, */
      nir_unit_test_uniform_input(nb, 1, 32, .base = 0);
      nir_jump(nb, nir_jump_continue);
   }
   nir_pop_loop(nb, loop);

   finish_isel_test();
END_TEST

/**
 * loop {
 *   if (divergent) {
 *     break;
 *   } else {
 *     val = uniform;
 *   }
 *   use(val);
 * }
 */
BEGIN_TEST(isel.cf.divergent_if_branch_use)
   if (!setup_nir_cs(GFX11))
      return;

   nir_push_loop(nb);
   {
      nir_def* val;
      nir_push_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 2));
      {
         //>> BB2
         //! /* logical preds: BB1, / linear preds: BB1, / kind: break, */
         nir_jump(nb, nir_jump_break);
      }
      nir_push_else(nb, NULL);
      {
         /* The contents of this branch is moved to the merge block. */
         //>> BB6
         //! /* logical preds: BB1, / linear preds: BB4, BB5, / kind: uniform, merge, */
         //! p_logical_start
         //! s1: %val = p_unit_test 0
         val = nir_unit_test_uniform_input(nb, 1, 32, .base = 0);
      }
      nir_pop_if(nb, NULL);

      //! p_unit_test 1, %val
      nir_unit_test_output(nb, val, .base = 1);
   }
   nir_pop_loop(nb, NULL);

   finish_isel_test();
END_TEST

/**
 * loop {
 *   if (divergent) {
 *     continue;
 *   }
 *   if (uniform) {
 *     break;
 *   } else {
 *     val = uniform;
 *   }
 *   use(val);
 * }
 *
 * after nir_lower_continue_constructs() and sanitize_if():
 *
 * loop {
 *   if (divergent) {
 *   } else {
 *     if (uniform) {
 *       break;
 *     }
 *     val = uniform;
 *     use(val);
 *   }
 * }
 */
BEGIN_TEST(isel.cf.uniform_if_branch_use)
   if (!setup_nir_cs(GFX11))
      return;

   nir_loop* loop = nir_push_loop(nb);
   nir_loop_add_continue_construct(loop);
   {
      //>> BB1
      //! /* logical preds: BB0, BB15, / linear preds: BB0, BB15, / kind: loop-header, branch, */
      //>> s2: %_ = p_unit_test 3
      nir_push_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 3));
      {
         nir_jump(nb, nir_jump_continue);
      }
      nir_pop_if(nb, NULL);

      //>> BB4
      //! /* logical preds: / linear preds: BB2, BB3, / kind: invert, */
      //>> BB5
      //! /* logical preds: BB1, / linear preds: BB4, / kind: uniform, */
      //>> s2: %cond = p_unit_test 2
      //! s2: %_,  s1: %_:scc = s_and_b64 %cond, %0:exec
      //! p_logical_end
      //! p_cbranch_z %_:scc
      nir_def* val;
      nir_push_if(nb, nir_unit_test_uniform_input(nb, 1, 1, .base = 2));
      {
         //>> BB6
         //! /* logical preds: BB5, / linear preds: BB5, / kind: break, */
         nir_jump(nb, nir_jump_break);
      }
      nir_push_else(nb, NULL);
      {
         /* The contents of this branch is moved to the merge block. */
         //>> BB10
         //! /* logical preds: BB9, / linear preds: BB8, BB9, / kind: uniform, */
         //>> p_cbranch_z %0:exec rarely_taken
         //! BB11
         //! /* logical preds: BB10, / linear preds: BB10, / kind: uniform, */
         //! p_logical_start
         //! s1: %val = p_unit_test 0
         //! p_unit_test 1, %val
         val = nir_unit_test_uniform_input(nb, 1, 32, .base = 0);
      }
      nir_pop_if(nb, NULL);

      nir_unit_test_output(nb, val, .base = 1);

      //>> BB15
      //! /* logical preds: BB2, BB13, / linear preds: BB13, BB14, / kind: uniform, merge, */
   }
   nir_pop_loop(nb, loop);

   finish_isel_test();
END_TEST

/**
 * b = ...
 * loop {
 *    a = linear_phi b, c, d
 *    if (divergent) {
 *       c = ...
 *       continue
 *    }
 *    d = c or undef
 *    break
 * }
 *
 * after nir_lower_continue_constructs() and sanitize_if():
 *
 * b = ...
 * loop {
 *    a = linear_phi b, c
 *    if (!divergent) {
 *       break
 *    }
 *    c = ...
 * }
 */
BEGIN_TEST(isel.cf.hidden_continue)
   if (!setup_nir_cs(GFX11))
      return;

   //>> s1: %init = p_unit_test 0
   nir_def* init = nir_unit_test_uniform_input(nb, 1, 32, .base = 0);
   nir_phi_instr* phi;

   nir_loop* loop = nir_push_loop(nb);
   nir_loop_add_continue_construct(loop);
   {
      //>> BB1
      //! /* logical preds: BB0, BB6, / linear preds: BB0, BB6, / kind: loop-header, branch, */
      //! s1: %2 = p_linear_phi %init, %cont
      phi = nir_phi_instr_create(nb->shader);
      nir_def_init(&phi->instr, &phi->def, 1, 32);
      nir_phi_instr_add_src(phi, nir_def_block(init), init);

      //>> s2: %cond = p_unit_test 4
      //! s2: %inverse_cond,  s1: %_:scc = s_not_b64 %cond
      //>> p_cbranch_z %inverse_cond
      //>> BB2
      //! /* logical preds: BB1, / linear preds: BB1, / kind: break, */
      nir_push_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 4));
      {
         //>> BB6
         //! /* logical preds: BB1, / linear preds: BB4, BB5, / kind: uniform, merge, */
         //! p_logical_start
         //! s1: %cont = p_unit_test 1
         nir_def* cont = nir_unit_test_uniform_input(nb, 1, 32, .base = 1);
         nir_phi_instr_add_src(phi, nir_loop_first_continue_block(loop), cont);
         nir_jump(nb, nir_jump_continue);
      }
      nir_pop_if(nb, NULL);

      nir_jump(nb, nir_jump_break);
   }
   //>> BB7
   //! /* logical preds: BB2, / linear preds: BB3, / kind: uniform, top-level, loop-exit, */
   nir_pop_loop(nb, loop);

   nb->cursor = nir_after_phis(nir_loop_first_block(loop));
   nir_builder_instr_insert(nb, &phi->instr);
   nir_unit_test_output(nb, &phi->def);

   finish_isel_test();
END_TEST

/**
 * if (divergent) {
 *   a =
 * } else {
 * }
 * b = phi(a, undef);
 * }
 */
BEGIN_TEST(isel.cf.divergent_if_undef.basic_then)
   if (!setup_nir_cs(GFX11))
      return;

   nir_push_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 2));
   //>> BB1
   //! /* logical preds: BB0, / linear preds: BB0, / kind: uniform, */
   //! p_logical_start
   //! s1: %val = p_unit_test 0
   nir_def* val = nir_unit_test_uniform_input(nb, 1, 32, .base = 0);
   nir_pop_if(nb, NULL);

   //>> BB3
   //! /* logical preds: / linear preds: BB1, BB2, / kind: invert, */
   //! s1: %phi = p_linear_phi %val, s1: undef
   //>> BB6
   //! /* logical preds: BB1, BB4, / linear preds: BB4, BB5, / kind: uniform, top-level, merge, */
   //! s1: %phi2 = p_linear_phi %phi, %phi
   //! p_logical_start
   //! p_unit_test 1, %phi2
   nir_unit_test_output(nb, nir_if_phi(nb, val, nir_undef(nb, 1, 32)), .base = 1);

   finish_isel_test();
END_TEST

/**
 * if (divergent) {
 * } else {
 *   a =
 * }
 * b = phi(undef, a);
 * }
 */
BEGIN_TEST(isel.cf.divergent_if_undef.basic_else)
   if (!setup_nir_cs(GFX11))
      return;

   nir_push_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 2));
   nir_push_else(nb, NULL);
   //>> BB3
   //! /* logical preds: / linear preds: BB1, BB2, / kind: invert, */
   //>> BB4
   //! /* logical preds: BB0, / linear preds: BB3, / kind: uniform, */
   //! p_logical_start
   //! s1: %val = p_unit_test 0
   nir_def* val = nir_unit_test_uniform_input(nb, 1, 32, .base = 0);
   nir_pop_if(nb, NULL);

   //>> BB6
   //! /* logical preds: BB1, BB4, / linear preds: BB4, BB5, / kind: uniform, top-level, merge, */
   //! s1: %phi = p_linear_phi %val, s1: undef
   //! p_logical_start
   //! p_unit_test 1, %phi
   nir_unit_test_output(nb, nir_if_phi(nb, nir_undef(nb, 1, 32), val), .base = 1);

   finish_isel_test();
END_TEST

/**
 * loop {
 *   a =
 *   if (divergent) {
 *     break;
 *   } else {
 *   }
 *   b = phi(a);
 * }
 */
BEGIN_TEST(isel.cf.divergent_if_phi.break)
   if (!setup_nir_cs(GFX11))
      return;

   nir_push_loop(nb);
   {
      //>> BB1
      //! /* logical preds: BB0, BB6, / linear preds: BB0, BB6, / kind: loop-header, branch, */
      //! p_logical_start
      //! s1: %val = p_unit_test 0
      //! s2: %_ = p_unit_test 2
      nir_def* val = nir_unit_test_uniform_input(nb, 1, 32, .base = 0);
      nir_if* nif = nir_push_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 2));
      {
         //>> BB2
         //! /* logical preds: BB1, / linear preds: BB1, / kind: break, */
         nir_jump(nb, nir_jump_break);
      }
      nir_push_else(nb, NULL);
      {}
      nir_pop_if(nb, NULL);
      /* As the ELSE gets omitted, the logical predecessor dominates both linear predecessors. */

      //>> BB6
      //! /* logical preds: BB1, / linear preds: BB4, BB5, / kind: uniform, merge, */
      //! s1: %phi = p_linear_phi %val, %val
      nir_phi_instr* phi = nir_phi_instr_create(nb->shader);
      nir_phi_instr_add_src(phi, nir_if_last_else_block(nif), val);
      nir_def_init(&phi->instr, &phi->def, 1, 32);
      nir_builder_instr_insert(nb, &phi->instr);

      //! p_logical_start
      //! p_unit_test 1, %phi
      nir_unit_test_output(nb, &phi->def, .base = 1);
   }
   nir_pop_loop(nb, NULL);

   finish_isel_test();
END_TEST

/**
 * if (divergent) {
 * } else {
 * }
 * a = phi(undef, undef);
 * }
 */
BEGIN_TEST(isel.cf.divergent_if_undef.both)
   if (!setup_nir_cs(GFX11))
      return;

   nir_push_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 1));
   nir_pop_if(nb, NULL);
   //>> BB6
   //! /* logical preds: BB1, BB4, / linear preds: BB4, BB5, / kind: uniform, top-level, merge, */
   //! s1: %4 = p_linear_phi  s1: undef, s1: undef
   nir_unit_test_output(nb, nir_if_phi(nb, nir_undef(nb, 1, 32), nir_undef(nb, 1, 32)), .base = 0);

   finish_isel_test();
END_TEST

/*
 * if (uniform) {
 *   terminate_if
 * }
 */
BEGIN_TEST(isel.cf.empty_exec.uniform_if)
   if (!setup_nir_cs(GFX11))
      return;

   //>> BB0
   //>> s2: %_ = p_unit_test 0
   //>> p_cbranch_z %_:scc
   nir_push_if(nb, nir_unit_test_uniform_input(nb, 1, 1, .base = 0));
   {
      //>> BB1
      //>> s2: %_ = p_unit_test 1
      //>> p_discard_if %_
      //>> p_unit_test 2, %_
      nir_terminate_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 1));
      nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 2);
   }
   nir_pop_if(nb, NULL);
   //>> BB3
   //! /* logical preds: BB1, BB2, / linear preds: BB1, BB2, / kind: uniform, top-level, */

   //>> p_unit_test 3, %_
   nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 3);

   finish_isel_test();
END_TEST

/*
 * if (divergent) {
 *    if (uniform) {
 *       terminate_if
 *       // exec potentially empty
 *    } else {
 *    }
 *    // exec potentially empty
 * }
 */
BEGIN_TEST(isel.cf.empty_exec.nested_uniform_if)
   if (!setup_nir_cs(GFX11))
      return;

   //>> BB0
   //>> s2: %_ = p_unit_test 0
   //>> p_cbranch_z %_
   nir_push_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 0));
   {
      //>> BB1
      //>> s2: %_ = p_unit_test 1
      //>> p_cbranch_z %_:scc
      nir_push_if(nb, nir_unit_test_uniform_input(nb, 1, 1, .base = 1));
      {
         //>> BB2
         //>> s2: %_ = p_unit_test 2
         //>> p_discard_if %_
         nir_terminate_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 2));

         //>> p_cbranch_z %0:exec rarely_taken
         //>> p_unit_test 3, %_
         nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 3);
      }
      nir_push_else(nb, NULL);
      {
         //>> BB6
         //>> p_unit_test 4, %_
         nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 4);
      }
      nir_pop_if(nb, NULL);

      //>> BB7
      //>> p_cbranch_z %0:exec rarely_taken
      //>> p_unit_test 5, %_
      nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 5);
   }
   nir_pop_if(nb, NULL);
   //>> BB15
   //! /* logical preds: BB10, BB13, / linear preds: BB13, BB14, / kind: uniform, top-level, merge, */
   //>> p_unit_test 6, %_
   nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 6);

   finish_isel_test();
END_TEST

/*
 * if (divergent) {
 *   terminate_if
 *   //potentially empty
 *   if (divergent) {
 *     terminate_if
 *     //potentially empty
 *   } else {
 *     terminate_if
 *     //potentially empty
 *   }
 *   //potentially empty
 * }
 */
BEGIN_TEST(isel.cf.empty_exec.divergent_if)
   if (!setup_nir_cs(GFX11))
      return;

   //>> BB0
   //>> s2: %_ = p_unit_test 0
   //>> p_cbranch_z %_
   nir_push_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 0));
   {
      //>> BB1
      //>> s2: %_ = p_unit_test 1
      //>> p_discard_if %_
      //>> p_cbranch_z %0:exec rarely_taken
      nir_terminate_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 1));

      //>> p_unit_test 2, %_
      nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 2);

      //>> s2: %_ = p_unit_test 3
      //>> p_cbranch_z %_
      nir_push_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 3));
      {
         //>> p_unit_test 4, %_
         //>> s2: %_ = p_unit_test 5
         //>> p_discard_if %_
         //>> p_cbranch_z %0:exec rarely_taken
         nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 4);
         nir_terminate_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 5));

         //>> p_unit_test 6, %_
         nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 6);
      }
      nir_push_else(nb, NULL);
      {
         //>> p_unit_test 7, %_
         //>> s2: %_ = p_unit_test 8
         //>> p_discard_if %_
         //>> p_cbranch_z %0:exec rarely_taken
         nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 7);
         nir_terminate_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 8));

         //>> p_unit_test 9, %_
         nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 9);
      }
      nir_pop_if(nb, NULL);
      //>> BB14
      //! /* logical preds: BB6, BB12, / linear preds: BB12, BB13, / kind: uniform, merge, */
      //>> BB15
      //>> /* logical preds: / linear preds: BB1, / kind: uniform, */
      //>> BB16
      //! /* logical preds: BB14, / linear preds: BB14, BB15, / kind: uniform, */
      //>> p_cbranch_z %0:exec rarely_taken

      //>> p_unit_test 10, %_
      nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 10);
   }
   nir_pop_if(nb, NULL);

   //>> BB24
   //! /* logical preds: BB19, BB22, / linear preds: BB22, BB23, / kind: uniform, top-level, merge, */
   //! p_logical_start
   //! p_unit_test 11, %_
   nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 11);

   finish_isel_test();
END_TEST

/*
 * loop {
 *   if (divergent) {
 *     if (divergent) {
 *       break
 *     }
 *     //potentially empty
 *   }
 * }
 */
BEGIN_TEST(isel.cf.empty_exec.loop_break)
   if (!setup_nir_cs(GFX11))
      return;

   nir_push_loop(nb);
   {
      //>> BB1
      //>> p_unit_test 0, %_
      nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 0);

      //>> s2: %_ = p_unit_test 1
      nir_push_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 1));
      {
         //>> BB2
         //>> s2: %_ = p_unit_test 2
         //>> BB3
         //! /* logical preds: BB2, / linear preds: BB2, / kind: break, */
         nir_break_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 2));
         //>> BB7
         //! /* logical preds: BB2, / linear preds: BB5, BB6, / kind: uniform, merge, */

         //>> p_cbranch_z %0:exec rarely_taken
         //>> BB8
         //>> p_unit_test 3, %_
         nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 3);
      }
      nir_pop_if(nb, NULL);
      //>> BB15
      //! /* logical preds: BB10, BB13, / linear preds: BB13, BB14, / kind: uniform, merge, */
      //! p_logical_start

      //! p_unit_test 4, %_
      nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 4);
   }
   nir_pop_loop(nb, NULL);
   //>> BB16
   //! /* logical preds: BB3, / linear preds: BB4, / kind: uniform, top-level, loop-exit, */
   //! p_logical_start

   //! p_unit_test 5, %_
   nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 5);

   finish_isel_test();
END_TEST

/*
 * loop {
 *   if (divergent) {
 *     if (divergent) {
 *       continue
 *     }
 *     unit_test 3
 *     //potentially empty
 *   }
 *   unit_test 4
 * }
 *
 * after nir_lower_continue_constructs() and sanitize_if():
 *
 * loop {
 *   if (divergent) {
 *     if (divergent) {
 *       cont = true
 *     } else {
 *       unit_test 3
 *       //potentially empty
 *     }
 *   }
 *   if (cont) {
 *   } else {
 *     unit_test 4
 *   }
 * }
 */
BEGIN_TEST(isel.cf.empty_exec.loop_continue)
   if (!setup_nir_cs(GFX11))
      return;

   nir_loop* loop = nir_push_loop(nb);
   nir_loop_add_continue_construct(loop);
   {
      nir_break_if(nb, nir_imm_false(nb));

      //>> BB3
      //>> p_unit_test 0, %_
      //>> s2: %_ = p_unit_test 1
      nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 0);
      nir_push_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 1));
      {
         //>> BB4
         //>> s2: %_ = p_unit_test 2
         nir_push_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 2));
         {
            //>> BB5
            //! /* logical preds: BB4, / linear preds: BB4, / kind: uniform, */
            //>> s2: %_ = p_parallelcopy -1
            //>> s2: %cont1 = p_parallelcopy %0:exec
            nir_jump(nb, nir_jump_continue);
         }
         nir_pop_if(nb, NULL);
         //>> BB8
         //! /* logical preds: BB4, / linear preds: BB7, / kind: uniform, */
         //>> p_unit_test 3, %_

         //>> BB10
         //! /* logical preds: BB5, BB8, / linear preds: BB8, BB9, / kind: uniform, merge, */
         //! s2: %cont2 = p_linear_phi %cont1, %cont1
         nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 3);
      }
      nir_pop_if(nb, NULL);
      //>> BB12
      //! /* logical preds: / linear preds: BB10, BB11, / kind: invert, */
      //! s2: %tmp = p_linear_phi %cont2,  s2: undef
      //! s2: %cont3,  s1: %_:scc = s_and_b64 %tmp, %0:exec
      //>> BB15
      //! /* logical preds: BB10, BB13, / linear preds: BB13, BB14, / kind: branch, merge, */
      //! s2: %cont = p_linear_phi %cont3, %cont3
      //>> p_cbranch_z %cont
      //>> BB19
      //! /* logical preds: BB15, / linear preds: BB18, / kind: uniform, */
      //>> p_unit_test 4, %_
      nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 4);
      //>> BB21
      //! /* logical preds: BB16, BB19, / linear preds: BB19, BB20, / kind: uniform, merge, */
   }
   nir_pop_loop(nb, loop);
   //>> BB22
   //! /* logical preds: BB2, / linear preds: BB2, / kind: uniform, top-level, loop-exit, */
   //! p_logical_start

   //! p_unit_test 5, %_
   nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 5);

   finish_isel_test();
END_TEST

/*
 * loop {
 *   if (divergent) {
 *     continue
 *   }
 *   if (divergent) {
 *     break
 *   }
 *   //potentially empty
 * }
 *
 * after nir_lower_continue_constructs() and sanitize_if():
 *
 * loop {
 *   if (divergent) {
 *   } else {
 *     if (divergent) {
 *       break
 *     }
 *     //potentially empty
 *   }
 * }
 */
BEGIN_TEST(isel.cf.empty_exec.loop_continue_then_break)
   if (!setup_nir_cs(GFX11))
      return;

   nir_loop* loop = nir_push_loop(nb);
   nir_loop_add_continue_construct(loop);
   {
      //>> BB1
      //! /* logical preds: BB0, BB15, / linear preds: BB0, BB15, / kind: loop-header, branch, */
      //>> p_unit_test 0, %_
      nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 0);

      //>> s2: %_ = p_unit_test 1
      nir_push_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 1));
      {
         //>> BB2
         //! /* logical preds: BB1, / linear preds: BB1, / kind: uniform, */
         nir_jump(nb, nir_jump_continue);
      }
      nir_pop_if(nb, NULL);

      //>> BB4
      //! /* logical preds: / linear preds: BB2, BB3, / kind: invert, */
      //>> BB5
      //! /* logical preds: BB1, / linear preds: BB4, / kind: branch, */
      //>> p_unit_test 2, %_
      nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 2);

      //>> s2: %_ = p_unit_test 3
      //>> BB6
      //! /* logical preds: BB5, / linear preds: BB5, / kind: break, */
      nir_break_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 3));
      //>> BB10
      //! /* logical preds: BB5, / linear preds: BB8, BB9, / kind: uniform, merge, */
      //>> p_cbranch_z %0:exec rarely_taken

      //>> BB11
      //! /* logical preds: BB10, / linear preds: BB10, / kind: uniform, */
      //>> p_unit_test 4, %_
      nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 4);

      //>> BB15
      //! /* logical preds: BB2, BB13, / linear preds: BB13, BB14, / kind: uniform, merge, */
   }
   nir_pop_loop(nb, loop);
   //>> BB16
   //! /* logical preds: BB6, / linear preds: BB7, / kind: uniform, top-level, loop-exit, */
   //! p_logical_start

   //! p_unit_test 5, %_
   nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 5);

   finish_isel_test();
END_TEST

/*
 * if (divergent) {
 *   terminate_if
 *   //potentially empty
 *   if (uniform) {
 *   }
 *   //potentially empty
 * }
 */
BEGIN_TEST(isel.cf.empty_exec.terminate_then_uniform_if)
   if (!setup_nir_cs(GFX11))
      return;

   //>> BB0
   //>> s2: %_ = p_unit_test 0
   //>> p_cbranch_z %_
   nir_push_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 0));
   {
      //>> BB1
      //>> s2: %_ = p_unit_test 1
      //>> s2: %_ = p_unit_test 2
      //>> p_discard_if %_
      nir_def* cond = nir_unit_test_uniform_input(nb, 1, 1, .base = 1);
      nir_terminate_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 2));
      //>> p_cbranch_z %0:exec rarely_taken

      //>> p_cbranch_z %_:scc
      nir_push_if(nb, cond);
      {
         //>> p_unit_test 3, %2
         nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 3);
      }
      nir_pop_if(nb, NULL);

      //>> p_unit_test 4, %1
      nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 4);

      //>> BB6
      //! /* logical preds: / linear preds: BB1, / kind: uniform, */
   }
   nir_pop_if(nb, NULL);

   finish_isel_test();
END_TEST

/*
 * if (divergent) {
 *   terminate_if
 *   if (divergent) {
 *   }
 *   //potentially empty
 * }
 */
BEGIN_TEST(isel.cf.empty_exec.terminate_then_divergent_if)
   if (!setup_nir_cs(GFX11))
      return;

   //>> BB0
   //>> s2: %_ = p_unit_test 0
   //>> p_cbranch_z %_
   nir_push_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 0));
   {
      //>> BB1
      //>> s2: %_ = p_unit_test 1
      //>> s2: %_ = p_unit_test 2
      //>> p_discard_if %_
      nir_def* cond = nir_unit_test_divergent_input(nb, 1, 1, .base = 1);
      nir_terminate_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 2));
      //>> p_cbranch_z %0:exec rarely_taken

      //>> p_cbranch_z %_
      nir_push_if(nb, cond);
      {
         //>> BB3
         //! /* logical preds: BB2, / linear preds: BB2, / kind: uniform, */
         //! p_logical_start
         //! p_unit_test 3, %_
         nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 3);
      }
      nir_pop_if(nb, NULL);

      //>> p_unit_test 4, %1
      nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 4);

      //>> BB9
      //! /* logical preds: / linear preds: BB1, / kind: uniform, */
   }
   nir_pop_if(nb, NULL);

   finish_isel_test();
END_TEST

/*
 * if (divergent) {
 *   terminate_if
 *   //potentially empty
 *   loop {
 *   }
 *   //potentially empty
 * }
 */
BEGIN_TEST(isel.cf.empty_exec.terminate_then_loop)
   if (!setup_nir_cs(GFX11))
      return;

   //>> BB0
   //>> s2: %_ = p_unit_test 0
   //>> p_cbranch_z %_
   nir_push_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 0));
   {
      //>> BB1
      //>> s2: %_ = p_unit_test 1
      //>> p_discard_if %_
      nir_terminate_if(nb, nir_unit_test_divergent_input(nb, 1, 1, .base = 1));
      //>> p_cbranch_z %0:exec rarely_taken

      //>> BB2
      //! /* logical preds: BB1, / linear preds: BB1, / kind: uniform, loop-preheader, */
      nir_push_loop(nb);
      {
         nir_break_if(nb, nir_imm_false(nb));

         //>> BB5
         //! /* logical preds: BB3, / linear preds: BB3, / kind: uniform, */
         //>> p_unit_test 2, %1
         nir_unit_test_output(nb, nir_undef(nb, 1, 32), .base = 2);
      }
      nir_pop_loop(nb, NULL);
      //>> BB6
      //! /* logical preds: BB4, / linear preds: BB4, / kind: uniform, loop-exit, */
   }

   finish_isel_test();
END_TEST

BEGIN_TEST(isel.gfx12.swmmac_all_11_ops)
   if (!setup_nir_cs(GFX12))
      return;

   nir_def* a4 = nir_unit_test_divergent_input(nb, 4, 32, .base = 0);
   nir_def* a2 = nir_unit_test_divergent_input(nb, 2, 32, .base = 1);
   nir_def* a1 = nir_unit_test_divergent_input(nb, 1, 32, .base = 2);
   nir_def* b8 = nir_unit_test_divergent_input(nb, 8, 32, .base = 3);
   nir_def* b4 = nir_unit_test_divergent_input(nb, 4, 32, .base = 4);
   nir_def* b2 = nir_unit_test_divergent_input(nb, 2, 32, .base = 5);
   nir_def* idx = nir_unit_test_divergent_input(nb, 1, 32, .base = 6);
   nir_def* c8 = nir_unit_test_divergent_input(nb, 8, 32, .base = 7);
   nir_def* c4 = nir_unit_test_divergent_input(nb, 4, 32, .base = 8);

   //>> v8: %_ = v_swmmac_f32_16x16x32_f16 %_, %_, %_, %_
   nir_def* r0 = nir_swmmac_amd(nb, a4, b8, idx, c8, .base = 0, .flags = 0);
   //>> v8: %_ = v_swmmac_f32_16x16x32_bf16 %_.yy, %_, %_, %_
   nir_def* r1 = nir_swmmac_amd(nb, a4, b8, idx, r0, .base = 1, .flags = 1);
   //>> v4: %_ = v_swmmac_f16_16x16x32_f16 %_, %_, %_, %_
   nir_def* r2 = nir_swmmac_amd(nb, a4, b8, idx, c4, .base = 2, .flags = 0);
   //>> v4: %_ = v_swmmac_bf16_16x16x32_bf16 %_.yy, %_, %_, %_
   nir_def* r3 = nir_swmmac_amd(nb, a4, b8, idx, r2, .base = 3, .flags = 1);
   //>> v8: %_ = v_swmmac_i32_16x16x32_iu8 %_.yy*[-1,1], %_*[-1,1], %_, %_ clamp
   nir_def* r4 = nir_swmmac_amd(nb, a2, b4, idx, r1, .base = 4, .flags = 0xf);
   //>> v8: %_ = v_swmmac_i32_16x16x32_iu4 %_*[-1,1], %_, %_, %_
   nir_def* r5 = nir_swmmac_amd(nb, a1, b2, idx, r4, .base = 5, .flags = 0x2);
   //>> v8: %_ = v_swmmac_i32_16x16x64_iu4 %_*[-1,1], %_*[-1,1], %_, %_ clamp
   nir_def* r6 = nir_swmmac_amd(nb, a2, b4, idx, r5, .base = 6, .flags = 0xe);
   //>> v8: %_ = v_swmmac_f32_16x16x32_fp8_fp8 %_, %_, %_, %_
   nir_def* r7 = nir_swmmac_amd(nb, a2, b4, idx, r6, .base = 7, .flags = 0);
   //>> v8: %_ = v_swmmac_f32_16x16x32_fp8_bf8 %_.yy, %_, %_, %_
   nir_def* r8 = nir_swmmac_amd(nb, a2, b4, idx, r7, .base = 8, .flags = 1);
   //>> v8: %_ = v_swmmac_f32_16x16x32_bf8_fp8 %_, %_, %_, %_
   nir_def* r9 = nir_swmmac_amd(nb, a2, b4, idx, r8, .base = 9, .flags = 0);
   //>> v8: %_ = v_swmmac_f32_16x16x32_bf8_bf8 %_.yy, %_, %_, %_
   nir_def* r10 = nir_swmmac_amd(nb, a2, b4, idx, r9, .base = 10, .flags = 1);

   nir_unit_test_output(nb, r10, .base = 0);
   nir_unit_test_output(nb, r3, .base = 1);

   finish_isel_test(AC_HW_COMPUTE_SHADER, 32);
END_TEST

static std::vector<uint32_t>
build_spv_swmmac_all_11_ops(unsigned wave_size, unsigned local_size_x)
{
   std::vector<uint32_t> cap, ext, entry, mode, deco, type, body;
   uint32_t nid = 1;
   auto emit = [](std::vector<uint32_t>& v, uint16_t op, std::initializer_list<uint32_t> args) {
      v.push_back((uint32_t)((1u + args.size()) << 16) | op);
      for (uint32_t a : args)
         v.push_back(a);
   };
   auto emit_str = [](std::vector<uint32_t>& v, const char* s) {
      size_t len = strlen(s) + 1;
      for (size_t i = 0; i < len; i += 4) {
         uint32_t w = 0;
         for (size_t j = 0; j < 4 && i + j < len; j++)
            w |= (uint32_t)(uint8_t)s[i + j] << (j * 8);
         v.push_back(w);
      }
   };

   /* Capabilities: Shader(1), Vector16(22) for vec8 */
   emit(cap, 17, {1});
   emit(cap, 17, {22});

   /* OpExtInstImport "SPV_GARNET_rdna4_swmmac" */
   uint32_t ext_id = nid++;
   const char* ext_name = "SPV_GARNET_rdna4_swmmac";
   uint32_t ext_words = (uint32_t)((strlen(ext_name) + 4) / 4);
   ext.push_back(((2u + ext_words) << 16) | 11u);
   ext.push_back(ext_id);
   emit_str(ext, ext_name);

   /* OpMemoryModel Logical(0) GLSL450(1) */
   emit(ext, 14, {0, 1});

   uint32_t t_void = nid++, t_u32 = nid++, t_v2 = nid++, t_v4 = nid++, t_v8 = nid++, t_fn = nid++;
   emit(type, 19, {t_void});
   emit(type, 21, {t_u32, 32, 0});
   emit(type, 23, {t_v2, t_u32, 2});
   emit(type, 23, {t_v4, t_u32, 4});
   emit(type, 23, {t_v8, t_u32, 8});
   emit(type, 33, {t_fn, t_void});

   uint32_t c_idx[32];
   for (uint32_t i = 0; i < 32; i++) {
      c_idx[i] = nid++;
      emit(type, 43, {t_u32, c_idx[i], i});
   }

   /* BuiltIn LocalInvocationIndex (29) */
   uint32_t t_ptr_in_u32 = nid++, var_lid = nid++;
   emit(type, 32, {t_ptr_in_u32, 1, t_u32});
   emit(type, 59, {t_ptr_in_u32, var_lid, 1});
   emit(deco, 71, {var_lid, 11, 29});

   /* Single SSBO binding=0: uint data[] */
   uint32_t t_rta = nid++, t_blk = nid++, t_ptr_blk = nid++, t_ptr_sb = nid++, var_sb = nid++;
   emit(type, 29, {t_rta, t_u32});
   emit(deco, 71, {t_rta, 6, 4});
   emit(type, 30, {t_blk, t_rta});
   emit(deco, 71, {t_blk, 2});
   emit(deco, 72, {t_blk, 0, 35, 0});
   emit(type, 32, {t_ptr_blk, 12, t_blk});
   emit(type, 32, {t_ptr_sb, 12, t_u32});
   emit(type, 59, {t_ptr_blk, var_sb, 12});
   emit(deco, 71, {var_sb, 34, 0});
   emit(deco, 71, {var_sb, 33, 0});

   uint32_t fn_id = nid++, lbl_id = nid++;
   entry.push_back(((1u + 2u + 2u + 2u) << 16) | 15u);
   entry.push_back(5u); /* GLCompute */
   entry.push_back(fn_id);
   emit_str(entry, "main");
   entry.push_back(var_lid);
   entry.push_back(var_sb);

   emit(mode, 16, {fn_id, 17, local_size_x, 1, 1});

   /* Load divergent inputs indexed by lid * 32 + slot */
   uint32_t lid = nid++, base = nid++;
   emit(body, 61, {t_u32, lid, var_lid});
   emit(body, 196, {t_u32, base, lid, c_idx[5]}); /* ShiftLeftLogical by 5 (*32) */

   auto load_u32 = [&](uint32_t slot) -> uint32_t {
      uint32_t off = nid++, ptr = nid++, val = nid++;
      emit(body, 128, {t_u32, off, base, c_idx[slot]});
      emit(body, 65, {t_ptr_sb, ptr, var_sb, c_idx[0], off});
      emit(body, 61, {t_u32, val, ptr});
      return val;
   };
   auto load_vec = [&](uint32_t n, uint32_t start_slot) -> uint32_t {
      if (n == 1)
         return load_u32(start_slot);
      uint32_t res_t = n == 2 ? t_v2 : (n == 4 ? t_v4 : t_v8);
      uint32_t elems[8];
      for (uint32_t i = 0; i < n; i++)
         elems[i] = load_u32(start_slot + i);
      uint32_t vec = nid++;
      body.push_back((uint32_t)((3u + n) << 16) | 80u); /* OpCompositeConstruct */
      body.push_back(res_t);
      body.push_back(vec);
      for (uint32_t i = 0; i < n; i++)
         body.push_back(elems[i]);
      return vec;
   };
   auto swmmac = [&](uint32_t res_t, uint32_t op, uint32_t a, uint32_t b, uint32_t idx, uint32_t c,
                     uint32_t fl) -> uint32_t {
      uint32_t r = nid++;
      emit(body, 12, {res_t, r, ext_id, op, a, b, idx, c, c_idx[fl]});
      return r;
   };

   const bool w32 = wave_size == 32;
   uint32_t t_d8 = w32 ? t_v8 : t_v4;
   uint32_t t_d4 = w32 ? t_v4 : t_v2;
   uint32_t a4 = load_vec(w32 ? 4 : 2, 0);
   uint32_t a2 = load_vec(w32 ? 2 : 1, 4);
   uint32_t a1 = load_vec(1, 6);
   uint32_t b8 = load_vec(w32 ? 8 : 4, 8);
   uint32_t b4 = load_vec(w32 ? 4 : 2, 16);
   uint32_t b2 = load_vec(w32 ? 2 : 1, 20);
   uint32_t idx = load_u32(22);
   uint32_t c8 = load_vec(w32 ? 8 : 4, 24);
   uint32_t c4 = load_vec(w32 ? 4 : 2, 24);

   uint32_t r0 = swmmac(t_d8, 0, a4, b8, idx, c8, 0x0);
   uint32_t r1 = swmmac(t_d8, 1, a4, b8, idx, r0, 0x1);
   uint32_t r2 = swmmac(t_d4, 2, a4, b8, idx, c4, 0x0);
   uint32_t r3 = swmmac(t_d4, 3, a4, b8, idx, r2, 0x1);
   uint32_t r4a = swmmac(t_d8, 4, a2, b4, idx, r1, 0x0);  /* unsigned */
   uint32_t r4b = swmmac(t_d8, 4, a2, b4, idx, r4a, 0xf); /* signed+clamp+index_key:1 */
   uint32_t r5a = swmmac(t_d8, 5, a1, b2, idx, r4b, 0x2); /* a_signed */
   uint32_t r5b = swmmac(t_d8, 5, a1, b2, idx, r5a, 0x4); /* b_signed */
   uint32_t r6 = swmmac(t_d8, 6, a2, b4, idx, r5b, w32 ? 0xe : 0xf);
   uint32_t r7 = swmmac(t_d8, 7, a2, b4, idx, r6, 0x0);
   uint32_t r8 = swmmac(t_d8, 8, a2, b4, idx, r7, 0x1);
   uint32_t r9 = swmmac(t_d8, 9, a2, b4, idx, r8, 0x0);
   uint32_t r10 = swmmac(t_d8, 10, a2, b4, idx, r9, 0x1);

   /* Store r10[0] ^ r3[0] so every chained op stays live (OpBitwiseXor = 198). */
   uint32_t e0 = nid++, e1 = nid++, xr = nid++, dst_ptr = nid++;
   emit(body, 81, {t_u32, e0, r10, 0});
   emit(body, 81, {t_u32, e1, r3, 0});
   emit(body, 198, {t_u32, xr, e0, e1});
   emit(body, 65, {t_ptr_sb, dst_ptr, var_sb, c_idx[0], base});
   emit(body, 62, {dst_ptr, xr});

   std::vector<uint32_t> out = {0x07230203u, 0x00010500u, 0u, nid, 0u};
   for (auto* sec : {&cap, &ext, &entry, &mode, &deco, &type})
      out.insert(out.end(), sec->begin(), sec->end());
   emit(out, 54, {t_void, fn_id, 0, t_fn});
   emit(out, 248, {lbl_id});
   out.insert(out.end(), body.begin(), body.end());
   emit(out, 253, {});
   emit(out, 56, {});
   return out;
}

BEGIN_TEST(isel.gfx12.swmmac_spirv_e2e_wave32)
   /* End-to-end SPIR-V OpExtInstImport "SPV_GARNET_rdna4_swmmac" -> NIR -> RADV -> ACO -> GFX12
    * ISA for all 11 opcodes in Wave32 with local_size_x=128 and NO requiredSubgroupSize
    * (verifies RADV automatically pins Wave32 from swmmac_amd operand layout). */
   if (!set_variant(GFX12))
      return;

   std::vector<uint32_t> spv = build_spv_swmmac_all_11_ops(32, 128);
   QoShaderDecl decls[1] = {{"buf", "", QoShaderDeclType_ssbo, 0, 0, 0, 0}};
   QoShaderModuleCreateInfo cs = {
      .pNext = NULL,
      .spirvSize = spv.size() * sizeof(uint32_t),
      .pSpirv = spv.data(),
      .declarationCount = 1,
      .pDeclarations = decls,
      .stage = VK_SHADER_STAGE_COMPUTE_BIT,
   };

   //>> v_swmmac_f32_16x16x32_f16 v[#d0:#d1], v[#a0:#a1], v[#b0:#b1], v#_
   //; success = (int(d1) - int(d0) == 7 and int(a1) - int(a0) == 3 and int(b1) - int(b0) == 7)
   //>> v_swmmac_f16_16x16x32_f16 v[#h0:#h1], v[#_:#_], v[#_:#_], v#_
   //; success = (int(h1) - int(h0) == 3)
   //>> v_swmmac_f32_16x16x32_bf16 v[#_:#_], v[#_:#_], v[#_:#_], v#_ index_key:1
   //>> v_swmmac_bf16_16x16x32_bf16 v[#_:#_], v[#_:#_], v[#_:#_], v#_ index_key:1
   //>> v_swmmac_i32_16x16x32_iu8 v[#_:#_], v[#_:#_], v[#_:#_], v#_
   //>> v_swmmac_i32_16x16x32_iu8 v[#_:#_], v[#_:#_], v[#_:#_], v#_ index_key:1 neg_lo:[1,1,0] clamp
   //>> v_swmmac_i32_16x16x32_iu4 v[#_:#_], v#_, v[#_:#_], v#_ neg_lo:[1,0,0]
   //>> v_swmmac_i32_16x16x32_iu4 v[#_:#_], v#_, v[#_:#_], v#_ neg_lo:[0,1,0]
   //>> v_swmmac_i32_16x16x64_iu4 v[#_:#_], v[#_:#_], v[#_:#_], v#_ neg_lo:[1,1,0] clamp
   //>> v_swmmac_f32_16x16x32_fp8_fp8 v[#_:#_], v[#_:#_], v[#_:#_], v#_
   //>> v_swmmac_f32_16x16x32_fp8_bf8 v[#_:#_], v[#_:#_], v[#_:#_], v#_ index_key:1
   //>> v_swmmac_f32_16x16x32_bf8_fp8 v[#_:#_], v[#_:#_], v[#_:#_], v#_
   //>> v_swmmac_f32_16x16x32_bf8_bf8 v[#_:#_], v[#_:#_], v[#_:#_], v#_ index_key:1
   PipelineBuilder pbld(get_vk_device(GFX12));
   pbld.add_cs(cs);
   pbld.print_ir(VK_SHADER_STAGE_COMPUTE_BIT, "Assembly", true);
END_TEST

BEGIN_TEST(isel.gfx12.swmmac_spirv_e2e_wave64)
   /* End-to-end SPIR-V -> NIR -> RADV -> ACO -> GFX12 ISA for all 11 opcodes in Wave64
    * (including Wave64 index_key:1 on v_swmmac_i32_16x16x64_iu4). */
   if (!set_variant(GFX12))
      return;

   std::vector<uint32_t> spv = build_spv_swmmac_all_11_ops(64, 64);
   QoShaderDecl decls[1] = {{"buf", "", QoShaderDeclType_ssbo, 0, 0, 0, 0}};
   QoShaderModuleCreateInfo cs = {
      .pNext = NULL,
      .spirvSize = spv.size() * sizeof(uint32_t),
      .pSpirv = spv.data(),
      .declarationCount = 1,
      .pDeclarations = decls,
      .stage = VK_SHADER_STAGE_COMPUTE_BIT,
   };

   //>> v_swmmac_f32_16x16x32_f16 v[#d0:#d1], v[#a0:#a1], v[#b0:#b1], v#_
   //; success = (int(d1) - int(d0) == 3 and int(a1) - int(a0) == 1 and int(b1) - int(b0) == 3)
   //>> v_swmmac_f16_16x16x32_f16 v[#h0:#h1], v[#_:#_], v[#_:#_], v#_
   //; success = (int(h1) - int(h0) == 1)
   //>> v_swmmac_f32_16x16x32_bf16 v[#_:#_], v[#_:#_], v[#_:#_], v#_ index_key:1
   //>> v_swmmac_bf16_16x16x32_bf16 v[#_:#_], v[#_:#_], v[#_:#_], v#_ index_key:1
   //>> v_swmmac_i32_16x16x32_iu8 v[#_:#_], v#_, v[#_:#_], v#_
   //>> v_swmmac_i32_16x16x32_iu8 v[#_:#_], v#_, v[#_:#_], v#_ index_key:1 neg_lo:[1,1,0] clamp
   //>> v_swmmac_i32_16x16x32_iu4 v[#_:#_], v#_, v#_, v#_ neg_lo:[1,0,0]
   //>> v_swmmac_i32_16x16x32_iu4 v[#_:#_], v#_, v#_, v#_ neg_lo:[0,1,0]
   //>> v_swmmac_i32_16x16x64_iu4 v[#_:#_], v#_, v[#_:#_], v#_ index_key:1 neg_lo:[1,1,0] clamp
   //>> v_swmmac_f32_16x16x32_fp8_fp8 v[#_:#_], v#_, v[#_:#_], v#_
   //>> v_swmmac_f32_16x16x32_fp8_bf8 v[#_:#_], v#_, v[#_:#_], v#_ index_key:1
   //>> v_swmmac_f32_16x16x32_bf8_fp8 v[#_:#_], v#_, v[#_:#_], v#_
   //>> v_swmmac_f32_16x16x32_bf8_bf8 v[#_:#_], v#_, v[#_:#_], v#_ index_key:1
   PipelineBuilder pbld(get_vk_device(GFX12));
   pbld.add_cs(cs);
   pbld.print_ir(VK_SHADER_STAGE_COMPUTE_BIT, "Assembly", true);
END_TEST

static unsigned
count_substr(const std::string& s, const char* needle)
{
   unsigned n = 0;
   size_t pos = 0;
   const size_t len = strlen(needle);
   while ((pos = s.find(needle, pos)) != std::string::npos) {
      n++;
      pos += len;
   }
   return n;
}

static void
print_cs_stack_metrics(PipelineBuilder& pbld)
{
   const std::string asm_str = pbld.get_ir(VK_SHADER_STAGE_COMPUTE_BIT, "Assembly");
   const unsigned ds_load = count_substr(asm_str, "ds_load_");
   const unsigned ds_store = count_substr(asm_str, "ds_store_");
   const unsigned scratch_load = count_substr(asm_str, "scratch_load_");
   const unsigned scratch_store = count_substr(asm_str, "scratch_store_");
   const unsigned cndmask = count_substr(asm_str, "v_cndmask_b32");
   fprintf(output, "subgroup_size: %u\n", pbld.get_subgroup_size(VK_SHADER_STAGE_COMPUTE_BIT));
   fprintf(output, "has_ds: %u\n", (ds_load > 0 && ds_store > 0) ? 1u : 0u);
   fprintf(output, "has_scratch: %u\n", (scratch_load > 0 && scratch_store > 0) ? 1u : 0u);
   fprintf(output, "cndmask_small: %u\n", cndmask <= 8 ? 1u : 0u);
}

BEGIN_TEST(isel.gfx12.cs_private_stack_alu_lds_wave32)
   /* Pure-ALU 128 B dynamically indexed private stack in a loop at wg=64 selects
    * Wave32 and promotes to bank-conflict-free LDS (no VMEM latency to hide). */
   if (!set_variant(GFX12))
      return;

   QoShaderModuleCreateInfo cs = qoShaderModuleCreateInfoGLSL(COMPUTE,
      layout(local_size_x = 64) in;
      layout(binding = 0) buffer Buf {
         uint nodes[];
      };
      void main() {
         uint gid = gl_GlobalInvocationID.x;
         uint seed = nodes[gid];
         uint limit = (seed & 63u) + 1u;
         uint stack[32];
         uint sp = 1u;
         stack[0] = seed;
         uint acc = 0u;
         for (uint step = 0u; step < limit && sp > 0u; step++) {
            sp--;
            uint cur = stack[sp];
            acc ^= cur;
            uint next = (cur * 1664525u + 1013904223u) ^ step;
            if ((next & 1u) != 0u && sp < 31u) {
               stack[sp] = next;
               sp++;
            }
            if ((next & 2u) != 0u && sp < 31u) {
               stack[sp] = next ^ 0x9e3779b9u;
               sp++;
            }
         }
         nodes[gid] = acc;
      }
   );

   //>> subgroup_size: 32
   //! has_ds: 1
   //! has_scratch: 0
   //! cndmask_small: 1
   PipelineBuilder pbld(get_vk_device(GFX12));
   pbld.add_cs(cs);
   print_cs_stack_metrics(pbld);
END_TEST

BEGIN_TEST(isel.gfx12.cs_private_stack_vmem_64b_lds_wave32)
   /* A 64 B dynamically indexed stack in a VMEM loop at wg=64 uses 4096 B LDS/WG,
    * keeping full 16 Wave32/SIMD occupancy (zero occupancy loss), so it promotes to LDS. */
   if (!set_variant(GFX12))
      return;

   QoShaderModuleCreateInfo cs = qoShaderModuleCreateInfoGLSL(COMPUTE,
      layout(local_size_x = 64) in;
      layout(binding = 0) buffer Buf {
         uint nodes[];
      };
      void main() {
         uint gid = gl_GlobalInvocationID.x;
         uint stack[16];
         uint sp = 1u;
         stack[0] = nodes[gid];
         uint acc = 0u;
         while (sp > 0u) {
            sp--;
            uint cur = stack[sp];
            acc ^= cur;
            uint child = nodes[cur & 1023u];
            if (child != 0u && sp < 15u) {
               stack[sp] = child;
               sp++;
            }
         }
         nodes[gid] = acc;
      }
   );

   //>> subgroup_size: 32
   //! has_ds: 1
   //! has_scratch: 0
   //! cndmask_small: 1
   PipelineBuilder pbld(get_vk_device(GFX12));
   pbld.add_cs(cs);
   print_cs_stack_metrics(pbld);
END_TEST

BEGIN_TEST(isel.gfx12.cs_private_stack_vmem_128b_stays_vgpr_wave64)
   /* A 128 B stack in a VMEM-latency loop at wg=64 declines LDS promotion (LDS=0)
    * and stays in VGPRs; keep Wave64 so thread occupancy stays 640/SIMD instead of
    * dropping to 512/SIMD with Wave32. */
   if (!set_variant(GFX12))
      return;

   QoShaderModuleCreateInfo cs = qoShaderModuleCreateInfoGLSL(COMPUTE,
      layout(local_size_x = 64) in;
      layout(binding = 0) buffer Buf {
         uint nodes[];
      };
      void main() {
         uint gid = gl_GlobalInvocationID.x;
         uint stack[32];
         uint sp = 1u;
         stack[0] = nodes[gid];
         uint acc = 0u;
         while (sp > 0u) {
            sp--;
            uint cur = stack[sp];
            acc ^= cur;
            uint child = nodes[cur & 1023u];
            if (child != 0u && sp < 31u) {
               stack[sp] = child;
               sp++;
            }
         }
         nodes[gid] = acc;
      }
   );

   //>> subgroup_size: 64
   //! has_ds: 0
   //! has_scratch: 0
   PipelineBuilder pbld(get_vk_device(GFX12));
   pbld.add_cs(cs);
   print_cs_stack_metrics(pbld);
END_TEST

struct ScopedEnvVar {
   std::string name;
   bool had_prev;
   std::string prev;
   ScopedEnvVar(const char* k, const char* v) : name(k), had_prev(false)
   {
      const char* old = getenv(k);
      if (old) {
         had_prev = true;
         prev = old;
      }
      if (v)
         setenv(k, v, 1);
      else
         unsetenv(k);
   }
   ~ScopedEnvVar()
   {
      if (had_prev)
         setenv(name.c_str(), prev.c_str(), 1);
      else
         unsetenv(name.c_str());
   }
};

BEGIN_TEST(isel.gfx12.cs_vmem_stack_scratch_wave64)
   /* With GARNET_GFX12_CS_VMEM_STACK_SCRATCH=1, a 128 B stack in a VMEM loop lowers
    * to GL0/L1-cached scratch on Wave64 (LDS=0, eliminating the VGPR mux tree). */
   if (!set_variant(GFX12))
      return;

   ScopedEnvVar e1("GARNET_GFX12_CS_VMEM_STACK_SCRATCH", "1");
   ScopedEnvVar e2("GARNET_GFX12_CS_SOA_LDS_STACK", "0");

   QoShaderModuleCreateInfo cs = qoShaderModuleCreateInfoGLSL(COMPUTE,
      layout(local_size_x = 64) in;
      layout(binding = 0) buffer Buf {
         uint nodes[];
      };
      void main() {
         uint gid = gl_GlobalInvocationID.x;
         uint stack[32];
         uint sp = 1u;
         stack[0] = nodes[gid];
         uint acc = 0u;
         while (sp > 0u) {
            sp--;
            uint cur = stack[sp];
            acc ^= cur;
            uint child = nodes[cur & 1023u];
            if (child != 0u && sp < 31u) {
               stack[sp] = child;
               sp++;
            }
         }
         nodes[gid] = acc;
      }
   );

   //>> subgroup_size: 64
   //! has_ds: 0
   //! has_scratch: 1
   //! cndmask_small: 1
   //! lds_size: 0
   PipelineBuilder pbld(get_vk_device(GFX12));
   pbld.add_cs(cs);
   print_cs_stack_metrics(pbld);
   fprintf(output, "lds_size: %llu\n",
           (unsigned long long)pbld.get_stat_u64(VK_SHADER_STAGE_COMPUTE_BIT, "LDS size"));
END_TEST

BEGIN_TEST(isel.gfx12.cs_vmem_stack_scratch_wave32)
   /* With GARNET_GFX12_CS_VMEM_STACK_SCRATCH=2, a 128 B stack in a VMEM loop lowers
    * to GL0/L1-cached scratch and selects Wave32. */
   if (!set_variant(GFX12))
      return;

   ScopedEnvVar e1("GARNET_GFX12_CS_VMEM_STACK_SCRATCH", "2");
   ScopedEnvVar e2("GARNET_GFX12_CS_SOA_LDS_STACK", "0");

   QoShaderModuleCreateInfo cs = qoShaderModuleCreateInfoGLSL(COMPUTE,
      layout(local_size_x = 64) in;
      layout(binding = 0) buffer Buf {
         uint nodes[];
      };
      void main() {
         uint gid = gl_GlobalInvocationID.x;
         uint stack[32];
         uint sp = 1u;
         stack[0] = nodes[gid];
         uint acc = 0u;
         while (sp > 0u) {
            sp--;
            uint cur = stack[sp];
            acc ^= cur;
            uint child = nodes[cur & 1023u];
            if (child != 0u && sp < 31u) {
               stack[sp] = child;
               sp++;
            }
         }
         nodes[gid] = acc;
      }
   );

   //>> subgroup_size: 32
   //! has_ds: 0
   //! has_scratch: 1
   //! cndmask_small: 1
   //! lds_size: 0
   PipelineBuilder pbld(get_vk_device(GFX12));
   pbld.add_cs(cs);
   print_cs_stack_metrics(pbld);
   fprintf(output, "lds_size: %llu\n",
           (unsigned long long)pbld.get_stat_u64(VK_SHADER_STAGE_COMPUTE_BIT, "LDS size"));
END_TEST

BEGIN_TEST(isel.gfx12.cs_vmem_stack_soa_lds_wave32)
   /* With GARNET_GFX12_CS_SOA_LDS_STACK=1, a nested uint[1][32] (128 B) VMEM-loop
    * stack uses zero-padding transposed SoA LDS (exact 8192 B for wg=64) on Wave32. */
   if (!set_variant(GFX12))
      return;

   ScopedEnvVar e1("GARNET_GFX12_CS_SOA_LDS_STACK", "1");
   ScopedEnvVar e2("GARNET_GFX12_CS_VMEM_STACK_SCRATCH", "0");

   QoShaderModuleCreateInfo cs = qoShaderModuleCreateInfoGLSL(COMPUTE,
      layout(local_size_x = 64) in;
      layout(binding = 0) buffer Buf {
         uint nodes[];
      };
      void main() {
         uint gid = gl_GlobalInvocationID.x;
         uint stack[1][32];
         uint sp = 1u;
         stack[0][0] = nodes[gid];
         uint acc = 0u;
         while (sp > 0u) {
            sp--;
            uint cur = stack[0][sp];
            acc ^= cur;
            uint child = nodes[cur & 1023u];
            if (child != 0u && sp < 31u) {
               stack[0][sp] = child;
               sp++;
            }
         }
         nodes[gid] = acc;
      }
   );

   //>> subgroup_size: 32
   //! has_ds: 1
   //! has_scratch: 0
   //! cndmask_small: 1
   //! lds_size: 8192
   PipelineBuilder pbld(get_vk_device(GFX12));
   pbld.add_cs(cs);
   print_cs_stack_metrics(pbld);
   fprintf(output, "lds_size: %llu\n",
           (unsigned long long)pbld.get_stat_u64(VK_SHADER_STAGE_COMPUTE_BIT, "LDS size"));
END_TEST

BEGIN_TEST(isel.gfx12.cs_vmem_stack_soa_lds_wave64)
   /* GARNET_GFX12_CS_SOA_LDS_STACK=1 with GARNET_GFX12_CS_DIVERGENT_WAVE32=0 keeps
    * Wave64 while still promoting the 128 B VMEM-loop stack to exact 8192 B SoA LDS. */
   if (!set_variant(GFX12))
      return;

   ScopedEnvVar e1("GARNET_GFX12_CS_SOA_LDS_STACK", "1");
   ScopedEnvVar e2("GARNET_GFX12_CS_DIVERGENT_WAVE32", "0");
   ScopedEnvVar e3("GARNET_GFX12_CS_VMEM_STACK_SCRATCH", "0");

   QoShaderModuleCreateInfo cs = qoShaderModuleCreateInfoGLSL(COMPUTE,
      layout(local_size_x = 64) in;
      layout(binding = 0) buffer Buf {
         uint nodes[];
      };
      void main() {
         uint gid = gl_GlobalInvocationID.x;
         uint stack[32];
         uint sp = 1u;
         stack[0] = nodes[gid];
         uint acc = 0u;
         while (sp > 0u) {
            sp--;
            uint cur = stack[sp];
            acc ^= cur;
            uint child = nodes[cur & 1023u];
            if (child != 0u && sp < 31u) {
               stack[sp] = child;
               sp++;
            }
         }
         nodes[gid] = acc;
      }
   );

   //>> subgroup_size: 64
   //! has_ds: 1
   //! has_scratch: 0
   //! cndmask_small: 1
   //! lds_size: 8192
   PipelineBuilder pbld(get_vk_device(GFX12));
   pbld.add_cs(cs);
   print_cs_stack_metrics(pbld);
   fprintf(output, "lds_size: %llu\n",
           (unsigned long long)pbld.get_stat_u64(VK_SHADER_STAGE_COMPUTE_BIT, "LDS size"));
END_TEST

BEGIN_TEST(isel.gfx12.cs_private_stack_large_scratch_avoidance_lds)
   /* Arrays > 256 B (288 B = uint[72]) would spill to slow VMEM scratch; promote to LDS
    * when within 32 KiB and >= 4 waves/SIMD (18432 B/WG -> 4 Wave32/SIMD at wg=64). */
   if (!set_variant(GFX12))
      return;

   QoShaderModuleCreateInfo cs = qoShaderModuleCreateInfoGLSL(COMPUTE,
      layout(local_size_x = 64) in;
      layout(binding = 0) buffer Buf {
         uint nodes[];
      };
      void main() {
         uint gid = gl_GlobalInvocationID.x;
         uint stack[72];
         uint sp = 1u;
         stack[0] = nodes[gid];
         uint acc = 0u;
         while (sp > 0u) {
            sp--;
            uint cur = stack[sp];
            acc ^= cur;
            uint child = nodes[cur & 1023u];
            if (child != 0u && sp < 71u) {
               stack[sp] = child;
               sp++;
            }
         }
         nodes[gid] = acc;
      }
   );

   //>> subgroup_size: 32
   //! has_ds: 1
   //! has_scratch: 0
   //! cndmask_small: 1
   PipelineBuilder pbld(get_vk_device(GFX12));
   pbld.add_cs(cs);
   print_cs_stack_metrics(pbld);
END_TEST

BEGIN_TEST(isel.gfx12.cs_private_stack_large_scratch_fallback)
   /* When existing shared memory exhausts the 32 KiB LDS budget, a > 256 B (288 B) stack
    * falls back cleanly to VMEM scratch while selecting Wave32. */
   if (!set_variant(GFX12))
      return;

   QoShaderModuleCreateInfo cs = qoShaderModuleCreateInfoGLSL(COMPUTE,
      layout(local_size_x = 64) in;
      layout(binding = 0) buffer Buf {
         uint nodes[];
      };
      shared uint lds_buf[4096];
      void main() {
         uint gid = gl_GlobalInvocationID.x;
         uint lid = gl_LocalInvocationIndex;
         uint idx = (lid + nodes[gid]) % 4096u;
         lds_buf[idx] = nodes[gid];
         barrier();
         uint stack[72];
         uint sp = 1u;
         stack[0] = lds_buf[(idx + 17u) % 4096u];
         uint acc = 0u;
         while (sp > 0u) {
            sp--;
            uint cur = stack[sp];
            acc ^= cur;
            uint child = nodes[cur & 1023u];
            if (child != 0u && sp < 71u) {
               stack[sp] = child;
               sp++;
            }
         }
         nodes[gid] = acc;
      }
   );

   //>> subgroup_size: 32
   //! has_ds: 1
   //! has_scratch: 1
   //! cndmask_small: 1
   PipelineBuilder pbld(get_vk_device(GFX12));
   pbld.add_cs(cs);
   print_cs_stack_metrics(pbld);
END_TEST

BEGIN_TEST(isel.gfx12.cs_private_stack_128b_lds_pressure_stays_vgpr)
   /* Under LDS pressure exceeding 32 KiB, a 128 B stack (<= 256 B threshold) must stay
    * in VGPRs instead of spilling to VMEM scratch. */
   if (!set_variant(GFX12))
      return;

   QoShaderModuleCreateInfo cs = qoShaderModuleCreateInfoGLSL(COMPUTE,
      layout(local_size_x = 64) in;
      layout(binding = 0) buffer Buf {
         uint nodes[];
      };
      shared uint lds_buf[6144];
      void main() {
         uint gid = gl_GlobalInvocationID.x;
         uint lid = gl_LocalInvocationIndex;
         uint idx = (lid + nodes[gid]) % 6144u;
         lds_buf[idx] = nodes[gid];
         barrier();
         uint stack[32];
         uint sp = 1u;
         stack[0] = lds_buf[(idx + 17u) % 6144u];
         uint acc = 0u;
         for (uint step = 0u; step < 32u && sp > 0u; step++) {
            sp--;
            uint cur = stack[sp];
            acc ^= cur;
            uint next = (cur * 1664525u + 1013904223u) ^ step;
            if ((next & 3u) != 0u && sp < 31u) {
               stack[sp] = next;
               sp++;
            }
         }
         nodes[gid] = acc;
      }
   );

   //>> subgroup_size: 64
   //! has_ds: 1
   //! has_scratch: 0
   PipelineBuilder pbld(get_vk_device(GFX12));
   pbld.add_cs(cs);
   print_cs_stack_metrics(pbld);
END_TEST

BEGIN_TEST(isel.gfx12.cs_private_stack_subgroup_stays_wave64)
   /* A shader reading subgroup size is not subgroup-invariant and must stay Wave64,
    * while still promoting a pure-ALU 128 B private stack to LDS (>= 4 waves/SIMD). */
   if (!set_variant(GFX12))
      return;

   QoShaderModuleCreateInfo cs = qoShaderModuleCreateInfoGLSL(COMPUTE,
      QO_EXTENSION GL_KHR_shader_subgroup_basic : require
      layout(local_size_x = 64) in;
      layout(binding = 0) buffer Buf {
         uint nodes[];
      };
      void main() {
         uint gid = gl_GlobalInvocationID.x;
         uint seed = nodes[gid] ^ gl_SubgroupSize;
         uint limit = (seed & 63u) + 1u;
         uint stack[32];
         uint sp = 1u;
         stack[0] = seed;
         uint acc = 0u;
         for (uint step = 0u; step < limit && sp > 0u; step++) {
            sp--;
            uint cur = stack[sp];
            acc ^= cur;
            uint next = (cur * 1664525u + 1013904223u) ^ step;
            if ((next & 1u) != 0u && sp < 31u) {
               stack[sp] = next;
               sp++;
            }
            if ((next & 2u) != 0u && sp < 31u) {
               stack[sp] = next ^ 0x9e3779b9u;
               sp++;
            }
         }
         nodes[gid] = acc;
      }
   );

   //>> subgroup_size: 64
   //! has_ds: 1
   //! has_scratch: 0
   //! cndmask_small: 1
   PipelineBuilder pbld(get_vk_device(GFX12));
   pbld.add_cs(cs);
   print_cs_stack_metrics(pbld);
END_TEST

BEGIN_TEST(isel.gfx12.cs_const_private_array_stays_vgpr_wave64)
   /* Constant-indexed private arrays (e.g. GEMM accumulators) stay VGPR-scalarized
    * and keep default Wave64 (zero LDS/scratch overhead). */
   if (!set_variant(GFX12))
      return;

   QoShaderModuleCreateInfo cs = qoShaderModuleCreateInfoGLSL(COMPUTE,
      layout(local_size_x = 64) in;
      layout(binding = 0) buffer Buf {
         uint data[];
      };
      void main() {
         uint gid = gl_GlobalInvocationID.x;
         uint acc[8];
         for (uint i = 0u; i < 8u; i++)
            acc[i] = data[gid + i];
         for (uint k = 0u; k < 4u; k++) {
            uint v = data[gid + k * 8u];
            for (uint i = 0u; i < 8u; i++)
               acc[i] = acc[i] * 3u + v;
         }
         uint out_v = 0u;
         for (uint i = 0u; i < 8u; i++)
            out_v ^= acc[i];
         data[gid] = out_v;
      }
   );

   //>> subgroup_size: 64
   //! has_ds: 0
   //! has_scratch: 0
   //! cndmask_small: 1
   PipelineBuilder pbld(get_vk_device(GFX12));
   pbld.add_cs(cs);
   print_cs_stack_metrics(pbld);
END_TEST

static std::vector<uint32_t>
build_spv_swmmac_wave64_with_private_stack_loop(bool emit_swmmac)
{
   std::vector<uint32_t> cap, ext, entry, mode, deco, type, body;
   uint32_t nid = 1;
   auto emit = [](std::vector<uint32_t>& v, uint16_t op, std::initializer_list<uint32_t> args) {
      v.push_back((uint32_t)((1u + args.size()) << 16) | op);
      for (uint32_t a : args)
         v.push_back(a);
   };
   auto emit_str = [](std::vector<uint32_t>& v, const char* s) {
      size_t len = strlen(s) + 1;
      for (size_t i = 0; i < len; i += 4) {
         uint32_t w = 0;
         for (size_t j = 0; j < 4 && i + j < len; j++)
            w |= (uint32_t)(uint8_t)s[i + j] << (j * 8);
         v.push_back(w);
      }
   };

   /* Capability: Shader(1) */
   emit(cap, 17, {1});

   uint32_t ext_id = 0;
   if (emit_swmmac) {
      ext_id = nid++;
      const char* ext_name = "SPV_GARNET_rdna4_swmmac";
      uint32_t ext_words = (uint32_t)((strlen(ext_name) + 4) / 4);
      ext.push_back(((2u + ext_words) << 16) | 11u);
      ext.push_back(ext_id);
      emit_str(ext, ext_name);
   }

   /* OpMemoryModel Logical(0) GLSL450(1) */
   emit(ext, 14, {0, 1});

   uint32_t t_void = nid++, t_bool = nid++, t_u32 = nid++, t_v2 = nid++, t_v4 = nid++, t_fn = nid++;
   emit(type, 19, {t_void});
   emit(type, 20, {t_bool});
   emit(type, 21, {t_u32, 32, 0});
   emit(type, 23, {t_v2, t_u32, 2});
   emit(type, 23, {t_v4, t_u32, 4});
   emit(type, 33, {t_fn, t_void});

   uint32_t c_idx[33];
   for (uint32_t i = 0; i <= 32; i++) {
      c_idx[i] = nid++;
      emit(type, 43, {t_u32, c_idx[i], i});
   }
   uint32_t c63 = nid++;
   emit(type, 43, {t_u32, c63, 63});

   /* Function-scope uint stack[32] (128 B >= 64 B) for private-stack loop heuristic */
   uint32_t t_arr32 = nid++, t_ptr_fn_arr32 = nid++, t_ptr_fn_u32 = nid++;
   emit(type, 28, {t_arr32, t_u32, c_idx[32]});
   emit(type, 32, {t_ptr_fn_arr32, 7, t_arr32});
   emit(type, 32, {t_ptr_fn_u32, 7, t_u32});

   /* BuiltIn LocalInvocationIndex (29) */
   uint32_t t_ptr_in_u32 = nid++, var_lid = nid++;
   emit(type, 32, {t_ptr_in_u32, 1, t_u32});
   emit(type, 59, {t_ptr_in_u32, var_lid, 1});
   emit(deco, 71, {var_lid, 11, 29});

   /* Single SSBO binding=0: uint data[] */
   uint32_t t_rta = nid++, t_blk = nid++, t_ptr_blk = nid++, t_ptr_sb = nid++, var_sb = nid++;
   emit(type, 29, {t_rta, t_u32});
   emit(deco, 71, {t_rta, 6, 4});
   emit(type, 30, {t_blk, t_rta});
   emit(deco, 71, {t_blk, 2});
   emit(deco, 72, {t_blk, 0, 35, 0});
   emit(type, 32, {t_ptr_blk, 12, t_blk});
   emit(type, 32, {t_ptr_sb, 12, t_u32});
   emit(type, 59, {t_ptr_blk, var_sb, 12});
   emit(deco, 71, {var_sb, 34, 0});
   emit(deco, 71, {var_sb, 33, 0});

   uint32_t fn_id = nid++;
   entry.push_back(((1u + 2u + 2u + 2u) << 16) | 15u);
   entry.push_back(5u); /* GLCompute */
   entry.push_back(fn_id);
   emit_str(entry, "main");
   entry.push_back(var_lid);
   entry.push_back(var_sb);

   /* local_size_x = 64, no requiredSubgroupSize, no subgroup builtins */
   emit(mode, 16, {fn_id, 17, 64, 1, 1});

   uint32_t lbl_entry = nid++, lbl_hdr = nid++, lbl_body = nid++, lbl_cont = nid++, lbl_exit = nid++;
   uint32_t var_stack = nid++;
   emit(body, 248, {lbl_entry});
   emit(body, 59, {t_ptr_fn_arr32, var_stack, 7});

   uint32_t lid = nid++, base = nid++;
   emit(body, 61, {t_u32, lid, var_lid});
   emit(body, 196, {t_u32, base, lid, c_idx[5]});

   auto load_u32 = [&](uint32_t slot) -> uint32_t {
      uint32_t off = nid++, ptr = nid++, val = nid++;
      emit(body, 128, {t_u32, off, base, c_idx[slot]});
      emit(body, 65, {t_ptr_sb, ptr, var_sb, c_idx[0], off});
      emit(body, 61, {t_u32, val, ptr});
      return val;
   };
   auto load_vec = [&](uint32_t n, uint32_t start_slot) -> uint32_t {
      uint32_t res_t = n == 2 ? t_v2 : t_v4;
      uint32_t elems[4];
      for (uint32_t i = 0; i < n; i++)
         elems[i] = load_u32(start_slot + i);
      uint32_t vec = nid++;
      body.push_back((uint32_t)((3u + n) << 16) | 80u); /* OpCompositeConstruct */
      body.push_back(res_t);
      body.push_back(vec);
      for (uint32_t i = 0; i < n; i++)
         body.push_back(elems[i]);
      return vec;
   };

   /* Wave64 swmmac operands (a:v2, b:v4, idx:u32, c:v4) loaded prior to the pure-ALU loop */
   uint32_t a2 = load_vec(2, 0);
   uint32_t b4 = load_vec(4, 2);
   uint32_t idx = load_u32(6);
   uint32_t c4 = load_vec(4, 7);

   uint32_t seed = nid++, seed_mask = nid++, limit = nid++, p0 = nid++;
   emit(body, 81, {t_u32, seed, a2, 0});
   emit(body, 199, {t_u32, seed_mask, seed, c63});
   emit(body, 128, {t_u32, limit, seed_mask, c_idx[1]});
   emit(body, 65, {t_ptr_fn_u32, p0, var_stack, c_idx[0]});
   emit(body, 62, {p0, seed});
   emit(body, 249, {lbl_hdr});

   /* Pure-ALU dynamically indexed 128 B private stack loop */
   uint32_t step = nid++, sp = nid++, acc = nid++;
   uint32_t step_next = nid++, sp_next = nid++, acc_next = nid++;
   emit(body, 248, {lbl_hdr});
   emit(body, 245, {t_u32, step, c_idx[0], lbl_entry, step_next, lbl_cont});
   emit(body, 245, {t_u32, sp, c_idx[1], lbl_entry, sp_next, lbl_cont});
   emit(body, 245, {t_u32, acc, c_idx[0], lbl_entry, acc_next, lbl_cont});
   uint32_t cond1 = nid++, cond2 = nid++, cond = nid++;
   emit(body, 177, {t_bool, cond1, step, limit});
   emit(body, 173, {t_bool, cond2, sp, c_idx[0]});
   emit(body, 167, {t_bool, cond, cond1, cond2});
   emit(body, 246, {lbl_exit, lbl_cont, 0});
   emit(body, 250, {cond, lbl_body, lbl_exit});

   emit(body, 248, {lbl_body});
   uint32_t sp_dec = nid++, sp_idx = nid++, p_rd = nid++, cur = nid++;
   emit(body, 130, {t_u32, sp_dec, sp, c_idx[1]});
   emit(body, 199, {t_u32, sp_idx, sp_dec, c_idx[31]});
   emit(body, 65, {t_ptr_fn_u32, p_rd, var_stack, sp_idx});
   emit(body, 61, {t_u32, cur, p_rd});
   emit(body, 198, {t_u32, acc_next, acc, cur});
   uint32_t next_v = nid++, next_idx = nid++, p_wr = nid++, bit = nid++, sp_inc = nid++;
   emit(body, 128, {t_u32, next_v, cur, step});
   emit(body, 199, {t_u32, next_idx, next_v, c_idx[31]});
   emit(body, 65, {t_ptr_fn_u32, p_wr, var_stack, next_idx});
   emit(body, 62, {p_wr, next_v});
   emit(body, 199, {t_u32, bit, next_v, c_idx[1]});
   emit(body, 128, {t_u32, sp_inc, sp_dec, bit});
   emit(body, 128, {t_u32, sp_next, sp_inc, c_idx[1]});
   emit(body, 249, {lbl_cont});

   emit(body, 248, {lbl_cont});
   emit(body, 128, {t_u32, step_next, step, c_idx[1]});
   emit(body, 249, {lbl_hdr});

   emit(body, 248, {lbl_exit});
   uint32_t idx_dyn = nid++, out0 = nid++, dst_ptr = nid++;
   emit(body, 198, {t_u32, idx_dyn, idx, acc});
   if (emit_swmmac) {
      uint32_t res = nid++;
      emit(body, 12, {t_v4, res, ext_id, 0, a2, b4, idx_dyn, c4, c_idx[0]});
      emit(body, 81, {t_u32, out0, res, 0});
   } else {
      uint32_t b0 = nid++, c0_v = nid++, t0 = nid++;
      emit(body, 81, {t_u32, b0, b4, 0});
      emit(body, 81, {t_u32, c0_v, c4, 0});
      emit(body, 198, {t_u32, t0, idx_dyn, b0});
      emit(body, 198, {t_u32, out0, t0, c0_v});
   }
   emit(body, 65, {t_ptr_sb, dst_ptr, var_sb, c_idx[0], base});
   emit(body, 62, {dst_ptr, out0});
   emit(body, 253, {});

   std::vector<uint32_t> out = {0x07230203u, 0x00010500u, 0u, nid, 0u};
   for (auto* sec : {&cap, &ext, &entry, &mode, &deco, &type})
      out.insert(out.end(), sec->begin(), sec->end());
   emit(out, 54, {t_void, fn_id, 0, t_fn});
   out.insert(out.end(), body.begin(), body.end());
   emit(out, 56, {});
   return out;
}

BEGIN_TEST(isel.gfx12.swmmac_wave64_beats_divergent_wave32)
   /* Verify Wave64 SPV_GARNET_rdna4_swmmac strictly takes precedence over
    * GARNET_GFX12_CS_DIVERGENT_WAVE32 on a compute shader with a dynamically
    * indexed 128 B private stack loop and no requiredSubgroupSize:
    * 1) Without swmmac, the exact same stack loop selects Wave32 and promotes to LDS.
    * 2) With Wave64 swmmac, RADV pins Wave64 (while still promoting the stack to LDS)
    *    and emits Wave64 v_swmmac_f32_16x16x32_f16 (d:v4, a:v2, b:v4). */
   if (!set_variant(GFX12))
      return;

   QoShaderDecl decls[1] = {{"buf", "", QoShaderDeclType_ssbo, 0, 0, 0, 0}};
   VkDevice dev = get_vk_device(GFX12);

   //>> baseline:
   //! subgroup_size: 32
   //! has_ds: 1
   //! has_scratch: 0
   //! cndmask_small: 1
   {
      std::vector<uint32_t> spv_base = build_spv_swmmac_wave64_with_private_stack_loop(false);
      QoShaderModuleCreateInfo cs_base = {
         .pNext = NULL,
         .spirvSize = spv_base.size() * sizeof(uint32_t),
         .pSpirv = spv_base.data(),
         .declarationCount = 1,
         .pDeclarations = decls,
         .stage = VK_SHADER_STAGE_COMPUTE_BIT,
      };
      fprintf(output, "baseline:\n");
      PipelineBuilder pbld_base(dev);
      pbld_base.add_cs(cs_base);
      print_cs_stack_metrics(pbld_base);
   }

   //! swmmac_w64:
   //! subgroup_size: 64
   //! has_ds: 1
   //! has_scratch: 0
   //! cndmask_small: 1
   //>> v_swmmac_f32_16x16x32_f16 v[#d0:#d1], v[#a0:#a1], v[#b0:#b1], v#_
   //; success = (int(d1) - int(d0) == 3 and int(a1) - int(a0) == 1 and int(b1) - int(b0) == 3)
   {
      std::vector<uint32_t> spv_sw = build_spv_swmmac_wave64_with_private_stack_loop(true);
      QoShaderModuleCreateInfo cs_sw = {
         .pNext = NULL,
         .spirvSize = spv_sw.size() * sizeof(uint32_t),
         .pSpirv = spv_sw.data(),
         .declarationCount = 1,
         .pDeclarations = decls,
         .stage = VK_SHADER_STAGE_COMPUTE_BIT,
      };
      fprintf(output, "swmmac_w64:\n");
      PipelineBuilder pbld_sw(dev);
      pbld_sw.add_cs(cs_sw);
      print_cs_stack_metrics(pbld_sw);
      pbld_sw.print_ir(VK_SHADER_STAGE_COMPUTE_BIT, "Assembly", true);
   }
END_TEST
