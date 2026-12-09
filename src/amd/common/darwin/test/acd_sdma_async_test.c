/*
 * Copyright 2026 Garnet Contributors
 * SPDX-License-Identifier: MIT
 *
 * Host ASan+UBSan test suite for Darwin RADV dedicated AMD_IP_SDMA transfer queue,
 * multi-SKU dynamic ring exposure (Navi 44 2-ring vs Navi 48 4-ring), older-kernel
 * 0-queue fallback, and cross-queue GFX <-> SDMA <-> Compute async syncobj/timeline bridge.
 */
#include "ac_darwin_drm.h"
#include "ac_darwin_kext.h"
#include "drm-uapi/drm.h"
#include "rdna4_native_abi.h"
#include "util/u_sync_provider.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int acd_kext_open_iokit(struct acd_kext **out)
{
   (void)out;
   return -ENODEV;
}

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

static void
close_dev(acd_device_handle dev)
{
   if (!dev)
      return;
   struct util_sync_provider *sync = acd_device_get_sync_provider(dev);
   if (sync)
      sync->finalize(sync);
   acd_device_deinitialize(dev);
}

static int
query_info(acd_device_handle dev, uint32_t query, uint32_t ip, void *out, size_t size)
{
   struct drm_amdgpu_info q = {
      .return_pointer = (uintptr_t)out,
      .return_size = (uint32_t)size,
      .query = query,
   };
   q.query_hw_ip.type = ip;
   return acd_ioctl(dev, DRM_AMDGPU_INFO, &q, sizeof(q));
}

static void
test_older_kernel_fallback_zero_sdma(void)
{
   setenv("RADV_DARWIN_MOCK", "1", 1);
   setenv("RADV_DARWIN_MOCK_GC", "gfx1201", 1);
   unsetenv("RADV_DARWIN_MOCK_ASYNC_SDMA");
   unsetenv("RADV_DARWIN_MOCK_MAX_BOS");
   unsetenv("RADV_DARWIN_MOCK_NO_TIMESTAMP");
   unsetenv("RADV_DARWIN_HOST_BO");

   uint32_t maj = 0, min = 0;
   acd_device_handle dev = NULL;
   CHECK(acd_device_initialize(&maj, &min, &dev) == 0 && dev != NULL);

   struct drm_amdgpu_info_hw_ip sdma = { 0 };
   CHECK(query_info(dev, AMDGPU_INFO_HW_IP_INFO, AMDGPU_HW_IP_DMA, &sdma, sizeof(sdma)) == 0);
   CHECK(sdma.available_rings == 0u);

   uint32_t count = 99u;
   CHECK(query_info(dev, AMDGPU_INFO_HW_IP_COUNT, AMDGPU_HW_IP_DMA, &count, sizeof(count)) == 0);
   CHECK(count == 0u);

   struct drm_amdgpu_info_firmware fw = { 0 };
   struct drm_amdgpu_info fwq = {
      .return_pointer = (uintptr_t)&fw,
      .return_size = sizeof(fw),
      .query = AMDGPU_INFO_FW_VERSION,
   };
   fwq.query_fw.fw_type = AMDGPU_INFO_FW_SDMA;
   CHECK(acd_ioctl(dev, DRM_AMDGPU_INFO, &fwq, sizeof(fwq)) == -ENOTSUP);

   uint32_t max_ibs[16] = { 0 };
   CHECK(query_info(dev, AMDGPU_INFO_MAX_IBS, 0, max_ibs, sizeof(max_ibs)) == 0);
   CHECK(max_ibs[AMDGPU_HW_IP_GFX] == RDNA4N_MAX_IBS && max_ibs[AMDGPU_HW_IP_DMA] == 0u);

   /* Submitting an SDMA IB on an older kernel without RDNA4N_CAP_ASYNC_SDMA fails closed. */
   struct drm_amdgpu_cs_chunk_ib ib = {
      .va_start = 0x100000ull,
      .ib_bytes = 64u,
      .ip_type = AMDGPU_HW_IP_DMA,
   };
   struct drm_amdgpu_cs_chunk ch = {
      .chunk_id = AMDGPU_CHUNK_ID_IB,
      .length_dw = sizeof(ib) / 4u,
      .chunk_data = (uintptr_t)&ib,
   };
   uint64_t ptr = (uintptr_t)&ch;
   union drm_amdgpu_cs cs = { .in = { .ctx_id = 1u, .num_chunks = 1u, .chunks = (uintptr_t)&ptr } };
   CHECK(acd_ioctl(dev, DRM_AMDGPU_CS, &cs, sizeof(cs)) == -EOPNOTSUPP);

   close_dev(dev);
}

