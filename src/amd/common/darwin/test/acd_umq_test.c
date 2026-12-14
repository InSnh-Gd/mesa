/*
 * SPDX-License-Identifier: MIT
 *
 * Host unit tests for GRNT ABI 2.1 layout/gating and default-ON GARNET_UMQ
 * (kill-switch, executable BO mappings, BAR2 Page 0 refusal, GFX12 PM4 ring
 * emission, doorbell kick, wait/syncobj integration, fallback, and teardown).
 *
 * Build and run:
 *   clang -std=gnu11 -Wall -Wextra -Werror -Wno-unused-parameter \
 *     -DUTIL_ARCH_LITTLE_ENDIAN=1 -DUTIL_ARCH_BIG_ENDIAN=0 -DDETECT_OS_POSIX=1 \
 *     -I include -I include/darwin -I src -I src/amd -I src/amd/common/darwin \
 *     src/amd/common/darwin/test/acd_umq_test.c \
 *     src/amd/common/darwin/ac_darwin_drm.c \
 *     src/amd/common/darwin/ac_darwin_kext.c \
 *     src/amd/common/darwin/ac_darwin_mock.c \
 *     src/amd/common/darwin/ac_darwin_sync.c \
 *     src/amd/common/darwin/ac_darwin_umq.c \
 *     src/amd/common/darwin/amdgpu_vamgr.c \
 *     src/amd/common/amdgpu_devices.c \
 *     -lpthread -o acd_umq_test && ./acd_umq_test
 */
#include "ac_darwin_drm.h"
#include "ac_darwin_kext.h"
#include "ac_darwin_umq.h"
#include "util/u_sync_provider.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int acd_kext_open_iokit(struct acd_kext **out) { (void)out; return -ENODEV; }

static int failures, checks;
#define CHECK(c)                                                                                   \
   do {                                                                                            \
      checks++;                                                                                    \
      if (!(c)) {                                                                                  \
         failures++;                                                                               \
         printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                       \
      }                                                                                            \
   } while (0)

/* ---- 1. GRNT ABI 2.1 layout and (major > 1 || minor >= N) gating ---- */
static void
test_abi_2_1_layout_and_gating(void)
{
   CHECK(RDNA4N_ABI_VERSION == 2u);
   CHECK(RDNA4N_ABI_MINOR == 2u);
   CHECK(RDNA4N_MAX_BOS == 16384u);
   CHECK(RDNA4N_IMPORT_MAX_BO == (256ull << 20));
   CHECK(sizeof(struct rdna4n_info) == 224u);
   CHECK(sizeof(struct rdna4n_umq_create_in) == 56u);
   CHECK(sizeof(struct rdna4n_umq_create_out) == 32u);
   CHECK(RDNA4N_SEL_UMQ_CREATE == 55 && ACD_SEL_UMQ_CREATE == 55);
   CHECK(RDNA4N_SEL_UMQ_DESTROY == 56 && ACD_SEL_UMQ_DESTROY == 56);
   CHECK(RDNA4N_SEL_TRACE_CTRL == 57 && RDNA4N_SEL_TRACE_READ == 58);
   CHECK(RDNA4N_SEL_IOACCEL_RES_IMPORT == 59 && ACD_SEL_IOACCEL_RES_IMPORT == 59);
   CHECK(RDNA4N_SEL_IOACCEL_RES_SYNC_STATE == 60 && ACD_SEL_IOACCEL_RES_SYNC_STATE == 60);
   CHECK(RDNA4N_CAP_MES_UMQ == (1u << 21));
   CHECK(RDNA4N_CAP_IOACCEL_RES == (1u << 23));
   CHECK(RDNA4N_MEM_SEQNO_RO_PAGE == 0x80000001u);
   CHECK(RDNA4N_MEM_BAR2_DOORBELL_DENY == 0x80000002u);
   CHECK(RDNA4N_MEM_UMQ_DOORBELL_PAGE == 0x80000003u);

   /* Version comparison must not regress when major bumps to 2 and minor resets to 0/1. */
   CHECK(!acd_abi_at_least(1, 8, 1, ACD_ABI_MINOR_IMPORT_HOST));
   CHECK(acd_abi_at_least(1, 9, 1, ACD_ABI_MINOR_IMPORT_HOST));
   CHECK(acd_abi_at_least(2, 0, 1, ACD_ABI_MINOR_IMPORT_HOST));
   CHECK(acd_abi_at_least(2, 1, 1, ACD_ABI_MINOR_IMPORT_HOST));
   CHECK(acd_abi_at_least(2, 0, 1, ACD_ABI_MINOR_VM_PRT));
   CHECK(acd_abi_at_least(2, 1, 1, ACD_ABI_MINOR_VM_PRT));
   CHECK(acd_abi_at_least(2, 1, 1, ACD_ABI_MINOR_WEBKIT_SAFE_APP));
   CHECK(acd_abi_at_least(2, 1, 1, 15));
   CHECK(acd_abi_at_least(2, 1, 1, ACD_ABI_MINOR_TIMESTAMP));
   CHECK(!acd_abi_at_least(2, 0, 2, 1));
   CHECK(acd_abi_at_least(2, 1, 2, 1));

   /* WebKit APP selector aliasing must stay enabled on ABI 2.0 and 2.1. */
   CHECK(acd_kext_select_app_selector(ACD_SEL_BO_CREATE, true, 1, 13) == ACD_SEL_BO_CREATE);
   CHECK(acd_kext_select_app_selector(ACD_SEL_BO_CREATE, true, 1, 14) == ACD_SEL_BO_CREATE_APP);
   CHECK(acd_kext_select_app_selector(ACD_SEL_BO_CREATE, true, 2, 0) == ACD_SEL_BO_CREATE_APP);
   CHECK(acd_kext_select_app_selector(ACD_SEL_BO_CREATE, true, 2, 1) == ACD_SEL_BO_CREATE_APP);
   CHECK(acd_kext_select_app_selector(ACD_SEL_BO_IMPORT_HOST, true, 2, 1) == ACD_SEL_BO_IMPORT_HOST_APP);
   CHECK(acd_kext_select_app_selector(RDNA4N_SEL_BUFFER_COPY, true, 2, 1) == ACD_SEL_BUFFER_COPY_APP);
   CHECK(acd_kext_select_app_selector(ACD_SEL_BO_CREATE, false, 2, 1) == ACD_SEL_BO_CREATE);
}

