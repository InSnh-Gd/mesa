/*
 * SPDX-License-Identifier: MIT
 *
 * Host unit tests for ABI 2.2 VRAM BO handle import (`acd_bo_import_handle`),
 * ABI 2.0 kernel-backed timeline syncobjs (`acd_sync_register_khandle` /
 * `acd_sync_export_khandle`), and GPU-side `RDNA4N_SEL_SUBMIT_TIMELINE` routing.
 */
#include "ac_darwin_drm.h"
#include "ac_darwin_kext.h"
#include "drm-uapi/drm.h"
#include "util/u_sync_provider.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int acd_mock_open(struct acd_kext **out) { (void)out; return -ENODEV; }

static int failures, checks;
#define CHECK(c)                                                                                   \
   do {                                                                                            \
      checks++;                                                                                    \
      if (!(c)) {                                                                                  \
         failures++;                                                                               \
         printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                       \
      }                                                                                            \
   } while (0)

struct fake_k {
   uint32_t bo_freed[16];
   uint32_t n_bo_freed;
   uint32_t gem_va_ops[16];
   uint32_t gem_va_flags[16];
   uint32_t gem_va_handles[16];
   uint32_t n_gem_va;

   uint32_t tl_created;
   uint32_t tl_destroyed[16];
   uint32_t n_tl_destroyed;
   uint32_t tl_query_calls;
   uint32_t tl_wait_calls;
   uint32_t tl_signal_calls;
   uint32_t submit_tl_calls;
   uint32_t submit_plain_calls;
   uint64_t tl_val[256];
   bool tl_poisoned[256];
   bool tl_wait_timeout;
   bool submit_tl_defer;
   uint32_t last_submit_tl_nwaits;
   uint32_t last_submit_tl_nsigs;
   struct rdna4n_timeline_dep last_waits[8];
   struct rdna4n_timeline_dep last_sigs[8];
   uint64_t seq;
   uint64_t now;
   uint32_t conn;
   uint32_t map_calls;
   uint32_t unmap_calls;
   uint32_t last_unmap_handle;
   void *last_unmap_addr;
   uint32_t bo_free_calls;
   uint32_t bo_free_busy_left;
   bool bo_free_saw_unmapped;
   bool mapped_active;
};

static struct fake_k g_fk;
static uint8_t g_fk_map_backing[4096];

static uint32_t
fk_get_conn(void *ctx)
{
   struct fake_k *f = ctx;
   return f->conn;
}

static uint64_t
fk_now(void *ctx)
{
   struct fake_k *f = ctx;
   return f->now;
}

static int
fk_map(void *ctx, uint32_t handle, bool write_combine, void **addr, size_t *size)
{
   struct fake_k *f = ctx;
   (void)handle;
   (void)write_combine;
   f->map_calls++;
   f->mapped_active = true;
   *addr = g_fk_map_backing;
   *size = sizeof(g_fk_map_backing);
   return 0;
}

static int
fk_unmap(void *ctx, uint32_t handle, void *addr)
{
   struct fake_k *f = ctx;
   f->unmap_calls++;
   f->last_unmap_handle = handle;
   f->last_unmap_addr = addr;
   f->mapped_active = false;
   return 0;
}