static void
test_multi_sku_sdma_exposure_and_ring_alloc(void)
{
   struct {
      const char *gc;
      uint32_t expect_instances;
      uint32_t expect_rings_mask;
      uint32_t expect_ip_ver;
      uint32_t expect_slots;
   } cases[] = {
      { "gfx1200", 1u, 0x3u, 0x070000u, 2u },
      { "gfx1201", 2u, 0xFu, 0x070001u, 4u },
   };

   for (unsigned c = 0; c < 2u; c++) {
      setenv("RADV_DARWIN_MOCK", "1", 1);
      setenv("RADV_DARWIN_MOCK_GC", cases[c].gc, 1);
      setenv("RADV_DARWIN_MOCK_ASYNC_SDMA", "1", 1);
      setenv("RADV_DARWIN_MOCK_ASYNC_COMPUTE", "1", 1);

      uint32_t maj = 0, min = 0;
      acd_device_handle dev = NULL;
      CHECK(acd_device_initialize(&maj, &min, &dev) == 0 && dev != NULL);

      struct drm_amdgpu_info_hw_ip sdma = { 0 };
      CHECK(query_info(dev, AMDGPU_INFO_HW_IP_INFO, AMDGPU_HW_IP_DMA, &sdma, sizeof(sdma)) == 0);
      CHECK(sdma.hw_ip_version_major == 7u && sdma.hw_ip_version_minor == 0u);
      CHECK(sdma.ip_discovery_version == cases[c].expect_ip_ver);
      CHECK(sdma.available_rings == cases[c].expect_rings_mask);
      CHECK(sdma.ib_start_alignment == 256u && sdma.ib_size_alignment == 4u);

      uint32_t count = 0u;
      CHECK(query_info(dev, AMDGPU_INFO_HW_IP_COUNT, AMDGPU_HW_IP_DMA, &count, sizeof(count)) == 0);
      CHECK(count == cases[c].expect_instances);

      struct drm_amdgpu_info_firmware fw = { 0 };
      struct drm_amdgpu_info fwq = {
         .return_pointer = (uintptr_t)&fw,
         .return_size = sizeof(fw),
         .query = AMDGPU_INFO_FW_VERSION,
      };
      fwq.query_fw.fw_type = AMDGPU_INFO_FW_SDMA;
      CHECK(acd_ioctl(dev, DRM_AMDGPU_INFO, &fwq, sizeof(fwq)) == 0 && fw.ver == 1u);

      uint32_t max_ibs[16] = { 0 };
      CHECK(query_info(dev, AMDGPU_INFO_MAX_IBS, 0, max_ibs, sizeof(max_ibs)) == 0);
      CHECK(max_ibs[AMDGPU_HW_IP_DMA] == RDNA4N_MAX_IBS);

      /* Exercise direct user-space SDMA ring alloc/free through acd_kext wrappers. */
      struct acd_kext *k = acd_device_kext(dev, NULL);
      CHECK(k != NULL);
      static const uint32_t expect_db[4] = { 0x202u, 0x204u, 0x216u, 0x218u };
      struct rdna4n_sdma_ring_alloc_in ain = {
         .abi = RDNA4N_ABI_VERSION,
         .ring_size_bytes = 32768u,
         .preferred_slot = RDNA4N_SDMA_SLOT_ANY,
         .flags = RDNA4N_SDMA_RING_F_DIRECT_USER,
         .ring_gpu_va = 0ull,
         .wb_gpu_va = 0ull,
      };
      struct rdna4n_sdma_ring_alloc_out bad_out = { 0 };
      /* Fail-closed: DIRECT_USER requires user-VMID ring_gpu_va and wb_gpu_va. */
      CHECK(acd_kext_sdma_ring_alloc(k, &ain, &bad_out) == -EINVAL);
      ain.ring_gpu_va = 0x40000000ull;
      CHECK(acd_kext_sdma_ring_alloc(k, &ain, &bad_out) == -EINVAL);
      ain.wb_gpu_va = 0x40100000ull;
      for (uint32_t s = 0; s < cases[c].expect_slots; s++) {
         struct rdna4n_sdma_ring_alloc_out aout = { 0 };
         CHECK(acd_kext_sdma_ring_alloc(k, &ain, &aout) == 0);
         CHECK(aout.slot_index == s && aout.doorbell_dword_index == expect_db[s]);
      }
      struct rdna4n_sdma_ring_alloc_out extra = { 0 };
      CHECK(acd_kext_sdma_ring_alloc(k, &ain, &extra) == -ENOSPC);
      for (uint32_t s = 0; s < cases[c].expect_slots; s++)
         CHECK(acd_kext_sdma_ring_free(k, s) == 0);

      /* Allocate context and executable IB BO mappings for strict mock validation. */
      union drm_amdgpu_ctx ctx = { .in = { .op = AMDGPU_CTX_OP_ALLOC_CTX } };
      CHECK(acd_ioctl(dev, DRM_AMDGPU_CTX, &ctx, sizeof(ctx)) == 0 && ctx.out.alloc.ctx_id == 1u);
      const uint32_t ctx_id = ctx.out.alloc.ctx_id;

      struct amdgpu_bo_alloc_request req = {
         .alloc_size = 16384u,
         .phys_alignment = 4096u,
         .preferred_heap = AMDGPU_GEM_DOMAIN_GTT,
      };
      amdgpu_bo_handle ib_bo = NULL;
      uint32_t ib_handle = 0;
      CHECK(acd_bo_alloc(dev, &req, &ib_bo) == 0 && ib_bo != NULL);
      CHECK(acd_bo_export(dev, ib_bo, amdgpu_bo_handle_type_kms, &ib_handle) == 0 && ib_handle != 0);

      static const uint64_t ib_vas[3] = { 0x100000ull, 0x200000ull, 0x300000ull };
      for (unsigned m = 0; m < 3u; m++) {
         struct drm_amdgpu_gem_va va = {
            .handle = ib_handle,
            .operation = AMDGPU_VA_OP_MAP,
            .flags = AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_EXECUTABLE,
            .va_address = ib_vas[m],
            .offset_in_bo = (uint64_t)m * 4096ull,
            .map_size = 4096ull,
         };
         CHECK(acd_ioctl(dev, DRM_AMDGPU_GEM_VA, &va, sizeof(va)) == 0);
      }

      /* End-to-end DRM_AMDGPU_CS on SDMA + WAIT_CS with AMDGPU_HW_IP_DMA. */
      struct util_sync_provider *sync = acd_device_get_sync_provider(dev);
      uint32_t h_gfx = 0, h_comp = 0, h_sdma = 0;
      CHECK(sync->create(sync, 0, &h_gfx) == 0);
      CHECK(sync->create(sync, 0, &h_comp) == 0);
      CHECK(sync->create(sync, 0, &h_sdma) == 0);

      /* GFX submit -> signals h_gfx */
      struct drm_amdgpu_cs_chunk_ib gfx_ib = {
         .va_start = 0x100000ull, .ib_bytes = 64u, .ip_type = AMDGPU_HW_IP_GFX,
      };
      struct drm_amdgpu_cs_chunk_sem gfx_sig = { .handle = h_gfx };
      struct drm_amdgpu_cs_chunk gfx_chunks[2] = {
         { .chunk_id = AMDGPU_CHUNK_ID_IB, .length_dw = sizeof(gfx_ib) / 4u, .chunk_data = (uintptr_t)&gfx_ib },
         { .chunk_id = AMDGPU_CHUNK_ID_SYNCOBJ_OUT, .length_dw = sizeof(gfx_sig) / 4u, .chunk_data = (uintptr_t)&gfx_sig },
      };
      uint64_t gfx_ptrs[2] = { (uintptr_t)&gfx_chunks[0], (uintptr_t)&gfx_chunks[1] };
      union drm_amdgpu_cs cs_gfx = { .in = { .ctx_id = ctx_id, .num_chunks = 2u, .chunks = (uintptr_t)gfx_ptrs } };
      CHECK(acd_ioctl(dev, DRM_AMDGPU_CS, &cs_gfx, sizeof(cs_gfx)) == 0 && cs_gfx.out.handle == 1ull);

      /* Compute submit -> signals h_comp */
      struct drm_amdgpu_cs_chunk_ib comp_ib = {
         .va_start = 0x200000ull, .ib_bytes = 64u, .ip_type = AMDGPU_HW_IP_COMPUTE,
      };
      struct drm_amdgpu_cs_chunk_sem comp_sig = { .handle = h_comp };
      struct drm_amdgpu_cs_chunk comp_chunks[2] = {
         { .chunk_id = AMDGPU_CHUNK_ID_IB, .length_dw = sizeof(comp_ib) / 4u, .chunk_data = (uintptr_t)&comp_ib },
         { .chunk_id = AMDGPU_CHUNK_ID_SYNCOBJ_OUT, .length_dw = sizeof(comp_sig) / 4u, .chunk_data = (uintptr_t)&comp_sig },
      };
      uint64_t comp_ptrs[2] = { (uintptr_t)&comp_chunks[0], (uintptr_t)&comp_chunks[1] };
      union drm_amdgpu_cs cs_comp = { .in = { .ctx_id = ctx_id, .num_chunks = 2u, .chunks = (uintptr_t)comp_ptrs } };
      CHECK(acd_ioctl(dev, DRM_AMDGPU_CS, &cs_comp, sizeof(cs_comp)) == 0 &&
            cs_comp.out.handle == (1ull | RDNA4N_SEQ_RING_COMPUTE));

      /* SDMA submit waiting on BOTH h_gfx & h_comp -> signals h_sdma */
      struct drm_amdgpu_cs_chunk_ib sdma_ib = {
         .va_start = 0x300000ull, .ib_bytes = 64u, .ip_type = AMDGPU_HW_IP_DMA, .ring = 0u,
      };
      struct drm_amdgpu_cs_chunk_sem sdma_waits[2] = { { .handle = h_gfx }, { .handle = h_comp } };
      struct drm_amdgpu_cs_chunk_sem sdma_sig = { .handle = h_sdma };
      struct drm_amdgpu_cs_chunk sdma_chunks[3] = {
         { .chunk_id = AMDGPU_CHUNK_ID_IB, .length_dw = sizeof(sdma_ib) / 4u, .chunk_data = (uintptr_t)&sdma_ib },
         { .chunk_id = AMDGPU_CHUNK_ID_SYNCOBJ_IN, .length_dw = sizeof(sdma_waits) / 4u, .chunk_data = (uintptr_t)sdma_waits },
         { .chunk_id = AMDGPU_CHUNK_ID_SYNCOBJ_OUT, .length_dw = sizeof(sdma_sig) / 4u, .chunk_data = (uintptr_t)&sdma_sig },
      };
      uint64_t sdma_ptrs[3] = { (uintptr_t)&sdma_chunks[0], (uintptr_t)&sdma_chunks[1], (uintptr_t)&sdma_chunks[2] };
      union drm_amdgpu_cs cs_sdma = { .in = { .ctx_id = ctx_id, .num_chunks = 3u, .chunks = (uintptr_t)sdma_ptrs } };
      CHECK(acd_ioctl(dev, DRM_AMDGPU_CS, &cs_sdma, sizeof(cs_sdma)) == 0);
      CHECK(cs_sdma.out.handle == (1ull | RDNA4N_SEQ_RING_SDMA));

      /* Out-of-range SDMA ring index rejected fail-closed on both ibs[0] and ibs[1]. */
      sdma_ib.ring = cases[c].expect_slots;
      CHECK(acd_ioctl(dev, DRM_AMDGPU_CS, &cs_sdma, sizeof(cs_sdma)) == -EINVAL);

      struct drm_amdgpu_cs_chunk_ib multi_ibs[2] = {
         { .va_start = 0x300000ull, .ib_bytes = 64u, .ip_type = AMDGPU_HW_IP_DMA, .ring = 0u },
         { .va_start = 0x310000ull, .ib_bytes = 64u, .ip_type = AMDGPU_HW_IP_DMA, .ring = cases[c].expect_slots },
      };
      struct drm_amdgpu_cs_chunk multi_chunks[2] = {
         { .chunk_id = AMDGPU_CHUNK_ID_IB, .length_dw = sizeof(multi_ibs[0]) / 4u, .chunk_data = (uintptr_t)&multi_ibs[0] },
         { .chunk_id = AMDGPU_CHUNK_ID_IB, .length_dw = sizeof(multi_ibs[1]) / 4u, .chunk_data = (uintptr_t)&multi_ibs[1] },
      };
      uint64_t multi_ptrs[2] = { (uintptr_t)&multi_chunks[0], (uintptr_t)&multi_chunks[1] };
      union drm_amdgpu_cs cs_multi = { .in = { .ctx_id = ctx_id, .num_chunks = 2u, .chunks = (uintptr_t)multi_ptrs } };
      CHECK(acd_ioctl(dev, DRM_AMDGPU_CS, &cs_multi, sizeof(cs_multi)) == -EINVAL);

      union drm_amdgpu_wait_cs wcs = {
         .in = { .handle = 1ull, .timeout = 0, .ip_type = AMDGPU_HW_IP_DMA, .ctx_id = ctx_id },
      };
      CHECK(acd_ioctl(dev, DRM_AMDGPU_WAIT_CS, &wcs, sizeof(wcs)) == 0 && wcs.out.status == 0u);

      CHECK(sync->destroy(sync, h_sdma) == 0);
      CHECK(sync->destroy(sync, h_comp) == 0);
      CHECK(sync->destroy(sync, h_gfx) == 0);

      union drm_amdgpu_ctx fctx = { .in = { .op = AMDGPU_CTX_OP_FREE_CTX, .ctx_id = ctx_id } };
      CHECK(acd_ioctl(dev, DRM_AMDGPU_CTX, &fctx, sizeof(fctx)) == 0);
      CHECK(acd_bo_free(dev, ib_bo) == 0);

      close_dev(dev);
   }

   unsetenv("RADV_DARWIN_MOCK_ASYNC_SDMA");
   unsetenv("RADV_DARWIN_MOCK_ASYNC_COMPUTE");
}