/* ---- 2. Default-ON policy & GARNET_NO_UMQ=1 / GARNET_UMQ=0 kill-switch ---- */
static void
test_umq_env_policy(void)
{
   unsetenv("GARNET_NO_UMQ");
   unsetenv("GARNET_UMQ");
   CHECK(acd_umq_env_enabled());
   CHECK(acd_umq_should_enable(RDNA4N_CAP_MES_UMQ));
   CHECK(!acd_umq_should_enable(0u));

   setenv("GARNET_NO_UMQ", "1", 1);
   CHECK(!acd_umq_env_enabled());
   CHECK(!acd_umq_should_enable(RDNA4N_CAP_MES_UMQ));
   unsetenv("GARNET_NO_UMQ");

   setenv("GARNET_UMQ", "0", 1);
   CHECK(!acd_umq_env_enabled());
   CHECK(!acd_umq_should_enable(RDNA4N_CAP_MES_UMQ));

   setenv("GARNET_UMQ", "1", 1);
   CHECK(acd_umq_env_enabled());
   CHECK(acd_umq_should_enable(RDNA4N_CAP_MES_UMQ));
   unsetenv("GARNET_UMQ");
}

/* ---- 3. Pure GFX12 PM4 packet builder & 8-dword RPTR_BLOCK alignment ---- */
static void
test_umq_pm4_builder(void)
{
   uint32_t pkt[64];
   struct rdna4n_cs_ib ib = {
      .va_start = 0x100000ull,
      .ib_bytes = 64u,
      .ip_type = AMDGPU_HW_IP_GFX,
   };

   /* GFX: HDP_FLUSH (2) + ACQUIRE_MEM (8) + PFP_SYNC_ME (2) + 1 IB (4) + 1 RELEASE_MEM (8) = 24 dw. */
   uint32_t n = acd_umq_build_submit_dwords(pkt, 64, RDNA4N_UMQ_TYPE_GFX, &ib, 1,
                                            false, 0, 0, 0x200080ull, 42ull);
   CHECK(n == 24u && (n % ACD_UMQ_RPTR_BLOCK_DWORDS) == 0u);
   CHECK(pkt[0] == ACD_PM4_HDP_FLUSH && pkt[1] == 0u);
   CHECK(pkt[2] == ACD_PM4_ACQUIRE_MEM && pkt[5] == 0x00FFFFFFu && pkt[9] == ACD_PM4_GFX12_GCR_CNTL);
   CHECK(pkt[10] == ACD_PM4_PFP_SYNC_ME && pkt[11] == 0u);
   CHECK(pkt[12] == ACD_PM4_INDIRECT_BUFFER);
   CHECK(pkt[13] == 0x100000u && pkt[14] == 0u);
   CHECK(pkt[15] == (ACD_PM4_IB_INHERIT_VMID_PFP | 16u)); /* GFX: INHERIT_VMID_PFP (bit 22), no VALID bit */
   CHECK(pkt[16] == ACD_PM4_RELEASE_MEM && pkt[17] == ACD_PM4_RM_DW1 && pkt[18] == ACD_PM4_RM_DW2_64);
   CHECK(pkt[19] == 0x200080u && pkt[20] == 0u && pkt[21] == 42u && pkt[22] == 0u && pkt[23] == 0u);

   /* Compute: HDP_FLUSH (2) + ACQUIRE_MEM (8) + 1 IB (4) + 2 RELEASE_MEM (16) = 30 -> padded to 32 dw. */
   ib.ip_type = AMDGPU_HW_IP_COMPUTE;
   n = acd_umq_build_submit_dwords(pkt, 64, RDNA4N_UMQ_TYPE_COMPUTE, &ib, 1,
                                   true, 0x300000ull, 0x55aaull, 0x200080ull, 7ull);
   CHECK(n == 32u && (n % ACD_UMQ_RPTR_BLOCK_DWORDS) == 0u);
   CHECK(pkt[0] == ACD_PM4_HDP_FLUSH && pkt[1] == 0u);
   CHECK(pkt[2] == ACD_PM4_ACQUIRE_MEM && pkt[5] == 0x000000FFu && pkt[9] == ACD_PM4_GFX12_GCR_CNTL);
   CHECK(pkt[10] == ACD_PM4_INDIRECT_BUFFER);
   CHECK(pkt[13] == (ACD_PM4_IB_VALID | ACD_PM4_IB_INHERIT_VMID_MEC | 16u));
   CHECK(pkt[14] == ACD_PM4_RELEASE_MEM && pkt[17] == 0x300000u && pkt[19] == 0x55aau);
   CHECK(pkt[22] == ACD_PM4_RELEASE_MEM && pkt[25] == 0x200080u && pkt[27] == 7u);
   CHECK(pkt[30] == ACD_PM4_NOP1 && pkt[31] == ACD_PM4_NOP1);
}

/* ---- 4. Fake transport testing executable BO flags, BAR2 Page 0 refusal, ring & doorbell ---- */
struct umq_fake_bo {
   bool used;
   uint8_t *mem;
   uint64_t size;
   uint64_t va;
   uint32_t vm_flags;
};

struct umq_fake {
   struct umq_fake_bo bos[32];
   uint32_t next_bo;
   uint32_t create_calls;
   uint32_t destroy_calls;
   uint32_t map_db_calls;
   uint32_t unmap_db_calls;
   uint32_t reply_page_idx;
   uint32_t reply_map_handle;
   int create_kr;
   uint8_t doorbell_page[4096];
   uint32_t last_create_type;
   struct rdna4n_umq_create_in last_create_in;
   uint64_t now;
   uint64_t now_step_ns;
   volatile uint64_t *retire_fence_ptr;
   uint64_t retire_fence_val;
   unsigned retire_after_now_calls;
   unsigned now_calls;
};

