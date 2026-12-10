/*
 * SPDX-License-Identifier: MIT
 *
 * Marshaller between the DRM_AMDGPU_* commands RADV issues and the selectors
 * of the kext's GarnetNativeClient.  Contract: NATIVE-S1C-ABI.md (binding).
 */

#include "ac_darwin_kext.h"

#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ---- the mirrored structs must be layout-identical to their drm twins (D2) ---- */
_Static_assert(sizeof(struct rdna4n_gem_create_in) == 32, "gem_create_in size");
_Static_assert(sizeof(struct rdna4n_gem_create_in) == sizeof(struct drm_amdgpu_gem_create_in), "gem_create_in twin");
_Static_assert(sizeof(struct rdna4n_gem_va) == 64, "gem_va size");
_Static_assert(sizeof(struct rdna4n_gem_va) == sizeof(struct drm_amdgpu_gem_va), "gem_va twin");
_Static_assert(offsetof(struct rdna4n_gem_va, handle) == offsetof(struct drm_amdgpu_gem_va, handle), "va.handle");
_Static_assert(offsetof(struct rdna4n_gem_va, operation) == offsetof(struct drm_amdgpu_gem_va, operation), "va.op");
_Static_assert(offsetof(struct rdna4n_gem_va, flags) == offsetof(struct drm_amdgpu_gem_va, flags), "va.flags");
_Static_assert(offsetof(struct rdna4n_gem_va, va_address) == offsetof(struct drm_amdgpu_gem_va, va_address), "va.addr");
_Static_assert(offsetof(struct rdna4n_gem_va, offset_in_bo) == offsetof(struct drm_amdgpu_gem_va, offset_in_bo), "va.off");
_Static_assert(offsetof(struct rdna4n_gem_va, map_size) == offsetof(struct drm_amdgpu_gem_va, map_size), "va.size");
_Static_assert(offsetof(struct rdna4n_gem_va, vm_timeline_point) == offsetof(struct drm_amdgpu_gem_va, vm_timeline_point), "va.tp");
_Static_assert(offsetof(struct rdna4n_gem_va, vm_timeline_syncobj_out) ==
                  offsetof(struct drm_amdgpu_gem_va, vm_timeline_syncobj_out), "va.tso");
_Static_assert(offsetof(struct rdna4n_gem_va, num_syncobj_handles) ==
                  offsetof(struct drm_amdgpu_gem_va, num_syncobj_handles), "va.nsh");
_Static_assert(offsetof(struct rdna4n_gem_va, input_fence_syncobj_handles) ==
                  offsetof(struct drm_amdgpu_gem_va, input_fence_syncobj_handles), "va.ifsh");
_Static_assert(sizeof(struct rdna4n_ctx) == 16, "ctx size");
_Static_assert(sizeof(struct rdna4n_ctx) == sizeof(union drm_amdgpu_ctx), "ctx twin");
_Static_assert(sizeof(struct rdna4n_cs_ib) == 32, "cs_ib size");
_Static_assert(sizeof(struct rdna4n_cs_ib) == sizeof(struct drm_amdgpu_cs_chunk_ib), "cs_ib twin");
_Static_assert(offsetof(struct rdna4n_cs_ib, flags) == offsetof(struct drm_amdgpu_cs_chunk_ib, flags), "ib.flags");
_Static_assert(offsetof(struct rdna4n_cs_ib, va_start) == offsetof(struct drm_amdgpu_cs_chunk_ib, va_start), "ib.va");
_Static_assert(offsetof(struct rdna4n_cs_ib, ib_bytes) == offsetof(struct drm_amdgpu_cs_chunk_ib, ib_bytes), "ib.bytes");
_Static_assert(offsetof(struct rdna4n_cs_ib, ip_type) == offsetof(struct drm_amdgpu_cs_chunk_ib, ip_type), "ib.ip");
_Static_assert(offsetof(struct rdna4n_cs_ib, ring) == offsetof(struct drm_amdgpu_cs_chunk_ib, ring), "ib.ring");
_Static_assert(sizeof(struct rdna4n_cs_in) == 32, "cs_in size");
_Static_assert(sizeof(struct rdna4n_buffer_op) == 48, "buffer_op size");
_Static_assert(offsetof(struct rdna4n_buffer_op, src_offset) == 16, "buffer_op offsets");
_Static_assert(offsetof(struct rdna4n_buffer_op, reserved) == 40, "buffer_op reserved");
_Static_assert(sizeof(struct rdna4n_info) == 224, "info size");
_Static_assert(sizeof(struct rdna4n_umq_create_in) == 56, "umq_create_in size");
_Static_assert(sizeof(struct rdna4n_umq_create_out) == 32, "umq_create_out size");
_Static_assert(ACD_SEL_UMQ_CREATE == RDNA4N_SEL_UMQ_CREATE && ACD_SEL_UMQ_DESTROY == RDNA4N_SEL_UMQ_DESTROY &&
               ACD_SEL_TRACE_CTRL == RDNA4N_SEL_TRACE_CTRL && ACD_SEL_TRACE_READ == RDNA4N_SEL_TRACE_READ &&
               ACD_SEL_IOACCEL_RES_IMPORT == RDNA4N_SEL_IOACCEL_RES_IMPORT &&
               ACD_SEL_IOACCEL_RES_SYNC_STATE == RDNA4N_SEL_IOACCEL_RES_SYNC_STATE,
               "ABI 2.0/2.1/2.2 UMQ, trace, and IOAccelResource2 selector numbers");
_Static_assert(RDNA4N_CAP_MES_UMQ == (1u << 21) && RDNA4N_MEM_UMQ_DOORBELL_PAGE == 0x80000003u,
               "ABI 2.0 MES UMQ capability and doorbell handle");
_Static_assert(sizeof(struct rdna4n_video_info) == 64 && ACD_SEL_QUERY_VIDEO == RDNA4N_SEL_QUERY_VIDEO, "video info ABI");
_Static_assert(ACD_SEL_SCAN_QUERY == RDNA4N_SEL_SCAN_QUERY && ACD_SEL_SCAN_ACQUIRE == RDNA4N_SEL_SCAN_ACQUIRE &&
               ACD_SEL_SCAN_REGISTER == RDNA4N_SEL_SCAN_REGISTER && ACD_SEL_SCAN_PRESENT == RDNA4N_SEL_SCAN_PRESENT &&
               ACD_SEL_SCAN_STATUS == RDNA4N_SEL_SCAN_STATUS && ACD_SEL_SCAN_RELEASE == RDNA4N_SEL_SCAN_RELEASE,
               "scanout selector numbers");

/* my selector enum must equal the header's */
_Static_assert(ACD_SEL_HELLO == RDNA4N_SEL_HELLO && ACD_SEL_QUERY_INFO == RDNA4N_SEL_QUERYINFO &&
               ACD_SEL_READ_REGS == RDNA4N_SEL_READREGS && ACD_SEL_BO_CREATE == RDNA4N_SEL_BOCREATE &&
               ACD_SEL_BO_FREE == RDNA4N_SEL_BOFREE && ACD_SEL_GEM_VA == RDNA4N_SEL_GEMVA &&
               ACD_SEL_CTX == RDNA4N_SEL_CTX && ACD_SEL_SUBMIT == RDNA4N_SEL_SUBMIT &&
               ACD_SEL_WAIT_SEQ == RDNA4N_SEL_WAITSEQ, "selector numbers");
/* the drm values the kernel interprets equal amdgpu_drm.h's */
_Static_assert(RDNA4N_VA_OP_MAP == AMDGPU_VA_OP_MAP && RDNA4N_VA_OP_UNMAP == AMDGPU_VA_OP_UNMAP &&
               RDNA4N_VA_OP_CLEAR == AMDGPU_VA_OP_CLEAR && RDNA4N_VA_OP_REPLACE == AMDGPU_VA_OP_REPLACE &&
               RDNA4N_VM_DELAY_UPDATE == AMDGPU_VM_DELAY_UPDATE &&
               RDNA4N_VM_PAGE_READABLE == AMDGPU_VM_PAGE_READABLE &&
               RDNA4N_VM_PAGE_WRITEABLE == AMDGPU_VM_PAGE_WRITEABLE &&
               RDNA4N_VM_PAGE_EXECUTABLE == AMDGPU_VM_PAGE_EXECUTABLE &&
               RDNA4N_VM_PAGE_PRT == AMDGPU_VM_PAGE_PRT &&
               RDNA4N_VM_MTYPE_MASK == AMDGPU_VM_MTYPE_MASK &&
               RDNA4N_VM_MTYPE_UC == AMDGPU_VM_MTYPE_UC &&
               RDNA4N_VM_MTYPE_RW == AMDGPU_VM_MTYPE_RW &&
               RDNA4N_VM_PAGE_NOALLOC == AMDGPU_VM_PAGE_NOALLOC, "va values");
_Static_assert(RDNA4N_CAP_VM_PRT == (1u << 4), "vm prt capability bit");
_Static_assert(RDNA4N_CAP_GFX12_DCC == (1u << 5), "gfx12 dcc capability bit");
_Static_assert(RDNA4N_CAP_ASYNC_COMPUTE == (1u << 6), "async compute capability bit");
_Static_assert(ACD_SEL_BO_CREATE_APP == RDNA4N_SEL_BOCREATE_APP &&
               ACD_SEL_BO_IMPORT_HOST_APP == RDNA4N_SEL_BO_IMPORT_HOST_APP &&
               ACD_SEL_BUFFER_COPY_APP == RDNA4N_SEL_BUFFER_COPY_APP,
               "ABI 1.14 WebKit-silent APP alias selector numbers");
_Static_assert(ACD_SEL_QUERY_TIMESTAMP == RDNA4N_SEL_QUERY_TIMESTAMP && RDNA4N_CAP_TIMESTAMP == (1u << 14),
               "ABI 1.16 timestamp selector and capability bit");
_Static_assert(ACD_SEL_SDMA_RING_ALLOC == RDNA4N_SEL_SDMA_RING_ALLOC &&
               ACD_SEL_SDMA_RING_FREE == RDNA4N_SEL_SDMA_RING_FREE &&
               ACD_SEL_SDMA_SUBMIT == RDNA4N_SEL_SDMA_SUBMIT &&
               ACD_SEL_SDMA_QUERY == RDNA4N_SEL_SDMA_QUERY &&
               RDNA4N_CAP_ASYNC_SDMA == (1u << 15) &&
               RDNA4N_SEQ_RING_SDMA == (1ull << 60),
               "ABI 1.17 async SDMA selector and capability constants");
_Static_assert(RDNA4N_INFO_READY == (1u << 8) && RDNA4N_INFO_DISPLAY_ACTIVE == (1u << 9) &&
               RDNA4N_INFO_KILL_SWITCH == (1u << 10), "ABI 1.14 info flags");
_Static_assert(RDNA4N_HW_IP_COMPUTE == AMDGPU_HW_IP_COMPUTE, "compute ip_type");
_Static_assert(RDNA4N_SEQ_RING_COMPUTE == (1ull << 62), "compute seqno tag bit");
_Static_assert(RDNA4N_CTX_OP_ALLOC == AMDGPU_CTX_OP_ALLOC_CTX && RDNA4N_CTX_OP_FREE == AMDGPU_CTX_OP_FREE_CTX &&
               RDNA4N_CTX_OP_QUERY_STATE2 == AMDGPU_CTX_OP_QUERY_STATE2, "ctx ops");