struct cross_ring_be {
   uint64_t retired[ACD_NUM_RINGS];
   uint64_t ooo_sdma_done; /* Single SDMA raw seq completed out of order ahead of retired[SDMA] */
   uint32_t wait_calls[ACD_NUM_RINGS];
   uint64_t last_waited[ACD_NUM_RINGS];
};

static int
cross_wait_seq(void *ctx, uint64_t seq, uint64_t rel_ns, bool *busy, uint64_t *retired)
{
   (void)rel_ns;
   struct cross_ring_be *be = (struct cross_ring_be *)ctx;
   uint32_t ring = ACD_RING_GFX;
   uint64_t tag = 0ull;
   if (seq & RDNA4N_SEQ_RING_SDMA) {
      ring = ACD_RING_SDMA;
      tag = RDNA4N_SEQ_RING_SDMA;
   } else if (seq & RDNA4N_SEQ_RING_VCN) {
      ring = ACD_RING_VCN;
      tag = RDNA4N_SEQ_RING_VCN;
   } else if (seq & RDNA4N_SEQ_RING_COMPUTE) {
      ring = ACD_RING_COMPUTE;
      tag = RDNA4N_SEQ_RING_COMPUTE;
   }
   const uint64_t raw = seq & ~(RDNA4N_SEQ_RING_COMPUTE | RDNA4N_SEQ_RING_VCN | RDNA4N_SEQ_RING_SDMA);
   be->wait_calls[ring]++;
   be->last_waited[ring] = seq;
   bool done = (raw <= be->retired[ring]) ||
               (ring == ACD_RING_SDMA && be->ooo_sdma_done != 0ull && raw == be->ooo_sdma_done);
   *busy = !done;
   *retired = tag | be->retired[ring];
   return 0;
}