static int
uf_call(void *ctx, uint32_t sel, const uint64_t *sin, uint32_t nsin, const void *stin, size_t stinsz,
        uint64_t *sout, uint32_t *nsout, void *stout, size_t *stoutsz)
{
   struct umq_fake *f = ctx;
   (void)nsin;
   (void)stinsz;
   switch (sel) {
   case ACD_SEL_BO_CREATE: {
      const struct rdna4n_gem_create_in *in = stin;
      uint32_t h = ++f->next_bo;
      if (h >= 32)
         return (int)ACD_KR_NO_RESOURCES;
      f->bos[h].used = true;
      f->bos[h].size = (in->bo_size + 4095ull) & ~4095ull;
      f->bos[h].mem = calloc(1, f->bos[h].size);
      sout[0] = h;
      sout[1] = f->bos[h].size;
      sout[2] = RDNA4N_GEM_DOMAIN_GTT;
      sout[3] = RDNA4N_PLACED_ZEROED;
      *nsout = 4;
      return (int)ACD_KR_SUCCESS;
   }
   case ACD_SEL_BO_FREE: {
      uint32_t h = (uint32_t)sin[0];
      if (h == 0 || h >= 32 || !f->bos[h].used)
         return (int)ACD_KR_NOT_FOUND;
      free(f->bos[h].mem);
      memset(&f->bos[h], 0, sizeof(f->bos[h]));
      return (int)ACD_KR_SUCCESS;
   }
   case ACD_SEL_GEM_VA: {
      const struct rdna4n_gem_va *v = stin;
      if (v->handle == 0 || v->handle >= 32 || !f->bos[v->handle].used)
         return (int)ACD_KR_NOT_FOUND;
      if (v->operation == RDNA4N_VA_OP_MAP) {
         f->bos[v->handle].va = v->va_address;
         f->bos[v->handle].vm_flags = v->flags;
      } else if (v->operation == RDNA4N_VA_OP_UNMAP) {
         f->bos[v->handle].va = 0;
         f->bos[v->handle].vm_flags = 0;
      }
      return (int)ACD_KR_SUCCESS;
   }
   case ACD_SEL_UMQ_CREATE: {
      f->create_calls++;
      if (f->create_kr)
         return f->create_kr;
      const struct rdna4n_umq_create_in *in = stin;
      f->last_create_in = *in;
      f->last_create_type = in->queue_type;
      uint32_t pidx = f->reply_page_idx;
      uint32_t in_page = (in->queue_type == RDNA4N_UMQ_TYPE_GFX) ? 0x480u : 0x040u;
      struct rdna4n_umq_create_out out = {
         .queue_id = f->create_calls,
         .status = 0,
         .doorbell_page_index = pidx,
         .doorbell_dword_offset = pidx * 1024u + (in_page >> 2),
         .doorbell_bar2_byte_offset = (uint64_t)pidx * 4096ull,
         .doorbell_in_page_offset = in_page,
         .map_handle = f->reply_map_handle,
      };
      memcpy(stout, &out, sizeof(out));
      *stoutsz = sizeof(out);
      return (int)ACD_KR_SUCCESS;
   }
   case ACD_SEL_UMQ_DESTROY:
      f->destroy_calls++;
      return (int)ACD_KR_SUCCESS;
   default:
      return (int)ACD_KR_BAD_ARGUMENT;
   }
}

static int
uf_map(void *ctx, uint32_t handle, bool write_combine, void **addr, size_t *size)
{
   struct umq_fake *f = ctx;
   (void)write_combine;
   if (handle == RDNA4N_MEM_BAR2_DOORBELL_DENY)
      return (int)ACD_KR_NOT_PERMITTED;
   if (handle == RDNA4N_MEM_UMQ_DOORBELL_PAGE) {
      f->map_db_calls++;
      *addr = f->doorbell_page;
      *size = sizeof(f->doorbell_page);
      return (int)ACD_KR_SUCCESS;
   }
   if (handle == 0 || handle >= 32 || !f->bos[handle].used)
      return (int)ACD_KR_NOT_FOUND;
   *addr = f->bos[handle].mem;
   *size = f->bos[handle].size;
   return (int)ACD_KR_SUCCESS;
}

static int
uf_unmap(void *ctx, uint32_t handle, void *addr)
{
   struct umq_fake *f = ctx;
   (void)addr;
   if (handle == RDNA4N_MEM_UMQ_DOORBELL_PAGE)
      f->unmap_db_calls++;
   return (int)ACD_KR_SUCCESS;
}

static uint64_t
uf_now(void *ctx)
{
   struct umq_fake *f = ctx;
   f->now_calls++;
   f->now += f->now_step_ns ? f->now_step_ns : 1000000ull;
   if (f->retire_fence_ptr && f->retire_after_now_calls > 0u &&
       f->now_calls >= f->retire_after_now_calls) {
      __atomic_store_n(f->retire_fence_ptr, f->retire_fence_val, __ATOMIC_RELEASE);
   }
   return f->now;
}

