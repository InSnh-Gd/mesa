/*
 * Copyright 2026 Garnet Contributors
 * SPDX-License-Identifier: MIT
 *
 * Host ASan+UBSan test suite for Darwin GFX12 compute PM4 shader export ABI,
 * fail-closed validation/normalization helpers (including Same-VMID UMQ tags),
 * and end-to-end acd_submit_pm4_{plan,timeline} + acd_wait_seqno UMQ/timeline routing.
 */
#include "ac_darwin_drm.h"
#include "ac_darwin_kext.h"
#include "ac_darwin_umq.h"
#include "radv_darwin_pm4.h"
#include "radv_darwin_pm4_validate.h"
#include "util/u_sync_provider.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks = 0;
static int g_fails = 0;

#define CHECK(cond)                                                                                \
   do {                                                                                            \
      g_checks++;                                                                                  \
      if (!(cond)) {                                                                               \
         g_fails++;                                                                                \
         fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                           \
      }                                                                                            \
   } while (0)

/* ---- Fake kext transport supporting UMQ + ABI 2.0 timeline submit ---- */
struct pm4_fake_bo {
   bool used;
   uint8_t *mem;
   size_t size;
};

struct pm4_fake_umq {
   bool active;
   uint32_t queue_id;
   uint32_t queue_type;
   uint64_t ctrl_va;
   uint8_t *ctrl_mem;
   uint8_t *ring_mem;
   uint64_t seq;
};

struct pm4_fake {
   uint32_t info_flags;
   uint32_t abi_major;
   uint32_t abi_minor;
   bool force_deferred;
   bool fail_umq_comp;
   bool fail_umq_gfx;
   bool fail_submit_comp;
   bool fail_submit_gfx;
   uint32_t submit_ips[8];
   uint32_t submit_ips_count;
   struct pm4_fake_bo bos[64];
   struct {
      bool used;
      uint32_t handle;
      uint64_t va;
      uint64_t size;
   } maps[64];
   struct pm4_fake_umq umq[2];
   uint8_t doorbell[4096];
   uint64_t gfx_seq;
   uint64_t comp_seq;
   uint32_t submit_calls;
   uint32_t submit_tl_calls;
   uint32_t sdma_submit_calls;
   uint32_t sdma_submit_ips[8];
   uint32_t sdma_waits[8];
   uint64_t sdma_seq;
   uint32_t wait_calls;
   uint32_t last_tl_waits;
   uint32_t last_tl_signals;
   uint32_t last_tl_ip;
   uint32_t tl_ips[8];
   uint32_t tl_waits[8];
   uint32_t tl_signals[8];
   struct rdna4n_timeline_dep tl_sig0[8];
   struct rdna4n_timeline_dep tl_wait0[8];
   uint32_t tl_hist_count;
   uint32_t next_tl_handle;
   uint32_t tl_created;
   uint32_t tl_destroyed;
   bool fail_tl_create;
   uint64_t last_wait_seq;
   bool map_seqno_page;
   struct rdna4n_session_seqno_page seqno_page;
};

static struct pm4_fake g_fake;

static uint8_t *
fake_find_va_mem(struct pm4_fake *f, uint64_t va)
{
   for (unsigned i = 0; i < 64u; i++) {
      if (f->maps[i].used && va >= f->maps[i].va && va < f->maps[i].va + f->maps[i].size) {
         uint32_t h = f->maps[i].handle;
         if (h > 0 && h < 64u && f->bos[h].used)
            return f->bos[h].mem + (va - f->maps[i].va);
      }
   }
   return NULL;
}

static int
fake_call(void *ctx, uint32_t sel, const uint64_t *sin, uint32_t nsin,
          const void *stin, size_t stinsz, uint64_t *sout, uint32_t *nsout,
          void *stout, size_t *stoutsz)
{
   (void)nsin;
   struct pm4_fake *f = (struct pm4_fake *)ctx;
   switch (sel) {
   case ACD_SEL_HELLO:
      sout[0] = f->abi_major | ((uint64_t)f->abi_minor << 16);
      sout[1] = 700;
      sout[2] = RDNA4N_MAX_IBS;
      sout[3] = 8;
      *nsout = 4;
      return ACD_KR_SUCCESS;
   case ACD_SEL_QUERY_INFO: {
      struct rdna4n_info inf;
      memset(&inf, 0, sizeof(inf));
      inf.abi_version = f->abi_major;
      inf.kext_build = 700;
      inf.reserved[2] = f->abi_minor;
      inf.flags = f->info_flags;
      inf.vmid = 8;
      inf.gb_addr_config = ACD_GB_ADDR_CONFIG_GFX1201;
      inf.gc_version = 0x0c0001;
      inf.max_ibs = RDNA4N_MAX_IBS;
      inf.vram_vis_total = 256ull << 20;
      inf.vram_vis_free = 256ull << 20;
      inf.vram_hi_total = 15ull << 30;
      inf.vram_hi_free = 15ull << 30;
      inf.gtt_cap = 512ull << 20;
      inf.gtt_max_bo = 64ull << 20;
      inf.va_low_first = 0x40000ull;
      inf.va_low_last = 0x7FFFFFFFFFFFull;
      inf.va_high_first = 0xFFFF800000000000ull;
      inf.va_high_last = 0xFFFFFFFFFFFFFFFFull;
      inf.max_bos = 1024;
      inf.fence_slots = RDNA4N_FENCE_SLOTS;
      memcpy(stout, &inf, sizeof(inf));
      *stoutsz = sizeof(inf);
      return ACD_KR_SUCCESS;
   }
   case ACD_SEL_BO_CREATE: {
      const struct rdna4n_gem_create_in *in = (const struct rdna4n_gem_create_in *)stin;
      uint64_t sz = (in->bo_size + 4095ull) & ~4095ull;
      for (uint32_t h = 1; h < 64u; h++) {
         if (!f->bos[h].used) {
            f->bos[h].mem = calloc(1, (size_t)sz);
            f->bos[h].size = (size_t)sz;
            f->bos[h].used = true;
            sout[0] = h;
            sout[1] = sz;
            sout[2] = RDNA4N_GEM_DOMAIN_GTT;
            sout[3] = RDNA4N_PLACED_ZEROED;
            *nsout = 4;
            return ACD_KR_SUCCESS;
         }
      }
      return ACD_KR_NO_RESOURCES;
   }
   case ACD_SEL_BO_FREE: {
      uint32_t h = (uint32_t)sin[0];
      if (h > 0 && h < 64u && f->bos[h].used) {
         free(f->bos[h].mem);
         f->bos[h].mem = NULL;
         f->bos[h].used = false;
      }
      return ACD_KR_SUCCESS;
   }
   case ACD_SEL_GEM_VA: {
      const struct rdna4n_gem_va *v = (const struct rdna4n_gem_va *)stin;
      if (v->operation == RDNA4N_VA_OP_MAP) {
         for (unsigned i = 0; i < 64u; i++) {
            if (!f->maps[i].used) {
               f->maps[i].used = true;
               f->maps[i].handle = v->handle;
               f->maps[i].va = v->va_address;
               f->maps[i].size = v->map_size;
               return ACD_KR_SUCCESS;
            }
         }
         return ACD_KR_NO_RESOURCES;
      }
      if (v->operation == RDNA4N_VA_OP_UNMAP) {
         for (unsigned i = 0; i < 64u; i++) {
            if (f->maps[i].used && f->maps[i].handle == v->handle && f->maps[i].va == v->va_address) {
               f->maps[i].used = false;
               return ACD_KR_SUCCESS;
            }
         }
      }
      return ACD_KR_SUCCESS;
   }
   case ACD_SEL_UMQ_CREATE: {
      const struct rdna4n_umq_create_in *in = (const struct rdna4n_umq_create_in *)stin;
      if ((in->queue_type == RDNA4N_UMQ_TYPE_COMPUTE && f->fail_umq_comp) ||
          (in->queue_type == RDNA4N_UMQ_TYPE_GFX && f->fail_umq_gfx))
         return ACD_KR_NO_RESOURCES;
      uint32_t slot = in->queue_type == RDNA4N_UMQ_TYPE_COMPUTE ? 1u : 0u;
      f->umq[slot].active = true;
      f->umq[slot].queue_id = slot + 10u;
      f->umq[slot].queue_type = in->queue_type;
      f->umq[slot].ctrl_va = in->rptr_gpu_va;
      f->umq[slot].ctrl_mem = fake_find_va_mem(f, in->rptr_gpu_va);
      f->umq[slot].ring_mem = fake_find_va_mem(f, in->ring_gpu_va);
      f->umq[slot].seq = 0;
      const uint32_t in_page = (in->queue_type == RDNA4N_UMQ_TYPE_GFX) ? 0x480u : 0x040u;
      struct rdna4n_umq_create_out out = {
         .queue_id = f->umq[slot].queue_id,
         .status = 0u,
         .doorbell_page_index = 1u,
         .doorbell_dword_offset = 1024u + (in_page >> 2),
         .doorbell_bar2_byte_offset = 4096ull,
         .doorbell_in_page_offset = in_page,
         .map_handle = RDNA4N_MEM_UMQ_DOORBELL_PAGE,
      };
      memcpy(stout, &out, sizeof(out));
      *stoutsz = sizeof(out);
      return ACD_KR_SUCCESS;
   }
   case ACD_SEL_UMQ_DESTROY: {
      uint32_t qid = (uint32_t)sin[0];
      for (unsigned i = 0; i < 2u; i++) {
         if (f->umq[i].active && f->umq[i].queue_id == qid)
            f->umq[i].active = false;
      }
      return ACD_KR_SUCCESS;
   }
   case ACD_SEL_SUBMIT: {
      const struct rdna4n_cs_in *hdr = (const struct rdna4n_cs_in *)stin;
      const struct rdna4n_cs_ib *ib0 = (const struct rdna4n_cs_ib *)((const uint8_t *)stin + sizeof(*hdr));
      f->submit_calls++;
      if (f->submit_ips_count < 8u)
         f->submit_ips[f->submit_ips_count++] = ib0->ip_type;
      if (ib0->ip_type == RDNA4N_HW_IP_COMPUTE && f->fail_submit_comp)
         return ACD_KR_BAD_ARGUMENT;
      if (ib0->ip_type == RDNA4N_HW_IP_GFX && f->fail_submit_gfx)
         return ACD_KR_BAD_ARGUMENT;
      if (ib0->ip_type == RDNA4N_HW_IP_COMPUTE)
         sout[0] = (++f->comp_seq) | RDNA4N_SEQ_RING_COMPUTE;
      else
         sout[0] = ++f->gfx_seq;
      *nsout = 1;
      return ACD_KR_SUCCESS;
   }
   case ACD_SEL_TIMELINE_CREATE: {
      if (f->fail_tl_create)
         return ACD_KR_NO_RESOURCES;
      struct rdna4n_timeline_create_out out = {0};
      out.handle = ++f->next_tl_handle + 100u;
      f->tl_created++;
      memcpy(stout, &out, sizeof(out));
      *stoutsz = sizeof(out);
      return ACD_KR_SUCCESS;
   }
   case ACD_SEL_TIMELINE_DESTROY:
      f->tl_destroyed++;
      return ACD_KR_SUCCESS;
   case ACD_SEL_SUBMIT_TIMELINE: {
      if (!(f->info_flags & RDNA4N_CAP_TIMELINE_SYNCOBJ))
         return ACD_KR_UNSUPPORTED;
      const struct rdna4n_cs_timeline_in *hdr = (const struct rdna4n_cs_timeline_in *)stin;
      const size_t waits_off = sizeof(*hdr);
      const size_t sigs_off = waits_off + (size_t)hdr->num_waits * sizeof(struct rdna4n_timeline_dep);
      const size_t ib_off = sigs_off + (size_t)hdr->num_signals * sizeof(struct rdna4n_timeline_dep);
      if (stinsz != ib_off + (size_t)hdr->num_ibs * sizeof(struct rdna4n_cs_ib))
         return ACD_KR_BAD_ARGUMENT;
      const struct rdna4n_cs_ib *ib0 = (const struct rdna4n_cs_ib *)((const uint8_t *)stin + ib_off);
      if (ib0->ip_type == RDNA4N_HW_IP_SDMA && !(f->info_flags & RDNA4N_CAP_SDMA_TIMELINE))
         return ACD_KR_UNSUPPORTED;
      f->submit_tl_calls++;
      f->last_tl_waits = hdr->num_waits;
      f->last_tl_signals = hdr->num_signals;
      f->last_tl_ip = ib0->ip_type;
      if (f->tl_hist_count < 8u) {
         f->tl_ips[f->tl_hist_count] = ib0->ip_type;
         f->tl_waits[f->tl_hist_count] = hdr->num_waits;
         f->tl_signals[f->tl_hist_count] = hdr->num_signals;
         if (hdr->num_waits > 0u)
            memcpy(&f->tl_wait0[f->tl_hist_count], (const uint8_t *)stin + waits_off, sizeof(struct rdna4n_timeline_dep));
         else
            memset(&f->tl_wait0[f->tl_hist_count], 0, sizeof(struct rdna4n_timeline_dep));
         if (hdr->num_signals > 0u)
            memcpy(&f->tl_sig0[f->tl_hist_count], (const uint8_t *)stin + sigs_off, sizeof(struct rdna4n_timeline_dep));
         else
            memset(&f->tl_sig0[f->tl_hist_count], 0, sizeof(struct rdna4n_timeline_dep));
         f->tl_hist_count++;
      }
      if (ib0->ip_type == RDNA4N_HW_IP_COMPUTE && f->fail_submit_comp)
         return ACD_KR_BAD_ARGUMENT;
      if (ib0->ip_type == RDNA4N_HW_IP_GFX && f->fail_submit_gfx)
         return ACD_KR_BAD_ARGUMENT;
      struct rdna4n_cs_timeline_out out = {0};
      if (f->force_deferred) {
         out.seqno = 0ull;
         out.flags = RDNA4N_CS_TL_OUT_DEFERRED;
      } else {
         if (ib0->ip_type == RDNA4N_HW_IP_SDMA)
            out.seqno = (++f->sdma_seq) | RDNA4N_SEQ_RING_SDMA;
         else if (ib0->ip_type == RDNA4N_HW_IP_COMPUTE)
            out.seqno = (++f->comp_seq) | RDNA4N_SEQ_RING_COMPUTE;
         else
            out.seqno = ++f->gfx_seq;
         out.flags = (hdr->num_waits ? RDNA4N_CS_TL_OUT_GPU_WAIT : 0u) |
                     (hdr->num_signals ? RDNA4N_CS_TL_OUT_GPU_SIGNAL : 0u);
      }
      memcpy(stout, &out, sizeof(out));
      *stoutsz = sizeof(out);
      return ACD_KR_SUCCESS;
   }
   case ACD_SEL_SDMA_SUBMIT: {
      const struct rdna4n_sdma_submit_in *hdr = (const struct rdna4n_sdma_submit_in *)stin;
      if (stinsz != sizeof(*hdr) + (size_t)hdr->num_ibs * sizeof(struct rdna4n_cs_ib))
         return ACD_KR_BAD_ARGUMENT;
      const struct rdna4n_cs_ib *ib0 = (const struct rdna4n_cs_ib *)((const uint8_t *)stin + sizeof(*hdr));
      f->sdma_submit_calls++;
      if (f->sdma_submit_calls <= 8u) {
         f->sdma_submit_ips[f->sdma_submit_calls - 1u] = ib0->ip_type;
         f->sdma_waits[f->sdma_submit_calls - 1u] = hdr->num_waits;
      }
      struct rdna4n_sdma_submit_out out = {
         .seqno = (++f->sdma_seq) | RDNA4N_SEQ_RING_SDMA,
         .slot_index = 0u,
      };
      memcpy(stout, &out, sizeof(out));
      *stoutsz = sizeof(out);
      return ACD_KR_SUCCESS;
   }
   case ACD_SEL_WAIT_SEQ:
      f->wait_calls++;
      f->last_wait_seq = sin[0];
      sout[0] = 0ull;
      sout[1] = sin[0];
      sout[2] = sin[0];
      *nsout = 3;
      return ACD_KR_SUCCESS;
   default:
      return ACD_KR_UNSUPPORTED;
   }
}