struct capture_sdma_submit {
   uint32_t calls;
   uint32_t wait_counts[4];
   uint64_t wait_seqs[4][RDNA4N_SDMA_MAX_WAIT_DEPS];
   uint32_t ib_counts[4];
   uint32_t flags[4];
   uint64_t next_seq;
   uint32_t wait_seq_calls;
};

static int
capture_call(void *ctx, uint32_t sel,
             const uint64_t *sin, uint32_t nsin,
             const void *stin, size_t stinsz,
             uint64_t *sout, uint32_t *nsout,
             void *stout, size_t *stoutsz)
{
   (void)nsin;
   struct capture_sdma_submit *c = (struct capture_sdma_submit *)ctx;
   if (sel == ACD_SEL_SDMA_SUBMIT) {
      const struct rdna4n_sdma_submit_in *hdr = (const struct rdna4n_sdma_submit_in *)stin;
      if (stinsz != sizeof(*hdr) + hdr->num_ibs * sizeof(struct rdna4n_cs_ib))
         return ACD_KR_BAD_ARGUMENT;
      if (c->calls < 4u) {
         c->wait_counts[c->calls] = hdr->num_waits;
         for (uint32_t i = 0; i < hdr->num_waits && i < RDNA4N_SDMA_MAX_WAIT_DEPS; i++)
            c->wait_seqs[c->calls][i] = hdr->wait_seqnos[i];
         c->ib_counts[c->calls] = hdr->num_ibs;
         c->flags[c->calls] = hdr->flags;
      }
      c->calls++;
      struct rdna4n_sdma_submit_out out = {
         .seqno = (++c->next_seq) | RDNA4N_SEQ_RING_SDMA,
         .wptr_bytes = c->next_seq * 64ull,
         .slot_index = 1u,
         .flags = hdr->num_waits ? RDNA4N_SDMA_SUBMIT_OUT_GPU_WAIT : 0u,
      };
      memcpy(stout, &out, sizeof(out));
      *stoutsz = sizeof(out);
      return ACD_KR_SUCCESS;
   }
   if (sel == ACD_SEL_WAIT_SEQ) {
      c->wait_seq_calls++;
      sout[0] = 0ull;
      sout[1] = sin[0];
      sout[2] = sin[0];
      *nsout = 3u;
      return ACD_KR_SUCCESS;
   }
   return ACD_KR_UNSUPPORTED;
}