static void
test_umq_lifecycle_ring_doorbell_and_exec_pte(void)
{
   unsetenv("GARNET_NO_UMQ");
   unsetenv("GARNET_UMQ");

   struct umq_fake f;
   memset(&f, 0, sizeof(f));
   f.reply_page_idx = 1u;
   f.reply_map_handle = RDNA4N_MEM_UMQ_DOORBELL_PAGE;

   struct acd_kext_ops ops = {.call = uf_call, .map = uf_map, .unmap = uf_unmap, .now_ns = uf_now};
   struct acd_kext *k = acd_kext_create(&ops, &f);
   struct amdgpu_va_manager *va_mgr = amdgpu_va_manager_alloc();
   amdgpu_va_manager_init2(va_mgr, 0x100000ull, 0x7ffffffff000ull, 0, 0, 4096u, 0);

   /* BAR2 Page 0 deny handle is always refused fail-closed before transport. */
   void *bad_addr = NULL;
   size_t bad_sz = 0;
   CHECK(acd_kext_bo_map(k, RDNA4N_MEM_BAR2_DOORBELL_DENY, false, &bad_addr, &bad_sz) == -EACCES);

   /* Kernel returning doorbell_page_index == 0 MUST be rejected fail-closed and destroyed! */
   f.reply_page_idx = 0u;
   struct rdna4n_umq_create_in bad_in = {
      .abi = RDNA4N_ABI_VERSION,
      .queue_type = RDNA4N_UMQ_TYPE_GFX,
      .ring_size_bytes = ACD_UMQ_RING_BYTES,
      .ring_gpu_va = 0x100000ull,
      .rptr_gpu_va = 0x200000ull,
      .wptr_gpu_va = 0x200040ull,
   };
   struct rdna4n_umq_create_out bad_out = {0};
   CHECK(acd_kext_umq_create(k, &bad_in, &bad_out) == -EIO);
   CHECK(f.destroy_calls == 1u); /* leaked queue destroyed immediately */

   /* Valid exclusive BAR2 Page 1 creation + GFX & Compute ring submission. */
   f.reply_page_idx = 2u;
   f.create_calls = 0;
   f.destroy_calls = 0;

   struct acd_umq_mgr mgr;
   acd_umq_mgr_init(&mgr, k, va_mgr, RDNA4N_CAP_MES_UMQ);
   CHECK(mgr.enabled);

   struct rdna4n_cs_ib gfx_ib = {.va_start = 0x400000ull, .ib_bytes = 128u, .ip_type = AMDGPU_HW_IP_GFX};
   uint64_t gseq = 0;
   CHECK(acd_umq_submit(&mgr, RDNA4N_UMQ_TYPE_GFX, &gfx_ib, 1, false, 0, &gseq) == 0);
   CHECK((gseq & ACD_SEQ_RING_UMQ) != 0 && !(gseq & RDNA4N_SEQ_RING_COMPUTE) && (gseq & 0xffffu) == 1u);
   CHECK(f.create_calls == 1u && f.map_db_calls == 1u);
   CHECK(f.last_create_in.eop_gpu_va == 0ull);

   /* Verify GFX12 UTCL2 execute-permission invariant on ring & ctrl BOs! */
   const uint32_t gfx_ring_h = mgr.q[RDNA4N_UMQ_TYPE_GFX].ring_bo.handle;
   const uint32_t gfx_ctrl_h = mgr.q[RDNA4N_UMQ_TYPE_GFX].ctrl_bo.handle;
   CHECK((f.bos[gfx_ring_h].vm_flags & AMDGPU_VM_PAGE_EXECUTABLE) != 0);
   CHECK((f.bos[gfx_ctrl_h].vm_flags & AMDGPU_VM_PAGE_EXECUTABLE) != 0);

   /* Verify ring PM4 words, monotonic wptr, and BAR2 doorbell write at 0x480! */
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_GFX].ring_cpu[0] == ACD_PM4_HDP_FLUSH);
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_GFX].ring_cpu[2] == ACD_PM4_ACQUIRE_MEM);
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_GFX].ring_cpu[12] == ACD_PM4_INDIRECT_BUFFER);
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_GFX].ring_cpu[13] == 0x400000u);
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_GFX].ring_cpu[15] == (ACD_PM4_IB_INHERIT_VMID_PFP | 32u));
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_GFX].ring_cpu[16] == ACD_PM4_RELEASE_MEM);
   CHECK(*mgr.q[RDNA4N_UMQ_TYPE_GFX].wptr_cpu == 24ull);
   uint64_t db_val = 0;
   memcpy(&db_val, f.doorbell_page + 0x480u, sizeof(db_val));
   CHECK(db_val == 24ull);

   /* Wait sees busy=true before fence updates, then busy=false once GPU writes fence! */
   bool busy = false;
   uint64_t retired = 0;
   CHECK(acd_umq_wait_seq(&mgr, gseq, 0, &busy, &retired) == 0 && busy == true);
   *mgr.q[RDNA4N_UMQ_TYPE_GFX].fence_cpu = 1ull;
   *mgr.q[RDNA4N_UMQ_TYPE_GFX].rptr_cpu = 24u;
   CHECK(acd_umq_wait_seq(&mgr, gseq, 0, &busy, &retired) == 0 && busy == false && retired == gseq);

   /* Compute UMQ allocates executable EOP BO and reuses the already-mapped BAR2 doorbell page. */
   struct rdna4n_cs_ib comp_ib = {.va_start = 0x500000ull, .ib_bytes = 64u, .ip_type = AMDGPU_HW_IP_COMPUTE};
   uint64_t cseq = 0;
   CHECK(acd_umq_submit(&mgr, RDNA4N_UMQ_TYPE_COMPUTE, &comp_ib, 1, false, 0, &cseq) == 0);
   CHECK((cseq & (ACD_SEQ_RING_UMQ | RDNA4N_SEQ_RING_COMPUTE)) == (ACD_SEQ_RING_UMQ | RDNA4N_SEQ_RING_COMPUTE));
   CHECK(f.create_calls == 2u && f.map_db_calls == 1u);
   CHECK(f.last_create_in.eop_gpu_va != 0ull);
   const uint32_t comp_eop_h = mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].eop_bo.handle;
   CHECK((f.bos[comp_eop_h].vm_flags & AMDGPU_VM_PAGE_EXECUTABLE) != 0);
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].ring_cpu[13] == (ACD_PM4_IB_VALID | ACD_PM4_IB_INHERIT_VMID_MEC | 16u));
   memcpy(&db_val, f.doorbell_page + 0x040u, sizeof(db_val));
   CHECK(db_val == 24ull);
   *mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].fence_cpu = 1ull;

   /* Teardown unmaps doorbell, calls UMQ_DESTROY for both queues, and frees all 5 BOs. */
   acd_umq_mgr_fini(&mgr);
   CHECK(f.unmap_db_calls == 1u && f.destroy_calls == 2u);
   for (uint32_t h = 1; h < 32; h++)
      CHECK(!f.bos[h].used);

   amdgpu_va_manager_deinit(va_mgr);
   free(va_mgr);
   acd_kext_destroy(k);
}