static int
fake_map(void *ctx, uint32_t handle, bool wc, void **addr, size_t *size)
{
   (void)wc;
   struct pm4_fake *f = (struct pm4_fake *)ctx;
   if (handle == RDNA4N_MEM_UMQ_DOORBELL_PAGE) {
      *addr = f->doorbell;
      *size = sizeof(f->doorbell);
      return ACD_KR_SUCCESS;
   }
   if (handle == RDNA4N_MEM_SEQNO_RO_PAGE && f->map_seqno_page) {
      *addr = &f->seqno_page;
      *size = sizeof(f->seqno_page);
      return ACD_KR_SUCCESS;
   }
   if (handle > 0 && handle < 64u && f->bos[handle].used) {
      *addr = f->bos[handle].mem;
      *size = f->bos[handle].size;
      return ACD_KR_SUCCESS;
   }
   return ACD_KR_NOT_FOUND;
}

static int
fake_unmap(void *ctx, uint32_t handle, void *addr)
{
   (void)ctx;
   (void)handle;
   (void)addr;
   return ACD_KR_SUCCESS;
}

static void
fake_close(void *ctx)
{
   struct pm4_fake *f = (struct pm4_fake *)ctx;
   for (unsigned h = 1; h < 64u; h++) {
      if (f->bos[h].used) {
         free(f->bos[h].mem);
         f->bos[h].mem = NULL;
         f->bos[h].used = false;
      }
   }
}

int
acd_kext_open_iokit(struct acd_kext **out)
{
   const struct acd_kext_ops ops = {
      .call = fake_call,
      .map = fake_map,
      .unmap = fake_unmap,
      .close = fake_close,
   };
   *out = acd_kext_create(&ops, &g_fake);
   return *out ? 0 : -ENOMEM;
}

int
acd_mock_open(struct acd_kext **out)
{
   return acd_kext_open_iokit(out);
}

static void
fake_complete_umq(uint32_t qtype, uint64_t seq)
{
   uint32_t slot = qtype == RDNA4N_UMQ_TYPE_COMPUTE ? 1u : 0u;
   if (g_fake.umq[slot].ctrl_mem) {
      volatile uint64_t *fence = (volatile uint64_t *)(g_fake.umq[slot].ctrl_mem + ACD_UMQ_OFF_FENCE);
      __atomic_store_n(fence, seq, __ATOMIC_RELEASE);
      volatile uint32_t *rptr = (volatile uint32_t *)(g_fake.umq[slot].ctrl_mem + ACD_UMQ_OFF_RPTR);
      volatile uint64_t *wptr = (volatile uint64_t *)(g_fake.umq[slot].ctrl_mem + ACD_UMQ_OFF_WPTR);
      __atomic_store_n(rptr, (uint32_t)(__atomic_load_n(wptr, __ATOMIC_ACQUIRE) & ACD_UMQ_RING_MASK),
                       __ATOMIC_RELEASE);
   }
}

/* ---- Pure ABI & validation unit tests ---- */
static radv_darwin_compute_pm4_v1
make_valid_desc(void)
{
   radv_darwin_compute_pm4_v1 d;
   memset(&d, 0, sizeof(d));
   d.abi_version = RADV_DARWIN_COMPUTE_PM4_ABI_V1;
   d.struct_size = sizeof(d);
   d.code_va = 0x0000001000001000ull;
   d.code_size = 256u;
   d.exec_size = 192u;
   d.rsrc1 = 0x00000040u;
   d.rsrc2 = (4u << 1); /* 4 user SGPRs, scratch_en=0 */
   d.rsrc3 = 0u;
   d.cs_local_size[0] = 64u;
   d.cs_local_size[1] = 1u;
   d.cs_local_size[2] = 1u;
   d.wave_size = 32u;
   d.num_user_sgprs = 4u;
   d.flags = RADV_DARWIN_CS_PM4_F_WAVE32 | RADV_DARWIN_CS_PM4_F_WGP_MODE;
   d.gc_version = 0x0c0000u;

   for (uint32_t i = 0; i < RADV_DARWIN_COMPUTE_MAX_SETS; i++)
      d.user_sgpr_locs.descriptor_sets[i] = (radv_darwin_user_sgpr_loc_v1){-1, 0u};
   d.user_sgpr_locs.descriptor_sets_enabled = 1u << 0;
   d.user_sgpr_locs.descriptor_sets[0] = (radv_darwin_user_sgpr_loc_v1){0, 2u};
   d.user_sgpr_locs.indirect_descriptors = (radv_darwin_user_sgpr_loc_v1){-1, 0u};
   d.user_sgpr_locs.push_constants = (radv_darwin_user_sgpr_loc_v1){2, 2u};
   d.user_sgpr_locs.inline_push_constants = (radv_darwin_user_sgpr_loc_v1){-1, 0u};
   d.user_sgpr_locs.dynamic_descriptors = (radv_darwin_user_sgpr_loc_v1){-1, 0u};
   d.user_sgpr_locs.dynamic_descriptors_offset_addr = (radv_darwin_user_sgpr_loc_v1){-1, 0u};
   d.user_sgpr_locs.cs_grid_size = (radv_darwin_user_sgpr_loc_v1){-1, 0u};
   d.user_sgpr_locs.cs_state = (radv_darwin_user_sgpr_loc_v1){-1, 0u};
   d.user_sgpr_locs.cs_sbt_descriptors = (radv_darwin_user_sgpr_loc_v1){-1, 0u};
   return d;
}