_Static_assert(RDNA4N_IB_FLAG_CE == AMDGPU_IB_FLAG_CE && RDNA4N_IB_FLAG_PREAMBLE == AMDGPU_IB_FLAG_PREAMBLE &&
               RDNA4N_IB_FLAG_TC_WB_NOT_INVALIDATE == AMDGPU_IB_FLAG_TC_WB_NOT_INVALIDATE &&
               RDNA4N_IB_FLAG_EMIT_MEM_SYNC == AMDGPU_IB_FLAG_EMIT_MEM_SYNC &&
               RDNA4N_IB_FLAG_SECURE == AMDGPU_IB_FLAGS_SECURE, "ib flags");
_Static_assert(RDNA4N_GEM_DOMAIN_GTT == AMDGPU_GEM_DOMAIN_GTT && RDNA4N_GEM_DOMAIN_VRAM == AMDGPU_GEM_DOMAIN_VRAM &&
               RDNA4N_GEM_NO_CPU_ACCESS == AMDGPU_GEM_CREATE_NO_CPU_ACCESS &&
               RDNA4N_GEM_CP_MQD_GFX9 == AMDGPU_GEM_CREATE_CP_MQD_GFX9 &&
               RDNA4N_GEM_ENCRYPTED == AMDGPU_GEM_CREATE_ENCRYPTED &&
               RDNA4N_GEM_PREEMPTIBLE == AMDGPU_GEM_CREATE_PREEMPTIBLE, "gem values");

struct acd_kext {
   struct acd_kext_ops ops;
   void *ctx;
   bool is_accel_route;
   atomic_uint abi_major;
   atomic_uint abi_minor;
   atomic_uint max_bos;
   atomic_bool submit_lost;
   atomic_int buffer_support;
   atomic_int vm_prt_support;
   atomic_int timestamp_support;
   _Atomic uint64_t retired_seqno[ACD_KEXT_NUM_RINGS];
   _Atomic(const struct rdna4n_session_seqno_page *) seqno_page;
   size_t seqno_page_size;
   atomic_bool seqno_page_tried;
};

static inline uint32_t
acd_kext_seq_to_ring(uint64_t seq)
{
   if (seq == RDNA4N_SEQ_LAST)
      return ACD_KEXT_RING_GFX;
   if (seq & RDNA4N_SEQ_RING_SDMA)
      return ACD_KEXT_RING_SDMA;
   if (seq & RDNA4N_SEQ_RING_VCN)
      return ACD_KEXT_RING_VCN;
   if (seq & RDNA4N_SEQ_RING_COMPUTE)
      return ACD_KEXT_RING_COMPUTE;
   return ACD_KEXT_RING_GFX;
}

static inline uint64_t
acd_kext_ring_seq_tag(uint32_t ring)
{
   if (ring == ACD_KEXT_RING_SDMA)
      return RDNA4N_SEQ_RING_SDMA;
   if (ring == ACD_KEXT_RING_VCN)
      return RDNA4N_SEQ_RING_VCN;
   if (ring == ACD_KEXT_RING_COMPUTE)
      return RDNA4N_SEQ_RING_COMPUTE;
   return 0ull;
}

static inline uint64_t
acd_kext_seq_raw(uint64_t seq)
{
   return seq & ~(RDNA4N_SEQ_RING_COMPUTE | RDNA4N_SEQ_RING_VCN | RDNA4N_SEQ_RING_SDMA);
}

static void
acd_kext_observe_retired(struct acd_kext *k, uint32_t ring, uint64_t raw_val)
{
   if (!k || ring >= ACD_KEXT_NUM_RINGS || raw_val == 0)
      return;
   uint64_t cur = atomic_load_explicit(&k->retired_seqno[ring], memory_order_relaxed);
   while (raw_val > cur) {
      if (atomic_compare_exchange_weak_explicit(&k->retired_seqno[ring], &cur, raw_val,
                                                memory_order_release, memory_order_relaxed))
         break;
   }
}

/* G6: the service class of the RDNA4N open. A pointer to one of the two string literals below (never to the caller's buffer). */
static const char *volatile acd_service_class = ACD_SERVICE_BRINGUP;

int
acd_kext_set_service_class(const char *cls)
{
   if (!cls)
      return -EINVAL;
   if (!strcmp(cls, ACD_SERVICE_BRINGUP))
      acd_service_class = ACD_SERVICE_BRINGUP;
   else if (!strcmp(cls, ACD_SERVICE_ACCELERATOR))
      acd_service_class = ACD_SERVICE_ACCELERATOR;
   else
      return -EINVAL;
   return 0;
}

const char *
acd_kext_service_class(void)
{
   return acd_service_class;
}

struct acd_kext *
acd_kext_create(const struct acd_kext_ops *ops, void *ctx)
{
   struct acd_kext *k = calloc(1, sizeof(*k));
   if (!k) {
      if (ops->close)
         ops->close(ctx);
      return NULL;
   }
   k->ops = *ops;
   k->ctx = ctx;
   k->is_accel_route = false;
   atomic_init(&k->abi_major, 0u);
   atomic_init(&k->abi_minor, 0u);
   atomic_init(&k->max_bos, 0u);
   atomic_init(&k->submit_lost, false);
   atomic_init(&k->buffer_support, 0);
   atomic_init(&k->vm_prt_support, 0);
   atomic_init(&k->timestamp_support, 0);
   for (uint32_t i = 0; i < ACD_KEXT_NUM_RINGS; i++)
      atomic_init(&k->retired_seqno[i], 0ull);
   atomic_init(&k->seqno_page, NULL);
   k->seqno_page_size = 0;
   atomic_init(&k->seqno_page_tried, false);
   return k;
}

static uint64_t
seqno_page_read_ring(const struct rdna4n_session_seqno_page *page, uint32_t ring)
{
   if (!page)
      return 0ull;
   switch (ring) {
   case ACD_KEXT_RING_GFX:
      return __atomic_load_n(&page->gfx_retired, __ATOMIC_ACQUIRE);
   case ACD_KEXT_RING_COMPUTE:
      return __atomic_load_n(&page->compute_retired, __ATOMIC_ACQUIRE);
   case ACD_KEXT_RING_VCN:
      return __atomic_load_n(&page->vcn_retired, __ATOMIC_ACQUIRE);
   case ACD_KEXT_RING_SDMA:
      return __atomic_load_n(&page->sdma_retired, __ATOMIC_ACQUIRE);
   default:
      return 0ull;
   }
}

static void
seqno_page_try_attach(struct acd_kext *k)
{
   if (!k || !k->ops.map)
      return;
   if (atomic_exchange_explicit(&k->seqno_page_tried, true, memory_order_acq_rel))
      return;
   void *addr = NULL;
   size_t sz = 0;
   if (k->ops.map(k->ctx, RDNA4N_MEM_SEQNO_RO_PAGE, false, &addr, &sz) != (int)ACD_KR_SUCCESS ||
       !addr || sz != RDNA4N_SEQNO_PAGE_BYTES) {
      if (addr && k->ops.unmap)
         (void)k->ops.unmap(k->ctx, RDNA4N_MEM_SEQNO_RO_PAGE, addr);
      return;
   }
   const struct rdna4n_session_seqno_page *page = (const struct rdna4n_session_seqno_page *)addr;
   if (__atomic_load_n(&page->magic, __ATOMIC_ACQUIRE) != RDNA4N_SEQNO_PAGE_MAGIC ||
       __atomic_load_n(&page->version, __ATOMIC_ACQUIRE) != RDNA4N_SEQNO_PAGE_VERSION) {
      if (k->ops.unmap)
         (void)k->ops.unmap(k->ctx, RDNA4N_MEM_SEQNO_RO_PAGE, addr);
      return;
   }
   k->seqno_page_size = sz;
   atomic_store_explicit(&k->seqno_page, page, memory_order_release);
}

static void
seqno_page_detach(struct acd_kext *k)
{
   if (!k)
      return;
   const struct rdna4n_session_seqno_page *page =
      atomic_exchange_explicit(&k->seqno_page, NULL, memory_order_acq_rel);
   if (!page)
      return;
   if (k->ops.unmap)
      (void)k->ops.unmap(k->ctx, RDNA4N_MEM_SEQNO_RO_PAGE, (void *)page);
   k->seqno_page_size = 0;
}

bool
acd_kext_has_seqno_ro_page(const struct acd_kext *k)
{
   return k != NULL && atomic_load_explicit(&k->seqno_page, memory_order_acquire) != NULL;
}

uint64_t
acd_kext_peek_retired(struct acd_kext *k, uint32_t ring)
{
   if (!k || ring >= ACD_KEXT_NUM_RINGS)
      return 0ull;
   const struct rdna4n_session_seqno_page *page = atomic_load_explicit(&k->seqno_page, memory_order_acquire);
   if (page) {
      const uint32_t pflags = __atomic_load_n(&page->flags, __ATOMIC_ACQUIRE);
      if ((pflags & (RDNA4N_SEQNO_PAGE_F_HUNG | RDNA4N_SEQNO_PAGE_F_POISONED)) != 0u)
         return 0ull;
   }
   uint64_t cached = atomic_load_explicit(&k->retired_seqno[ring], memory_order_acquire);
   if (page) {
      const uint64_t live = seqno_page_read_ring(page, ring);
      if (live > cached) {
         acd_kext_observe_retired(k, ring, live);
         cached = live;
      }
   }
   return cached;
}

void
acd_kext_set_accel_route(struct acd_kext *k, bool is_accel_route)
{
   if (k)
      k->is_accel_route = is_accel_route;
}

bool
acd_kext_abi_at_least(const struct acd_kext *k, uint32_t req_major, uint32_t req_minor)
{
   if (!k)
      return false;
   return acd_abi_at_least(atomic_load(&k->abi_major), atomic_load(&k->abi_minor), req_major, req_minor);
}

uint32_t
acd_kext_select_app_selector(uint32_t sel, bool is_accel_route, uint32_t abi_major, uint32_t abi_minor)
{
   if (!is_accel_route || !acd_abi_at_least(abi_major, abi_minor, 1u, ACD_ABI_MINOR_WEBKIT_SAFE_APP))
      return sel;
   if (sel == ACD_SEL_BO_CREATE)
      return ACD_SEL_BO_CREATE_APP;
   if (sel == ACD_SEL_BO_IMPORT_HOST)
      return ACD_SEL_BO_IMPORT_HOST_APP;
   if (sel == RDNA4N_SEL_BUFFER_COPY)
      return ACD_SEL_BUFFER_COPY_APP;
   return sel;
}

void
acd_kext_destroy(struct acd_kext *k)
{
   if (!k)
      return;
   seqno_page_detach(k);
   if (k->ops.close)
      k->ops.close(k->ctx);
   free(k);
}

int
acd_kext_open(struct acd_kext **out)
{
   const char *mock = getenv("RADV_DARWIN_MOCK");
   if (mock && mock[0] == '1')
      return acd_mock_open(out);
   return acd_kext_open_iokit(out);
}