/* ---- 5. End-to-end DRM fallback on UMQ_CREATE NoResources & userptr on ABI 2.1 ---- */
static void
test_drm_abi21_userptr_and_umq_fallback(void)
{
   unsetenv("GARNET_NO_UMQ");
   unsetenv("GARNET_UMQ");
   CHECK(setenv("RADV_DARWIN_MOCK", "1", 1) == 0);
   CHECK(setenv("RADV_DARWIN_MOCK_MAX_BOS", "4096", 1) == 0);
   CHECK(setenv("RADV_DARWIN_MOCK_UMQ", "1", 1) == 0);
   CHECK(setenv("RADV_DARWIN_MOCK_UMQ_FAIL", "1", 1) == 0);

   uint32_t maj = 0, min = 0;
   acd_device_handle dev = NULL;
   CHECK(acd_device_initialize(&maj, &min, &dev) == 0 && dev != NULL);
   if (!dev)
      return;

   /* ABI 2.1 (minor=1 < 9) MUST still advertise userptr! */
   CHECK(acd_device_has_userptr(dev));

   /* Allocate context + executable IB BO and submit CS: UMQ_CREATE fails (NoResources),
    * so acd_cmd_cs seamlessly falls back to RDNA4N_SEL_SUBMIT and returns a kernel seqno! */
   union drm_amdgpu_ctx ctx = {0};
   ctx.in.op = AMDGPU_CTX_OP_ALLOC_CTX;
   CHECK(acd_ioctl(dev, DRM_AMDGPU_CTX, &ctx, sizeof(ctx)) == 0 && ctx.out.alloc.ctx_id == 1u);

   struct amdgpu_bo_alloc_request req = {
      .alloc_size = 4096,
      .phys_alignment = 4096,
      .preferred_heap = AMDGPU_GEM_DOMAIN_GTT,
      .flags = 0,
   };
   amdgpu_bo_handle ib_bo = NULL;
   CHECK(acd_bo_alloc(dev, &req, &ib_bo) == 0 && ib_bo != NULL);
   uint32_t ib_h = 0;
   CHECK(acd_bo_export(dev, ib_bo, amdgpu_bo_handle_type_kms, &ib_h) == 0);

   uint64_t ib_va = 0;
   amdgpu_va_handle ib_vah = NULL;
   CHECK(acd_va_range_alloc(dev, amdgpu_gpu_va_range_general, 4096, 4096, 0, &ib_va, &ib_vah, 0) == 0);
   struct drm_amdgpu_gem_va va = {
      .handle = ib_h,
      .operation = AMDGPU_VA_OP_MAP,
      .flags = AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE | AMDGPU_VM_PAGE_EXECUTABLE,
      .va_address = ib_va,
      .offset_in_bo = 0,
      .map_size = 4096,
   };
   CHECK(acd_ioctl(dev, DRM_AMDGPU_GEM_VA, &va, sizeof(va)) == 0);

   struct drm_amdgpu_cs_chunk_ib ib_chunk_data = {
      .va_start = ib_va,
      .ib_bytes = 64,
      .ip_type = AMDGPU_HW_IP_GFX,
   };
   struct drm_amdgpu_cs_chunk chunk = {
      .chunk_id = AMDGPU_CHUNK_ID_IB,
      .length_dw = sizeof(ib_chunk_data) / 4,
      .chunk_data = (uintptr_t)&ib_chunk_data,
   };
   uint64_t chunks[1] = {(uintptr_t)&chunk};
   union drm_amdgpu_cs cs = {0};
   cs.in.ctx_id = ctx.out.alloc.ctx_id;
   cs.in.num_chunks = 1;
   cs.in.chunks = (uintptr_t)chunks;

   CHECK(acd_ioctl(dev, DRM_AMDGPU_CS, &cs, sizeof(cs)) == 0);
   CHECK(cs.out.handle == 1ull && !(cs.out.handle & ACD_SEQ_RING_UMQ)); /* fell back to kernel ring! */

   union drm_amdgpu_wait_cs wcs = {0};
   wcs.in.handle = cs.out.handle;
   wcs.in.timeout = ACD_TIMEOUT_INFINITE;
   CHECK(acd_ioctl(dev, DRM_AMDGPU_WAIT_CS, &wcs, sizeof(wcs)) == 0 && wcs.out.status == 0);

   ctx.in.op = AMDGPU_CTX_OP_FREE_CTX;
   ctx.in.ctx_id = 1u;
   CHECK(acd_ioctl(dev, DRM_AMDGPU_CTX, &ctx, sizeof(ctx)) == 0);

   CHECK(acd_bo_free(dev, ib_bo) == 0);
   CHECK(amdgpu_va_range_free(ib_vah) == 0);

   struct util_sync_provider *sync = acd_device_get_sync_provider(dev);
   if (sync)
      sync->finalize(sync);
   acd_device_deinitialize(dev);
   unsetenv("RADV_DARWIN_MOCK_UMQ");
   unsetenv("RADV_DARWIN_MOCK_UMQ_FAIL");
}

/* ---- 6. Syncobj cross-ring ordering between UMQ GFX and UMQ Compute ---- */
struct sync_umq_prog {
   uint64_t complete[ACD_NUM_RINGS];
   uint64_t last_seq;
};

static int
sync_umq_wait(void *ctx, uint64_t seq, uint64_t rel_ns, bool *busy, uint64_t *retired)
{
   struct sync_umq_prog *p = ctx;
   (void)rel_ns;
   p->last_seq = seq;
   uint32_t ring = (seq & ACD_SEQ_RING_UMQ)
                      ? ((seq & RDNA4N_SEQ_RING_COMPUTE) ? ACD_RING_UMQ_COMPUTE : ACD_RING_UMQ_GFX)
                      : ((seq & RDNA4N_SEQ_RING_COMPUTE) ? ACD_RING_COMPUTE : ACD_RING_GFX);
   uint64_t tags = seq & (ACD_SEQ_RING_UMQ | RDNA4N_SEQ_RING_COMPUTE | RDNA4N_SEQ_RING_VCN);
   *busy = (seq & ~tags) > p->complete[ring];
   *retired = tags | p->complete[ring];
   return 0;
}

static void
test_umq_syncobj_cross_ring(void)
{
   struct sync_umq_prog prog = {0};
   struct acd_sync_backend be = {.wait_seq = sync_umq_wait, .ctx = &prog};
   struct util_sync_provider *sync = acd_sync_provider_create(&be);
   CHECK(sync != NULL);
   uint32_t h = 0;
   CHECK(sync->create(sync, 0, &h) == 0);

   const uint64_t ugfx_seq = ACD_SEQ_RING_UMQ | 3ull;
   CHECK(acd_sync_cs_attach(sync, h, 0, ugfx_seq) == 0);

   /* Same UMQ GFX ring: hardware FIFO -> zero CPU wait! */
   CHECK(acd_sync_cs_wait_ready(sync, 1u << ACD_RING_UMQ_GFX, h, 0, 0) == 0);
   CHECK(prog.last_seq == 0);

   /* Cross-ring (UMQ Compute waiting on UMQ GFX): must wait on UMQ GFX seqno! */
   CHECK(acd_sync_cs_wait_ready(sync, 1u << ACD_RING_UMQ_COMPUTE, h, 0, 0) == -ETIME);
   CHECK(prog.last_seq == ugfx_seq);

   /* Kernel GFX waiting on UMQ GFX: also cross-ring! */
   prog.last_seq = 0;
   CHECK(acd_sync_cs_wait_ready(sync, 1u << ACD_RING_GFX, h, 0, 0) == -ETIME);
   CHECK(prog.last_seq == ugfx_seq);

   /* Once UMQ GFX retires 3, cross-ring wait passes. */
   prog.complete[ACD_RING_UMQ_GFX] = 3;
   CHECK(acd_sync_cs_wait_ready(sync, 1u << ACD_RING_UMQ_COMPUTE, h, 0, 0) == 0);
   sync->finalize(sync);
}