static void
test_cross_queue_syncobj_timeline_and_wait_propagation(void)
{
   struct cross_ring_be be = { .retired = { 0 } };
   struct acd_sync_backend sbe = { .wait_seq = cross_wait_seq, .ctx = &be };
   struct util_sync_provider *p = acd_sync_provider_create(&sbe);
   CHECK(p != NULL);

   uint32_t h_gfx = 0, h_comp = 0, h_sdma = 0, h_tl = 0;
   CHECK(p->create(p, 0, &h_gfx) == 0);
   CHECK(p->create(p, 0, &h_comp) == 0);
   CHECK(p->create(p, 0, &h_sdma) == 0);
   CHECK(p->create(p, 0, &h_tl) == 0);

   const uint64_t gfx_seq = 12ull;
   const uint64_t comp_seq = 7ull | RDNA4N_SEQ_RING_COMPUTE;
   const uint64_t sdma_seq = 4ull | RDNA4N_SEQ_RING_SDMA;

   CHECK(acd_sync_cs_attach(p, h_gfx, 0, gfx_seq) == 0);
   CHECK(acd_sync_cs_attach(p, h_comp, 0, comp_seq) == 0);
   CHECK(acd_sync_cs_attach(p, h_sdma, 0, sdma_seq) == 0);
   CHECK(acd_sync_cs_attach(p, h_tl, 5, sdma_seq) == 0);

   /* Multi-slot SDMA -> SDMA wait is NOT elided as single-ring FIFO; it extracts cleanly
    * with 0 CPU WaitSeq calls so the kernel can emit cross-slot GPU POLL_REGMEM. */
   uint64_t sdma_deps[RDNA4N_SDMA_MAX_WAIT_DEPS] = { 0 };
   uint32_t n_sdma_deps = 0;
   bool sdma_needs_cpu = false;
   CHECK(acd_sync_cs_extract_wait_seqs(p, 1u << ACD_RING_SDMA, h_sdma, 0,
                                       sdma_deps, RDNA4N_SDMA_MAX_WAIT_DEPS, &n_sdma_deps,
                                       &sdma_needs_cpu) == 0);
   CHECK(!sdma_needs_cpu && n_sdma_deps == 1u && sdma_deps[0] == sdma_seq);
   CHECK(be.wait_calls[ACD_RING_SDMA] == 0u);

   /* Out-of-order multi-slot SDMA completion: retiring seq #11 while #10 is still in flight
    * must unblock h_s11 WITHOUT advancing global retired[SDMA] or falsely retiring h_s10! */
   uint32_t h_s10 = 0, h_s11 = 0;
   CHECK(p->create(p, 0, &h_s10) == 0 && p->create(p, 0, &h_s11) == 0);
   CHECK(acd_sync_cs_attach(p, h_s10, 0, 10ull | RDNA4N_SEQ_RING_SDMA) == 0);
   CHECK(acd_sync_cs_attach(p, h_s11, 0, 11ull | RDNA4N_SEQ_RING_SDMA) == 0);
   be.retired[ACD_RING_SDMA] = 0ull;
   be.ooo_sdma_done = 11ull;
   /* Distinct SDMA waits (10 and 11) must NOT collapse into max(10, 11). */
   uint64_t multi_sdma[RDNA4N_SDMA_MAX_WAIT_DEPS] = { 0 };
   uint32_t n_multi_sdma = 0;
   CHECK(acd_sync_cs_extract_wait_seqs(p, 1u << ACD_RING_SDMA, h_s10, 0,
                                       multi_sdma, RDNA4N_SDMA_MAX_WAIT_DEPS, &n_multi_sdma,
                                       &sdma_needs_cpu) == 0);
   CHECK(acd_sync_cs_extract_wait_seqs(p, 1u << ACD_RING_SDMA, h_s11, 0,
                                       multi_sdma, RDNA4N_SDMA_MAX_WAIT_DEPS, &n_multi_sdma,
                                       &sdma_needs_cpu) == 0);
   CHECK(!sdma_needs_cpu && n_multi_sdma == 2u &&
         multi_sdma[0] == (10ull | RDNA4N_SEQ_RING_SDMA) &&
         multi_sdma[1] == (11ull | RDNA4N_SEQ_RING_SDMA));
   /* Polling h_s11 via syncobj_wait retires h_s11 alone;
    * h_s10 remains busy (-1 / errno == ETIME) and acd_sync_cs_wait_ready returns -ETIME! */
   errno = 0;
   CHECK(p->wait(p, &h_s11, 1, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL) == 0);
   errno = 0;
   CHECK(p->wait(p, &h_s10, 1, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL) == -1 && errno == ETIME);
   CHECK(acd_sync_cs_wait_ready(p, 1u << ACD_RING_GFX, h_s10, 0, 0) == -ETIME);
   /* Also test acd_sync_cs_wait_ready OOO retirement on a fresh syncobj h_s11b. */
   uint32_t h_s11b = 0;
   CHECK(p->create(p, 0, &h_s11b) == 0);
   CHECK(acd_sync_cs_attach(p, h_s11b, 0, 11ull | RDNA4N_SEQ_RING_SDMA) == 0);
   CHECK(acd_sync_cs_wait_ready(p, 1u << ACD_RING_GFX, h_s11b, 0, 0) == 0);
   CHECK(acd_sync_cs_wait_ready(p, 1u << ACD_RING_GFX, h_s10, 0, 0) == -ETIME);
   be.ooo_sdma_done = 0ull;
   CHECK(p->destroy(p, h_s11b) == 0 && p->destroy(p, h_s11) == 0 && p->destroy(p, h_s10) == 0);

   /* GPU-side wait seqno extraction for SDMA waiting on GFX + Compute (0 CPU WaitSeq calls!). */
   uint64_t extracted[RDNA4N_SDMA_MAX_WAIT_DEPS] = { 0 };
   uint32_t n_ext = 0;
   bool needs_cpu = false;
   CHECK(acd_sync_cs_extract_wait_seqs(p, 1u << ACD_RING_SDMA, h_gfx, 0,
                                       extracted, RDNA4N_SDMA_MAX_WAIT_DEPS, &n_ext, &needs_cpu) == 0);
   CHECK(!needs_cpu && n_ext == 1u && extracted[0] == gfx_seq);
   CHECK(acd_sync_cs_extract_wait_seqs(p, 1u << ACD_RING_SDMA, h_comp, 0,
                                       extracted, RDNA4N_SDMA_MAX_WAIT_DEPS, &n_ext, &needs_cpu) == 0);
   CHECK(!needs_cpu && n_ext == 2u && extracted[1] == comp_seq);
   CHECK(be.wait_calls[ACD_RING_GFX] == 0u && be.wait_calls[ACD_RING_COMPUTE] == 0u);

   /* Verify acd_kext_sdma_submit forwards extracted cross-queue deps + splits >64 IBs properly. */
   struct capture_sdma_submit cap = { 0 };
   struct acd_kext_ops ops = { .call = capture_call };
   struct acd_kext *k = acd_kext_create(&ops, &cap);
   CHECK(k != NULL);

   struct rdna4n_cs_ib big_ibs[70];
   for (uint32_t i = 0; i < 70u; i++) {
      memset(&big_ibs[i], 0, sizeof(big_ibs[i]));
      big_ibs[i].va_start = 0x400000ull + i * 256ull;
      big_ibs[i].ib_bytes = 32u;
      big_ibs[i].ip_type = AMDGPU_HW_IP_DMA;
   }
   struct acd_cs_plan plan = {
      .ctx_id = 2u,
      .ibs = big_ibs,
      .n_ibs = 70u,
      .has_fence = true,
      .fence_handle = 9u,
      .fence_offset = 16u,
      .ring_mask = 1u << ACD_RING_SDMA,
   };
   uint64_t out_seq = 0;
   CHECK(acd_kext_sdma_submit(k, &plan, extracted, n_ext, RDNA4N_SDMA_SLOT_ANY, &out_seq) == 0);
   CHECK(cap.calls == 2u && out_seq == (2ull | RDNA4N_SEQ_RING_SDMA));
   CHECK(cap.ib_counts[0] == 64u && cap.wait_counts[0] == 2u &&
         cap.wait_seqs[0][0] == gfx_seq && cap.wait_seqs[0][1] == comp_seq &&
         (cap.flags[0] & RDNA4N_SDMA_SUBMIT_F_HAS_FENCE) == 0u);
   CHECK(cap.ib_counts[1] == 6u && cap.wait_counts[1] == 0u &&
         (cap.flags[1] & RDNA4N_SDMA_SUBMIT_F_HAS_FENCE) != 0u);

   /* Independent SDMA retired-seqno cache in acd_kext_wait_seq (0 calls after cached retirement). */
   bool busy = true;
   CHECK(acd_kext_wait_seq(k, 2ull | RDNA4N_SEQ_RING_SDMA, 0, &busy, NULL) == 0 && !busy);
   CHECK(cap.wait_seq_calls == 1u);
   CHECK(acd_kext_wait_seq(k, 1ull | RDNA4N_SEQ_RING_SDMA, 0, &busy, NULL) == 0 && !busy);
   CHECK(cap.wait_seq_calls == 1u); /* Served from SDMA cache! */

   /* Mixed SDMA + GFX gang submit rejected fail-closed. */
   struct rdna4n_cs_ib mix_ibs[2] = {
      { .va_start = 0x100000ull, .ib_bytes = 32u, .ip_type = RDNA4N_HW_IP_SDMA },
      { .va_start = 0x200000ull, .ib_bytes = 32u, .ip_type = RDNA4N_HW_IP_GFX },
   };
   struct acd_cs_plan mix_plan = { .ctx_id = 1u, .ibs = mix_ibs, .n_ibs = 2u };
   CHECK(acd_kext_submit(k, &mix_plan, &out_seq) == -EINVAL);
   acd_kext_destroy(k);

   /* SDMA -> GFX and SDMA -> Compute cross-queue timeline waits! */
   be.retired[ACD_RING_GFX] = 999ull;
   be.retired[ACD_RING_COMPUTE] = 999ull;
   CHECK(acd_sync_cs_wait_ready(p, 1u << ACD_RING_GFX, h_tl, 5, 0) == -ETIME);
   CHECK(be.last_waited[ACD_RING_SDMA] == sdma_seq);
   CHECK(acd_sync_cs_wait_ready(p, 1u << ACD_RING_COMPUTE, h_sdma, 0, 0) == -ETIME);

   /* Retiring SDMA seq 4 immediately unblocks GFX, Compute, and CPU timeline_query! */
   be.retired[ACD_RING_SDMA] = 4ull;
   CHECK(acd_sync_cs_wait_ready(p, 1u << ACD_RING_GFX, h_tl, 5, 0) == 0);
   CHECK(acd_sync_cs_wait_ready(p, 1u << ACD_RING_COMPUTE, h_sdma, 0, 0) == 0);
   uint64_t qpt = 0;
   CHECK(p->query(p, &h_tl, &qpt, 1, 0) == 0 && qpt == 5ull);

   p->finalize(p);
}

int
main(void)
{
   test_older_kernel_fallback_zero_sdma();
   test_multi_sku_sdma_exposure_and_ring_alloc();
   test_cross_queue_syncobj_timeline_and_wait_propagation();
   printf("acd_sdma_async_test: %d checks, %d failures\n", g_checks, g_fails);
   return g_fails != 0;
}
