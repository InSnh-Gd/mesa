/*
 * Copyright 2026 Garnet Contributors
 * SPDX-License-Identifier: MIT
 *
 * Public C ABI exported by libvulkan_radeon for Darwin GFX12 compute PM4 ACO
 * shader export and GPU timeline syncobj PM4 submission (v1).
 * Layout must match src/garnet-metal/core/gm_radv_darwin_abi.h byte-for-byte.
 */
#ifndef RADV_DARWIN_PM4_H
#define RADV_DARWIN_PM4_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "rdna4_native_abi.h"

#ifdef __cplusplus
extern "C" {
#define RADV_DARWIN_PM4_STATIC_ASSERT(c, m) static_assert(c, m)
#else
#define RADV_DARWIN_PM4_STATIC_ASSERT(c, m) _Static_assert(c, m)
#endif

#ifndef RADV_DARWIN_COMPUTE_PM4_ABI_V1

/* ---- Compute PM4 ACO Shader Export ABI (v1) ---- */
#define RADV_DARWIN_COMPUTE_PM4_ABI_V1      1u
#define RADV_DARWIN_COMPUTE_MAX_SETS        32u
#define RADV_DARWIN_COMPUTE_MAX_USER_SGPRS  16u

/* Feature and layout flags for radv_darwin_compute_pm4_v1.flags */
#define RADV_DARWIN_CS_PM4_F_USES_SCRATCH               (1u << 0)
#define RADV_DARWIN_CS_PM4_F_USES_INDIRECT_DESC         (1u << 1)
#define RADV_DARWIN_CS_PM4_F_LOADS_PUSH_CONSTANTS       (1u << 2)
#define RADV_DARWIN_CS_PM4_F_CAN_INLINE_ALL_PUSH_CONST  (1u << 3)
#define RADV_DARWIN_CS_PM4_F_LOADS_DYNAMIC_OFFSETS      (1u << 4)
#define RADV_DARWIN_CS_PM4_F_LOADS_DYNAMIC_OFFSET_ADDR  (1u << 5)
#define RADV_DARWIN_CS_PM4_F_USES_GRID_SIZE             (1u << 6)
#define RADV_DARWIN_CS_PM4_F_GRID_SIZE_IN_USER_SGPR     (1u << 7)
#define RADV_DARWIN_CS_PM4_F_USES_CS_STATE              (1u << 8)
#define RADV_DARWIN_CS_PM4_F_USES_SAMPLER               (1u << 9)
#define RADV_DARWIN_CS_PM4_F_DESCRIPTOR_HEAP            (1u << 10)
#define RADV_DARWIN_CS_PM4_F_WAVE32                     (1u << 11)
#define RADV_DARWIN_CS_PM4_F_WGP_MODE                   (1u << 12)

typedef struct radv_darwin_user_sgpr_loc_v1 {
   int8_t  sgpr_idx;  /* -1 if unused, else 0..15 */
   uint8_t num_sgprs; /* 0 if unused, else SGPR count */
} radv_darwin_user_sgpr_loc_v1;
RADV_DARWIN_PM4_STATIC_ASSERT(sizeof(radv_darwin_user_sgpr_loc_v1) == 2u,
                              "radv_darwin_user_sgpr_loc_v1 must be 2 B");

typedef struct radv_darwin_compute_user_sgpr_locs_v1 {
   uint32_t descriptor_sets_enabled; /* bitmask of enabled descriptor_sets[0..31] */
   uint32_t reserved0;
   radv_darwin_user_sgpr_loc_v1 descriptor_sets[RADV_DARWIN_COMPUTE_MAX_SETS];
   radv_darwin_user_sgpr_loc_v1 indirect_descriptors;            /* AC_UD_INDIRECT_DESCRIPTORS */
   radv_darwin_user_sgpr_loc_v1 push_constants;                  /* AC_UD_PUSH_CONSTANTS */
   radv_darwin_user_sgpr_loc_v1 inline_push_constants;           /* AC_UD_INLINE_PUSH_CONSTANTS */
   radv_darwin_user_sgpr_loc_v1 dynamic_descriptors;             /* AC_UD_DYNAMIC_DESCRIPTORS */
   radv_darwin_user_sgpr_loc_v1 dynamic_descriptors_offset_addr; /* AC_UD_DYNAMIC_DESCRIPTORS_OFFSET_ADDR */
   radv_darwin_user_sgpr_loc_v1 cs_grid_size;                    /* AC_UD_CS_GRID_SIZE */
   radv_darwin_user_sgpr_loc_v1 cs_state;                        /* AC_UD_CS_STATE */
   radv_darwin_user_sgpr_loc_v1 cs_sbt_descriptors;              /* AC_UD_CS_SBT_DESCRIPTORS */
} radv_darwin_compute_user_sgpr_locs_v1;
RADV_DARWIN_PM4_STATIC_ASSERT(sizeof(radv_darwin_compute_user_sgpr_locs_v1) == 88u,
                              "radv_darwin_compute_user_sgpr_locs_v1 must be 88 B");

typedef struct radv_darwin_compute_pm4_v1 {
   uint32_t abi_version;               /* RADV_DARWIN_COMPUTE_PM4_ABI_V1 (1) */
   uint32_t struct_size;               /* caller sets 0 or sizeof(*out); filled with sizeof(*out) */
   uint64_t code_va;                   /* resident 256B-aligned GPU VA (valid while VkPipeline lives) */
   uint32_t code_size;                 /* compiled code allocation byte length */
   uint32_t exec_size;                 /* executable instruction byte length */
   uint32_t rsrc1;                     /* COMPUTE_PGM_RSRC1 */
   uint32_t rsrc2;                     /* COMPUTE_PGM_RSRC2 */
   uint32_t rsrc3;                     /* COMPUTE_PGM_RSRC3 */
   uint32_t compute_resource_limits;   /* precomputed COMPUTE_RESOURCE_LIMITS */
   uint32_t compute_num_thread[3];     /* precomputed COMPUTE_NUM_THREAD_{X,Y,Z} */
   uint32_t cs_local_size[3];          /* workgroup block_size[0..2] */
   uint32_t wave_size;                 /* 32 or 64 */
   uint32_t lds_size_bytes;            /* static LDS bytes required by shader */
   uint32_t scratch_bytes_per_wave;    /* 0 on eligible shaders */
   uint32_t address32_hi;              /* high 32 bits for RADV 32-bit pointer user SGPRs */
   uint32_t num_user_sgprs;            /* total user SGPR count (0..16) */
   uint32_t push_constant_size;        /* push constant byte size */
   uint32_t num_sgprs;                 /* allocated SGPR count */
   uint32_t num_vgprs;                 /* allocated VGPR count */
   uint32_t flags;                     /* RADV_DARWIN_CS_PM4_F_* */
   uint32_t gc_version;                /* live GC IP version (major<<16 | minor<<8 | rev) */
   uint64_t inline_push_constant_mask; /* 64-bit mask of inlined push-constant dwords */
   uint64_t pipeline_hash;             /* RADV pipeline hash */
   radv_darwin_compute_user_sgpr_locs_v1 user_sgpr_locs;
   uint64_t reserved[4];
} radv_darwin_compute_pm4_v1;
RADV_DARWIN_PM4_STATIC_ASSERT(sizeof(radv_darwin_compute_pm4_v1) == 240u,
                              "radv_darwin_compute_pm4_v1 must be 240 B");
RADV_DARWIN_PM4_STATIC_ASSERT(offsetof(radv_darwin_compute_pm4_v1, user_sgpr_locs) == 120u,
                              "user_sgpr_locs must start at offset 120");

/* ---- GPU Timeline Syncobj + Typed Compute PM4 Submit ABI (v1) ---- */
#define RADV_DARWIN_PM4_SUBMIT_ABI_V1   1u
#define RADV_DARWIN_PM4_MAX_DEPS        RDNA4N_TIMELINE_MAX_DEPS

#define RADV_DARWIN_PM4_QUEUE_DEFAULT   0u /* derive from VkQueue (COMPUTE->KCQ, GENERAL->KGQ) */
#define RADV_DARWIN_PM4_QUEUE_GFX       1u /* GFX KGQ (RDNA4N_HW_IP_GFX) */
#define RADV_DARWIN_PM4_QUEUE_COMPUTE   2u /* Async Compute KCQ (RDNA4N_HW_IP_COMPUTE) */

#define RADV_DARWIN_PM4_OUT_DEFERRED    RDNA4N_CS_TL_OUT_DEFERRED
#define RADV_DARWIN_PM4_OUT_GPU_WAIT    RDNA4N_CS_TL_OUT_GPU_WAIT
#define RADV_DARWIN_PM4_OUT_GPU_SIGNAL  RDNA4N_CS_TL_OUT_GPU_SIGNAL

typedef struct radv_darwin_timeline_dep_v1 {
   uint32_t syncobj_handle; /* Garnet kernel timeline syncobj handle */
   uint32_t flags;          /* reserved, must be 0 */
   uint64_t value;          /* 64-bit timeline counter value */
} radv_darwin_timeline_dep_v1;
RADV_DARWIN_PM4_STATIC_ASSERT(sizeof(radv_darwin_timeline_dep_v1) == 16u,
                              "radv_darwin_timeline_dep_v1 must be 16 B");

typedef struct radv_darwin_pm4_submit_v1 {
   uint32_t abi_version;    /* must be RADV_DARWIN_PM4_SUBMIT_ABI_V1 (1) */
   uint32_t struct_size;    /* must be sizeof(radv_darwin_pm4_submit_v1) */
   uint64_t ib_va;          /* canonical 48-bit 4B-aligned IB GPU VA in session VM */
   uint32_t ib_dwords;      /* IB length in dwords (1..0xFFFFFu) */
   uint32_t queue_class;    /* RADV_DARWIN_PM4_QUEUE_{DEFAULT,GFX,COMPUTE} */
   uint32_t ib_flags;       /* subset of RDNA4N_IB_FLAG_{PREAMBLE,PREEMPT,TC_WB_NOT_INVALIDATE} */
   uint32_t flags;          /* reserved, must be 0 */
   const radv_darwin_timeline_dep_v1 *waits;
   uint32_t num_waits;      /* 0..RADV_DARWIN_PM4_MAX_DEPS (8) */
   uint32_t num_signals;    /* 0..RADV_DARWIN_PM4_MAX_DEPS (8) */
   const radv_darwin_timeline_dep_v1 *signals;
   uint64_t timeout_ns;     /* 0 => kernel default (5 s) for SW-deferred waits */
   uint64_t *out_seqno;     /* optional: ring-tagged seqno (0 if DEFERRED) */
   uint32_t *out_flags;     /* optional: RADV_DARWIN_PM4_OUT_* status bits */
   uint64_t reserved[2];    /* must be 0 */
} radv_darwin_pm4_submit_v1;
#if UINTPTR_MAX == 0xFFFFFFFFFFFFFFFFull
RADV_DARWIN_PM4_STATIC_ASSERT(sizeof(radv_darwin_pm4_submit_v1) == 96u,
                              "radv_darwin_pm4_submit_v1 must be 96 B on 64-bit");
#endif

#endif /* RADV_DARWIN_COMPUTE_PM4_ABI_V1 */

#ifndef RADV_DARWIN_GFX3D_PM4_ABI_V1

/* ---- Graphics VS+FS PSO & Surface PM4 Export ABI (v1) ---- */
#define RADV_DARWIN_GFX3D_PM4_ABI_V1         1u
#define RADV_DARWIN_SURFACE_PM4_ABI_V1       1u
#define RADV_DARWIN_GFX3D_MAX_RTS            4u
#define RADV_DARWIN_GFX3D_MAX_PS_INPUTS      32u
#define RADV_DARWIN_GFX3D_MAX_USER_SGPRS     32u

/* Feature and layout flags for radv_darwin_gfx3d_pso_v1.flags */
#define RADV_DARWIN_GFX3D_F_VS_WAVE32                (1u << 0)
#define RADV_DARWIN_GFX3D_F_PS_WAVE32                (1u << 1)
#define RADV_DARWIN_GFX3D_F_USES_BASE_INSTANCE       (1u << 2)
#define RADV_DARWIN_GFX3D_F_USES_DRAW_ID             (1u << 3)
#define RADV_DARWIN_GFX3D_F_HAS_VERTEX_BUFFERS       (1u << 4)
#define RADV_DARWIN_GFX3D_F_NGG_PASSTHRU             (1u << 5)
#define RADV_DARWIN_GFX3D_F_USES_INDIRECT_DESC_VS    (1u << 6)
#define RADV_DARWIN_GFX3D_F_USES_INDIRECT_DESC_PS    (1u << 7)
#define RADV_DARWIN_GFX3D_F_PS_CAN_DISCARD           (1u << 8)
#define RADV_DARWIN_GFX3D_F_PS_EARLY_Z               (1u << 9)
#define RADV_DARWIN_GFX3D_F_PS_WRITES_Z              (1u << 10)
#define RADV_DARWIN_GFX3D_F_PS_WRITES_STENCIL        (1u << 11)
#define RADV_DARWIN_GFX3D_F_PS_WRITES_MEMORY         (1u << 12)
#define RADV_DARWIN_GFX3D_F_RASTER_DISCARD           (1u << 13)
#define RADV_DARWIN_GFX3D_F_HAS_RBPLUS               (1u << 14)
#define RADV_DARWIN_GFX3D_F_DUAL_SRC_BLEND           (1u << 15)
#define RADV_DARWIN_GFX3D_F_LOGIC_OP                 (1u << 16)
#define RADV_DARWIN_GFX3D_F_ALPHA_TO_COVERAGE        (1u << 17)

/* Surface descriptor kind and flags for radv_darwin_surface_desc_v1 */
#define RADV_DARWIN_SURFACE_NONE             0u
#define RADV_DARWIN_SURFACE_COLOR            1u
#define RADV_DARWIN_SURFACE_DEPTH_STENCIL    2u

#define RADV_DARWIN_SURF_F_HAS_DCC           (1u << 0)
#define RADV_DARWIN_SURF_F_HAS_HIZ           (1u << 1)
#define RADV_DARWIN_SURF_F_HAS_DEPTH         (1u << 2)
#define RADV_DARWIN_SURF_F_HAS_STENCIL       (1u << 3)
#define RADV_DARWIN_SURF_F_LINEAR            (1u << 4)
#define RADV_DARWIN_SURF_F_HIZ_WA_PARTIAL    (1u << 5)

typedef struct radv_darwin_gfx3d_stage_sgprs_v1 {
   uint32_t descriptor_sets_enabled; /* bitmask of enabled descriptor_sets[0..31] */
   uint32_t reserved0;
   radv_darwin_user_sgpr_loc_v1 descriptor_sets[RADV_DARWIN_COMPUTE_MAX_SETS];
   radv_darwin_user_sgpr_loc_v1 indirect_descriptors;            /* AC_UD_INDIRECT_DESCRIPTORS */
   radv_darwin_user_sgpr_loc_v1 push_constants;                  /* AC_UD_PUSH_CONSTANTS */
   radv_darwin_user_sgpr_loc_v1 inline_push_constants;           /* AC_UD_INLINE_PUSH_CONSTANTS */
   radv_darwin_user_sgpr_loc_v1 dynamic_descriptors;             /* AC_UD_DYNAMIC_DESCRIPTORS */
   radv_darwin_user_sgpr_loc_v1 dynamic_descriptors_offset_addr; /* AC_UD_DYNAMIC_DESCRIPTORS_OFFSET_ADDR */
   radv_darwin_user_sgpr_loc_v1 vs_vertex_buffers;               /* AC_UD_VS_VERTEX_BUFFERS */
   radv_darwin_user_sgpr_loc_v1 vs_base_vertex_start_instance;   /* AC_UD_VS_BASE_VERTEX_START_INSTANCE */
   radv_darwin_user_sgpr_loc_v1 ngg_lds_layout;                  /* AC_UD_NGG_LDS_LAYOUT */
   radv_darwin_user_sgpr_loc_v1 ngg_state;                       /* AC_UD_NGG_STATE */
   radv_darwin_user_sgpr_loc_v1 ps_state;                        /* AC_UD_PS_STATE */
   radv_darwin_user_sgpr_loc_v1 view_index;                      /* AC_UD_VIEW_INDEX */
   radv_darwin_user_sgpr_loc_v1 reserved_loc;                    /* must be {-1, 0} */
} radv_darwin_gfx3d_stage_sgprs_v1;
RADV_DARWIN_PM4_STATIC_ASSERT(sizeof(radv_darwin_gfx3d_stage_sgprs_v1) == 96u,
                              "radv_darwin_gfx3d_stage_sgprs_v1 must be 96 B");

typedef struct radv_darwin_gfx3d_pso_v1 {
   uint32_t abi_version;                  /* RADV_DARWIN_GFX3D_PM4_ABI_V1 (1) */
   uint32_t struct_size;                  /* caller sets 0 or sizeof(*out); filled with sizeof(*out) */
   uint32_t gc_version;                   /* live GC IP version (major<<16 | minor<<8 | rev) */
   uint32_t address32_hi;                 /* high 32 bits for RADV 32-bit pointer user SGPRs */
   uint64_t pipeline_hash;                /* RADV pipeline hash */
   uint32_t flags;                        /* RADV_DARWIN_GFX3D_F_* */
   uint32_t color_target_count;           /* validated MRT count (0..RADV_DARWIN_GFX3D_MAX_RTS) */

   /* NGG Vertex Shader (GFX12 HW GS stage) */
   uint64_t vs_code_va;                   /* resident 256B-aligned GPU VA (valid while VkPipeline lives) */
   uint32_t vs_code_size;                 /* compiled code allocation byte length */
   uint32_t vs_exec_size;                 /* executable instruction byte length */
   uint32_t vs_rsrc1;                     /* SPI_SHADER_PGM_RSRC1_GS */
   uint32_t vs_rsrc2;                     /* SPI_SHADER_PGM_RSRC2_GS */
   uint32_t vs_rsrc4;                     /* SPI_SHADER_PGM_RSRC4_GS */
   uint32_t vs_num_user_sgprs;            /* 0..32 */
   uint32_t vs_push_constant_size;        /* push constant bytes */
   uint32_t vs_ngg_lds_layout_val;        /* precomputed AC_UD_NGG_LDS_LAYOUT word */
   uint64_t vs_inline_push_constant_mask; /* 64-bit mask of inlined push-constant dwords */

   /* Fragment Shader (GFX12 HW PS stage) */
   uint64_t ps_code_va;                   /* resident 256B-aligned GPU VA (valid while VkPipeline lives) */
   uint32_t ps_code_size;                 /* compiled code allocation byte length */
   uint32_t ps_exec_size;                 /* executable instruction byte length */
   uint32_t ps_rsrc1;                     /* SPI_SHADER_PGM_RSRC1_PS */
   uint32_t ps_rsrc2;                     /* SPI_SHADER_PGM_RSRC2_PS */
   uint32_t ps_rsrc4;                     /* SPI_SHADER_PGM_RSRC4_PS */
   uint32_t ps_num_user_sgprs;            /* 0..32 */
   uint32_t ps_push_constant_size;        /* push constant bytes */
   uint32_t ps_num_inputs;                /* valid entries in spi_ps_input_cntl[] (0..32) */
   uint64_t ps_inline_push_constant_mask; /* 64-bit mask of inlined push-constant dwords */

   /* Precomputed RADV GFX12 SH / Context / UConfig register templates */
   uint32_t spi_shader_gs_out_config_ps;  /* R_00B0C4_SPI_SHADER_GS_OUT_CONFIG_PS */
   uint32_t pa_cl_vs_out_cntl;            /* R_028818_PA_CL_VS_OUT_CNTL */
   uint32_t vgt_gs_instance_cnt;          /* R_028B3C_VGT_GS_INSTANCE_CNT */
   uint32_t spi_shader_idx_format;        /* R_028648_SPI_SHADER_IDX_FORMAT */
   uint32_t spi_shader_pos_format;        /* R_02864C_SPI_SHADER_POS_FORMAT */
   uint32_t ge_max_output_per_subgroup;   /* R_0287FC_GE_MAX_OUTPUT_PER_SUBGROUP */
   uint32_t ge_ngg_subgrp_cntl;           /* R_028B4C_GE_NGG_SUBGRP_CNTL */
   uint32_t ge_cntl;                      /* R_03096C_GE_CNTL */
   uint32_t vgt_primitiveid_en;           /* R_030988_VGT_PRIMITIVEID_EN */
   uint32_t vgt_shader_stages_en;         /* R_028A98_VGT_SHADER_STAGES_EN */
   uint32_t vgt_draw_payload_cntl;        /* R_028AA0_VGT_DRAW_PAYLOAD_CNTL */
   uint32_t spi_ps_in_control;            /* R_028640_SPI_PS_IN_CONTROL */
   uint32_t spi_shader_z_format;          /* R_028650_SPI_SHADER_Z_FORMAT */
   uint32_t spi_shader_col_format;        /* R_028654_SPI_SHADER_COL_FORMAT (compacted) */
   uint32_t spi_baryc_cntl;               /* R_028658_SPI_BARYC_CNTL */
   uint32_t spi_ps_input_ena;             /* R_02865C_SPI_PS_INPUT_ENA */
   uint32_t spi_ps_input_addr;            /* R_028660_SPI_PS_INPUT_ADDR */
   uint32_t db_shader_control;            /* R_02806C_DB_SHADER_CONTROL */
   uint32_t pa_sc_hisz_control;           /* R_028BBC_PA_SC_HISZ_CONTROL */
   uint32_t cb_target_mask;               /* R_028850_CB_TARGET_MASK */
   uint32_t cb_shader_mask;               /* R_028854_CB_SHADER_MASK */
   uint32_t cb_color_control;             /* R_028858_CB_COLOR_CONTROL */
   uint32_t db_depth_control;             /* R_028070_DB_DEPTH_CONTROL (pipeline base) */
   uint32_t db_stencil_control;           /* R_028074_DB_STENCIL_CONTROL (pipeline base) */
   uint32_t pa_cl_clip_cntl;              /* R_028810_PA_CL_CLIP_CNTL (pipeline base) */
   uint32_t pa_su_sc_mode_cntl;           /* R_02881C_PA_SU_SC_MODE_CNTL (pipeline base) */
   uint32_t pa_sc_mode_cntl_1_no_hiz;     /* R_028A4C_PA_SC_MODE_CNTL_1 (walk_align8=1) */
   uint32_t pa_sc_mode_cntl_1_hiz;        /* R_028A4C_PA_SC_MODE_CNTL_1 (walk_align8=0 for HiZ) */
   uint32_t cb_blend_control[RADV_DARWIN_GFX3D_MAX_RTS];  /* R_028780_CB_BLEND0..3_CONTROL */
   uint32_t sx_mrt_blend_opt[RADV_DARWIN_GFX3D_MAX_RTS];  /* R_028760_SX_MRT0..3_BLEND_OPT */
   uint32_t spi_ps_input_cntl[RADV_DARWIN_GFX3D_MAX_PS_INPUTS]; /* R_028664_SPI_PS_INPUT_CNTL_0..31 */

   radv_darwin_gfx3d_stage_sgprs_v1 vs_sgprs;
   radv_darwin_gfx3d_stage_sgprs_v1 ps_sgprs;
   uint64_t reserved[4];
} radv_darwin_gfx3d_pso_v1;
RADV_DARWIN_PM4_STATIC_ASSERT(sizeof(radv_darwin_gfx3d_pso_v1) == 624u,
                              "radv_darwin_gfx3d_pso_v1 must be 624 B");
RADV_DARWIN_PM4_STATIC_ASSERT(offsetof(radv_darwin_gfx3d_pso_v1, vs_sgprs) == 400u,
                              "vs_sgprs must start at offset 400");
RADV_DARWIN_PM4_STATIC_ASSERT(offsetof(radv_darwin_gfx3d_pso_v1, ps_sgprs) == 496u,
                              "ps_sgprs must start at offset 496");

typedef struct radv_darwin_surface_desc_v1 {
   uint32_t abi_version;            /* RADV_DARWIN_SURFACE_PM4_ABI_V1 (1) */
   uint32_t struct_size;            /* caller sets 0 or sizeof(*out); filled with sizeof(*out) */
   uint32_t gc_version;             /* live GC IP version */
   uint32_t kind;                   /* RADV_DARWIN_SURFACE_{COLOR,DEPTH_STENCIL} */
   uint32_t vk_format;              /* VkFormat */
   uint32_t width;                  /* base-mip extent width */
   uint32_t height;                 /* base-mip extent height */
   uint32_t samples;                /* sample count (must be 1 in v1) */
   uint32_t layer_count;            /* layer count (must be 1 in v1) */
   uint32_t mip_level;              /* base mip level */
   uint32_t flags;                  /* RADV_DARWIN_SURF_F_* */
   uint32_t reserved0;

   /* RADV-computed GFX12 CB_COLORn_* register words (valid when kind == COLOR) */
   uint64_t cb_color_base;          /* shifted >> 8: low32 -> CB_COLORn_BASE, hi -> BASE_EXT */
   uint32_t cb_color_view;          /* R_028C64_CB_COLOR0_VIEW */
   uint32_t cb_color_view2;         /* R_028C68_CB_COLOR0_VIEW2 */
   uint32_t cb_color_attrib;        /* R_028C6C_CB_COLOR0_ATTRIB */
   uint32_t cb_color_fdcc_control;  /* R_028C70_CB_COLOR0_FDCC_CONTROL */
   uint32_t cb_color_attrib2;       /* R_028C78_CB_COLOR0_ATTRIB2 */
   uint32_t cb_color_attrib3;       /* R_028C7C_CB_COLOR0_ATTRIB3 */
   uint32_t cb_color_info;          /* R_028EC0_CB_COLOR0_INFO */
   uint32_t reserved_cb;

   /* RADV-computed GFX12 DB_* / HiZ register words (valid when kind == DEPTH_STENCIL) */
   uint64_t db_z_base;              /* shifted >> 8: low32 -> DB_Z_*_BASE, hi -> BASE_HI */
   uint64_t db_stencil_base;        /* shifted >> 8: low32 -> DB_STENCIL_*_BASE, hi -> BASE_HI */
   uint64_t pa_sc_hiz_base;         /* shifted >> 8: low32 -> PA_SC_HIZ_BASE, hi -> BASE_EXT */
   uint32_t db_depth_view;          /* R_028004_DB_DEPTH_VIEW */
   uint32_t db_depth_view1;         /* R_028008_DB_DEPTH_VIEW1 */
   uint32_t db_render_override2;    /* R_028010_DB_RENDER_OVERRIDE2 */
   uint32_t db_render_control;      /* R_028000_DB_RENDER_CONTROL */
   uint32_t db_depth_size_xy;       /* R_028014_DB_DEPTH_SIZE_XY */
   uint32_t db_z_info;              /* R_028018_DB_Z_INFO */
   uint32_t db_stencil_info;        /* R_02801C_DB_STENCIL_INFO */
   uint32_t pa_sc_hiz_info;         /* R_028B94_PA_SC_HIZ_INFO */
   uint32_t pa_sc_hiz_size_xy;      /* R_028BA4_PA_SC_HIZ_SIZE_XY */
   uint32_t reserved_ds;

   uint64_t reserved[4];
} radv_darwin_surface_desc_v1;
RADV_DARWIN_PM4_STATIC_ASSERT(sizeof(radv_darwin_surface_desc_v1) == 184u,
                              "radv_darwin_surface_desc_v1 must be 184 B");
RADV_DARWIN_PM4_STATIC_ASSERT(offsetof(radv_darwin_surface_desc_v1, cb_color_base) == 48u,
                              "cb_color_base must start at offset 48");
RADV_DARWIN_PM4_STATIC_ASSERT(offsetof(radv_darwin_surface_desc_v1, db_z_base) == 88u,
                              "db_z_base must start at offset 88");

#endif /* RADV_DARWIN_GFX3D_PM4_ABI_V1 */

#if defined(VK_VERSION_1_0)
int radv_darwin_export_compute_pm4_v1(VkDevice device, VkPipeline pipeline,
                                      radv_darwin_compute_pm4_v1 *out);
int radv_darwin_submit_compute_pm4_v1(VkDevice device, VkQueue queue,
                                      const radv_darwin_pm4_submit_v1 *req);
int radv_darwin_cmd_begin_dispatch_overflow_v1(VkCommandBuffer commandBuffer, uint64_t indirect_va,
                                               uint32_t in_host_memory);
int radv_darwin_cmd_end_dispatch_overflow_v1(VkCommandBuffer commandBuffer);
int radv_darwin_wait_seqno_v1(VkDevice device, uint32_t queue_class,
                              uint64_t seqno, uint64_t timeout_ns);
int radv_darwin_export_gfx3d_pm4_v1(VkDevice device, VkPipeline pipeline,
                                    radv_darwin_gfx3d_pso_v1 *out);
int radv_darwin_export_surface_pm4_v1(VkDevice device, VkImageView image_view,
                                      uint32_t aspect_flags,
                                      radv_darwin_surface_desc_v1 *out);
#endif

#ifdef __cplusplus
}
#endif

#endif /* RADV_DARWIN_PM4_H */