/* ---- 7. GL2-preserving consecutive compute UMQ submits, kill-switch, & peek_retired ---- */
static void
test_umq_l2_coherence_opt(void)
{
   unsetenv("GARNET_NO_UMQ");
   unsetenv("GARNET_UMQ");
   unsetenv("GARNET_UMQ_L2_COHERENCE_OPT");
   CHECK(acd_umq_l2_coherence_opt_enabled());
   setenv("GARNET_UMQ_L2_COHERENCE_OPT", "0", 1);
   CHECK(!acd_umq_l2_coherence_opt_enabled());
   setenv("GARNET_UMQ_L2_COHERENCE_OPT", "1", 1);
   CHECK(acd_umq_l2_coherence_opt_enabled());
   unsetenv("GARNET_UMQ_L2_COHERENCE_OPT");

   /* Pure packet builder: compute L0-only vs full GL2, GFX always full GL2. */
   uint32_t pkt[64];
   struct rdna4n_cs_ib ib = {
      .va_start = 0x500000ull,
      .ib_bytes = 64u,
      .ip_type = AMDGPU_HW_IP_COMPUTE,
   };
   uint32_t n = acd_umq_build_submit_dwords_ex(pkt, 64, RDNA4N_UMQ_TYPE_COMPUTE, &ib, 1,
                                               false, 0, 0, 0x200080ull, 2ull, 0u);
   CHECK(n == 24u && (n % ACD_UMQ_RPTR_BLOCK_DWORDS) == 0u);
   CHECK(pkt[0] == ACD_PM4_HDP_FLUSH && pkt[1] == 0u);
   CHECK(pkt[2] == ACD_PM4_EVENT_WRITE && pkt[3] == ACD_PM4_EVENT_CS_PARTIAL_FLUSH);
   CHECK(pkt[4] == ACD_PM4_ACQUIRE_MEM && pkt[7] == 0x000000FFu && pkt[11] == ACD_PM4_GFX12_GCR_CNTL_L0_ONLY);
   CHECK(pkt[12] == ACD_PM4_INDIRECT_BUFFER);
   CHECK(pkt[15] == (ACD_PM4_IB_VALID | ACD_PM4_IB_INHERIT_VMID_MEC | 16u));
   CHECK(pkt[16] == ACD_PM4_RELEASE_MEM);

   ib.ip_type = AMDGPU_HW_IP_GFX;
   n = acd_umq_build_submit_dwords_ex(pkt, 64, RDNA4N_UMQ_TYPE_GFX, &ib, 1,
                                      false, 0, 0, 0x200080ull, 3ull, 0u);
   CHECK(n == 24u && pkt[2] == ACD_PM4_ACQUIRE_MEM && pkt[9] == ACD_PM4_GFX12_GCR_CNTL);

   /* Live ring emission: submit 1 full GL2 -> submit 2 L0-only -> dirty -> submit 3 full GL2 -> explicit flag. */
   struct umq_fake f;
   memset(&f, 0, sizeof(f));
   f.reply_page_idx = 2u;
   f.reply_map_handle = RDNA4N_MEM_UMQ_DOORBELL_PAGE;
   struct acd_kext_ops ops = {.call = uf_call, .map = uf_map, .unmap = uf_unmap, .now_ns = uf_now};
   struct acd_kext *k = acd_kext_create(&ops, &f);
   struct amdgpu_va_manager *va_mgr = amdgpu_va_manager_alloc();
   amdgpu_va_manager_init2(va_mgr, 0x100000ull, 0x7ffffffff000ull, 0, 0, 4096u, 0);

   struct acd_umq_mgr mgr;
   acd_umq_mgr_init(&mgr, k, va_mgr, RDNA4N_CAP_MES_UMQ);
   CHECK(mgr.l2_coherence_opt);

   ib.ip_type = AMDGPU_HW_IP_COMPUTE;
   uint64_t s1 = 0, s2 = 0, s3 = 0, s4 = 0;
   CHECK(acd_umq_submit(&mgr, RDNA4N_UMQ_TYPE_COMPUTE, &ib, 1, false, 0, &s1) == 0);
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].ring_cpu[2] == ACD_PM4_ACQUIRE_MEM);
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].ring_cpu[9] == ACD_PM4_GFX12_GCR_CNTL);

   CHECK(acd_umq_submit(&mgr, RDNA4N_UMQ_TYPE_COMPUTE, &ib, 1, false, 0, &s2) == 0);
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].ring_cpu[24 + 2] == ACD_PM4_EVENT_WRITE);
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].ring_cpu[24 + 3] == ACD_PM4_EVENT_CS_PARTIAL_FLUSH);
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].ring_cpu[24 + 4] == ACD_PM4_ACQUIRE_MEM);
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].ring_cpu[24 + 11] == ACD_PM4_GFX12_GCR_CNTL_L0_ONLY);

   acd_umq_mark_gl2_dirty(&mgr);
   CHECK(acd_umq_submit(&mgr, RDNA4N_UMQ_TYPE_COMPUTE, &ib, 1, false, 0, &s3) == 0);
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].ring_cpu[48 + 2] == ACD_PM4_ACQUIRE_MEM);
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].ring_cpu[48 + 9] == ACD_PM4_GFX12_GCR_CNTL);

   CHECK(acd_umq_submit_ex(&mgr, RDNA4N_UMQ_TYPE_COMPUTE, &ib, 1, false, 0,
                           ACD_UMQ_SUBMIT_F_FULL_GL2_SYNC, &s4) == 0);
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].ring_cpu[72 + 2] == ACD_PM4_ACQUIRE_MEM);
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].ring_cpu[72 + 9] == ACD_PM4_GFX12_GCR_CNTL);

   /* Lock-free peek_retired observes fence_cpu directly and survives teardown via last_retired. */
   CHECK(acd_umq_peek_retired(&mgr, RDNA4N_UMQ_TYPE_COMPUTE) == 0ull);
   *mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].fence_cpu = 4ull;
   CHECK(acd_umq_peek_retired(&mgr, RDNA4N_UMQ_TYPE_COMPUTE) == 4ull);
   acd_umq_mgr_teardown(&mgr);
   CHECK(acd_umq_peek_retired(&mgr, RDNA4N_UMQ_TYPE_COMPUTE) == 4ull);
   acd_umq_mgr_fini(&mgr);

   /* Kill-switch GARNET_UMQ_L2_COHERENCE_OPT=0 keeps full GL2 sync on consecutive compute submits. */
   setenv("GARNET_UMQ_L2_COHERENCE_OPT", "0", 1);
   acd_umq_mgr_init(&mgr, k, va_mgr, RDNA4N_CAP_MES_UMQ);
   CHECK(!mgr.l2_coherence_opt);
   CHECK(acd_umq_submit(&mgr, RDNA4N_UMQ_TYPE_COMPUTE, &ib, 1, false, 0, &s1) == 0);
   *mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].fence_cpu = 1ull;
   CHECK(acd_umq_submit(&mgr, RDNA4N_UMQ_TYPE_COMPUTE, &ib, 1, false, 0, &s2) == 0);
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].ring_cpu[24 + 2] == ACD_PM4_ACQUIRE_MEM);
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].ring_cpu[24 + 9] == ACD_PM4_GFX12_GCR_CNTL);
   *mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].fence_cpu = 2ull;
   acd_umq_mgr_fini(&mgr);
   unsetenv("GARNET_UMQ_L2_COHERENCE_OPT");

   /* GEM_VA GL2 dirty filter: UC MAP keeps GL2 clean; non-UC MAP (including fresh
    * VRAM BOs zeroed/paged-on by SDMA), UNMAP/REPLACE/CLEAR, and PRT dirty GL2. */
   const uint64_t rw = AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE;
   CHECK(acd_umq_gem_va_needs_gl2_dirty(AMDGPU_VA_OP_MAP, rw, false, false));
   CHECK(!acd_umq_gem_va_needs_gl2_dirty(AMDGPU_VA_OP_MAP, rw | AMDGPU_VM_MTYPE_UC, false, false));
   CHECK(!acd_umq_gem_va_needs_gl2_dirty(AMDGPU_VA_OP_MAP, rw | AMDGPU_VM_MTYPE_UC, true, false));
   CHECK(!acd_umq_gem_va_needs_gl2_dirty(AMDGPU_VA_OP_MAP, rw | AMDGPU_VM_MTYPE_UC, false, true));
   CHECK(acd_umq_gem_va_needs_gl2_dirty(AMDGPU_VA_OP_MAP, rw, true, false));
   CHECK(acd_umq_gem_va_needs_gl2_dirty(AMDGPU_VA_OP_MAP, rw, false, true));
   CHECK(acd_umq_gem_va_needs_gl2_dirty(AMDGPU_VA_OP_MAP, rw | AMDGPU_VM_PAGE_PRT, false, false));
   CHECK(acd_umq_gem_va_needs_gl2_dirty(AMDGPU_VA_OP_UNMAP, 0ull, false, false));
   CHECK(acd_umq_gem_va_needs_gl2_dirty(AMDGPU_VA_OP_REPLACE, rw, false, false));
   CHECK(acd_umq_gem_va_needs_gl2_dirty(AMDGPU_VA_OP_CLEAR, rw, false, false));

   /* Pure packet builder: idle consecutive compute omits CS_PARTIAL_FLUSH while keeping HDP_FLUSH + L0_ONLY. */
   n = acd_umq_build_submit_dwords_ex(pkt, 64, RDNA4N_UMQ_TYPE_COMPUTE, &ib, 1,
                                      false, 0, 0, 0x200080ull, 5ull, ACD_UMQ_SUBMIT_F_QUEUE_IDLE);
   CHECK(n == 24u && pkt[0] == ACD_PM4_HDP_FLUSH && pkt[1] == 0u);
   CHECK(pkt[2] == ACD_PM4_ACQUIRE_MEM && pkt[9] == ACD_PM4_GFX12_GCR_CNTL_L0_ONLY);
   CHECK(pkt[10] == ACD_PM4_INDIRECT_BUFFER && pkt[14] == ACD_PM4_RELEASE_MEM);
   CHECK(pkt[22] == ACD_PM4_NOP1 && pkt[23] == ACD_PM4_NOP1);

   /* Live idle-queue CS_PARTIAL_FLUSH skip + in-flight CS_PARTIAL_FLUSH retention + <50us fast-poll. */
   acd_umq_mgr_init(&mgr, k, va_mgr, RDNA4N_CAP_MES_UMQ);
   CHECK(acd_umq_submit(&mgr, RDNA4N_UMQ_TYPE_COMPUTE, &ib, 1, false, 0, &s1) == 0);
   /* Retire s1 so queue is idle before s2 -> s2 skips CS_PARTIAL_FLUSH (ACQUIRE_MEM L0_ONLY at dw 2). */
   *mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].fence_cpu = 1ull;
   CHECK(acd_umq_submit(&mgr, RDNA4N_UMQ_TYPE_COMPUTE, &ib, 1, false, 0, &s2) == 0);
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].ring_cpu[24 + 0] == ACD_PM4_HDP_FLUSH);
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].ring_cpu[24 + 2] == ACD_PM4_ACQUIRE_MEM);
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].ring_cpu[24 + 9] == ACD_PM4_GFX12_GCR_CNTL_L0_ONLY);
   /* s2 is still in-flight (fence_cpu == 1 < 2) -> s3 MUST emit CS_PARTIAL_FLUSH + L0_ONLY. */
   CHECK(acd_umq_submit(&mgr, RDNA4N_UMQ_TYPE_COMPUTE, &ib, 1, false, 0, &s3) == 0);
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].ring_cpu[48 + 2] == ACD_PM4_EVENT_WRITE);
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].ring_cpu[48 + 3] == ACD_PM4_EVENT_CS_PARTIAL_FLUSH);
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].ring_cpu[48 + 4] == ACD_PM4_ACQUIRE_MEM);
   CHECK(mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].ring_cpu[48 + 11] == ACD_PM4_GFX12_GCR_CNTL_L0_ONLY);

   /* Short-wait <50us fast-poll on fence_cpu retires cleanly without sleeping. */
   f.now = 0ull;
   f.now_step_ns = 10000ull;
   f.now_calls = 0u;
   f.retire_fence_ptr = mgr.q[RDNA4N_UMQ_TYPE_COMPUTE].fence_cpu;
   f.retire_fence_val = 3ull;
   f.retire_after_now_calls = 3u;
   bool busy = true;
   uint64_t ret_seq = 0ull;
   CHECK(acd_umq_wait_seq(&mgr, s3, 1000000ull, &busy, &ret_seq) == 0);
   CHECK(!busy && ret_seq == s3 && f.now < 50000ull);
   f.retire_fence_ptr = NULL;
   f.now_step_ns = 0ull;
   acd_umq_mgr_fini(&mgr);

   amdgpu_va_manager_deinit(va_mgr);
   free(va_mgr);
   acd_kext_destroy(k);
}