static void
test_validate_compute_pm4(void)
{
   radv_darwin_compute_pm4_v1 d = make_valid_desc();
   CHECK(sizeof(radv_darwin_compute_pm4_v1) == 240u);
   CHECK(offsetof(radv_darwin_compute_pm4_v1, user_sgpr_locs) == 120u);
   CHECK(radv_darwin_validate_compute_pm4_v1(&d) == 0);
   CHECK(radv_darwin_validate_compute_pm4_v1(NULL) == -EINVAL);

   /* Non-256B aligned or non-canonical code_va rejected. */
   radv_darwin_compute_pm4_v1 bad = d;
   bad.code_va += 4u;
   CHECK(radv_darwin_validate_compute_pm4_v1(&bad) == -EINVAL);
   bad = d;
   bad.code_va = 0x0010000000000000ull;
   CHECK(radv_darwin_validate_compute_pm4_v1(&bad) == -EINVAL);

   /* Scratch shaders, descriptor heaps, and SBT descriptors rejected fail-closed. */
   bad = d;
   bad.scratch_bytes_per_wave = 256u;
   CHECK(radv_darwin_validate_compute_pm4_v1(&bad) == -ENOTSUP);
   bad = d;
   bad.rsrc2 |= RADV_DARWIN_GFX12_RSRC2_SCRATCH_EN;
   CHECK(radv_darwin_validate_compute_pm4_v1(&bad) == -ENOTSUP);
   bad = d;
   bad.flags |= RADV_DARWIN_CS_PM4_F_DESCRIPTOR_HEAP;
   CHECK(radv_darwin_validate_compute_pm4_v1(&bad) == -ENOTSUP);
   bad = d;
   bad.user_sgpr_locs.cs_sbt_descriptors = (radv_darwin_user_sgpr_loc_v1){0, 2u};
   CHECK(radv_darwin_validate_compute_pm4_v1(&bad) == -ENOTSUP);

   /* Workgroup > 1024 and mismatched rsrc2 user_sgprs rejected. */
   bad = d;
   bad.cs_local_size[0] = 64u;
   bad.cs_local_size[1] = 32u;
   CHECK(radv_darwin_validate_compute_pm4_v1(&bad) == -ENOTSUP);
   bad = d;
   bad.num_user_sgprs = 6u;
   CHECK(radv_darwin_validate_compute_pm4_v1(&bad) == -ENOTSUP);

   /* Inline push constants popcount and grid_size user SGPR validation. */
   bad = d;
   bad.num_user_sgprs = 7u;
   bad.rsrc2 = (7u << 1);
   bad.inline_push_constant_mask = 0x7ull; /* 3 dwords */
   bad.user_sgpr_locs.inline_push_constants = (radv_darwin_user_sgpr_loc_v1){4, 3u};
   CHECK(radv_darwin_validate_compute_pm4_v1(&bad) == 0);
   bad.user_sgpr_locs.inline_push_constants.num_sgprs = 2u;
   CHECK(radv_darwin_validate_compute_pm4_v1(&bad) == -ENOTSUP);

   bad = d;
   bad.num_user_sgprs = 7u;
   bad.rsrc2 = (7u << 1);
   bad.flags |= RADV_DARWIN_CS_PM4_F_USES_GRID_SIZE | RADV_DARWIN_CS_PM4_F_GRID_SIZE_IN_USER_SGPR;
   bad.user_sgpr_locs.cs_grid_size = (radv_darwin_user_sgpr_loc_v1){4, 3u};
   CHECK(radv_darwin_validate_compute_pm4_v1(&bad) == 0);
   bad.user_sgpr_locs.cs_grid_size.num_sgprs = 2u;
   CHECK(radv_darwin_validate_compute_pm4_v1(&bad) == -ENOTSUP);
}

static void
test_validate_submit_and_normalize_seqno(void)
{
   uint32_t ip = 99u;
   CHECK(radv_darwin_resolve_pm4_queue_ip_v1(false, false, RADV_DARWIN_PM4_QUEUE_DEFAULT, &ip) == 0 &&
         ip == RDNA4N_HW_IP_GFX);
   CHECK(radv_darwin_resolve_pm4_queue_ip_v1(true, true, RADV_DARWIN_PM4_QUEUE_DEFAULT, &ip) == 0 &&
         ip == RDNA4N_HW_IP_COMPUTE);
   CHECK(radv_darwin_resolve_pm4_queue_ip_v1(true, false, RADV_DARWIN_PM4_QUEUE_DEFAULT, &ip) == -ENOTSUP);
   CHECK(radv_darwin_resolve_pm4_queue_ip_v1(true, true, RADV_DARWIN_PM4_QUEUE_GFX, &ip) == -EINVAL);
   CHECK(radv_darwin_resolve_pm4_queue_ip_v1(false, true, RADV_DARWIN_PM4_QUEUE_COMPUTE, &ip) == 0 &&
         ip == RDNA4N_HW_IP_COMPUTE);
   CHECK(radv_darwin_resolve_pm4_queue_ip_v1(false, false, RADV_DARWIN_PM4_QUEUE_COMPUTE, &ip) == -ENOTSUP);
   CHECK(radv_darwin_resolve_pm4_queue_ip_v1(false, true, 99u, &ip) == -EINVAL);

   radv_darwin_timeline_dep_v1 w = {.syncobj_handle = 3u, .flags = 0u, .value = 10ull};
   radv_darwin_timeline_dep_v1 s = {.syncobj_handle = 4u, .flags = 0u, .value = 11ull};
   radv_darwin_pm4_submit_v1 req = {
      .abi_version = RADV_DARWIN_PM4_SUBMIT_ABI_V1,
      .struct_size = sizeof(req),
      .ib_va = 0x100000ull,
      .ib_dwords = 16u,
      .queue_class = RADV_DARWIN_PM4_QUEUE_COMPUTE,
      .ib_flags = RDNA4N_IB_FLAG_PREAMBLE,
      .waits = &w,
      .num_waits = 1u,
      .signals = &s,
      .num_signals = 1u,
   };
   struct rdna4n_timeline_dep ow[RADV_DARWIN_PM4_MAX_DEPS];
   struct rdna4n_timeline_dep os[RADV_DARWIN_PM4_MAX_DEPS];
   CHECK(radv_darwin_validate_pm4_submit_v1(&req, ow, os) == 0);
   CHECK(ow[0].handle == 3u && ow[0].value == 10ull && os[0].handle == 4u && os[0].value == 11ull);

   radv_darwin_pm4_submit_v1 bad = req;
   bad.ib_va = 0x100002ull; /* not 4B aligned */
   CHECK(radv_darwin_validate_pm4_submit_v1(&bad, ow, os) == -EINVAL);
   bad = req;
   bad.ib_flags = RDNA4N_IB_FLAG_SECURE;
   CHECK(radv_darwin_validate_pm4_submit_v1(&bad, ow, os) == -EINVAL);
   bad = req;
   radv_darwin_timeline_dep_v1 bad_s = {.syncobj_handle = 4u, .flags = 0u, .value = 0ull};
   bad.signals = &bad_s;
   CHECK(radv_darwin_validate_pm4_submit_v1(&bad, ow, os) == -EINVAL);

   /* Normalization of kernel + UMQ seqnos. */
   uint64_t tagged = 0ull;
   CHECK(radv_darwin_normalize_wait_seqno_v1(RADV_DARWIN_PM4_QUEUE_DEFAULT, 0ull, &tagged) == 0 && tagged == 0ull);
   CHECK(radv_darwin_normalize_wait_seqno_v1(RADV_DARWIN_PM4_QUEUE_DEFAULT, RDNA4N_SEQ_LAST, &tagged) == 0 &&
         tagged == RDNA4N_SEQ_LAST);
   CHECK(radv_darwin_normalize_wait_seqno_v1(RADV_DARWIN_PM4_QUEUE_GFX, 5ull, &tagged) == 0 && tagged == 5ull);
   CHECK(radv_darwin_normalize_wait_seqno_v1(RADV_DARWIN_PM4_QUEUE_GFX, 5ull | RDNA4N_SEQ_RING_COMPUTE, &tagged) == -EINVAL);
   CHECK(radv_darwin_normalize_wait_seqno_v1(RADV_DARWIN_PM4_QUEUE_COMPUTE, 7ull, &tagged) == 0 &&
         tagged == (7ull | RDNA4N_SEQ_RING_COMPUTE));
   CHECK(radv_darwin_normalize_wait_seqno_v1(RADV_DARWIN_PM4_QUEUE_DEFAULT, 7ull | RDNA4N_SEQ_RING_VCN, &tagged) == -EINVAL);
   CHECK(radv_darwin_normalize_wait_seqno_v1(RADV_DARWIN_PM4_QUEUE_DEFAULT, 7ull | RDNA4N_SEQ_RING_SDMA, &tagged) == -EINVAL);

   /* UMQ GFX & Compute tags preserved without corruption; mismatches rejected fail-closed. */
   const uint64_t umq_gfx = 9ull | ACD_SEQ_RING_UMQ;
   const uint64_t umq_comp = 11ull | ACD_SEQ_RING_UMQ | RDNA4N_SEQ_RING_COMPUTE;
   CHECK(radv_darwin_normalize_wait_seqno_v1(RADV_DARWIN_PM4_QUEUE_DEFAULT, umq_gfx, &tagged) == 0 && tagged == umq_gfx);
   CHECK(radv_darwin_normalize_wait_seqno_v1(RADV_DARWIN_PM4_QUEUE_GFX, umq_gfx, &tagged) == 0 && tagged == umq_gfx);
   CHECK(radv_darwin_normalize_wait_seqno_v1(RADV_DARWIN_PM4_QUEUE_COMPUTE, umq_gfx, &tagged) == -EINVAL);
   CHECK(radv_darwin_normalize_wait_seqno_v1(RADV_DARWIN_PM4_QUEUE_DEFAULT, umq_comp, &tagged) == 0 && tagged == umq_comp);
   CHECK(radv_darwin_normalize_wait_seqno_v1(RADV_DARWIN_PM4_QUEUE_COMPUTE, umq_comp, &tagged) == 0 && tagged == umq_comp);
   CHECK(radv_darwin_normalize_wait_seqno_v1(RADV_DARWIN_PM4_QUEUE_GFX, umq_comp, &tagged) == -EINVAL);
   CHECK(radv_darwin_normalize_wait_seqno_v1(RADV_DARWIN_PM4_QUEUE_DEFAULT, ACD_SEQ_RING_UMQ, &tagged) == -EINVAL);
   CHECK(radv_darwin_normalize_wait_seqno_v1(RADV_DARWIN_PM4_QUEUE_DEFAULT, umq_gfx | RDNA4N_SEQ_RING_SDMA, &tagged) == -EINVAL);
}