uint64_t
acd_kext_now_ns(struct acd_kext *k)
{
   if (k->ops.now_ns)
      return k->ops.now_ns(k->ctx);
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Contract 1.1. */
int
acd_kr_to_errno(uint32_t sel, int kr_signed)
{
   const uint32_t kr = (uint32_t)kr_signed;
   switch (kr) {
   case ACD_KR_SUCCESS:
      return 0;
   case ACD_KR_BAD_ARGUMENT:
      return -EINVAL;
   case ACD_KR_NOT_FOUND:
      return -ENOENT;
   case ACD_KR_UNSUPPORTED:
      return sel == RDNA4N_SEL_BUFFER_COPY || sel == RDNA4N_SEL_BUFFER_COPY_APP || sel == RDNA4N_SEL_BUFFER_FILL ? -ENOSYS :
             sel == ACD_SEL_QUERY_TIMESTAMP || sel == ACD_SEL_UMQ_CREATE || sel == ACD_SEL_UMQ_DESTROY ||
                (sel >= ACD_SEL_SDMA_RING_ALLOC && sel <= ACD_SEL_SDMA_QUERY) ||
                (sel >= ACD_SEL_TIMELINE_CREATE && sel <= ACD_SEL_SUBMIT_TIMELINE) ||
                sel == ACD_SEL_IOACCEL_RES_IMPORT || sel == ACD_SEL_IOACCEL_RES_SYNC_STATE ? -ENOTSUP :
             sel == ACD_SEL_HELLO ? -ENODEV : -EINVAL;
   case ACD_KR_NO_MEMORY:
      return -ENOMEM;
   case ACD_KR_NO_RESOURCES:
      return sel == ACD_SEL_SDMA_RING_ALLOC ? -ENOSPC : -ENOMEM;
   case ACD_KR_NOT_READY:
      return -ENODEV;
   case ACD_KR_EXCLUSIVE_ACCESS:
      return -EBUSY;
   case ACD_KR_NOT_PRIVILEGED:
      if (sel == RDNA4N_SEL_BUFFER_COPY || sel == RDNA4N_SEL_BUFFER_COPY_APP || sel == RDNA4N_SEL_BUFFER_FILL)
         return -ENOSYS;
      return -EACCES;
   case ACD_KR_NOT_PERMITTED:
      return -EACCES;
   case ACD_KR_TIMEOUT:
      return -ETIME; /* RADV: DEVICE_LOST (the call that detected the hang) */
   case ACD_KR_ABORTED:
      return -ECANCELED; /* RADV: DEVICE_LOST (every later GPU call) */
   case ACD_KR_BUSY:
      return -EBUSY;
   default:
      break;
   }
   /* any mach/IPC error (kext gone): MACH_SEND_INVALID_DEST 0x10000003 and friends,
    * MACH_SEND_* 0x1000xxxx, MACH_RCV_* 0x1000{4,5}xxx, MIG_SERVER_DIED -300 */
   if ((kr & 0xffff0000u) == 0x10000000u || kr == 0xfffffed4u)
      return -ENODEV;
   fprintf(stderr, "radv-darwin: sel %u -> 0x%08x\n", sel, kr);
   return -EIO;
}

static inline void
acd_sfence(void)
{
#if defined(__x86_64__) || defined(__i386__)
   __builtin_ia32_sfence();
#else
   __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static inline void
acd_cpu_pause(void)
{
#if defined(__x86_64__) || defined(__i386__)
   __builtin_ia32_pause();
#elif defined(__aarch64__)
   __asm__ volatile("yield" ::: "memory");
#else
   sched_yield();
#endif
}

#define ACD_KEXT_SEQNO_FAST_POLL_NS        50000ull
#define ACD_KEXT_SEQNO_FAST_POLL_MAX_ITERS 2048u

static bool
trace_enabled(void)
{
   static int t = -1;
   if (t < 0) {
      const char *v = getenv("RADV_DARWIN_TRACE");
      t = v && v[0] == '1';
   }
   return t;
}

static int
kcall(struct acd_kext *k, uint32_t sel, const uint64_t *sin, uint32_t nsin, const void *stin,
      size_t stinsz, uint64_t *sout, uint32_t *nsout, void *stout, size_t *stoutsz)
{
   int kr = k->ops.call(k->ctx, sel, sin, nsin, stin, stinsz, sout, nsout, stout, stoutsz);
   const int r = acd_kr_to_errno(sel, kr);
   if (r && (sel == ACD_SEL_BO_IMPORT_HOST || sel == ACD_SEL_BO_IMPORT_HOST_APP))
      fprintf(stderr,
              "radv-darwin: host import failed pid=%ld sel=%u host=0x%llx size=%llu flags=0x%llx gpuVA=0x%llx "
              "IOReturn=0x%08x errno=%d\n",
              (long)getpid(), sel, (unsigned long long)sin[0], (unsigned long long)sin[1],
              (unsigned long long)sin[2], (unsigned long long)sin[3], (unsigned)kr, r);
   if (trace_enabled())
      fprintf(stderr, "radv-darwin: trace sel %u nsin %u stin %zu -> IOReturn 0x%08x errno %d\n", sel, nsin, stinsz,
              (unsigned)kr, r);
   return r;
}

/* ---- pure helpers ---- */

uint32_t
acd_canon_bits_ok(uint64_t va)
{
   uint64_t top = va >> 47; /* bits 63..47, 17 bits */
   return top == 0 || top == 0x1ffffull;
}

bool
acd_hello_vmid_ok(uint32_t vmid)
{
   /* 0 = unbound multi-session / legacy handshake; 8 = WindowServer; 9..15 = app sessions. */
   return vmid == 0u || (vmid >= 8u && vmid < 16u);
}

bool
acd_gb_addr_config_valid(uint32_t gb)
{
   if (gb == 0u || gb == 0xffffffffu)
      return false;
   /* ac_fill_tiling_info() asserts 256 << PIPE_INTERLEAVE_SIZE == AMD_MEMCHANNEL_INTERLEAVE_BYTES (256). */
   const unsigned num_pipes_log2 = gb & 7u;
   const unsigned pipe_interleave = (gb >> 3) & 7u;
   const unsigned num_pkrs_log2 = (gb >> 8) & 7u;
   return pipe_interleave == 0u && num_pipes_log2 <= 5u && num_pkrs_log2 <= 5u;
}

bool
acd_wait_expired(uint64_t abs_deadline_ns, uint64_t now_ns)
{
   return abs_deadline_ns != ACD_TIMEOUT_INFINITE && now_ns >= abs_deadline_ns;
}

/* Relative ns for the next WaitSeq call, clamped to [0, 2 s]. */
uint64_t
acd_wait_slice_ns(uint64_t abs_deadline_ns, uint64_t now_ns)
{
   if (abs_deadline_ns == ACD_TIMEOUT_INFINITE)
      return RDNA4N_WAIT_CAP_NS;
   if (now_ns >= abs_deadline_ns)
      return 0;
   uint64_t rem = abs_deadline_ns - now_ns;
   return rem > RDNA4N_WAIT_CAP_NS ? RDNA4N_WAIT_CAP_NS : rem;
}

uint32_t
acd_cs_split_count(uint32_t n_ibs)
{
   return (n_ibs + RDNA4N_MAX_IBS - 1) / RDNA4N_MAX_IBS;
}

/* ---- selectors ---- */

int
acd_kext_hello(struct acd_kext *k, struct acd_hello *out)
{
   /* First ask for the minor (ABI 1.1, flags bit 8); a v1.0 kernel refuses unknown flags with
    * BadArgument, which is the probe: retry plain. */
   for (int with_minor = 1; with_minor >= 0; with_minor--) {
      const uint64_t sin[2] = {RDNA4N_ABI_VERSION, with_minor ? RDNA4N_HELLO_F_MINOR : 0};
      uint64_t sout[4] = {0};
      uint32_t nout = 4;
      int r = kcall(k, ACD_SEL_HELLO, sin, 2, NULL, 0, sout, &nout, NULL, NULL);
      if (r == -EINVAL && with_minor)
         continue;
      if (r)
         return r;
      if (nout != 4)
         return -EIO;
      out->abi = (uint32_t)(sout[0] & 0xffff);
      out->minor = with_minor ? (uint32_t)(sout[0] >> 16) : 0;
      out->build = (uint32_t)sout[1];
      out->max_ibs = (uint32_t)sout[2];
      out->vmid = (uint32_t)sout[3];
      atomic_store(&k->abi_major, out->abi);
      atomic_store(&k->abi_minor, out->minor);
      return 0;
   }
   return -EINVAL;
}

bool
acd_max_bos_valid(uint32_t max_bos)
{
   return max_bos >= ACD_MIN_BOS && max_bos <= ACD_MAX_BOS_CAP;
}

uint32_t
acd_kext_max_bos(const struct acd_kext *k)
{
   if (!k)
      return RDNA4N_MAX_BOS;
   const uint32_t m = atomic_load(&k->max_bos);
   return m ? m : RDNA4N_MAX_BOS;
}

int
acd_kext_query_info(struct acd_kext *k, struct rdna4n_info *info)
{
   size_t sz = sizeof(*info);
   memset(info, 0, sizeof(*info));
   int r = kcall(k, ACD_SEL_QUERY_INFO, NULL, 0, NULL, 0, NULL, NULL, info, &sz);
   if (r)
      return r;
   if (sz != sizeof(*info))
      return -EIO;
   if (!acd_max_bos_valid(info->max_bos))
      return -EIO;
   uint32_t expected = 0u;
   if (!atomic_compare_exchange_strong(&k->max_bos, &expected, info->max_bos) &&
       expected != info->max_bos)
      return -EIO;
   if (atomic_load(&k->abi_major) == 0u && info->abi_version != 0u)
      atomic_store(&k->abi_major, info->abi_version);
   if (atomic_load(&k->abi_minor) == 0u && info->reserved[2] != 0u)
      atomic_store(&k->abi_minor, info->reserved[2]);
   atomic_store(&k->vm_prt_support, (info->flags & RDNA4N_CAP_VM_PRT) ? 1 : -1);
   atomic_store(&k->timestamp_support, (info->flags & RDNA4N_CAP_TIMESTAMP) ? 1 : -1);
   if ((info->flags & RDNA4N_CAP_SEQNO_RO_PAGE) != 0u)
      seqno_page_try_attach(k);
   return 0;
}

int
acd_kext_query_chip_info(struct acd_kext *k, struct acd_chip_info *chip)
{
   uint64_t words[RDNA4N_CHIP_INFO_WORDS] = {0};
   uint32_t count = RDNA4N_CHIP_INFO_WORDS;
   struct rdna4n_info info = {0};
   size_t size = sizeof(info);
   int r = kcall(k, ACD_SEL_QUERY_INFO, NULL, 0, NULL, 0, words, &count, &info, &size);
   if (r)
      return r;
   if (count != RDNA4N_CHIP_INFO_WORDS || size != sizeof(info) ||
       info.abi_version != RDNA4N_ABI_VERSION || !(info.flags & RDNA4N_CAP_CHIP_INFO) ||
       !words[0] || words[0] > UINT16_MAX || words[1] > UINT8_MAX || !words[2] ||
       words[2] > 64u || !words[3] ||
       info.vram_vis_total > words[3] || info.vram_hi_total > words[3] - info.vram_vis_total)
      return -EIO;
   unsigned mask_cus = 0;
   for (unsigned se = 0; se < 4; ++se)
      mask_cus += (unsigned)__builtin_popcountll(words[4 + se]);
   /* Accept either exact per-SE fuse masks (mask_cus == words[2]) or zero masks
    * (mask_cus == 0) so acd_apply_chip_info can synthesize a balanced CU bitmap. */
   if (mask_cus != 0u && mask_cus != words[2])
      return -EIO;
   *chip = (struct acd_chip_info){.device_id = (uint32_t)words[0], .pci_rev = (uint32_t)words[1],
                                  .cu_count = (uint32_t)words[2], .vram_bytes = words[3]};
   memcpy(chip->se_masks, words + 4, sizeof(chip->se_masks));
   return 0;
}

int
acd_apply_chip_info(struct drm_amdgpu_info_device *dev, const struct acd_chip_info *chip,
                    uint32_t gb_addr_config)
{
   if (!dev || !chip || !chip->device_id || chip->device_id > UINT16_MAX ||
       chip->pci_rev > UINT8_MAX || !chip->cu_count)
      return -EINVAL;

   const unsigned max_se = dev->num_shader_engines;
   const unsigned max_sa = dev->num_shader_arrays_per_engine;
   const unsigned max_rb = dev->num_rb_pipes;
   if (!max_se || max_se > 4u || !max_sa || max_sa > 2u || !max_rb || max_rb > 32u ||
       (max_rb % (max_se * max_sa)) != 0u)
      return -EINVAL;

   unsigned cu_sum = 0;
   for (unsigned se = 0; se < 4u; ++se) {
      if (se >= max_se && chip->se_masks[se])
         return -EINVAL;
      cu_sum += (unsigned)__builtin_popcountll(chip->se_masks[se]);
   }

   uint32_t eff_cu_bitmap[4][2] = {{0}};
   if (cu_sum == 0u) {
      /* Harvested SKUs without per-SE fuse masks distribute CUs round-robin across
       * all active max_se * max_sa SAs so trailing SE/SA RBs are not erroneously zeroed. */
      const uint32_t total_sa = max_se * max_sa;
      const uint32_t max_per_sa = 8u;
      if (chip->cu_count > total_sa * max_per_sa)
         return -EINVAL;
      const uint32_t base = chip->cu_count / total_sa;
      const uint32_t extra = chip->cu_count % total_sa;
      uint32_t sa_idx = 0u;
      for (unsigned se = 0; se < max_se; ++se) {
         for (unsigned sa = 0; sa < max_sa; ++sa) {
            uint32_t take = base + (sa_idx < extra ? 1u : 0u);
            eff_cu_bitmap[se][sa] = take ? ((1u << take) - 1u) : 0u;
            sa_idx++;
         }
      }
   } else {
      if (cu_sum != chip->cu_count)
         return -EINVAL;
      for (unsigned se = 0; se < 4u; ++se) {
         eff_cu_bitmap[se][0] = (uint32_t)chip->se_masks[se];
         eff_cu_bitmap[se][1] = (uint32_t)(chip->se_masks[se] >> 32);
      }
   }

   const unsigned rbs_per_se = max_rb / max_se;
   const unsigned rbs_per_sa = rbs_per_se / max_sa;
   const uint32_t sa_rb_bits = (1u << rbs_per_sa) - 1u;

   uint32_t rb_mask = 0;
   unsigned active_ses = 0;
   unsigned active_sas = 0;
   for (unsigned se = 0; se < max_se; ++se) {
      bool se_active = false;
      for (unsigned sa = 0; sa < max_sa; ++sa) {
         if (eff_cu_bitmap[se][sa]) {
            se_active = true;
            active_sas++;
            rb_mask |= sa_rb_bits << ((se * max_sa + sa) * rbs_per_sa);
         }
      }
      if (se_active)
         active_ses++;
   }
   if (!rb_mask)
      return -EIO;

   /* If live GB_ADDR_CONFIG advertises fewer RBs/SE than the full die (e.g. 2 vs 4),
    * trim each active SA proportionally while preserving physical SA bit positions. */
   if (acd_gb_addr_config_valid(gb_addr_config)) {
      const unsigned gb_rb_per_se = 1u << ((gb_addr_config >> 26) & 3u);
      if (gb_rb_per_se < rbs_per_se && (gb_rb_per_se % max_sa) == 0u) {
         const unsigned active_rbs_per_sa = gb_rb_per_se / max_sa;
         const uint32_t trimmed_sa_bits = (1u << active_rbs_per_sa) - 1u;
         uint32_t trimmed = 0;
         for (unsigned se = 0; se < max_se; ++se) {
            for (unsigned sa = 0; sa < max_sa; ++sa) {
               if (eff_cu_bitmap[se][sa])
                  trimmed |= trimmed_sa_bits << ((se * max_sa + sa) * rbs_per_sa);
            }
         }
         rb_mask &= trimmed;
      }
   }

   dev->device_id = chip->device_id;
   dev->pci_rev = chip->pci_rev;
   dev->cu_active_number = chip->cu_count;
   memset(dev->cu_bitmap, 0, sizeof(dev->cu_bitmap));
   for (unsigned se = 0; se < 4u; ++se) {
      dev->cu_bitmap[se][0] = eff_cu_bitmap[se][0];
      dev->cu_bitmap[se][1] = eff_cu_bitmap[se][1];
   }

   const bool is_navi44 = (chip->device_id == 0x7590u);
   if (!is_navi44 && ((chip->device_id == 0x7550u && chip->pci_rev == 0xc2u) ||
                      (chip->vram_bytes > 0 && chip->vram_bytes <= (12ull << 30)))) {
      /* 192-bit Navi 48 SKU (RX 9070 GRE 12 GiB): 192-bit bus, 48 MiB MALL, 6 MiB GL2
       * (24/32 TCCs), 12 RBs. 3-SE (6 active SAs) and 4-SE/6-SA variants already derive
       * 12 RB bits from se_masks; only a 4-SE/8-SA variant trims 1 RB per SE (0x7777). */
      dev->vram_bit_width = 192u;
      dev->mall_size = UINT64_C(48) * 1024 * 1024;
      dev->tcc_disabled_mask = UINT64_C(0xff000000);
      dev->gl2c_cache_size = 6144u;
      if (active_ses == 4u && active_sas == 8u && __builtin_popcount(rb_mask) > 12)
         rb_mask &= 0x7777u;
   }

   dev->enabled_rb_pipes_mask = rb_mask;
   dev->enabled_rb_pipes_mask_hi = 0u;
   return 0;
}

int
acd_kext_query_video(struct acd_kext *k, struct rdna4n_video_info *info)
{
   if (!acd_kext_abi_at_least(k, 1u, 15u))
      return -EOPNOTSUPP;
   size_t size = sizeof(*info);
   memset(info, 0, size);
   int result = kcall(k, ACD_SEL_QUERY_VIDEO, NULL, 0, NULL, 0, NULL, NULL, info, &size);
   if (result)
      return result;
   if (size != sizeof(*info) || info->vcn_ip_version != 0x050000 ||
       !info->vcn_num_instances || info->vcn_num_instances > 2 || !info->vcn_fw_version ||
       !(info->vcn_flags & (RDNA4N_VIDEO_DECODE | RDNA4N_VIDEO_ENCODE)))
      return -EIO;
   return 0;
}

bool
acd_video_caps(const struct rdna4n_video_info *video, bool encode, struct drm_amdgpu_info_video_caps *caps)
{
   memset(caps, 0, sizeof(*caps));
   if (!video->vcn_num_instances || !(video->vcn_flags & (encode ? RDNA4N_VIDEO_ENCODE : RDNA4N_VIDEO_DECODE)))
      return false;
   static const struct {
      uint32_t codec, disable, width, height;
   } codecs[] = {
      {AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_MPEG4_AVC, RDNA4N_VIDEO_DISABLE_AVC, 4096, 4096},
      {AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_HEVC, RDNA4N_VIDEO_DISABLE_HEVC, 8192, 4352},
      {AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_VP9, RDNA4N_VIDEO_DISABLE_VP9, 8192, 4352},
      {AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_AV1, RDNA4N_VIDEO_DISABLE_AV1, 8192, 4352},
   };
   bool any = false;
   for (unsigned index = 0; index < sizeof(codecs) / sizeof(codecs[0]); index++) {
      const uint32_t codec = codecs[index].codec;
      if ((video->vcn_codec_disable_mask & codecs[index].disable) ||
          (encode && codec == AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_VP9))
         continue;
      struct drm_amdgpu_info_video_codec_info *cap = &caps->codec_info[codec];
      cap->valid = 1;
      any = true;
      cap->max_width = codecs[index].width;
      cap->max_height = codecs[index].height;
      if (encode && (codec == AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_MPEG4_AVC || codec == AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_HEVC)) {
         cap->max_width = 4096;
         cap->max_height = 2304;
      }
   }
   return any;
}

bool
acd_kext_has_timestamp(struct acd_kext *k)
{
   if (!k)
      return false;
   int support = atomic_load(&k->timestamp_support);
   if (!support) {
      struct rdna4n_info info;
      if (acd_kext_query_info(k, &info) != 0)
         return false;
      support = atomic_load(&k->timestamp_support);
   }
   return support > 0;
}

int
acd_kext_query_timestamp(struct acd_kext *k, uint64_t *ticks)
{
   if (!k || !ticks)
      return -EINVAL;
   if (!acd_kext_has_timestamp(k))
      return -ENOTSUP;
   uint64_t sout[1] = {0};
   uint32_t nout = 1;
   int r = kcall(k, ACD_SEL_QUERY_TIMESTAMP, NULL, 0, NULL, 0, sout, &nout, NULL, NULL);
   if (r)
      return r;
   if (nout != 1)
      return -EIO;
   *ticks = sout[0];
   return 0;
}

int
acd_kext_read_regs(struct acd_kext *k, uint32_t dword_offset, uint32_t count, uint32_t *vals)
{
   if (count < 1 || count > 16)
      return -EINVAL;
   const uint64_t sin[3] = {dword_offset, count, 0xFFFFFFFFull};
   size_t sz = count * sizeof(uint32_t);
   int r = kcall(k, ACD_SEL_READ_REGS, sin, 3, NULL, 0, NULL, NULL, vals, &sz);
   if (r)
      return r;
   return sz == count * sizeof(uint32_t) ? 0 : -EIO;
}

int
acd_kext_bo_create(struct acd_kext *k, const struct rdna4n_gem_create_in *in, struct acd_bo_created *out)
{
   uint64_t sout[4] = {0};
   uint32_t nout = 4;
   const uint32_t sel = acd_kext_select_app_selector(ACD_SEL_BO_CREATE, k->is_accel_route,
                                                     atomic_load(&k->abi_major), atomic_load(&k->abi_minor));
   int r = kcall(k, sel, NULL, 0, in, sizeof(*in), sout, &nout, NULL, NULL);
   if (r)
      return r;
   const uint32_t max_bos = acd_kext_max_bos(k);
   if (nout != 4 || sout[0] == 0 || sout[0] >= max_bos)
      return -EIO;
   out->handle = (uint32_t)sout[0];
   out->size = sout[1];
   out->domain = (uint32_t)sout[2];
   out->bits = (uint32_t)sout[3];
   return 0;
}

int
acd_kext_bo_free(struct acd_kext *k, uint32_t handle)
{
   const uint64_t sin[1] = {handle};
   acd_sfence();
   return kcall(k, ACD_SEL_BO_FREE, sin, 1, NULL, 0, NULL, NULL, NULL, NULL);
}

int
acd_kext_bo_import_host(struct acd_kext *k, void *host, uint64_t size, struct acd_bo_imported *out)
{
   /* [0] host va [1] size [2] flags 0 [3] GPU VA 0: no map at import (GemVa MAP does it, at the VA RADV's manager chose) */
   const uint64_t sin[4] = {(uint64_t)(uintptr_t)host, size, 0, 0};
   uint64_t sout[4] = {0};
   uint32_t nout = 4;
   acd_sfence();
   const uint32_t sel = acd_kext_select_app_selector(ACD_SEL_BO_IMPORT_HOST, k->is_accel_route,
                                                     atomic_load(&k->abi_major), atomic_load(&k->abi_minor));
   int r = kcall(k, sel, sin, 4, NULL, 0, sout, &nout, NULL, NULL);
   if (r)
      return r;
   const uint32_t max_bos = acd_kext_max_bos(k);
   if (nout != 4 || sout[0] == 0 || sout[0] >= max_bos)
      return -EIO;
   out->handle = (uint32_t)sout[0];
   out->size = sout[1];
   out->gpu_va = sout[2];
   out->bits = (uint32_t)sout[3];
   return 0;
}

int
acd_kext_bo_map(struct acd_kext *k, uint32_t handle, bool write_combine, void **addr, size_t *size)
{
   if (handle == RDNA4N_MEM_BAR2_DOORBELL_DENY)
      return -EACCES;
   int kr = k->ops.map(k->ctx, handle, write_combine, addr, size);
   /* the map path is not a selector: use sel 0xffffffff in the unknown-code log line */
   return acd_kr_to_errno(0xffffffffu, kr);
}

int
acd_kext_bo_unmap(struct acd_kext *k, uint32_t handle, void *addr)
{
   int kr = k->ops.unmap(k->ctx, handle, addr);
   return acd_kr_to_errno(0xffffffffu, kr);
}

static bool
acd_umq_create_out_valid(const struct rdna4n_umq_create_out *out)
{
   if (!out || out->status != 0u || out->queue_id == 0u)
      return false;
   /* BAR2 Page 0 is kernel-private and must never be accepted. */
   if (out->doorbell_page_index == 0u)
      return false;
   if (out->map_handle != RDNA4N_MEM_UMQ_DOORBELL_PAGE)
      return false;
   if (out->doorbell_bar2_byte_offset != (uint64_t)out->doorbell_page_index * 4096ull)
      return false;
   if (out->doorbell_in_page_offset >= 4096u || (out->doorbell_in_page_offset & 7u) != 0u)
      return false;
   if (out->doorbell_dword_offset !=
       out->doorbell_page_index * 1024u + (out->doorbell_in_page_offset >> 2))
      return false;
   return true;
}

int
acd_kext_umq_create(struct acd_kext *k, const struct rdna4n_umq_create_in *in, struct rdna4n_umq_create_out *out)
{
   if (!k || !in || !out)
      return -EINVAL;
   size_t sz = sizeof(*out);
   memset(out, 0, sizeof(*out));
   acd_sfence();
   int r = kcall(k, ACD_SEL_UMQ_CREATE, NULL, 0, in, sizeof(*in), NULL, NULL, out, &sz);
   if (r)
      return r;
   if (sz != sizeof(*out) || !acd_umq_create_out_valid(out)) {
      if (out->queue_id != 0u)
         (void)acd_kext_umq_destroy(k, out->queue_id);
      memset(out, 0, sizeof(*out));
      return -EIO;
   }
   return 0;
}

int
acd_kext_umq_destroy(struct acd_kext *k, uint32_t queue_id)
{
   if (!k || queue_id == 0u)
      return -EINVAL;
   const uint64_t sin[1] = {queue_id};
   acd_sfence();
   return kcall(k, ACD_SEL_UMQ_DESTROY, sin, 1, NULL, 0, NULL, NULL, NULL, NULL);
}

int
acd_kext_map_umq_doorbell(struct acd_kext *k, void **addr, size_t *size)
{
   if (!k || !addr || !size)
      return -EINVAL;
   *addr = NULL;
   *size = 0;
   void *a = NULL;
   size_t s = 0;
   int kr = k->ops.map(k->ctx, RDNA4N_MEM_UMQ_DOORBELL_PAGE, false, &a, &s);
   int r = acd_kr_to_errno(0xffffffffu, kr);
   if (r)
      return r;
   if (!a || s != 4096u) {
      if (a && k->ops.unmap)
         (void)k->ops.unmap(k->ctx, RDNA4N_MEM_UMQ_DOORBELL_PAGE, a);
      return -EIO;
   }
   *addr = a;
   *size = s;
   return 0;
}

int
acd_kext_unmap_umq_doorbell(struct acd_kext *k, void *addr)
{
   if (!k || !addr)
      return -EINVAL;
   int kr = k->ops.unmap(k->ctx, RDNA4N_MEM_UMQ_DOORBELL_PAGE, addr);
   return acd_kr_to_errno(0xffffffffu, kr);
}

/* ---- ABI 2.0+ kernel 64-bit timeline syncobjs (selectors 46..50, 53..54) ---- */

int
acd_kext_timeline_create(struct acd_kext *k, uint64_t initial_value, uint32_t flags, uint32_t *out_handle)
{
   if (!out_handle)
      return -EINVAL;
   *out_handle = 0u;
   if (!k)
      return -EINVAL;
   if (!acd_kext_abi_at_least(k, 2u, 0u))
      return -ENOSYS;
   const struct rdna4n_timeline_create_in in = {
      .initial_value = initial_value,
      .flags = flags,
      .reserved = 0u,
   };
   struct rdna4n_timeline_create_out out = {0};
   size_t sz = sizeof(out);
   int r = kcall(k, ACD_SEL_TIMELINE_CREATE, NULL, 0, &in, sizeof(in), NULL, NULL, &out, &sz);
   if (r)
      return r;
   if (sz != sizeof(out) || out.status != 0u || out.handle == 0u)
      return -EIO;
   *out_handle = out.handle;
   return 0;
}

int
acd_kext_timeline_destroy(struct acd_kext *k, uint32_t handle)
{
   if (!k || handle == 0u)
      return -EINVAL;
   const uint64_t sin[1] = {handle};
   return kcall(k, ACD_SEL_TIMELINE_DESTROY, sin, 1, NULL, 0, NULL, NULL, NULL, NULL);
}

int
acd_kext_timeline_query(struct acd_kext *k, uint32_t handle, uint64_t *out_value, uint64_t *out_flags)
{
   if (!k || handle == 0u || !out_value)
      return -EINVAL;
   const uint64_t sin[1] = {handle};
   uint64_t sout[2] = {0};
   uint32_t nout = 2;
   int r = kcall(k, ACD_SEL_TIMELINE_QUERY, sin, 1, NULL, 0, sout, &nout, NULL, NULL);
   if (r)
      return r;
   if (nout != 2)
      return -EIO;
   *out_value = sout[0];
   if (out_flags)
      *out_flags = sout[1];
   return 0;
}

int
acd_kext_timeline_signal(struct acd_kext *k, uint32_t handle, uint64_t value, uint64_t *out_new_value)
{
   if (!k || handle == 0u)
      return -EINVAL;
   const uint64_t sin[2] = {handle, value};
   uint64_t sout[1] = {0};
   uint32_t nout = 1;
   int r = kcall(k, ACD_SEL_TIMELINE_SIGNAL, sin, 2, NULL, 0, sout, &nout, NULL, NULL);
   if (r)
      return r;
   if (nout != 1)
      return -EIO;
   if (out_new_value)
      *out_new_value = sout[0];
   return 0;
}

int
acd_kext_timeline_wait(struct acd_kext *k, uint32_t handle, uint64_t target_value, uint64_t rel_ns,
                       bool *satisfied, uint64_t *current_value)
{
   if (!satisfied)
      return -EINVAL;
   *satisfied = false;
   if (!k || handle == 0u)
      return -EINVAL;
   if (rel_ns > RDNA4N_WAIT_CAP_NS)
      rel_ns = RDNA4N_WAIT_CAP_NS;
   const struct rdna4n_timeline_wait_in in = {
      .handle = handle,
      .flags = 0u,
      .target_value = target_value,
      .timeout_ns = rel_ns,
      .reserved = 0ull,
   };
   struct rdna4n_timeline_wait_out out = {0};
   size_t sz = sizeof(out);
   int r = kcall(k, ACD_SEL_TIMELINE_WAIT, NULL, 0, &in, sizeof(in), NULL, NULL, &out, &sz);
   if (r == -ETIME) {
      /* Normal wait timeout (device loss / poison returns -ECANCELED). */
      *satisfied = false;
      if (current_value && sz == sizeof(out))
         *current_value = out.current_value;
      return 0;
   }
   if (r)
      return r;
   if (sz != sizeof(out))
      return -EIO;
   *satisfied = out.satisfied != 0u;
   if (current_value)
      *current_value = out.current_value;
   return 0;
}

int
acd_kext_timeline_import(struct acd_kext *k, uint64_t export_token, uint32_t *out_handle, uint64_t *out_value)
{
   if (!out_handle)
      return -EINVAL;
   *out_handle = 0u;
   if (out_value)
      *out_value = 0ull;
   if (!k || export_token == 0ull)
      return -EINVAL;
   if (!acd_kext_abi_at_least(k, 2u, 0u))
      return -ENOSYS;
   const uint64_t sin[1] = {export_token};
   uint64_t sout[2] = {0};
   uint32_t nout = 2;
   int r = kcall(k, ACD_SEL_TIMELINE_IMPORT, sin, 1, NULL, 0, sout, &nout, NULL, NULL);
   if (r)
      return r;
   if (nout != 2 || sout[0] == 0ull || sout[0] > UINT32_MAX)
      return -EIO;
   *out_handle = (uint32_t)sout[0];
   if (out_value)
      *out_value = sout[1];
   return 0;
}

int
acd_kext_submit_timeline(struct acd_kext *k, uint32_t ctx_id, const struct rdna4n_cs_ib *ibs, uint32_t n_ibs,
                         bool has_fence, uint32_t fence_handle, uint32_t fence_offset,
                         const struct rdna4n_timeline_dep *waits, uint32_t n_waits,
                         const struct rdna4n_timeline_dep *signals, uint32_t n_signals,
                         uint64_t timeout_ns, struct rdna4n_cs_timeline_out *out)
{
   if (!k || !ibs || n_ibs == 0u || n_ibs > RDNA4N_MAX_IBS ||
       n_waits > RDNA4N_TIMELINE_MAX_DEPS || n_signals > RDNA4N_TIMELINE_MAX_DEPS ||
       (n_waits && !waits) || (n_signals && !signals) || !out)
      return -EINVAL;
   memset(out, 0, sizeof(*out));
   if (atomic_load(&k->submit_lost))
      return -ECANCELED;
   if (!acd_kext_abi_at_least(k, 2u, 0u))
      return -ENOSYS;

   uint8_t buf[sizeof(struct rdna4n_cs_timeline_in) +
               2u * RDNA4N_TIMELINE_MAX_DEPS * sizeof(struct rdna4n_timeline_dep) +
               RDNA4N_MAX_IBS * sizeof(struct rdna4n_cs_ib)];
   struct rdna4n_cs_timeline_in hdr = {
      .abi = RDNA4N_ABI_VERSION,
      .ctx_id = ctx_id,
      .num_ibs = n_ibs,
      .flags = has_fence ? RDNA4N_CS_HAS_FENCE : 0u,
      .fence_handle = has_fence ? fence_handle : 0u,
      .fence_offset = has_fence ? fence_offset : 0u,
      .num_waits = n_waits,
      .num_signals = n_signals,
      .timeout_ns = timeout_ns,
      .reserved = 0ull,
   };
   size_t off = 0;
   memcpy(buf + off, &hdr, sizeof(hdr));
   off += sizeof(hdr);
   if (n_waits) {
      const size_t wbytes = (size_t)n_waits * sizeof(*waits);
      memcpy(buf + off, waits, wbytes);
      off += wbytes;
   }
   if (n_signals) {
      const size_t sbytes = (size_t)n_signals * sizeof(*signals);
      memcpy(buf + off, signals, sbytes);
      off += sbytes;
   }
   for (uint32_t i = 0; i < n_ibs; i++) {
      struct rdna4n_cs_ib ib = ibs[i];
      if (ib.ip_type == AMDGPU_HW_IP_VCN_ENC)
         ib.ip_type = RDNA4N_HW_IP_VCN_UNIFIED;
      memcpy(buf + off, &ib, sizeof(ib));
      off += sizeof(ib);
   }

   size_t out_sz = sizeof(*out);
   acd_sfence();
   int r = kcall(k, ACD_SEL_SUBMIT_TIMELINE, NULL, 0, buf, off, NULL, NULL, out, &out_sz);
   if (r)
      return r;
   if (out_sz != sizeof(*out)) {
      acd_kext_abort_submissions(k);
      return -ECANCELED;
   }
   return 0;
}

#define ACD_VM_FLAGS_OK (RDNA4N_VM_DELAY_UPDATE | RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE | \
                         RDNA4N_VM_PAGE_EXECUTABLE | RDNA4N_VM_PAGE_PRT | RDNA4N_VM_MTYPE_MASK |        \
                         RDNA4N_VM_PAGE_NOALLOC)

static bool
acd_vm_flags_valid(uint32_t flags)
{
   return (flags & ~ACD_VM_FLAGS_OK) == 0 && ((flags & RDNA4N_VM_MTYPE_MASK) >> 5) <= 5u;
}

bool
acd_kext_has_vm_prt(struct acd_kext *k)
{
   if (!k)
      return false;
   int support = atomic_load(&k->vm_prt_support);
   if (!support) {
      struct rdna4n_info info;
      if (acd_kext_query_info(k, &info) != 0)
         return false;
      support = atomic_load(&k->vm_prt_support);
   }
   return support > 0;
}

int
acd_kext_translate_gem_va(const struct drm_amdgpu_gem_va *va, bool has_vm_prt,
                          struct rdna4n_gem_va *out)
{
   if (!va || !out)
      return -EINVAL;

   uint32_t op;
   switch (va->operation) {
   case AMDGPU_VA_OP_MAP:
      op = RDNA4N_VA_OP_MAP;
      break;
   case AMDGPU_VA_OP_UNMAP:
      op = RDNA4N_VA_OP_UNMAP;
      break;
   case AMDGPU_VA_OP_CLEAR:
      op = RDNA4N_VA_OP_CLEAR;
      break;
   case AMDGPU_VA_OP_REPLACE:
      op = RDNA4N_VA_OP_REPLACE;
      break;
   default:
      return -EINVAL;
   }

   const bool prt = (va->flags & AMDGPU_VM_PAGE_PRT) != 0;
   const bool sparse_op = (op == RDNA4N_VA_OP_CLEAR || op == RDNA4N_VA_OP_REPLACE || prt);
   if (sparse_op && !has_vm_prt)
      return -EOPNOTSUPP;

   if (op == RDNA4N_VA_OP_MAP || op == RDNA4N_VA_OP_REPLACE) {
      if (!acd_vm_flags_valid(va->flags))
         return -EINVAL;
      if (prt) {
         if (va->handle != 0 || va->offset_in_bo != 0)
            return -EINVAL;
      } else if (va->handle == 0) {
         return -EINVAL;
      }
   } else if (op == RDNA4N_VA_OP_CLEAR) {
      if (!acd_vm_flags_valid(va->flags))
         return -EINVAL;
      if ((prt && va->handle != 0) || va->offset_in_bo != 0)
         return -EINVAL;
   } else {
      /* UNMAP: non-PRT keeps legacy behavior (R/W/X flags ignored); PRT requires handle == 0 and offset == 0. */
      if (prt) {
         if (!acd_vm_flags_valid(va->flags) || va->handle != 0 || va->offset_in_bo != 0)
            return -EINVAL;
      } else if (va->handle == 0) {
         return -EINVAL;
      }
   }

   if (((va->va_address | va->offset_in_bo | va->map_size) & 4095ull) != 0 || va->map_size == 0)
      return -EINVAL;
   if (!acd_canon_bits_ok(va->va_address))
      return -EINVAL;
   const uint64_t stripped = va->va_address & ((1ull << 48) - 1);
   if (stripped < 0x10000ull || va->map_size > (1ull << 48) || stripped > (1ull << 48) - va->map_size)
      return -EINVAL;
   if ((stripped >> 47) != ((stripped + va->map_size - 1) >> 47))
      return -EINVAL;

   memset(out, 0, sizeof(*out));
   out->handle = prt ? 0u : va->handle;
   out->operation = op;
   out->flags = va->flags;
   out->va_address = va->va_address;
   out->offset_in_bo = va->offset_in_bo;
   out->map_size = va->map_size;
   /* vm_timeline_*, num_syncobj_handles and the input-fence pointer stay 0: Mesa
    * consumes them (MAP/UNMAP/CLEAR/REPLACE are synchronous in the kernel). */
   return 0;
}

int
acd_kext_gem_va(struct acd_kext *k, const struct drm_amdgpu_gem_va *va)
{
   if (!k || !va)
      return -EINVAL;
   const bool needs_prt = va->operation == AMDGPU_VA_OP_CLEAR || va->operation == AMDGPU_VA_OP_REPLACE ||
                          (va->flags & AMDGPU_VM_PAGE_PRT) != 0;
   const bool has_vm_prt = needs_prt ? acd_kext_has_vm_prt(k) : false;
   struct rdna4n_gem_va w;
   int r = acd_kext_translate_gem_va(va, has_vm_prt, &w);
   if (r)
      return r;
   acd_sfence();
   return kcall(k, ACD_SEL_GEM_VA, NULL, 0, &w, sizeof(w), NULL, NULL, NULL, NULL);
}

int
acd_kext_ctx(struct acd_kext *k, const struct rdna4n_ctx *in, struct rdna4n_ctx *out)
{
   size_t sz = sizeof(*out);
   memset(out, 0, sizeof(*out));
   int r = kcall(k, ACD_SEL_CTX, NULL, 0, in, sizeof(*in), NULL, NULL, out, &sz);
   if (r)
      return r;
   return sz == sizeof(*out) ? 0 : -EIO;
}

/* ---- CS ---- */

void
acd_cs_plan_fini(struct acd_cs_plan *plan)
{
   free(plan->ibs);
   free(plan->waits);
   free(plan->signals);
   memset(plan, 0, sizeof(*plan));
}

static int
plan_add_sync(struct acd_cs_sync **arr, uint32_t *n, uint32_t extra, const struct acd_cs_sync *items)
{
   struct acd_cs_sync *t = realloc(*arr, (*n + extra) * sizeof(**arr));
   if (!t)
      return -ENOMEM;
   *arr = t;
   memcpy(t + *n, items, extra * sizeof(*items));
   *n += extra;
   return 0;
}

static int
plan_parse_syncobj(struct acd_cs_sync **arr, uint32_t *n, const struct drm_amdgpu_cs_chunk *c, bool timeline)
{
   const size_t esz = timeline ? sizeof(struct drm_amdgpu_cs_chunk_syncobj) : sizeof(struct drm_amdgpu_cs_chunk_sem);
   const size_t bytes = (size_t)c->length_dw * 4;
   if (bytes % esz)
      return -EINVAL;
   const uint32_t count = (uint32_t)(bytes / esz);
   for (uint32_t i = 0; i < count; i++) {
      struct acd_cs_sync s;
      if (timeline) {
         const struct drm_amdgpu_cs_chunk_syncobj *e =
            (const struct drm_amdgpu_cs_chunk_syncobj *)(uintptr_t)c->chunk_data + i;
         s = (struct acd_cs_sync){.handle = e->handle, .point = e->point, .timeline = true};
      } else {
         const struct drm_amdgpu_cs_chunk_sem *e = (const struct drm_amdgpu_cs_chunk_sem *)(uintptr_t)c->chunk_data + i;
         s = (struct acd_cs_sync){.handle = e->handle, .point = 0, .timeline = false};
      }
      int r = plan_add_sync(arr, n, 1, &s);
      if (r)
         return r;
   }
   return 0;
}

int
acd_cs_plan_init(struct acd_cs_plan *plan, uint32_t ctx_id, uint32_t bo_list_handle, uint32_t num_chunks,
                 const uint64_t *chunks)
{
   memset(plan, 0, sizeof(*plan));
   plan->ctx_id = ctx_id;

   /* bo_list_handle must be 0 (RADV passes 0; the BO_HANDLES chunk is ignored: always-valid) */
   if (bo_list_handle != 0)
      return -EINVAL;

   uint32_t n_ib = 0;
   for (uint32_t i = 0; i < num_chunks; i++) {
      const struct drm_amdgpu_cs_chunk *c = (const struct drm_amdgpu_cs_chunk *)(uintptr_t)chunks[i];
      if (c->chunk_id == AMDGPU_CHUNK_ID_IB)
         n_ib++;
   }
   if (n_ib == 0)
      return -EINVAL;
   plan->ibs = calloc(n_ib, sizeof(*plan->ibs));
   if (!plan->ibs)
      return -ENOMEM;

   int r = 0;
   for (uint32_t i = 0; i < num_chunks && !r; i++) {
      const struct drm_amdgpu_cs_chunk *c = (const struct drm_amdgpu_cs_chunk *)(uintptr_t)chunks[i];
      switch (c->chunk_id) {
      case AMDGPU_CHUNK_ID_IB: {
         if (c->length_dw * 4 != sizeof(struct drm_amdgpu_cs_chunk_ib)) {
            r = -EINVAL;
            break;
         }
         const struct drm_amdgpu_cs_chunk_ib *ib = (const void *)(uintptr_t)c->chunk_data;
         plan->ibs[plan->n_ibs++] = (struct rdna4n_cs_ib){
            ._pad = 0,
            .flags = ib->flags,
            .va_start = ib->va_start,
            .ib_bytes = ib->ib_bytes,
            .ip_type = ib->ip_type,
            .ip_instance = ib->ip_instance,
            .ring = ib->ring,
         };
         break;
      }
      case AMDGPU_CHUNK_ID_FENCE: {
         if (plan->has_fence || c->length_dw * 4 != sizeof(struct drm_amdgpu_cs_chunk_fence)) {
            r = -EINVAL; /* at most one user fence per CS */
            break;
         }
         const struct drm_amdgpu_cs_chunk_fence *f = (const void *)(uintptr_t)c->chunk_data;
         plan->has_fence = true;
         plan->fence_handle = f->handle;
         plan->fence_offset = f->offset;
         break;
      }
      case AMDGPU_CHUNK_ID_DEPENDENCIES:
      case AMDGPU_CHUNK_ID_SCHEDULED_DEPENDENCIES:
      case AMDGPU_CHUNK_ID_BO_HANDLES:
         break; /* ignored: one ring, always-valid */
      case AMDGPU_CHUNK_ID_SYNCOBJ_IN:
         r = plan_parse_syncobj(&plan->waits, &plan->n_waits, c, false);
         break;
      case AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_WAIT:
         r = plan_parse_syncobj(&plan->waits, &plan->n_waits, c, true);
         break;
      case AMDGPU_CHUNK_ID_SYNCOBJ_OUT:
         r = plan_parse_syncobj(&plan->signals, &plan->n_signals, c, false);
         break;
      case AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_SIGNAL:
         r = plan_parse_syncobj(&plan->signals, &plan->n_signals, c, true);
         break;
      case AMDGPU_CHUNK_ID_CP_GFX_SHADOW:
      default:
         r = -EINVAL;
         break;
      }
   }
   if (r)
      acd_cs_plan_fini(plan);
   return r;
}

void
acd_kext_abort_submissions(struct acd_kext *k)
{
   atomic_store(&k->submit_lost, true);
}

static int
submit_ib_slice(struct acd_kext *k, uint32_t ctx_id, const struct rdna4n_cs_ib *ibs, uint32_t n_ibs,
                bool has_fence, uint32_t fence_handle, uint32_t fence_offset,
                uint64_t *last_seqno, bool *any_accepted)
{
   uint8_t buf[sizeof(struct rdna4n_cs_in) + RDNA4N_MAX_IBS * sizeof(struct rdna4n_cs_ib)];
   for (uint32_t off = 0; off < n_ibs; off += RDNA4N_MAX_IBS) {
      uint32_t n = n_ibs - off;
      if (n > RDNA4N_MAX_IBS)
         n = RDNA4N_MAX_IBS;
      const bool last = off + n == n_ibs;

      struct rdna4n_cs_in hdr;
      memset(&hdr, 0, sizeof(hdr));
      hdr.abi = RDNA4N_ABI_VERSION;
      hdr.ctx_id = ctx_id;
      hdr.num_ibs = n;
      if (last && has_fence) {
         hdr.flags = RDNA4N_CS_HAS_FENCE;
         hdr.fence_handle = fence_handle;
         hdr.fence_offset = fence_offset;
      }
      memcpy(buf, &hdr, sizeof(hdr));
      for (uint32_t index = 0; index < n; index++) {
         struct rdna4n_cs_ib ib = ibs[off + index];
         if (ib.ip_type == AMDGPU_HW_IP_VCN_ENC)
            ib.ip_type = RDNA4N_HW_IP_VCN_UNIFIED;
         memcpy(buf + sizeof(hdr) + index * sizeof(ib), &ib, sizeof(ib));
      }

      uint64_t sout[1] = {0};
      uint32_t nout = 1;
      acd_sfence();
      int r = kcall(k, ACD_SEL_SUBMIT, NULL, 0, buf, sizeof(hdr) + n * sizeof(struct rdna4n_cs_ib), sout, &nout,
                    NULL, NULL);
      if (r) {
         if (!*any_accepted)
            return r;
         acd_kext_abort_submissions(k);
         return -ECANCELED;
      }
      if (nout != 1) {
         acd_kext_abort_submissions(k);
         return -ECANCELED;
      }
      *any_accepted = true;
      *last_seqno = sout[0];
   }
   return 0;
}

int
acd_kext_sdma_query(struct acd_kext *k, struct rdna4n_sdma_query_out *out)
{
   if (!k || !out)
      return -EINVAL;
   struct rdna4n_sdma_query_out tmp;
   memset(&tmp, 0, sizeof(tmp));
   size_t stoutsz = sizeof(tmp);
   int r = kcall(k, ACD_SEL_SDMA_QUERY, NULL, 0, NULL, 0, NULL, NULL, &tmp, &stoutsz);
   if (r)
      return r;
   if (stoutsz != sizeof(tmp))
      return -EIO;
   *out = tmp;
   return 0;
}

int
acd_kext_sdma_ring_alloc(struct acd_kext *k, const struct rdna4n_sdma_ring_alloc_in *in,
                         struct rdna4n_sdma_ring_alloc_out *out)
{
   if (!k || !in || !out)
      return -EINVAL;
   struct rdna4n_sdma_ring_alloc_out tmp;
   memset(&tmp, 0, sizeof(tmp));
   size_t stoutsz = sizeof(tmp);
   int r = kcall(k, ACD_SEL_SDMA_RING_ALLOC, NULL, 0, in, sizeof(*in), NULL, NULL, &tmp, &stoutsz);
   if (r)
      return r;
   if (stoutsz != sizeof(tmp))
      return -EIO;
   *out = tmp;
   return 0;
}

int
acd_kext_sdma_ring_free(struct acd_kext *k, uint32_t slot_index)
{
   if (!k)
      return -EINVAL;
   const uint64_t sin[1] = {slot_index};
   return kcall(k, ACD_SEL_SDMA_RING_FREE, sin, 1u, NULL, 0, NULL, NULL, NULL, NULL);
}

int
acd_kext_sdma_submit(struct acd_kext *k, const struct acd_cs_plan *plan,
                     const uint64_t *wait_seqnos, uint32_t num_waits,
                     uint32_t slot_index, uint64_t *last_seqno)
{
   if (!k || !plan || !plan->ibs || plan->n_ibs == 0)
      return -EINVAL;
   if (num_waits > RDNA4N_SDMA_MAX_WAIT_DEPS || (num_waits > 0 && !wait_seqnos))
      return -EINVAL;
   if (atomic_load(&k->submit_lost))
      return -ECANCELED;

   for (uint32_t i = 0; i < plan->n_ibs; i++) {
      if (plan->ibs[i].ib_bytes == 0 || (plan->ibs[i].ib_bytes & 3u) != 0)
         return -EINVAL;
   }

   struct {
      struct rdna4n_sdma_submit_in hdr;
      struct rdna4n_cs_ib ibs[RDNA4N_MAX_IBS];
   } pkt;

   bool any_accepted = false;
   uint64_t last_seq = 0;
   uint32_t pos = 0;
   while (pos < plan->n_ibs) {
      const uint32_t chunk = (plan->n_ibs - pos > RDNA4N_MAX_IBS) ? RDNA4N_MAX_IBS : (plan->n_ibs - pos);
      const bool is_first = (pos == 0);
      const bool is_last = (pos + chunk == plan->n_ibs);

      memset(&pkt.hdr, 0, sizeof(pkt.hdr));
      pkt.hdr.abi = RDNA4N_ABI_VERSION;
      pkt.hdr.ctx_id = plan->ctx_id;
      pkt.hdr.slot_index = slot_index;
      pkt.hdr.num_ibs = chunk;
      pkt.hdr.flags = RDNA4N_SDMA_SUBMIT_F_GCR_SYNC;
      if (is_first && num_waits > 0) {
         pkt.hdr.num_waits = num_waits;
         memcpy(pkt.hdr.wait_seqnos, wait_seqnos, num_waits * sizeof(uint64_t));
      }
      if (is_last && plan->has_fence) {
         pkt.hdr.flags |= RDNA4N_SDMA_SUBMIT_F_HAS_FENCE;
         pkt.hdr.fence_handle = plan->fence_handle;
         pkt.hdr.fence_offset = plan->fence_offset;
      }

      for (uint32_t i = 0; i < chunk; i++) {
         pkt.ibs[i] = plan->ibs[pos + i];
         pkt.ibs[i].ip_type = RDNA4N_HW_IP_SDMA;
      }

      const size_t stinsz = sizeof(struct rdna4n_sdma_submit_in) + chunk * sizeof(struct rdna4n_cs_ib);
      struct rdna4n_sdma_submit_out out;
      memset(&out, 0, sizeof(out));
      size_t stoutsz = sizeof(out);

      acd_sfence();
      int r = kcall(k, ACD_SEL_SDMA_SUBMIT, NULL, 0, &pkt, stinsz, NULL, NULL, &out, &stoutsz);
      if (r) {
         if (any_accepted) {
            if (last_seqno)
               *last_seqno = last_seq;
            acd_kext_abort_submissions(k);
            return -ECANCELED;
         }
         return r;
      }
      if (stoutsz != sizeof(out) || out.seqno == 0 || (out.seqno & RDNA4N_SEQ_RING_SDMA) == 0) {
         any_accepted = true;
         if (last_seqno)
            *last_seqno = last_seq;
         acd_kext_abort_submissions(k);
         return -ECANCELED;
      }

      any_accepted = true;
      last_seq = out.seqno;
      slot_index = out.slot_index;
      pos += chunk;
   }

   if (last_seqno)
      *last_seqno = last_seq;
   return 0;
}

int
acd_kext_submit_ex(struct acd_kext *k, const struct acd_cs_plan *plan, uint64_t *last_seqno,
                   uint64_t *aux_seqno)
{
   *last_seqno = 0;
   if (aux_seqno)
      *aux_seqno = 0;
   if (atomic_load(&k->submit_lost))
      return -ECANCELED;

   if (plan->n_ibs == 0)
      return -EINVAL;

   uint32_t n_comp = 0, n_gfx = 0, n_video = 0, n_sdma = 0;
   for (uint32_t i = 0; i < plan->n_ibs; i++) {
      if (plan->ibs[i].ip_type == AMDGPU_HW_IP_COMPUTE)
         n_comp++;
      else if (plan->ibs[i].ip_type == AMDGPU_HW_IP_GFX)
         n_gfx++;
      else if (plan->ibs[i].ip_type == AMDGPU_HW_IP_VCN_ENC)
         n_video++;
      else if (plan->ibs[i].ip_type == AMDGPU_HW_IP_DMA || plan->ibs[i].ip_type == RDNA4N_HW_IP_SDMA)
         n_sdma++;
      else
         return -EOPNOTSUPP;
   }
   if (n_sdma && n_sdma != plan->n_ibs)
      return -EINVAL;
   if (n_sdma)
      return acd_kext_sdma_submit(k, plan, NULL, 0u, RDNA4N_SDMA_SLOT_ANY, last_seqno);
   if (n_video && (n_video != plan->n_ibs || plan->has_fence || !acd_kext_abi_at_least(k, 1u, 15u)))
      return -EOPNOTSUPP;
   bool any_accepted = false;
   if (n_comp == 0 || n_gfx == 0) {
      return submit_ib_slice(k, plan->ctx_id, plan->ibs, plan->n_ibs,
                             plan->has_fence, plan->fence_handle, plan->fence_offset,
                             last_seqno, &any_accepted);
   }

   /* Gang submission (e.g. RADV Task+Mesh): launch ACE follower IBs on KCQ, then immediately launch
    * GFX leader IBs on the GFX ring so both engines execute concurrently; report both seqnos so
    * callers track compute retirement alongside the GFX leader. */
   struct rdna4n_cs_ib *comp_ibs = malloc((size_t)n_comp * sizeof(*comp_ibs));
   struct rdna4n_cs_ib *gfx_ibs = malloc((size_t)n_gfx * sizeof(*gfx_ibs));
   if (!comp_ibs || !gfx_ibs) {
      free(comp_ibs);
      free(gfx_ibs);
      return -ENOMEM;
   }
   uint32_t ci = 0, gi = 0;
   for (uint32_t i = 0; i < plan->n_ibs; i++) {
      if (plan->ibs[i].ip_type == AMDGPU_HW_IP_COMPUTE)
         comp_ibs[ci++] = plan->ibs[i];
      else
         gfx_ibs[gi++] = plan->ibs[i];
   }
   uint64_t comp_seq = 0;
   int r = submit_ib_slice(k, plan->ctx_id, comp_ibs, n_comp, false, 0, 0, &comp_seq, &any_accepted);
   if (aux_seqno)
      *aux_seqno = comp_seq;
   if (!r)
      r = submit_ib_slice(k, plan->ctx_id, gfx_ibs, n_gfx,
                          plan->has_fence, plan->fence_handle, plan->fence_offset,
                          last_seqno, &any_accepted);
   free(comp_ibs);
   free(gfx_ibs);
   return r;
}

int
acd_kext_submit(struct acd_kext *k, const struct acd_cs_plan *plan, uint64_t *last_seqno)
{
   return acd_kext_submit_ex(k, plan, last_seqno, NULL);
}

int
acd_kext_buffer_op(struct acd_kext *k, const struct rdna4n_buffer_op *op, bool fill, uint64_t *seq)
{
   if (!seq)
      return -EINVAL;
   *seq = 0;
   if (!k || !op || !op->dst_handle || op->flags || op->reserved || !op->length ||
       op->length > RDNA4N_BUFFER_MAX_BYTES || ((op->src_offset | op->dst_offset | op->length) & 3) ||
       op->dst_offset > UINT64_MAX - op->length || op->src_offset > UINT64_MAX - op->length)
      return -EINVAL;
   if (fill ? (op->src_handle || op->src_offset) : (!op->src_handle || op->pattern))
      return -EINVAL;
   if (!fill && op->src_handle == op->dst_handle &&
       op->src_offset < op->dst_offset + op->length && op->dst_offset < op->src_offset + op->length)
      return -EINVAL;
   if (atomic_load(&k->submit_lost))
      return -ECANCELED;
   int support = atomic_load(&k->buffer_support);
   if (!support) {
      struct rdna4n_info info;
      int r = acd_kext_query_info(k, &info);
      if (r)
         return r;
      support = info.flags & RDNA4N_INFO_BUFFER_OPS ? 1 : -1;
      atomic_store(&k->buffer_support, support);
   }
   if (support < 0)
      return -ENOSYS;
   uint64_t out = 0;
   uint32_t nout = 1;
   acd_sfence();
   const uint32_t sel = fill ? RDNA4N_SEL_BUFFER_FILL
                             : acd_kext_select_app_selector(RDNA4N_SEL_BUFFER_COPY, k->is_accel_route,
                                                            atomic_load(&k->abi_major), atomic_load(&k->abi_minor));
   int r = kcall(k, sel, NULL, 0, op, sizeof(*op), &out, &nout, NULL, NULL);
   if (r)
      return r;
   if (nout != 1 || !out) {
      acd_kext_abort_submissions(k);
      return -ECANCELED;
   }
   *seq = out;
   return 0;
}

int
acd_kext_buffer_wait(struct acd_kext *k, uint64_t seq, uint64_t timeout_ns, bool *busy)
{
   if (!busy)
      return -EINVAL;
   *busy = true;
   if (!k || !seq)
      return -EINVAL;
   if (atomic_load(&k->submit_lost))
      return -ECANCELED;
   struct acd_wait_status status = {0};
   int r = acd_kext_wait_seq(k, seq, timeout_ns, busy, &status);
   if (r)
      return r;
   if (status.emitted < seq || status.retired > status.emitted || (!*busy && status.retired < seq)) {
      *busy = true;
      acd_kext_abort_submissions(k);
      return -ECANCELED;
   }
   return 0;
}

int
acd_kext_wait_seq(struct acd_kext *k, uint64_t seq, uint64_t rel_ns, bool *busy, struct acd_wait_status *st)
{
   const uint32_t ring = acd_kext_seq_to_ring(seq);
   const struct rdna4n_session_seqno_page *page = atomic_load_explicit(&k->seqno_page, memory_order_acquire);
   if (page) {
      const uint32_t pflags = __atomic_load_n(&page->flags, __ATOMIC_ACQUIRE);
      if ((pflags & (RDNA4N_SEQNO_PAGE_F_HUNG | RDNA4N_SEQNO_PAGE_F_POISONED)) != 0u)
         return -ECANCELED;
   }
   if (seq != RDNA4N_SEQ_LAST) {
      const uint64_t raw = acd_kext_seq_raw(seq);
      uint64_t cached = atomic_load_explicit(&k->retired_seqno[ring], memory_order_acquire);
      if (page) {
         const uint64_t live = seqno_page_read_ring(page, ring);
         if (live > cached) {
            acd_kext_observe_retired(k, ring, live);
            cached = live;
         }
      }
      if (raw != 0 && raw <= cached) {
         *busy = false;
         if (st) {
            const uint64_t tag = acd_kext_ring_seq_tag(ring);
            st->retired = tag | cached;
            st->emitted = tag | cached;
         }
         return 0;
      }
      if (page && raw != 0 && rel_ns > 0ull) {
         const uint64_t fast_cap = rel_ns < ACD_KEXT_SEQNO_FAST_POLL_NS ? rel_ns : ACD_KEXT_SEQNO_FAST_POLL_NS;
         const uint64_t start = acd_kext_now_ns(k);
         uint64_t elapsed = 0ull;
         for (unsigned iter = 0; iter < ACD_KEXT_SEQNO_FAST_POLL_MAX_ITERS; iter++) {
            const uint32_t pflags = __atomic_load_n(&page->flags, __ATOMIC_ACQUIRE);
            if ((pflags & (RDNA4N_SEQNO_PAGE_F_HUNG | RDNA4N_SEQNO_PAGE_F_POISONED)) != 0u)
               return -ECANCELED;
            const uint64_t live = seqno_page_read_ring(page, ring);
            if (live > cached) {
               acd_kext_observe_retired(k, ring, live);
               cached = live;
            }
            if (raw <= cached) {
               *busy = false;
               if (st) {
                  const uint64_t tag = acd_kext_ring_seq_tag(ring);
                  st->retired = tag | cached;
                  st->emitted = tag | cached;
               }
               return 0;
            }
            if ((iter & 15u) == 15u) {
               const uint64_t now = acd_kext_now_ns(k);
               elapsed = now >= start ? (now - start) : 0ull;
               if (elapsed >= fast_cap)
                  break;
            }
            acd_cpu_pause();
         }
         rel_ns = elapsed < rel_ns ? (rel_ns - elapsed) : 0ull;
      }
   }
   if (rel_ns > RDNA4N_WAIT_CAP_NS)
      rel_ns = RDNA4N_WAIT_CAP_NS;
   const uint64_t sin[3] = {seq, rel_ns, 0};
   uint64_t sout[3] = {0};
   uint32_t nout = 3;
   int r = kcall(k, ACD_SEL_WAIT_SEQ, sin, 3, NULL, 0, sout, &nout, NULL, NULL);
   if (r)
      return r;
   if (nout != 3)
      return -EIO;
   acd_kext_observe_retired(k, ring, acd_kext_seq_raw(sout[1]));
   *busy = sout[0] != 0;
   if (st) {
      st->retired = sout[1];
      st->emitted = sout[2];
   }
   return 0;
}

int
acd_kext_wait_deadline(struct acd_kext *k, uint64_t seq, uint64_t abs_deadline_ns, bool *busy)
{
   for (;;) {
      const uint64_t slice = acd_wait_slice_ns(abs_deadline_ns, acd_kext_now_ns(k));
      int r = acd_kext_wait_seq(k, seq, slice, busy, NULL);
      if (r)
         return r;
      if (!*busy)
         return 0;
      if (acd_wait_expired(abs_deadline_ns, acd_kext_now_ns(k))) {
         *busy = true;
         return 0;
      }
   }
}

/* ---- ABI 1.11 (RDNA4 M6 Stage 1b): the instance-2 scanout selectors, passed through ---- */

int
acd_kext_call(struct acd_kext *k, uint32_t sel, const uint64_t *sin, uint32_t nsin, const void *stin, size_t stinsz,
              uint64_t *sout, uint32_t *nsout, void *stout, size_t *stoutsz)
{
   if (!k)
      return -EINVAL;
   const bool ok = sel == ACD_SEL_HELLO ||
                   sel == ACD_SEL_QUERY_INFO ||
                   sel == ACD_SEL_SCAN_REGISTER ||
                   (sel >= ACD_SEL_SCANX_ACQUIRE && sel <= ACD_SEL_SCANX_RELEASE) ||
                   (sel >= ACD_SEL_TIMELINE_CREATE && sel <= ACD_SEL_TIMELINE_WAIT) ||
                   sel == ACD_SEL_TIMELINE_EXPORT ||
                   sel == ACD_SEL_TIMELINE_IMPORT ||
                   sel == ACD_SEL_UMQ_CREATE ||
                   sel == ACD_SEL_UMQ_DESTROY ||
                   sel == ACD_SEL_IOACCEL_RES_IMPORT ||
                   sel == ACD_SEL_IOACCEL_RES_SYNC_STATE;
   if (!ok)
      return -EPERM;
   if (sel == ACD_SEL_SCAN_REGISTER || sel == ACD_SEL_SCANX_REGISTER || sel == ACD_SEL_SCANX_PRESENT ||
       sel == ACD_SEL_UMQ_CREATE || sel == ACD_SEL_UMQ_DESTROY ||
       sel == ACD_SEL_IOACCEL_RES_IMPORT || sel == ACD_SEL_IOACCEL_RES_SYNC_STATE)
      acd_sfence(); /* CPU-written (WC) pixels / metadata must be visible before flip, UMQ, or SDMA sync */
   return kcall(k, sel, sin, nsin, stin, stinsz, sout, nsout, stout, stoutsz);
}

int
acd_kext_get_conn(const struct acd_kext *k, uint32_t *out_conn)
{
   if (!out_conn)
      return -EINVAL;
   *out_conn = 0u;
   if (!k)
      return -EINVAL;
   if (!k->ops.get_conn)
      return -ENOSYS;
   const uint32_t conn = k->ops.get_conn(k->ctx);
   if (conn == 0u)
      return -ENODEV;
   *out_conn = conn;
   return 0;
}

/* ---- ABI 1.1 scanout ---- */

int
acd_kext_scan_query(struct acd_kext *k, struct rdna4n_scan_query *q)
{
   size_t sz = sizeof(*q);
   memset(q, 0, sizeof(*q));
   int r = kcall(k, ACD_SEL_SCAN_QUERY, NULL, 0, NULL, 0, NULL, NULL, q, &sz);
   return r ? r : (sz == sizeof(*q) ? 0 : -EIO);
}

int
acd_kext_scan_acquire(struct acd_kext *k, uint64_t *console_mc, uint64_t *frame_count)
{
   const uint64_t sin[1] = {0};
   uint64_t sout[2] = {0};
   uint32_t nout = 2;
   int r = kcall(k, ACD_SEL_SCAN_ACQUIRE, sin, 1, NULL, 0, sout, &nout, NULL, NULL);
   if (r)
      return r;
   *console_mc = sout[0];
   *frame_count = sout[1];
   return nout == 2 ? 0 : -EIO;
}

int
acd_kext_scan_register(struct acd_kext *k, const struct rdna4n_scan_reg *reg, uint32_t *slot, uint64_t *mc)
{
   uint64_t sout[2] = {0};
   uint32_t nout = 2;
   acd_sfence();
   int r = kcall(k, ACD_SEL_SCAN_REGISTER, NULL, 0, reg, sizeof(*reg), sout, &nout, NULL, NULL);
   if (r)
      return r;
   *slot = (uint32_t)sout[0];
   *mc = sout[1];
   return nout == 2 ? 0 : -EIO;
}

int
acd_kext_scan_present(struct acd_kext *k, uint32_t slot, uint64_t out[3])
{
   const uint64_t sin[2] = {slot, 0};
   uint32_t nout = 3;
   acd_sfence(); /* CPU-written (WC) scanout pixels must be visible before the flip */
   int r = kcall(k, ACD_SEL_SCAN_PRESENT, sin, 2, NULL, 0, out, &nout, NULL, NULL);
   return r ? r : (nout == 3 ? 0 : -EIO);
}

int
acd_kext_scan_status(struct acd_kext *k, struct rdna4n_scan_status *st)
{
   size_t sz = sizeof(*st);
   memset(st, 0, sizeof(*st));
   int r = kcall(k, ACD_SEL_SCAN_STATUS, NULL, 0, NULL, 0, NULL, NULL, st, &sz);
   return r ? r : (sz == sizeof(*st) ? 0 : -EIO);
}

int
acd_kext_scan_release(struct acd_kext *k, uint64_t out[2])
{
   uint32_t nout = 2;
   int r = kcall(k, ACD_SEL_SCAN_RELEASE, NULL, 0, NULL, 0, out, &nout, NULL, NULL);
   return r ? r : (nout == 2 ? 0 : -EIO);
}
