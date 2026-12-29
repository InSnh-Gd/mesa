/*
 * Copyright © 2026 InSnh-Gd
 *
 * SPDX-License-Identifier: MIT
 */
#include "helpers.h"

using namespace aco;

BEGIN_TEST(combine_delay_alu.wait_alu)
   for (amd_gfx_level gfx : {GFX11, GFX12}) {
      if (!setup_cs(NULL, gfx))
         continue;

      /* GFX12 must not merge across s_wait_alu, but must still merge after it. */
      //>> p_unit_test 0
      //~gfx11! s_delay_alu valu_dep_1 skip_2 valu_dep_2
      //~gfx12! s_delay_alu valu_dep_1
      //! p_unit_test 1
      //! s_waitcnt_depctr sa_sdst(0)
      //! p_unit_test 2
      //~gfx12! s_delay_alu valu_dep_2 next valu_dep_3
      //! p_unit_test 3
      //~gfx11! s_delay_alu valu_dep_3
      //! p_unit_test 4
      bld.pseudo(aco_opcode::p_unit_test, Operand::c32(0));
      bld.sopp(aco_opcode::s_delay_alu, (unsigned)alu_delay_wait::VALU_DEP_1);
      bld.pseudo(aco_opcode::p_unit_test, Operand::c32(1));
      bld.sopp(aco_opcode::s_waitcnt_depctr, 0xfffe);
      bld.pseudo(aco_opcode::p_unit_test, Operand::c32(2));
      bld.sopp(aco_opcode::s_delay_alu, (unsigned)alu_delay_wait::VALU_DEP_2);
      bld.pseudo(aco_opcode::p_unit_test, Operand::c32(3));
      bld.sopp(aco_opcode::s_delay_alu, (unsigned)alu_delay_wait::VALU_DEP_3);
      bld.pseudo(aco_opcode::p_unit_test, Operand::c32(4));

      finish_combine_delay_alu_test();
   }
END_TEST