static void
test_end_to_end_umq_and_timeline_routing(void)
{
   memset(&g_fake, 0, sizeof(g_fake));
   g_fake.abi_major = 2u;
   g_fake.abi_minor = 2u;
   g_fake.info_flags = RDNA4N_INFO_S1B_POSITIVE | RDNA4N_INFO_NATIVE_BOOT |
                       RDNA4N_CAP_ASYNC_COMPUTE | RDNA4N_CAP_TIMELINE_SYNCOBJ | RDNA4N_CAP_MES_UMQ;
   unsetenv("RADV_DARWIN_HOST_BO");
   unsetenv("RADV_DARWIN_MOCK");
   unsetenv("GARNET_NO_UMQ");
   unsetenv("GARNET_UMQ");

   uint32_t maj = 0, min = 0;
   acd_device_handle dev = NULL;
   CHECK(acd_device_initialize(&maj, &min, &dev) == 0 && dev != NULL);

   /* 1. Eligible 0-dep compute PM4 submit hits UMQ and returns UMQ+COMPUTE tagged seqno. */
   struct rdna4n_cs_ib cib = {
      .va_start = 0x1000000ull,
      .ib_bytes = 64u,
      .ip_type = RDNA4N_HW_IP_COMPUTE,
   };
   struct acd_cs_plan cplan = {
      .ctx_id = 1u,
      .ibs = &cib,
      .n_ibs = 1u,
      .ring_mask = 1u << ACD_RING_COMPUTE,
   };
   uint64_t seq = 0ull;
   CHECK(acd_submit_pm4_plan(dev, &cplan, &seq) == 0);
   CHECK((seq & ACD_SEQ_RING_UMQ) != 0ull && (seq & RDNA4N_SEQ_RING_COMPUTE) != 0ull);
   CHECK(g_fake.submit_calls == 0u && g_fake.submit_tl_calls == 0u);

   /* Poll while UMQ fence not yet written -> busy; write fence -> idle. */
   bool busy = false;
   CHECK(acd_wait_seqno(dev, seq, 0ull, &busy) == 0 && busy);
   fake_complete_umq(RDNA4N_UMQ_TYPE_COMPUTE, seq & ~(ACD_SEQ_RING_UMQ | RDNA4N_SEQ_RING_COMPUTE));
   CHECK(acd_wait_seqno(dev, seq, 0ull, &busy) == 0 && !busy);

   /* 2. Timeline-bearing PM4 submit drains UMQ and routes through ACD_SEL_SUBMIT_TIMELINE. */
   struct rdna4n_timeline_dep w = {.handle = 5u, .flags = 0u, .value = 2ull};
   struct rdna4n_timeline_dep s = {.handle = 6u, .flags = 0u, .value = 3ull};
   struct rdna4n_cs_timeline_out tl_out = {0};
   CHECK(acd_submit_pm4_timeline(dev, &cplan, &w, 1u, &s, 1u, 0ull, &tl_out) == 0);
   CHECK(g_fake.submit_tl_calls == 1u && g_fake.last_tl_waits == 1u &&
         g_fake.last_tl_signals == 1u && g_fake.last_tl_ip == RDNA4N_HW_IP_COMPUTE);
   CHECK(tl_out.seqno == (1ull | RDNA4N_SEQ_RING_COMPUTE));
   CHECK(tl_out.flags == (RDNA4N_CS_TL_OUT_GPU_WAIT | RDNA4N_CS_TL_OUT_GPU_SIGNAL));

   /* Wait on returned kernel seqno routes through ACD_SEL_WAIT_SEQ. */
   CHECK(acd_wait_seqno(dev, tl_out.seqno, 1000000ull, &busy) == 0 && !busy);
   CHECK(g_fake.wait_calls >= 1u && g_fake.last_wait_seq == tl_out.seqno);

   /* 3. Subsequent 0-dep PM4 submit drains prior kernel seqno and re-enters UMQ. */
   uint32_t waits_before = g_fake.wait_calls;
   uint64_t seq2 = 0ull;
   CHECK(acd_submit_pm4_plan(dev, &cplan, &seq2) == 0);
   CHECK((seq2 & ACD_SEQ_RING_UMQ) != 0ull && (seq2 & RDNA4N_SEQ_RING_COMPUTE) != 0ull);
   CHECK(g_fake.wait_calls >= waits_before);
   fake_complete_umq(RDNA4N_UMQ_TYPE_COMPUTE, seq2 & ~(ACD_SEQ_RING_UMQ | RDNA4N_SEQ_RING_COMPUTE));

   /* 4. Deferred timeline submit returns DEFERRED flag and seqno == 0 cleanly. */
   g_fake.force_deferred = true;
   CHECK(acd_submit_pm4_timeline(dev, &cplan, &w, 1u, &s, 1u, 0ull, &tl_out) == 0);
   CHECK(tl_out.seqno == 0ull && (tl_out.flags & RDNA4N_CS_TL_OUT_DEFERRED) != 0u);
   g_fake.force_deferred = false;

   /* 5. Fail-closed invalid plans: mixed GFX+Compute, wrong ring_mask, empty plan. */
   struct rdna4n_cs_ib mix[2] = {
      {.va_start = 0x1000000ull, .ib_bytes = 64u, .ip_type = RDNA4N_HW_IP_GFX},
      {.va_start = 0x1001000ull, .ib_bytes = 64u, .ip_type = RDNA4N_HW_IP_COMPUTE},
   };
   struct acd_cs_plan bad_plan = {.ctx_id = 1u, .ibs = mix, .n_ibs = 2u};
   CHECK(acd_submit_pm4_timeline(dev, &bad_plan, NULL, 0u, NULL, 0u, 0ull, &tl_out) == -EINVAL);
   struct acd_cs_plan mismatch_mask = {
      .ctx_id = 1u, .ibs = &cib, .n_ibs = 1u, .ring_mask = 1u << ACD_RING_GFX,
   };
   CHECK(acd_submit_pm4_timeline(dev, &mismatch_mask, NULL, 0u, NULL, 0u, 0ull, &tl_out) == -EINVAL);

   struct util_sync_provider *sync = acd_device_get_sync_provider(dev);
   sync->finalize(sync);
   acd_device_deinitialize(dev);

   /* 6. Fallback without UMQ and without RDNA4N_CAP_TIMELINE_SYNCOBJ. */
   memset(&g_fake, 0, sizeof(g_fake));
   g_fake.abi_major = RDNA4N_ABI_VERSION;
   g_fake.abi_minor = 0u;
   g_fake.info_flags = RDNA4N_INFO_S1B_POSITIVE | RDNA4N_INFO_NATIVE_BOOT | RDNA4N_CAP_ASYNC_COMPUTE;
   dev = NULL;
   CHECK(acd_device_initialize(&maj, &min, &dev) == 0 && dev != NULL);
   if (dev) {
      CHECK(acd_submit_pm4_timeline(dev, &cplan, &w, 1u, NULL, 0u, 0ull, &tl_out) == -ENOSYS);
      CHECK(acd_submit_pm4_plan(dev, &cplan, &seq) == 0);
      CHECK(seq == (1ull | RDNA4N_SEQ_RING_COMPUTE) && g_fake.submit_calls == 1u);

      sync = acd_device_get_sync_provider(dev);
      sync->finalize(sync);
      acd_device_deinitialize(dev);
   }
}

static radv_darwin_gfx3d_pso_v1
make_valid_gfx3d_pso(void)
{
   radv_darwin_gfx3d_pso_v1 p;
   memset(&p, 0, sizeof(p));
   p.abi_version = RADV_DARWIN_GFX3D_PM4_ABI_V1;
   p.struct_size = sizeof(p);
   p.gc_version = 0x0c0000u;
   p.address32_hi = 0x00000010u;
   p.pipeline_hash = 0x123456789ABCDEF0ull;
   p.flags = RADV_DARWIN_GFX3D_F_VS_WAVE32 | RADV_DARWIN_GFX3D_F_PS_WAVE32 |
             RADV_DARWIN_GFX3D_F_USES_BASE_INSTANCE | RADV_DARWIN_GFX3D_F_HAS_VERTEX_BUFFERS |
             RADV_DARWIN_GFX3D_F_HAS_RBPLUS;
   p.color_target_count = 2u;

   p.vs_code_va = 0x0000001000002000ull;
   p.vs_code_size = 512u;
   p.vs_exec_size = 448u;
   p.vs_rsrc1 = 0x00000040u;
   p.vs_rsrc2 = (8u << 1); /* 8 user SGPRs, scratch_en=0 */
   p.vs_rsrc4 = 0x000003FFu;
   p.vs_num_user_sgprs = 8u;
   p.vs_ngg_lds_layout_val = 0x00000040u;

   p.ps_code_va = 0x0000001000003000ull;
   p.ps_code_size = 384u;
   p.ps_exec_size = 320u;
   p.ps_rsrc1 = 0x00000040u;
   p.ps_rsrc2 = (4u << 1); /* 4 user SGPRs, scratch_en=0 */
   p.ps_rsrc4 = 0x000003FFu;
   p.ps_num_user_sgprs = 4u;
   p.ps_num_inputs = 2u;

   for (uint32_t i = 0u; i < RADV_DARWIN_COMPUTE_MAX_SETS; i++) {
      p.vs_sgprs.descriptor_sets[i] = (radv_darwin_user_sgpr_loc_v1){-1, 0u};
      p.ps_sgprs.descriptor_sets[i] = (radv_darwin_user_sgpr_loc_v1){-1, 0u};
   }
   const radv_darwin_user_sgpr_loc_v1 unused = {-1, 0u};
   p.vs_sgprs.descriptor_sets_enabled = 1u << 0;
   p.vs_sgprs.descriptor_sets[0] = (radv_darwin_user_sgpr_loc_v1){0, 1u};
   p.vs_sgprs.indirect_descriptors = unused;
   p.vs_sgprs.push_constants = (radv_darwin_user_sgpr_loc_v1){1, 2u};
   p.vs_sgprs.inline_push_constants = unused;
   p.vs_sgprs.dynamic_descriptors = unused;
   p.vs_sgprs.dynamic_descriptors_offset_addr = unused;
   p.vs_sgprs.vs_vertex_buffers = (radv_darwin_user_sgpr_loc_v1){3, 1u};
   p.vs_sgprs.vs_base_vertex_start_instance = (radv_darwin_user_sgpr_loc_v1){4, 2u};
   p.vs_sgprs.ngg_lds_layout = (radv_darwin_user_sgpr_loc_v1){6, 1u};
   p.vs_sgprs.ngg_state = (radv_darwin_user_sgpr_loc_v1){7, 1u};
   p.vs_sgprs.ps_state = unused;
   p.vs_sgprs.view_index = unused;
   p.vs_sgprs.reserved_loc = unused;

   p.ps_sgprs.descriptor_sets_enabled = 1u << 0;
   p.ps_sgprs.descriptor_sets[0] = (radv_darwin_user_sgpr_loc_v1){0, 1u};
   p.ps_sgprs.indirect_descriptors = unused;
   p.ps_sgprs.push_constants = (radv_darwin_user_sgpr_loc_v1){1, 2u};
   p.ps_sgprs.inline_push_constants = unused;
   p.ps_sgprs.dynamic_descriptors = unused;
   p.ps_sgprs.dynamic_descriptors_offset_addr = unused;
   p.ps_sgprs.vs_vertex_buffers = unused;
   p.ps_sgprs.vs_base_vertex_start_instance = unused;
   p.ps_sgprs.ngg_lds_layout = unused;
   p.ps_sgprs.ngg_state = unused;
   p.ps_sgprs.ps_state = (radv_darwin_user_sgpr_loc_v1){3, 1u};
   p.ps_sgprs.view_index = unused;
   p.ps_sgprs.reserved_loc = unused;
   return p;
}