static int
fk_call(void *ctx, uint32_t sel, const uint64_t *sin, uint32_t nsin, const void *stin, size_t stinsz,
        uint64_t *sout, uint32_t *nsout, void *stout, size_t *stoutsz)
{
   struct fake_k *f = ctx;
   (void)nsin;
   switch (sel) {
   case ACD_SEL_HELLO:
      sout[0] = RDNA4N_ABI_VERSION | (RDNA4N_ABI_MINOR << 16);
      sout[1] = 700;
      sout[2] = RDNA4N_MAX_IBS;
      sout[3] = 8;
      *nsout = 4;
      return 0;
   case ACD_SEL_QUERY_INFO: {
      struct rdna4n_info inf = {0};
      inf.abi_version = RDNA4N_ABI_VERSION;
      inf.flags = RDNA4N_INFO_READY | RDNA4N_CAP_TIMELINE_SYNCOBJ | RDNA4N_CAP_IOACCEL_RES;
      inf.gb_addr_config = ACD_GB_ADDR_CONFIG_GFX1201;
      inf.gc_version = 0x0c0001;
      inf.max_ibs = RDNA4N_MAX_IBS;
      inf.max_bos = 1024;
      inf.vram_vis_total = 256ull << 20;
      inf.vram_vis_free = 200ull << 20;
      inf.vram_hi_total = 15ull << 30;
      inf.vram_hi_free = 14ull << 30;
      inf.gtt_cap = 4ull << 30;
      inf.gtt_max_bo = 256ull << 20;
      inf.va_low_first = 0x40000ull;
      inf.va_low_last = (1ull << 47) - 1ull;
      inf.va_high_first = 0xffff800000000000ull;
      inf.va_high_last = 0xfffffffffffff000ull;
      memcpy(stout, &inf, sizeof(inf));
      *stoutsz = sizeof(inf);
      return 0;
   }
   case ACD_SEL_BO_CREATE: {
      const struct rdna4n_gem_create_in *in = stin;
      sout[0] = 10u;
      sout[1] = in->bo_size;
      sout[2] = RDNA4N_GEM_DOMAIN_VRAM;
      sout[3] = 0u;
      *nsout = 4;
      return 0;
   }
   case ACD_SEL_BO_FREE:
      f->bo_free_calls++;
      f->bo_free_saw_unmapped = !f->mapped_active;
      if (f->bo_free_busy_left > 0u) {
         f->bo_free_busy_left--;
         return (int)ACD_KR_BUSY;
      }
      if (f->n_bo_freed < 16)
         f->bo_freed[f->n_bo_freed++] = (uint32_t)sin[0];
      return 0;
   case ACD_SEL_GEM_VA: {
      const struct rdna4n_gem_va *va = stin;
      if (f->n_gem_va < 16) {
         f->gem_va_ops[f->n_gem_va] = va->operation;
         f->gem_va_flags[f->n_gem_va] = va->flags;
         f->gem_va_handles[f->n_gem_va] = va->handle;
         f->n_gem_va++;
      }
      return 0;
   }
   case ACD_SEL_CTX: {
      const struct rdna4n_ctx *in = stin;
      struct rdna4n_ctx out = *in;
      if (in->op == RDNA4N_CTX_OP_ALLOC)
         out.ctx_id = 1u;
      memcpy(stout, &out, sizeof(out));
      *stoutsz = sizeof(out);
      return 0;
   }
   case ACD_SEL_SUBMIT:
      f->submit_plain_calls++;
      sout[0] = ++f->seq;
      *nsout = 1;
      return 0;
   case ACD_SEL_WAIT_SEQ:
      sout[0] = 0;
      sout[1] = f->seq;
      sout[2] = f->seq;
      *nsout = 3;
      return 0;
   case ACD_SEL_TIMELINE_CREATE: {
      const struct rdna4n_timeline_create_in *in = stin;
      uint32_t kh = 100u + (++f->tl_created);
      f->tl_val[kh] = in->initial_value;
      struct rdna4n_timeline_create_out out = {.handle = kh, .status = 0u, .value = in->initial_value};
      memcpy(stout, &out, sizeof(out));
      *stoutsz = sizeof(out);
      return 0;
   }
   case ACD_SEL_TIMELINE_DESTROY:
      if (f->n_tl_destroyed < 16)
         f->tl_destroyed[f->n_tl_destroyed++] = (uint32_t)sin[0];
      return 0;
   case ACD_SEL_TIMELINE_QUERY: {
      uint32_t kh = (uint32_t)sin[0];
      f->tl_query_calls++;
      sout[0] = kh < 256 ? f->tl_val[kh] : 0ull;
      sout[1] = (kh < 256 && f->tl_poisoned[kh]) ? RDNA4N_TIMELINE_STATE_POISONED : RDNA4N_TIMELINE_STATE_SHARED;
      *nsout = 2;
      return 0;
   }
   case ACD_SEL_TIMELINE_SIGNAL: {
      uint32_t kh = (uint32_t)sin[0];
      f->tl_signal_calls++;
      if (kh < 256 && sin[1] > f->tl_val[kh])
         f->tl_val[kh] = sin[1];
      sout[0] = kh < 256 ? f->tl_val[kh] : sin[1];
      *nsout = 1;
      return 0;
   }
   case ACD_SEL_TIMELINE_WAIT: {
      const struct rdna4n_timeline_wait_in *in = stin;
      f->tl_wait_calls++;
      f->now += in->timeout_ns;
      if (in->handle < 256 && f->tl_poisoned[in->handle])
         return (int)ACD_KR_ABORTED;
      if (f->tl_wait_timeout) {
         struct rdna4n_timeline_wait_out out = {
            .current_value = in->handle < 256 ? f->tl_val[in->handle] : 0ull,
            .satisfied = 0u,
            .status = 6u,
         };
         memcpy(stout, &out, sizeof(out));
         *stoutsz = sizeof(out);
         return (int)ACD_KR_TIMEOUT;
      }
      uint64_t cur = in->handle < 256 ? f->tl_val[in->handle] : 0ull;
      bool sat = cur >= in->target_value;
      struct rdna4n_timeline_wait_out out = {.current_value = cur, .satisfied = sat ? 1u : 0u, .status = 0u};
      memcpy(stout, &out, sizeof(out));
      *stoutsz = sizeof(out);
      return sat ? 0 : (int)ACD_KR_TIMEOUT;
   }
   case ACD_SEL_TIMELINE_IMPORT: {
      uint32_t kh = 200u;
      f->tl_val[kh] = 7ull;
      sout[0] = kh;
      sout[1] = 7ull;
      *nsout = 2;
      return 0;
   }
   case ACD_SEL_SUBMIT_TIMELINE: {
      f->submit_tl_calls++;
      struct rdna4n_cs_timeline_in hdr;
      memcpy(&hdr, stin, sizeof(hdr));
      f->last_submit_tl_nwaits = hdr.num_waits;
      f->last_submit_tl_nsigs = hdr.num_signals;
      const uint8_t *p = (const uint8_t *)stin + sizeof(hdr);
      if (hdr.num_waits) {
         memcpy(f->last_waits, p, hdr.num_waits * sizeof(struct rdna4n_timeline_dep));
         p += hdr.num_waits * sizeof(struct rdna4n_timeline_dep);
      }
      if (hdr.num_signals) {
         memcpy(f->last_sigs, p, hdr.num_signals * sizeof(struct rdna4n_timeline_dep));
         for (uint32_t i = 0; i < hdr.num_signals; i++) {
            if (f->last_sigs[i].handle < 256 && f->last_sigs[i].value > f->tl_val[f->last_sigs[i].handle])
               f->tl_val[f->last_sigs[i].handle] = f->last_sigs[i].value;
         }
      }
      struct rdna4n_cs_timeline_out out = {0};
      if (f->submit_tl_defer) {
         out.seqno = 0ull;
         out.flags = RDNA4N_CS_TL_OUT_DEFERRED;
         out.deferred_id = 1u;
      } else {
         out.seqno = ++f->seq;
         out.flags = (hdr.num_waits ? RDNA4N_CS_TL_OUT_GPU_WAIT : 0u) |
                     (hdr.num_signals ? RDNA4N_CS_TL_OUT_GPU_SIGNAL : 0u);
      }
      memcpy(stout, &out, sizeof(out));
      *stoutsz = sizeof(out);
      return 0;
   }
   default:
      (void)stinsz;
      return (int)ACD_KR_UNSUPPORTED;
   }
}