/* ---- 8. Lock-free peek_retired, cross-ring tracking, and single kernel-timeline wait slice ---- */
struct sync_opt_prog {
   uint64_t live[ACD_NUM_RINGS];
   unsigned wait_calls;
   unsigned tl_wait_calls;
   uint64_t last_tl_wait_rel;
   uint64_t tl_val;
};

static int
sync_opt_wait(void *ctx, uint64_t seq, uint64_t rel_ns, bool *busy, uint64_t *retired)
{
   struct sync_opt_prog *p = ctx;
   (void)rel_ns;
   p->wait_calls++;
   uint32_t ring = (seq & ACD_SEQ_RING_UMQ)
                      ? ((seq & RDNA4N_SEQ_RING_COMPUTE) ? ACD_RING_UMQ_COMPUTE : ACD_RING_UMQ_GFX)
                      : ((seq & RDNA4N_SEQ_RING_COMPUTE) ? ACD_RING_COMPUTE : ACD_RING_GFX);
   uint64_t tags = seq & (ACD_SEQ_RING_UMQ | RDNA4N_SEQ_RING_COMPUTE | RDNA4N_SEQ_RING_VCN);
   *busy = (seq & ~tags) > p->live[ring];
   *retired = tags | p->live[ring];
   return 0;
}