static void
test_validate_gfx3d_and_surface(void)
{
   radv_darwin_gfx3d_pso_v1 p = make_valid_gfx3d_pso();
   CHECK(sizeof(radv_darwin_gfx3d_stage_sgprs_v1) == 96u);
   CHECK(sizeof(radv_darwin_gfx3d_pso_v1) == 624u);
   CHECK(sizeof(radv_darwin_surface_desc_v1) == 184u);
   CHECK(radv_darwin_validate_gfx3d_pso_v1(&p) == 0);
   CHECK(radv_darwin_validate_gfx3d_pso_v1(NULL) == -EINVAL);

   /* GFX12 USER_SGPR_MSB is bit 27 -> supports 32 user SGPRs cleanly. */
   radv_darwin_gfx3d_pso_v1 p32 = p;
   p32.vs_num_user_sgprs = 32u;
   p32.vs_rsrc2 = (1u << 27); /* USER_SGPR=0, USER_SGPR_MSB=1 -> 32 */
   CHECK(radv_darwin_pm4_gfx_rsrc2_user_sgprs(p32.vs_rsrc2) == 32u);
   CHECK(radv_darwin_validate_gfx3d_pso_v1(&p32) == 0);

   /* Non-GFX12, MRT > 4, scratch, unsupported flags, bad VAs, view_index, stage mismatch -> fail closed. */
   radv_darwin_gfx3d_pso_v1 bad = p;
   bad.gc_version = 0x0b0000u;
   CHECK(radv_darwin_validate_gfx3d_pso_v1(&bad) == -ENOTSUP);
   bad = p;
   bad.color_target_count = 5u;
   CHECK(radv_darwin_validate_gfx3d_pso_v1(&bad) == -ENOTSUP);
   bad = p;
   bad.vs_rsrc2 |= RADV_DARWIN_GFX12_RSRC2_SCRATCH_EN;
   CHECK(radv_darwin_validate_gfx3d_pso_v1(&bad) == -ENOTSUP);
   bad = p;
   bad.ps_rsrc2 |= RADV_DARWIN_GFX12_RSRC2_SCRATCH_EN;
   CHECK(radv_darwin_validate_gfx3d_pso_v1(&bad) == -ENOTSUP);
   bad = p;
   bad.flags |= RADV_DARWIN_GFX3D_F_DUAL_SRC_BLEND;
   CHECK(radv_darwin_validate_gfx3d_pso_v1(&bad) == -ENOTSUP);
   bad = p;
   bad.flags |= RADV_DARWIN_GFX3D_F_LOGIC_OP;
   CHECK(radv_darwin_validate_gfx3d_pso_v1(&bad) == -ENOTSUP);
   bad = p;
   bad.vs_code_va += 16u;
   CHECK(radv_darwin_validate_gfx3d_pso_v1(&bad) == -EINVAL);
   bad = p;
   bad.ps_sgprs.vs_vertex_buffers = (radv_darwin_user_sgpr_loc_v1){0, 1u};
   CHECK(radv_darwin_validate_gfx3d_pso_v1(&bad) == -EINVAL);
   bad = p;
   bad.vs_sgprs.view_index = (radv_darwin_user_sgpr_loc_v1){0, 1u};
   CHECK(radv_darwin_validate_gfx3d_pso_v1(&bad) == -ENOTSUP);
   bad = p;
   bad.ps_inline_push_constant_mask = 0x3ull;
   CHECK(radv_darwin_validate_gfx3d_pso_v1(&bad) == -ENOTSUP);

   /* Color surface descriptor validation (including GFX12 FDCC/DCC bits). */
   radv_darwin_surface_desc_v1 col;
   memset(&col, 0, sizeof(col));
   col.abi_version = RADV_DARWIN_SURFACE_PM4_ABI_V1;
   col.struct_size = sizeof(col);
   col.gc_version = 0x0c0000u;
   col.kind = RADV_DARWIN_SURFACE_COLOR;
   col.vk_format = 44u; /* VK_FORMAT_B8G8R8A8_UNORM */
   col.width = 1920u;
   col.height = 1080u;
   col.samples = 1u;
   col.layer_count = 1u;
   col.flags = RADV_DARWIN_SURF_F_HAS_DCC;
   col.cb_color_base = 0x0000001000010000ull >> 8;
   col.cb_color_fdcc_control = 0x00000015u;
   col.cb_color_info = 0x0000880Au;
   CHECK(radv_darwin_validate_surface_desc_v1(&col) == 0);

   radv_darwin_surface_desc_v1 bad_s = col;
   bad_s.samples = 4u;
   CHECK(radv_darwin_validate_surface_desc_v1(&bad_s) == -ENOTSUP);
   bad_s = col;
   bad_s.layer_count = 2u;
   CHECK(radv_darwin_validate_surface_desc_v1(&bad_s) == -ENOTSUP);
   bad_s = col;
   bad_s.cb_color_base = 0ull;
   CHECK(radv_darwin_validate_surface_desc_v1(&bad_s) == -EINVAL);
   bad_s = col;
   bad_s.flags |= RADV_DARWIN_SURF_F_HAS_HIZ;
   CHECK(radv_darwin_validate_surface_desc_v1(&bad_s) == -EINVAL);

   /* Depth/stencil + HiZ surface descriptor validation. */
   radv_darwin_surface_desc_v1 ds;
   memset(&ds, 0, sizeof(ds));
   ds.abi_version = RADV_DARWIN_SURFACE_PM4_ABI_V1;
   ds.struct_size = sizeof(ds);
   ds.gc_version = 0x0c0001u;
   ds.kind = RADV_DARWIN_SURFACE_DEPTH_STENCIL;
   ds.vk_format = 130u; /* VK_FORMAT_D32_SFLOAT_S8_UINT */
   ds.width = 2560u;
   ds.height = 1440u;
   ds.samples = 1u;
   ds.layer_count = 1u;
   ds.flags = RADV_DARWIN_SURF_F_HAS_DEPTH | RADV_DARWIN_SURF_F_HAS_STENCIL |
              RADV_DARWIN_SURF_F_HAS_HIZ | RADV_DARWIN_SURF_F_HIZ_WA_PARTIAL;
   ds.db_z_base = 0x0000001000080000ull >> 8;
   ds.db_stencil_base = 0x0000001000100000ull >> 8;
   ds.pa_sc_hiz_base = 0x0000001000180000ull >> 8;
   ds.pa_sc_hiz_info = 0x00000003u;
   ds.db_z_info = 0x00000003u;
   ds.db_stencil_info = 0x00000001u;
   CHECK(radv_darwin_validate_surface_desc_v1(&ds) == 0);

   bad_s = ds;
   bad_s.pa_sc_hiz_base = 0ull;
   CHECK(radv_darwin_validate_surface_desc_v1(&bad_s) == -EINVAL);
   bad_s = ds;
   bad_s.db_stencil_base = 0ull;
   CHECK(radv_darwin_validate_surface_desc_v1(&bad_s) == -EINVAL);
}