int
acd_kext_open_iokit(struct acd_kext **out)
{
   static const struct acd_kext_ops ops = {
      .call = fk_call,
      .map = fk_map,
      .unmap = fk_unmap,
      .now_ns = fk_now,
      .get_conn = fk_get_conn,
   };
   *out = acd_kext_create(&ops, &g_fk);
   return *out ? 0 : -ENOMEM;
}

static void
test_bo_import_handle_lifecycle(acd_device_handle dev)
{
   amdgpu_bo_handle bo = NULL, dup_bo = NULL, bad_bo = NULL;

   /* Reject invalid handles and unaligned/zero sizes without calling BO_FREE. */
   CHECK(acd_bo_import_handle(dev, 0u, 4096u, &bad_bo) == -EINVAL && bad_bo == NULL);
   CHECK(acd_bo_import_handle(dev, 1024u, 4096u, &bad_bo) == -EINVAL && bad_bo == NULL);
   CHECK(acd_bo_import_handle(dev, 42u, 0u, &bad_bo) == -EINVAL && bad_bo == NULL);
   CHECK(acd_bo_import_handle(dev, 42u, 4097u, &bad_bo) == -EINVAL && bad_bo == NULL);
   CHECK(g_fk.n_bo_freed == 0);

   /* Import valid session handle 42 (16 MiB VRAM). */
   const uint64_t sz = 16ull << 20;
   CHECK(acd_bo_import_handle(dev, 42u, sz, &bo) == 0 && bo != NULL);
   uint32_t kms = 0;
   CHECK(acd_bo_export(dev, bo, amdgpu_bo_handle_type_kms, &kms) == 0 && kms == 42u);

   /* Duplicate import of live handle 42 fails with -EEXIST and does NOT free live handle 42. */
   CHECK(acd_bo_import_handle(dev, 42u, sz, &dup_bo) == -EEXIST && dup_bo == NULL);
   CHECK(g_fk.n_bo_freed == 0);

   /* Map GPU VA (RW and RO) and unmap cleanly via DRM_AMDGPU_GEM_VA. */
   uint64_t va = 0;
   amdgpu_va_handle vah = NULL;
   CHECK(acd_va_range_alloc(dev, amdgpu_gpu_va_range_general, sz, 1ull << 20, 0, &va, &vah, AMDGPU_VA_RANGE_HIGH) == 0);
   struct drm_amdgpu_gem_va map = {
      .handle = 42u,
      .operation = AMDGPU_VA_OP_MAP,
      .flags = AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE,
      .va_address = va,
      .map_size = sz,
   };
   CHECK(acd_ioctl(dev, DRM_AMDGPU_GEM_VA, &map, sizeof(map)) == 0);
   CHECK(g_fk.n_gem_va == 1 && g_fk.gem_va_handles[0] == 42u && g_fk.gem_va_ops[0] == RDNA4N_VA_OP_MAP);
   CHECK(g_fk.gem_va_flags[0] == (RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE));

   struct drm_amdgpu_gem_va unmap = {
      .handle = 42u,
      .operation = AMDGPU_VA_OP_UNMAP,
      .va_address = va,
      .map_size = sz,
   };
   CHECK(acd_ioctl(dev, DRM_AMDGPU_GEM_VA, &unmap, sizeof(unmap)) == 0);
   CHECK(g_fk.n_gem_va == 2 && g_fk.gem_va_ops[1] == RDNA4N_VA_OP_UNMAP);
   amdgpu_va_range_free(vah);

   /* Freeing calls RDNA4N_SEL_BOFREE(42) and clears bos[42] so handle 42 can be re-imported. */
   CHECK(acd_bo_free(dev, bo) == 0);
   CHECK(g_fk.n_bo_freed == 1 && g_fk.bo_freed[0] == 42u);
   CHECK(acd_bo_import_handle(dev, 42u, 4096u, &bo) == 0 && bo != NULL);
   CHECK(acd_bo_free(dev, bo) == 0);
   CHECK(g_fk.n_bo_freed == 2 && g_fk.bo_freed[1] == 42u);
}