static uint64_t
sync_opt_peek(void *ctx, uint32_t ring)
{
   struct sync_opt_prog *p = ctx;
   return ring < ACD_NUM_RINGS ? p->live[ring] : 0ull;
}

static int
sync_opt_tl_signal(void *ctx, uint32_t khandle, uint64_t value)
{
   struct sync_opt_prog *p = ctx;
   (void)khandle;
   if (value > p->tl_val)
      p->tl_val = value;
   return 0;
}

static int
sync_opt_tl_wait(void *ctx, uint32_t khandle, uint64_t target_value, uint64_t rel_ns,
                 bool *satisfied, uint64_t *current_value)
{
   struct sync_opt_prog *p = ctx;
   (void)khandle;
   p->tl_wait_calls++;
   p->last_tl_wait_rel = rel_ns;
   p->tl_val = target_value;
   *satisfied = true;
   if (current_value)
      *current_value = target_value;
   return 0;
}

static void
test_sync_peek_retired_and_single_ktl_slice(void)
{
   struct sync_opt_prog prog = {0};
   struct acd_sync_backend be = {
      .wait_seq = sync_opt_wait,
      .peek_retired = sync_opt_peek,
      .tl_signal = sync_opt_tl_signal,
      .tl_wait = sync_opt_tl_wait,
      .ctx = &prog,
   };
   struct util_sync_provider *sync = acd_sync_provider_create(&be);
   CHECK(sync != NULL);

   /* Already-retired UMQ compute seqno folds via peek_retired with ZERO wait_seq calls & no CPU wait. */
   uint32_t h = 0;
   CHECK(sync->create(sync, 0, &h) == 0);
   const uint64_t ucomp_seq = ACD_SEQ_RING_UMQ | RDNA4N_SEQ_RING_COMPUTE | 5ull;
   CHECK(acd_sync_cs_attach(sync, h, 0, ucomp_seq) == 0);
   prog.live[ACD_RING_UMQ_COMPUTE] = 5ull;

   uint64_t out_seqs[4] = {0};
   uint32_t count = 0;
   bool needs_cpu = true;
   CHECK(acd_sync_cs_extract_wait_seqs(sync, 1u << ACD_RING_SDMA, h, 0, out_seqs, 4, &count, &needs_cpu) == 0);
   CHECK(!needs_cpu && count == 0u && prog.wait_calls == 0u);

   /* Same-ring retired binary syncobj reports cross_ring == false; CPU-signaled reports cross_ring == true. */
   bool cross_ring = true;
   CHECK(acd_sync_cs_wait_ready_ex(sync, 1u << ACD_RING_UMQ_COMPUTE, h, 0, 0, &cross_ring) == 0);
   CHECK(!cross_ring && prog.wait_calls == 0u);
   CHECK(acd_sync_cs_wait_ready_ex(sync, 1u << ACD_RING_UMQ_GFX, h, 0, 0, &cross_ring) == 0);
   CHECK(cross_ring);

   uint32_t h_cpu = 0;
   CHECK(sync->create(sync, DRM_SYNCOBJ_CREATE_SIGNALED, &h_cpu) == 0);
   cross_ring = false;
   CHECK(acd_sync_cs_wait_ready_ex(sync, 1u << ACD_RING_UMQ_COMPUTE, h_cpu, 0, 0, &cross_ring) == 0);
   CHECK(cross_ring);

   /* Single kernel-backed timeline wait uses full RDNA4N_WAIT_CAP_NS slice instead of 20 ms cap. */
   uint32_t h_ktl = 0;
   CHECK(acd_sync_register_khandle(sync, 99u, 0ull, &h_ktl) == 0);
   uint64_t pt = 10ull;
   CHECK(sync->timeline_wait(sync, &h_ktl, &pt, 1, INT64_MAX, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL) == 0);
   CHECK(prog.tl_wait_calls == 1u && prog.last_tl_wait_rel == RDNA4N_WAIT_CAP_NS);

   /* Multi-handle wait stays capped at 1 ms to wake promptly on either handle. */
   prog.tl_wait_calls = 0;
   prog.last_tl_wait_rel = 0;
   uint32_t h_ktl2 = 0;
   CHECK(acd_sync_register_khandle(sync, 100u, 0ull, &h_ktl2) == 0);
   uint32_t hs[2] = {h_ktl, h_ktl2};
   uint64_t pts[2] = {20ull, 20ull};
   CHECK(sync->timeline_wait(sync, hs, pts, 2, INT64_MAX, 0, NULL) == 0);
   CHECK(prog.tl_wait_calls == 1u && prog.last_tl_wait_rel == 1000000ull);

   sync->finalize(sync);
}

int
main(void)
{
   test_abi_2_1_layout_and_gating();
   test_umq_env_policy();
   test_umq_pm4_builder();
   test_umq_lifecycle_ring_doorbell_and_exec_pte();
   test_drm_abi21_userptr_and_umq_fallback();
   test_umq_syncobj_cross_ring();
   test_umq_l2_coherence_opt();
   test_sync_peek_retired_and_single_ktl_slice();
   printf("acd_umq_test: %d checks, %d failures\n", checks, failures);
   return failures != 0;
}