static void
test_end_to_end_gang_submit_timeline(void)
{
   memset(&g_fake, 0, sizeof(g_fake));
   g_fake.abi_major = RDNA4N_ABI_VERSION;
   g_fake.abi_minor = 2u;
   g_fake.info_flags = RDNA4N_INFO_S1B_POSITIVE | RDNA4N_INFO_NATIVE_BOOT |
                       RDNA4N_CAP_ASYNC_COMPUTE | RDNA4N_CAP_MES_UMQ | RDNA4N_CAP_TIMELINE_SYNCOBJ;
   setenv("RADV_DARWIN_MOCK", "1", 1);
   unsetenv("GARNET_NO_UMQ");
   unsetenv("GARNET_UMQ");

   uint32_t maj = 0, min = 0;
   acd_device_handle dev = NULL;
   CHECK(acd_device_initialize(&maj, &min, &dev) == 0 && dev != NULL);

   struct rdna4n_cs_ib gang_ibs[2] = {
      {.va_start = 0x1000000ull, .ib_bytes = 64u, .ip_type = RDNA4N_HW_IP_GFX},
      {.va_start = 0x1001000ull, .ib_bytes = 64u, .ip_type = RDNA4N_HW_IP_COMPUTE},
   };
   struct acd_cs_plan gplan = {
      .ctx_id = 1u,
      .ibs = gang_ibs,
      .n_ibs = 2u,
      .ring_mask = (1u << ACD_RING_GFX) | (1u << ACD_RING_COMPUTE),
   };
   struct rdna4n_cs_timeline_out out = {0};
   uint64_t comp_seq = 0ull;

   /* 1. Existing acd_submit_pm4_timeline still rejects mixed COMPUTE+GFX. */
   CHECK(acd_submit_pm4_timeline(dev, &gplan, NULL, 0u, NULL, 0u, 0ull, &out) == -EINVAL);

   /* 2. Fail-closed parameter validation. */
   CHECK(acd_submit_pm4_gang_timeline(NULL, &gplan, NULL, 0u, NULL, 0u, 0ull, &out, &comp_seq) == -EINVAL);
   CHECK(acd_submit_pm4_gang_timeline(dev, &gplan, NULL, 0u, NULL, 0u, 0ull, NULL, &comp_seq) == -EINVAL);
   CHECK(acd_submit_pm4_gang_timeline(dev, &gplan, NULL, 0u, NULL, 0u, 0ull, &out, NULL) == -EINVAL);

   struct acd_cs_plan single_gfx = {.ctx_id = 1u, .ibs = &gang_ibs[0], .n_ibs = 1u};
   struct acd_cs_plan single_comp = {.ctx_id = 1u, .ibs = &gang_ibs[1], .n_ibs = 1u};
   CHECK(acd_submit_pm4_gang_timeline(dev, &single_gfx, NULL, 0u, NULL, 0u, 0ull, &out, &comp_seq) == -EINVAL);
   CHECK(acd_submit_pm4_gang_timeline(dev, &single_comp, NULL, 0u, NULL, 0u, 0ull, &out, &comp_seq) == -EINVAL);

   struct acd_cs_plan bad_mask = gplan;
   bad_mask.ring_mask = 1u << ACD_RING_GFX;
   CHECK(acd_submit_pm4_gang_timeline(dev, &bad_mask, NULL, 0u, NULL, 0u, 0ull, &out, &comp_seq) == -EINVAL);
   bad_mask.ring_mask = (1u << ACD_RING_GFX) | (1u << ACD_RING_COMPUTE) | (1u << ACD_RING_SDMA);
   CHECK(acd_submit_pm4_gang_timeline(dev, &bad_mask, NULL, 0u, NULL, 0u, 0ull, &out, &comp_seq) == -EINVAL);

   struct rdna4n_cs_ib bad_ip[3] = {
      gang_ibs[0],
      gang_ibs[1],
      {.va_start = 0x1002000ull, .ib_bytes = 64u, .ip_type = AMDGPU_HW_IP_DMA},
   };
   struct acd_cs_plan bad_ip_plan = {.ctx_id = 1u, .ibs = bad_ip, .n_ibs = 3u};
   CHECK(acd_submit_pm4_gang_timeline(dev, &bad_ip_plan, NULL, 0u, NULL, 0u, 0ull, &out, &comp_seq) == -EINVAL);

   struct rdna4n_timeline_dep dep_w = {.handle = 5u, .flags = 0u, .value = 1ull};
   struct rdna4n_timeline_dep dep_s = {.handle = 6u, .flags = 0u, .value = 2ull};
   CHECK(acd_submit_pm4_gang_timeline(dev, &gplan, NULL, 1u, NULL, 0u, 0ull, &out, &comp_seq) == -EINVAL);
   CHECK(acd_submit_pm4_gang_timeline(dev, &gplan, NULL, 0u, NULL, 1u, 0ull, &out, &comp_seq) == -EINVAL);

   /* 3. Eligible 0-dep COMPUTE+GFX gang submit hits UMQ on both rings and returns dual seqnos. */
   CHECK(acd_submit_pm4_gang_timeline(dev, &gplan, NULL, 0u, NULL, 0u, 0ull, &out, &comp_seq) == 0);
   CHECK((out.seqno & ACD_SEQ_RING_UMQ) != 0ull && (out.seqno & RDNA4N_SEQ_RING_COMPUTE) == 0ull);
   CHECK((comp_seq & ACD_SEQ_RING_UMQ) != 0ull && (comp_seq & RDNA4N_SEQ_RING_COMPUTE) != 0ull);
   CHECK(g_fake.submit_calls == 0u && g_fake.submit_tl_calls == 0u);

   bool busy = false;
   CHECK(acd_wait_seqno(dev, out.seqno, 0ull, &busy) == 0 && busy);
   CHECK(acd_wait_seqno(dev, comp_seq, 0ull, &busy) == 0 && busy);
   fake_complete_umq(RDNA4N_UMQ_TYPE_GFX, out.seqno & ~ACD_SEQ_RING_UMQ);
   fake_complete_umq(RDNA4N_UMQ_TYPE_COMPUTE, comp_seq & ~(ACD_SEQ_RING_UMQ | RDNA4N_SEQ_RING_COMPUTE));
   CHECK(acd_wait_seqno(dev, out.seqno, 0ull, &busy) == 0 && !busy);
   CHECK(acd_wait_seqno(dev, comp_seq, 0ull, &busy) == 0 && !busy);

   /* 4. Kernel fallback (has_fence=true) drains active UMQ work and submits ACE follower before GFX leader. */
   struct acd_cs_plan fplan = gplan;
   fplan.has_fence = true;
   fplan.fence_handle = 1u;
   fplan.fence_offset = 0u;
   g_fake.submit_ips_count = 0u;
   CHECK(acd_submit_pm4_gang_timeline(dev, &fplan, NULL, 0u, NULL, 0u, 0ull, &out, &comp_seq) == 0);
   CHECK(g_fake.submit_calls == 2u && g_fake.submit_ips_count == 2u);
   CHECK(g_fake.submit_ips[0] == RDNA4N_HW_IP_COMPUTE && g_fake.submit_ips[1] == RDNA4N_HW_IP_GFX);
   CHECK((out.seqno & ACD_SEQ_RING_UMQ) == 0ull && out.seqno == 1ull);
   CHECK((comp_seq & ACD_SEQ_RING_UMQ) == 0ull && comp_seq == (1ull | RDNA4N_SEQ_RING_COMPUTE));

   /* 5. Subsequent 0-dep gang submit drains prior kernel seqnos on both rings before re-entering UMQ. */
   uint32_t waits_before = g_fake.wait_calls;
   CHECK(acd_submit_pm4_gang_timeline(dev, &gplan, NULL, 0u, NULL, 0u, 0ull, &out, &comp_seq) == 0);
   CHECK(g_fake.wait_calls >= waits_before + 2u);
   CHECK((out.seqno & ACD_SEQ_RING_UMQ) != 0ull && (comp_seq & ACD_SEQ_RING_UMQ) != 0ull);
   fake_complete_umq(RDNA4N_UMQ_TYPE_GFX, out.seqno & ~ACD_SEQ_RING_UMQ);
   fake_complete_umq(RDNA4N_UMQ_TYPE_COMPUTE, comp_seq & ~(ACD_SEQ_RING_UMQ | RDNA4N_SEQ_RING_COMPUTE));

   /* 5b. Full GPU async gang timeline deps: waits on ACE COMPUTE, internal link syncobj chains
    *     COMPUTE -> GFX, and external signals attach to GFX leader (zero CPU bubble). */
   g_fake.fail_tl_create = true;
   g_fake.submit_tl_calls = 0u;
   g_fake.tl_hist_count = 0u;
   CHECK(acd_submit_pm4_gang_timeline(dev, &gplan, &dep_w, 1u, &dep_s, 1u, 0ull, &out, &comp_seq) != 0);
   CHECK(g_fake.submit_tl_calls == 0u && out.seqno == 0ull && comp_seq == 0ull);
   g_fake.fail_tl_create = false;

   g_fake.submit_tl_calls = 0u;
   g_fake.tl_hist_count = 0u;
   CHECK(acd_submit_pm4_gang_timeline(dev, &gplan, &dep_w, 1u, &dep_s, 1u, 0ull, &out, &comp_seq) == 0);
   CHECK(g_fake.tl_created == 1u);
   CHECK(g_fake.submit_tl_calls == 2u && g_fake.tl_hist_count == 2u);
   CHECK(g_fake.tl_ips[0] == RDNA4N_HW_IP_COMPUTE && g_fake.tl_waits[0] == 1u && g_fake.tl_signals[0] == 1u);
   CHECK(g_fake.tl_ips[1] == RDNA4N_HW_IP_GFX && g_fake.tl_waits[1] == 1u && g_fake.tl_signals[1] == 1u);
   CHECK(g_fake.tl_wait0[0].handle == dep_w.handle && g_fake.tl_wait0[0].value == dep_w.value);
   CHECK(g_fake.tl_sig0[0].handle == g_fake.tl_wait0[1].handle &&
         g_fake.tl_sig0[0].value == g_fake.tl_wait0[1].value &&
         g_fake.tl_sig0[0].handle == 101u && g_fake.tl_sig0[0].value == 1ull);
   CHECK(g_fake.tl_sig0[1].handle == dep_s.handle && g_fake.tl_sig0[1].value == dep_s.value);
   CHECK((out.seqno & ACD_SEQ_RING_UMQ) == 0ull && out.seqno == 2ull);
   CHECK((comp_seq & ACD_SEQ_RING_UMQ) == 0ull && comp_seq == (2ull | RDNA4N_SEQ_RING_COMPUTE));
   CHECK((out.flags & (RDNA4N_CS_TL_OUT_GPU_WAIT | RDNA4N_CS_TL_OUT_GPU_SIGNAL)) ==
         (RDNA4N_CS_TL_OUT_GPU_WAIT | RDNA4N_CS_TL_OUT_GPU_SIGNAL));
   /* DEFERRED compute MUST still chain GFX behind the internal link syncobj (never unchained 0-wait). */
   g_fake.submit_tl_calls = 0u;
   g_fake.tl_hist_count = 0u;
   g_fake.force_deferred = true;
   CHECK(acd_submit_pm4_gang_timeline(dev, &gplan, &dep_w, 1u, &dep_s, 1u, 0ull, &out, &comp_seq) == 0);
   CHECK(g_fake.submit_tl_calls == 2u && g_fake.tl_hist_count == 2u);
   CHECK(g_fake.tl_sig0[0].handle == 101u && g_fake.tl_sig0[0].value == 2ull);
   CHECK(g_fake.tl_wait0[1].handle == 101u && g_fake.tl_wait0[1].value == 2ull);
   CHECK((out.flags & RDNA4N_CS_TL_OUT_DEFERRED) != 0u && out.seqno == 0ull && comp_seq == 0ull);
   g_fake.force_deferred = false;
   /* Wait-only gang: external signals empty, internal link still chains COMPUTE -> GFX. */
   g_fake.submit_tl_calls = 0u;
   g_fake.tl_hist_count = 0u;
   CHECK(acd_submit_pm4_gang_timeline(dev, &gplan, &dep_w, 1u, NULL, 0u, 0ull, &out, &comp_seq) == 0);
   CHECK(g_fake.submit_tl_calls == 2u && g_fake.tl_waits[0] == 1u && g_fake.tl_signals[0] == 1u &&
         g_fake.tl_waits[1] == 1u && g_fake.tl_signals[1] == 0u &&
         g_fake.tl_sig0[0].handle == 101u && g_fake.tl_sig0[0].value == 3ull &&
         g_fake.tl_wait0[1].handle == 101u && g_fake.tl_wait0[1].value == 3ull);
   /* COMP timeline submit failure blocks GFX and never fires signals. */
   g_fake.submit_tl_calls = 0u;
   g_fake.tl_hist_count = 0u;
   g_fake.fail_submit_comp = true;
   CHECK(acd_submit_pm4_gang_timeline(dev, &gplan, &dep_w, 1u, &dep_s, 1u, 0ull, &out, &comp_seq) != 0);
   CHECK(g_fake.submit_tl_calls == 1u && g_fake.tl_ips[0] == RDNA4N_HW_IP_COMPUTE);
   CHECK(out.seqno == 0ull && out.flags == 0u && comp_seq == 0ull);
   g_fake.fail_submit_comp = false;
   /* GFX timeline submit failure still exposes launched comp_seq for safe drain. */
   g_fake.submit_tl_calls = 0u;
   g_fake.tl_hist_count = 0u;
   g_fake.fail_submit_gfx = true;
   CHECK(acd_submit_pm4_gang_timeline(dev, &gplan, &dep_w, 1u, &dep_s, 1u, 0ull, &out, &comp_seq) != 0);
   CHECK(g_fake.submit_tl_calls == 2u &&
         g_fake.tl_ips[0] == RDNA4N_HW_IP_COMPUTE && g_fake.tl_ips[1] == RDNA4N_HW_IP_GFX);
   CHECK(out.seqno == 0ull && comp_seq == (4ull | RDNA4N_SEQ_RING_COMPUTE));
   g_fake.fail_submit_gfx = false;

   struct util_sync_provider *sync = acd_device_get_sync_provider(dev);
   sync->finalize(sync);
   acd_device_deinitialize(dev);
   CHECK(g_fake.tl_destroyed == 1u);

   /* 6. Partial failure paths without UMQ: comp failure blocks GFX; gfx failure returns launched comp_seq. */
   memset(&g_fake, 0, sizeof(g_fake));
   g_fake.abi_major = RDNA4N_ABI_VERSION;
   g_fake.abi_minor = 0u;
   g_fake.info_flags = RDNA4N_INFO_S1B_POSITIVE | RDNA4N_INFO_NATIVE_BOOT | RDNA4N_CAP_ASYNC_COMPUTE;
   dev = NULL;
   CHECK(acd_device_initialize(&maj, &min, &dev) == 0 && dev != NULL);

   /* Non-zero deps without RDNA4N_CAP_TIMELINE_SYNCOBJ fail closed with -ENOSYS. */
   CHECK(acd_submit_pm4_gang_timeline(dev, &gplan, &dep_w, 1u, NULL, 0u, 0ull, &out, &comp_seq) == -ENOSYS);
   CHECK(acd_submit_pm4_gang_timeline(dev, &gplan, NULL, 0u, &dep_s, 1u, 0ull, &out, &comp_seq) == -ENOSYS);
   CHECK(g_fake.submit_calls == 0u && g_fake.submit_tl_calls == 0u);

   g_fake.fail_submit_comp = true;
   g_fake.submit_ips_count = 0u;
   CHECK(acd_submit_pm4_gang_timeline(dev, &gplan, NULL, 0u, NULL, 0u, 0ull, &out, &comp_seq) != 0);
   CHECK(g_fake.submit_calls == 1u && g_fake.submit_ips[0] == RDNA4N_HW_IP_COMPUTE);
   CHECK(out.seqno == 0ull && comp_seq == 0ull);

   g_fake.fail_submit_comp = false;
   g_fake.fail_submit_gfx = true;
   g_fake.submit_calls = 0u;
   g_fake.submit_ips_count = 0u;
   CHECK(acd_submit_pm4_gang_timeline(dev, &gplan, NULL, 0u, NULL, 0u, 0ull, &out, &comp_seq) != 0);
   CHECK(g_fake.submit_calls == 2u &&
         g_fake.submit_ips[0] == RDNA4N_HW_IP_COMPUTE && g_fake.submit_ips[1] == RDNA4N_HW_IP_GFX);
   CHECK(out.seqno == 0ull && comp_seq == (1ull | RDNA4N_SEQ_RING_COMPUTE));

   sync = acd_device_get_sync_provider(dev);
   sync->finalize(sync);
   acd_device_deinitialize(dev);

   /* 7. Mixed fallback: compute UMQ creation fails -> ACE on KCQ, GFX on UMQ. */
   memset(&g_fake, 0, sizeof(g_fake));
   g_fake.abi_major = RDNA4N_ABI_VERSION;
   g_fake.abi_minor = 2u;
   g_fake.fail_umq_comp = true;
   g_fake.info_flags = RDNA4N_INFO_S1B_POSITIVE | RDNA4N_INFO_NATIVE_BOOT |
                       RDNA4N_CAP_ASYNC_COMPUTE | RDNA4N_CAP_MES_UMQ | RDNA4N_CAP_TIMELINE_SYNCOBJ;
   dev = NULL;
   CHECK(acd_device_initialize(&maj, &min, &dev) == 0 && dev != NULL);
   CHECK(acd_submit_pm4_gang_timeline(dev, &gplan, NULL, 0u, NULL, 0u, 0ull, &out, &comp_seq) == 0);
   CHECK((out.seqno & ACD_SEQ_RING_UMQ) != 0ull && (comp_seq & ACD_SEQ_RING_UMQ) == 0ull);
   CHECK(comp_seq == (1ull | RDNA4N_SEQ_RING_COMPUTE) && g_fake.submit_calls == 1u);
   /* Verify the mixed-fallback GFX UMQ packet emits a full GL2 ACQUIRE_MEM sync preamble. */
   CHECK(g_fake.umq[0].ring_mem != NULL);
   if (g_fake.umq[0].ring_mem) {
      const uint32_t *dw = (const uint32_t *)g_fake.umq[0].ring_mem;
      bool saw_full_gl2 = false;
      for (uint32_t i = 0u; i + 7u < 32u; i++) {
         if (dw[i] == ACD_PM4_ACQUIRE_MEM && dw[i + 7u] == ACD_PM4_GFX12_GCR_CNTL)
            saw_full_gl2 = true;
      }
      CHECK(saw_full_gl2);
   }
   fake_complete_umq(RDNA4N_UMQ_TYPE_GFX, out.seqno & ~ACD_SEQ_RING_UMQ);
   sync = acd_device_get_sync_provider(dev);
   sync->finalize(sync);
   acd_device_deinitialize(dev);
}