static void
test_timeline_syncobj_bridge(acd_device_handle dev)
{
   struct util_sync_provider *sync = acd_device_get_sync_provider(dev);
   struct acd_kext *k = acd_device_kext(dev, NULL);

   /* 1. Consumer import (selector 53) + register in sync provider. */
   uint32_t kh_imp = 0;
   uint64_t val_imp = 0;
   CHECK(acd_kext_timeline_import(k, 0x11223344ull, &kh_imp, &val_imp) == 0 && kh_imp == 200u && val_imp == 7ull);
   uint32_t h_imp = 0;
   CHECK(acd_sync_register_khandle(sync, kh_imp, val_imp, &h_imp) == 0 && h_imp != 0u);
   CHECK(acd_sync_get_khandle(sync, h_imp) == 200u);

   /* 2. Producer local syncobj lazily promoted via export (selector 46) — idempotent. */
   uint32_t h_prod = 0;
   CHECK(sync->create(sync, 0, &h_prod) == 0 && h_prod != 0u);
   CHECK(acd_sync_get_khandle(sync, h_prod) == 0u);
   uint32_t kh_prod1 = 0, kh_prod2 = 0;
   CHECK(acd_sync_export_khandle(sync, h_prod, &kh_prod1) == 0 && kh_prod1 == 101u);
   CHECK(acd_sync_export_khandle(sync, h_prod, &kh_prod2) == 0 && kh_prod2 == 101u);
   CHECK(g_fk.tl_created == 1u);

   /* 3. Query & signal forward to kernel selectors 48 / 49. */
   uint64_t qv = 0;
   CHECK(sync->query(sync, &h_imp, &qv, 1, 0) == 0 && qv == 7ull);
   CHECK(g_fk.tl_query_calls == 1u);
   uint64_t sv = 12ull;
   CHECK(sync->timeline_signal(sync, &h_prod, &sv, 1) == 0);
   CHECK(g_fk.tl_signal_calls == 1u && g_fk.tl_val[101u] == 12ull);

   /* 4. Timeline wait timeout returns -1 with errno == ETIME (NOT ECANCELED); poisoned returns ECANCELED. */
   uint64_t wv = 99ull;
   g_fk.tl_wait_timeout = true;
   CHECK(sync->timeline_wait(sync, &h_imp, &wv, 1, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL) == -1 && errno == ETIME);
   g_fk.tl_wait_timeout = false;
   g_fk.tl_poisoned[200u] = true;
   CHECK(sync->timeline_wait(sync, &h_imp, &wv, 1, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL) == -1 && errno == ECANCELED);
   CHECK(sync->query(sync, &h_imp, &qv, 1, 0) == -1 && errno == ECANCELED);
   g_fk.tl_poisoned[200u] = false;

   /* 5. CS submit waiting on imported h_imp (val=15) and signaling exported h_prod (val=20)
    *    routes through RDNA4N_SEL_SUBMIT_TIMELINE (54) with ZERO CPU tl_wait! */
   const uint32_t waits_before = g_fk.tl_wait_calls;
   struct drm_amdgpu_cs_chunk_ib ib = {.va_start = 0x100000ull, .ib_bytes = 32u, .ip_type = AMDGPU_HW_IP_GFX};
   struct drm_amdgpu_cs_chunk_syncobj cs_wait = {.handle = h_imp, .point = 15ull};
   struct drm_amdgpu_cs_chunk_syncobj cs_sig = {.handle = h_prod, .point = 20ull};
   struct drm_amdgpu_cs_chunk ch[3] = {
      {.chunk_id = AMDGPU_CHUNK_ID_IB, .length_dw = sizeof(ib) / 4, .chunk_data = (uintptr_t)&ib},
      {.chunk_id = AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_WAIT, .length_dw = sizeof(cs_wait) / 4, .chunk_data = (uintptr_t)&cs_wait},
      {.chunk_id = AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_SIGNAL, .length_dw = sizeof(cs_sig) / 4, .chunk_data = (uintptr_t)&cs_sig},
   };
   uint64_t ch_ptrs[3] = {(uintptr_t)&ch[0], (uintptr_t)&ch[1], (uintptr_t)&ch[2]};
   union drm_amdgpu_cs cs = {0};
   cs.in.ctx_id = 1u;
   cs.in.num_chunks = 3u;
   cs.in.chunks = (uintptr_t)ch_ptrs;
   CHECK(acd_ioctl(dev, DRM_AMDGPU_CS, &cs, sizeof(cs)) == 0);
   CHECK(g_fk.submit_tl_calls == 1u && g_fk.submit_plain_calls == 0u);
   CHECK(g_fk.tl_wait_calls == waits_before); /* ZERO CPU wait! */
   CHECK(g_fk.last_submit_tl_nwaits == 1u && g_fk.last_waits[0].handle == 200u && g_fk.last_waits[0].value == 15ull);
   CHECK(g_fk.last_submit_tl_nsigs == 1u && g_fk.last_sigs[0].handle == 101u && g_fk.last_sigs[0].value == 20ull);

   /* 6. Normal non-kernel syncobj submit still takes plain ACD_SEL_SUBMIT (untouched). */
   uint32_t h_plain = 0;
   CHECK(sync->create(sync, 0, &h_plain) == 0);
   struct drm_amdgpu_cs_chunk_syncobj plain_sig = {.handle = h_plain, .point = 1ull};
   ch[1] = (struct drm_amdgpu_cs_chunk){
      .chunk_id = AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_SIGNAL,
      .length_dw = sizeof(plain_sig) / 4,
      .chunk_data = (uintptr_t)&plain_sig,
   };
   cs.in.num_chunks = 2u;
   CHECK(acd_ioctl(dev, DRM_AMDGPU_CS, &cs, sizeof(cs)) == 0);
   CHECK(g_fk.submit_plain_calls == 1u && g_fk.submit_tl_calls == 1u);

   /* 7. Destroy releases kernel timeline handles via RDNA4N_SEL_TIMELINE_DESTROY (47). */
   CHECK(sync->destroy(sync, h_plain) == 0);
   CHECK(g_fk.n_tl_destroyed == 0u);
   CHECK(sync->destroy(sync, h_imp) == 0);
   CHECK(sync->destroy(sync, h_prod) == 0);
   CHECK(g_fk.n_tl_destroyed == 2u && g_fk.tl_destroyed[0] == 200u && g_fk.tl_destroyed[1] == 101u);

   /* 8. Borrowed io_connect_t getter & session-reuse sel 0/1/46..50/52..53/55..56 passthrough. */
   uint32_t conn = 0u;
   g_fk.conn = 0u;
   CHECK(acd_kext_get_conn(k, &conn) == -ENODEV && conn == 0u);
   g_fk.conn = 0x1a03u;
   CHECK(acd_kext_get_conn(k, &conn) == 0 && conn == 0x1a03u);
   struct rdna4n_info qinf = {0};
   size_t qsz = sizeof(qinf);
   CHECK(acd_kext_call(k, ACD_SEL_QUERY_INFO, NULL, 0, NULL, 0, NULL, NULL, &qinf, &qsz) == 0 &&
         qsz == sizeof(qinf) && (qinf.flags & RDNA4N_CAP_IOACCEL_RES));
   uint64_t bad_in[1] = {1u};
   CHECK(acd_kext_call(k, ACD_SEL_TIMELINE_WAIT_ASYNC, bad_in, 1, NULL, 0, NULL, NULL, NULL, NULL) == -EPERM);
   CHECK(acd_kext_call(k, ACD_SEL_SUBMIT_TIMELINE, NULL, 0, NULL, 0, NULL, NULL, NULL, NULL) == -EPERM);
}