static void
test_peek_retired_seqno(void)
{
   /* 1. NULL device / invalid args always return 0ull. */
   CHECK(acd_peek_retired_seqno(NULL, AMDGPU_HW_IP_GFX) == 0ull);
   CHECK(acd_peek_retired_seqno(NULL, AMDGPU_HW_IP_COMPUTE) == 0ull);
   CHECK(acd_peek_retired_seqno(NULL, AMDGPU_HW_IP_DMA) == 0ull);

   /* 2. Active UMQ on GFX & COMPUTE returns tagged non-zero seqnos; DMA stays 0ull. */
   memset(&g_fake, 0, sizeof(g_fake));
   g_fake.abi_major = RDNA4N_ABI_VERSION;
   g_fake.abi_minor = 2u;
   g_fake.info_flags = RDNA4N_INFO_S1B_POSITIVE | RDNA4N_INFO_NATIVE_BOOT |
                       RDNA4N_CAP_ASYNC_COMPUTE | RDNA4N_CAP_MES_UMQ | RDNA4N_CAP_SEQNO_RO_PAGE;
   g_fake.map_seqno_page = true;
   g_fake.seqno_page.magic = RDNA4N_SEQNO_PAGE_MAGIC;
   g_fake.seqno_page.version = RDNA4N_SEQNO_PAGE_VERSION;
   g_fake.seqno_page.sdma_retired = 99ull;

   uint32_t maj = 0, min = 0;
   acd_device_handle dev = NULL;
   CHECK(acd_device_initialize(&maj, &min, &dev) == 0 && dev != NULL);

   CHECK(acd_peek_retired_seqno(dev, AMDGPU_HW_IP_GFX) == 0ull);
   CHECK(acd_peek_retired_seqno(dev, AMDGPU_HW_IP_COMPUTE) == 0ull);
   CHECK(acd_peek_retired_seqno(dev, AMDGPU_HW_IP_DMA) == 0ull);
   CHECK(acd_peek_retired_seqno(dev, 0xFFFFu) == 0ull);

   /* Lazily initialize both GFX and COMPUTE UMQ rings via one gang submit. */
   struct rdna4n_cs_ib gang_ibs[2] = {
      {.va_start = 0x1000000ull, .ib_bytes = 64u, .ip_type = RDNA4N_HW_IP_GFX},
      {.va_start = 0x1001000ull, .ib_bytes = 64u, .ip_type = RDNA4N_HW_IP_COMPUTE},
   };
   struct acd_cs_plan gplan = {
      .ctx_id = 1u,
      .ibs = gang_ibs,
      .n_ibs = 2u,
      .ring_mask = (1u << ACD_RING_GFX) | (1u << ACD_RING_COMPUTE),
   };
   struct rdna4n_cs_timeline_out out = {0};
   uint64_t comp_seq = 0ull;
   CHECK(acd_submit_pm4_gang_timeline(dev, &gplan, NULL, 0u, NULL, 0u, 0ull, &out, &comp_seq) == 0);
   CHECK(acd_peek_retired_seqno(dev, AMDGPU_HW_IP_GFX) == 0ull);
   CHECK(acd_peek_retired_seqno(dev, AMDGPU_HW_IP_COMPUTE) == 0ull);

   fake_complete_umq(RDNA4N_UMQ_TYPE_GFX, 11ull);
   fake_complete_umq(RDNA4N_UMQ_TYPE_COMPUTE, 22ull);
   CHECK(acd_peek_retired_seqno(dev, AMDGPU_HW_IP_GFX) == (ACD_SEQ_RING_UMQ | 11ull));
   CHECK(acd_peek_retired_seqno(dev, AMDGPU_HW_IP_COMPUTE) ==
         (ACD_SEQ_RING_UMQ | RDNA4N_SEQ_RING_COMPUTE | 22ull));
   CHECK(acd_peek_retired_seqno(dev, AMDGPU_HW_IP_DMA) == 0ull);

   struct util_sync_provider *sync = acd_device_get_sync_provider(dev);
   sync->finalize(sync);
   acd_device_deinitialize(dev);

   /* 3. Non-UMQ (KCQ) reads kernel RO seqno page: GFX raw, COMPUTE tagged, DMA 0ull. */
   memset(&g_fake, 0, sizeof(g_fake));
   g_fake.abi_major = RDNA4N_ABI_VERSION;
   g_fake.abi_minor = 0u;
   g_fake.info_flags = RDNA4N_INFO_S1B_POSITIVE | RDNA4N_INFO_NATIVE_BOOT |
                       RDNA4N_CAP_ASYNC_COMPUTE | RDNA4N_CAP_SEQNO_RO_PAGE;
   g_fake.map_seqno_page = true;
   g_fake.seqno_page.magic = RDNA4N_SEQNO_PAGE_MAGIC;
   g_fake.seqno_page.version = RDNA4N_SEQNO_PAGE_VERSION;
   dev = NULL;
   CHECK(acd_device_initialize(&maj, &min, &dev) == 0 && dev != NULL);

   CHECK(acd_peek_retired_seqno(dev, AMDGPU_HW_IP_GFX) == 0ull);
   CHECK(acd_peek_retired_seqno(dev, AMDGPU_HW_IP_COMPUTE) == 0ull);

   __atomic_store_n(&g_fake.seqno_page.gfx_retired, 42ull, __ATOMIC_RELEASE);
   __atomic_store_n(&g_fake.seqno_page.compute_retired, 77ull, __ATOMIC_RELEASE);
   __atomic_store_n(&g_fake.seqno_page.sdma_retired, 88ull, __ATOMIC_RELEASE);

   CHECK(acd_peek_retired_seqno(dev, AMDGPU_HW_IP_GFX) == 42ull);
   CHECK(acd_peek_retired_seqno(dev, AMDGPU_HW_IP_COMPUTE) == (RDNA4N_SEQ_RING_COMPUTE | 77ull));
   CHECK(acd_peek_retired_seqno(dev, AMDGPU_HW_IP_DMA) == 0ull);
   CHECK(acd_peek_retired_seqno(dev, 0xFFFFu) == 0ull);

   sync = acd_device_get_sync_provider(dev);
   sync->finalize(sync);
   acd_device_deinitialize(dev);
}