static void
test_bo_cpu_unmap_and_busy_retry(acd_device_handle dev)
{
   struct amdgpu_bo_alloc_request req = {
      .alloc_size = 4096u,
      .phys_alignment = 4096u,
      .preferred_heap = AMDGPU_GEM_DOMAIN_VRAM,
   };
   amdgpu_bo_handle bo = NULL;
   CHECK(acd_bo_alloc(dev, &req, &bo) == 0 && bo != NULL);

   /* 1. Refcounted map/unmap unmaps BAR0 mapping as soon as cpu_refs reaches 0. */
   void *p1 = NULL, *p2 = NULL;
   CHECK(acd_bo_cpu_map(dev, bo, &p1) == 0 && p1 == g_fk_map_backing);
   CHECK(acd_bo_cpu_map(dev, bo, &p2) == 0 && p2 == p1);
   CHECK(g_fk.map_calls == 1u && g_fk.unmap_calls == 0u && g_fk.mapped_active);
   CHECK(acd_bo_cpu_unmap(dev, bo) == 0 && g_fk.unmap_calls == 0u && g_fk.mapped_active);
   CHECK(acd_bo_cpu_unmap(dev, bo) == 0 && g_fk.unmap_calls == 1u && !g_fk.mapped_active);
   CHECK(g_fk.last_unmap_handle == 10u && g_fk.last_unmap_addr == g_fk_map_backing);

   /* 2. acd_bo_free unmaps any active CPU mapping BEFORE RDNA4N_SEL_BOFREE and retries transient -EBUSY. */
   void *p3 = NULL;
   CHECK(acd_bo_cpu_map(dev, bo, &p3) == 0 && p3 == g_fk_map_backing && g_fk.mapped_active);
   const uint32_t free_calls_before = g_fk.bo_free_calls;
   g_fk.bo_free_busy_left = 2u;
   CHECK(acd_bo_free(dev, bo) == 0);
   CHECK(g_fk.unmap_calls == 2u && !g_fk.mapped_active && g_fk.bo_free_saw_unmapped);
   CHECK(g_fk.bo_free_calls == free_calls_before + 3u);

   /* 3. Persistent -EBUSY stops after bounded retries (initial + 5 retries = 6 calls) and returns -EBUSY. */
   amdgpu_bo_handle bo2 = NULL;
   CHECK(acd_bo_alloc(dev, &req, &bo2) == 0 && bo2 != NULL);
   const uint32_t free_calls_before2 = g_fk.bo_free_calls;
   g_fk.bo_free_busy_left = 100u;
   CHECK(acd_bo_free(dev, bo2) == -EBUSY);
   CHECK(g_fk.bo_free_calls == free_calls_before2 + 6u);
   g_fk.bo_free_busy_left = 0u;
}

int
main(void)
{
   unsetenv("RADV_DARWIN_MOCK");
   unsetenv("RADV_DARWIN_HOST_BO");
   setenv("GARNET_NO_UMQ", "1", 1);
   memset(&g_fk, 0, sizeof(g_fk));

   uint32_t maj = 0, min = 0;
   acd_device_handle dev = NULL;
   CHECK(acd_device_initialize(&maj, &min, &dev) == 0 && dev != NULL);
   if (dev) {
      test_bo_import_handle_lifecycle(dev);
      test_timeline_syncobj_bridge(dev);
      test_bo_cpu_unmap_and_busy_retry(dev);
      struct util_sync_provider *sync = acd_device_get_sync_provider(dev);
      sync->finalize(sync);
      acd_device_deinitialize(dev);
   }
   printf("acd_vram_timeline_bridge_test: %d checks, %d failures\n", checks, failures);
   return failures != 0;
}