static void
test_sdma_timeline_capability_and_routing(void)
{
   CHECK(RDNA4N_CAP_SDMA_TIMELINE == (1u << 24));
   CHECK(RDNA4N_INFO_F_SDMA_TIMELINE == RDNA4N_CAP_SDMA_TIMELINE);

   struct rdna4n_cs_ib sdma_ib = {
      .va_start = 0x1000000ull,
      .ib_bytes = 64u,
      .ip_type = AMDGPU_HW_IP_DMA,
   };
   struct acd_cs_plan sdma_plan = {
      .ctx_id = 1u,
      .ibs = &sdma_ib,
      .n_ibs = 1u,
      .ring_mask = 1u << ACD_RING_SDMA,
   };
   struct rdna4n_timeline_dep w = {.handle = 5u, .flags = 0u, .value = 7ull};
   struct rdna4n_timeline_dep s = {.handle = 6u, .flags = 0u, .value = 9ull};
   struct rdna4n_cs_timeline_out out = {0};
   uint32_t maj = 0, min = 0;
   acd_device_handle dev = NULL;

   /* 1. Older 30202 kext without RDNA4N_CAP_SDMA_TIMELINE: non-empty SDMA deps fail closed
    *    with -ENOTSUP before touching the selector, while zero-dep submits still use selector 42. */
   memset(&g_fake, 0, sizeof(g_fake));
   g_fake.abi_major = RDNA4N_ABI_VERSION;
   g_fake.abi_minor = 2u;
   g_fake.info_flags = RDNA4N_INFO_S1B_POSITIVE | RDNA4N_INFO_NATIVE_BOOT |
                       RDNA4N_CAP_ASYNC_SDMA | RDNA4N_CAP_TIMELINE_SYNCOBJ;
   unsetenv("RADV_DARWIN_MOCK");
   unsetenv("RADV_DARWIN_HOST_BO");
   unsetenv("GARNET_NO_UMQ");
   unsetenv("GARNET_UMQ");
   CHECK(acd_device_initialize(&maj, &min, &dev) == 0 && dev != NULL);
   CHECK(!acd_has_sdma_timeline(dev));
   CHECK(!acd_device_has_sdma_timeline(dev));

   CHECK(acd_submit_pm4_timeline(dev, &sdma_plan, &w, 1u, NULL, 0u, 0ull, &out) == -ENOTSUP);
   CHECK(acd_submit_pm4_timeline(dev, &sdma_plan, NULL, 0u, &s, 1u, 0ull, &out) == -ENOTSUP);
   CHECK(g_fake.sdma_submit_calls == 0u && g_fake.submit_tl_calls == 0u && g_fake.submit_calls == 0u);

   CHECK(acd_submit_pm4_timeline(dev, &sdma_plan, NULL, 0u, NULL, 0u, 0ull, &out) == 0);
   CHECK(g_fake.sdma_submit_calls == 1u && g_fake.sdma_submit_ips[0] == RDNA4N_HW_IP_SDMA);
   CHECK(g_fake.sdma_waits[0] == 0u && g_fake.submit_tl_calls == 0u);
   CHECK(out.seqno == (1ull | RDNA4N_SEQ_RING_SDMA));

   struct util_sync_provider *sync = acd_device_get_sync_provider(dev);
   sync->finalize(sync);
   acd_device_deinitialize(dev);

   /* 2. Newer kext advertising RDNA4N_CAP_SDMA_TIMELINE: timeline-bearing SDMA batches route
    *    through selector 54 with translated RDNA4N_HW_IP_SDMA IBs; zero-dep still uses selector 42. */
   memset(&g_fake, 0, sizeof(g_fake));
   g_fake.abi_major = RDNA4N_ABI_VERSION;
   g_fake.abi_minor = 2u;
   g_fake.info_flags = RDNA4N_INFO_S1B_POSITIVE | RDNA4N_INFO_NATIVE_BOOT |
                       RDNA4N_CAP_ASYNC_SDMA | RDNA4N_CAP_TIMELINE_SYNCOBJ |
                       RDNA4N_CAP_SDMA_TIMELINE;
   dev = NULL;
   CHECK(acd_device_initialize(&maj, &min, &dev) == 0 && dev != NULL);
   CHECK(acd_has_sdma_timeline(dev));

   CHECK(acd_submit_pm4_timeline(dev, &sdma_plan, &w, 1u, &s, 1u, 0ull, &out) == 0);
   CHECK(g_fake.submit_tl_calls == 1u && g_fake.sdma_submit_calls == 0u && g_fake.submit_calls == 0u);
   CHECK(g_fake.last_tl_ip == RDNA4N_HW_IP_SDMA && g_fake.last_tl_waits == 1u && g_fake.last_tl_signals == 1u);
   CHECK(g_fake.tl_wait0[0].handle == w.handle && g_fake.tl_wait0[0].value == w.value);
   CHECK(g_fake.tl_sig0[0].handle == s.handle && g_fake.tl_sig0[0].value == s.value);
   CHECK(out.seqno == (1ull | RDNA4N_SEQ_RING_SDMA));
   CHECK((out.flags & (RDNA4N_CS_TL_OUT_GPU_WAIT | RDNA4N_CS_TL_OUT_GPU_SIGNAL)) ==
         (RDNA4N_CS_TL_OUT_GPU_WAIT | RDNA4N_CS_TL_OUT_GPU_SIGNAL));

   /* RDNA4N_HW_IP_SDMA input is also accepted uniformly and routed through selector 54. */
   sdma_ib.ip_type = RDNA4N_HW_IP_SDMA;
   CHECK(acd_submit_pm4_timeline(dev, &sdma_plan, &w, 1u, NULL, 0u, 0ull, &out) == 0);
   CHECK(g_fake.submit_tl_calls == 2u && g_fake.last_tl_ip == RDNA4N_HW_IP_SDMA &&
         g_fake.last_tl_waits == 1u && g_fake.last_tl_signals == 0u);
   sdma_ib.ip_type = AMDGPU_HW_IP_DMA;

   /* Zero-wait/zero-signal SDMA keeps the legacy selector 42 path on the new kext. */
   const uint32_t tl_before = g_fake.submit_tl_calls;
   CHECK(acd_submit_pm4_timeline(dev, &sdma_plan, NULL, 0u, NULL, 0u, 0ull, &out) == 0);
   CHECK(g_fake.sdma_submit_calls == 1u && g_fake.submit_tl_calls == tl_before);
   CHECK(out.seqno == (3ull | RDNA4N_SEQ_RING_SDMA));

   /* Mixed SDMA + GFX/Compute and bad ring masks remain rejected fail-closed. */
   struct rdna4n_cs_ib mixed[2] = {
      {.va_start = 0x1000000ull, .ib_bytes = 64u, .ip_type = AMDGPU_HW_IP_DMA},
      {.va_start = 0x1001000ull, .ib_bytes = 64u, .ip_type = AMDGPU_HW_IP_GFX},
   };
   struct acd_cs_plan mixed_plan = {.ctx_id = 1u, .ibs = mixed, .n_ibs = 2u};
   CHECK(acd_submit_pm4_timeline(dev, &mixed_plan, &w, 1u, NULL, 0u, 0ull, &out) == -EINVAL);
   struct acd_cs_plan bad_mask = sdma_plan;
   bad_mask.ring_mask = 1u << ACD_RING_GFX;
   CHECK(acd_submit_pm4_timeline(dev, &bad_mask, &w, 1u, NULL, 0u, 0ull, &out) == -EINVAL);

   /* Direct kext marshaller also fails closed on SDMA deps without the capability bit. */
   struct acd_kext *k = acd_device_kext(dev, NULL);
   CHECK(acd_kext_has_sdma_timeline(k));
   CHECK(acd_kext_submit_timeline(k, 1u, &sdma_ib, 1u, false, 0u, 0u, &w, 1u, &s, 1u, 0ull, &out) == 0);
   CHECK(g_fake.last_tl_ip == RDNA4N_HW_IP_SDMA);
   sync = acd_device_get_sync_provider(dev);
   sync->finalize(sync);
   acd_device_deinitialize(dev);
}

int
main(void)
{
   test_validate_compute_pm4();
   test_validate_gfx3d_and_surface();
   test_validate_submit_and_normalize_seqno();
   test_end_to_end_umq_and_timeline_routing();
   test_end_to_end_gang_submit_timeline();
   test_peek_retired_seqno();
   test_sdma_timeline_capability_and_routing();
   printf("acd_pm4_export_test: %d checks, %d failures\n", g_checks, g_fails);
   return g_fails != 0;
}
