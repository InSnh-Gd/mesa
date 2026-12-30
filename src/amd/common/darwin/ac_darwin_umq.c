/*
 * SPDX-License-Identifier: MIT
 *
 * GFX12 MES 12.1 User-Mode Queue (UMQ) direct ring submission for RADV on macOS.
 */

#include "ac_darwin_umq.h"

#include "ac_darwin_sleep.h"

#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define ACD_UMQ_HANG_PROBE_NS       500000000ull
#define ACD_UMQ_TEARDOWN_NS         500000000ull
#define ACD_UMQ_FAST_POLL_NS        50000ull
#define ACD_UMQ_FAST_POLL_MAX_ITERS 2048u
#define ACD_UMQ_RING_HEADROOM       16u
/* All UMQ BOs (ring, ctrl, EOP) require EXECUTABLE for GFX12 UTCL2 CP/MEC fetch. */
#define ACD_UMQ_VM_FLAGS (AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE | \
                          AMDGPU_VM_PAGE_EXECUTABLE | AMDGPU_VM_MTYPE_UC)

static inline void
umq_mfence(void)
{
#if defined(__x86_64__) || defined(__i386__)
   __builtin_ia32_mfence();
#else
   __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static inline void
umq_cpu_pause(void)
{
#if defined(__x86_64__) || defined(__i386__)
   __builtin_ia32_pause();
#elif defined(__aarch64__)
   __asm__ volatile("yield" ::: "memory");
#else
   sched_yield();
#endif
}

static inline uint64_t
umq_seq_tag(uint32_t queue_type)
{
   return ACD_SEQ_RING_UMQ | (queue_type == RDNA4N_UMQ_TYPE_COMPUTE ? RDNA4N_SEQ_RING_COMPUTE : 0ull);
}

static inline uint64_t
umq_seq_raw(uint64_t seq)
{
   return seq & ~(ACD_SEQ_RING_UMQ | RDNA4N_SEQ_RING_COMPUTE | RDNA4N_SEQ_RING_VCN);
}

bool
acd_umq_env_enabled(void)
{
   const char *no_umq = getenv("GARNET_NO_UMQ");
   if (no_umq && no_umq[0] == '1' && no_umq[1] == '\0')
      return false;
   const char *umq = getenv("GARNET_UMQ");
   if (umq && umq[0] == '0' && umq[1] == '\0')
      return false;
   return true;
}

bool
acd_umq_should_enable(uint32_t info_flags)
{
   return (info_flags & RDNA4N_CAP_MES_UMQ) != 0u && acd_umq_env_enabled();
}

bool
acd_umq_l2_coherence_opt_enabled(void)
{
   const char *v = getenv("GARNET_UMQ_L2_COHERENCE_OPT");
   if (v && v[0] == '0' && v[1] == '\0')
      return false;
   return true;
}

bool
acd_umq_gem_va_needs_gl2_dirty(uint32_t operation, uint64_t vm_flags,
                               bool bo_has_cpu_map, bool bo_is_userptr)
{
   (void)bo_has_cpu_map;
   (void)bo_is_userptr;
   if (operation != AMDGPU_VA_OP_MAP)
      return true;
   if ((vm_flags & AMDGPU_VM_PAGE_PRT) != 0ull)
      return true;
   if ((vm_flags & AMDGPU_VM_MTYPE_MASK) == AMDGPU_VM_MTYPE_UC)
      return false;
   /* SDMA pageon/clear writes VRAM bypassing GFX12 GL2 before the first GPU
    * use; mark GL2 dirty on every non-UC VA map so stale lines are invalidated. */
   return true;
}

static void
umq_note_retired(struct acd_umq_queue *q, uint64_t raw_val)
{
   uint64_t cur = __atomic_load_n(&q->last_retired, __ATOMIC_RELAXED);
   while (raw_val > cur &&
          !__atomic_compare_exchange_n(&q->last_retired, &cur, raw_val, false,
                                       __ATOMIC_RELEASE, __ATOMIC_RELAXED))
      ;
}

static uint32_t
emit_release_mem64(uint32_t *out, uint64_t addr_va, uint64_t val)
{
   out[0] = ACD_PM4_RELEASE_MEM;
   out[1] = ACD_PM4_RM_DW1;
   out[2] = ACD_PM4_RM_DW2_64;
   out[3] = (uint32_t)(addr_va & 0xFFFFFFF8ull);
   out[4] = (uint32_t)(addr_va >> 32);
   out[5] = (uint32_t)(val & 0xFFFFFFFFull);
   out[6] = (uint32_t)(val >> 32);
   out[7] = 0u;
   return 8u;
}

uint32_t
acd_umq_build_submit_dwords_ex(uint32_t *out, uint32_t cap, uint32_t queue_type,
                               const struct rdna4n_cs_ib *ibs, uint32_t n_ibs,
                               bool has_user_fence, uint64_t user_fence_va, uint64_t user_fence_val,
                               uint64_t seq_fence_va, uint64_t seq_fence_val, uint32_t submit_flags)
{
   if (!out || !ibs || n_ibs == 0u || n_ibs > RDNA4N_MAX_IBS)
      return 0u;
   if (queue_type != RDNA4N_UMQ_TYPE_GFX && queue_type != RDNA4N_UMQ_TYPE_COMPUTE)
      return 0u;
   if (seq_fence_va == 0ull || (seq_fence_va & 7ull) != 0ull)
      return 0u;
   if (has_user_fence && (user_fence_va == 0ull || (user_fence_va & 7ull) != 0ull))
      return 0u;

   const bool is_compute = (queue_type == RDNA4N_UMQ_TYPE_COMPUTE);
   const bool full_gl2 = !is_compute || (submit_flags & ACD_UMQ_SUBMIT_F_FULL_GL2_SYNC) != 0u;
   const bool need_cs_flush = is_compute && !full_gl2 && (submit_flags & ACD_UMQ_SUBMIT_F_QUEUE_IDLE) == 0u;
   /* Preamble:
    * - GFX: HDP_FLUSH (2) + ACQUIRE_MEM(GL2_WB|GL2_INV|L0) (8) + PFP_SYNC_ME (2) = 12 dw
    * - Full-GL2 compute: HDP_FLUSH (2) + ACQUIRE_MEM(GL2_WB|GL2_INV|L0) (8) = 10 dw
    * - Consecutive compute (in-flight prior waves): HDP_FLUSH (2) + EVENT_WRITE(CS_PARTIAL_FLUSH) (2)
    *   + ACQUIRE_MEM(L0_ONLY) (8) = 12 dw
    * - Consecutive compute (queue already idle): HDP_FLUSH (2) + ACQUIRE_MEM(L0_ONLY) (8) = 10 dw */
   const uint32_t preamble_dw = is_compute ? (need_cs_flush ? 12u : 10u) : 12u;
   const uint32_t raw_dw = preamble_dw + n_ibs * 4u + (has_user_fence ? 8u : 0u) + 8u;
   const uint32_t aligned_dw = (raw_dw + (ACD_UMQ_RPTR_BLOCK_DWORDS - 1u)) & ~(ACD_UMQ_RPTR_BLOCK_DWORDS - 1u);
   if (cap < aligned_dw)
      return 0u;

   /* GFX12 ring-level INDIRECT_BUFFER must inherit the MES-assigned queue VMID
    * (PFP bit 22, MEC bit 30); leaving inherit_vmid=0 faults on VMID 0. */
   const uint32_t ib_flags = is_compute ? (ACD_PM4_IB_VALID | ACD_PM4_IB_INHERIT_VMID_MEC)
                                        : ACD_PM4_IB_INHERIT_VMID_PFP;
   uint32_t k = 0u;

   /* Always flush BAR0 WC writes from NBIF HDP before IB fetch. */
   out[k++] = ACD_PM4_HDP_FLUSH;
   out[k++] = 0u;
   if (need_cs_flush) {
      /* Drain prior compute waves on MEC (UNORD_DISPATCH) and invalidate on-chip L0/I$
       * caches while preserving clean lines in the 4 MiB GL2 cache. */
      out[k++] = ACD_PM4_EVENT_WRITE;
      out[k++] = ACD_PM4_EVENT_CS_PARTIAL_FLUSH;
   }
   out[k++] = ACD_PM4_ACQUIRE_MEM;
   out[k++] = 0u;
   out[k++] = 0xFFFFFFFFu;
   out[k++] = is_compute ? 0x000000FFu : 0x00FFFFFFu;
   out[k++] = 0u;
   out[k++] = 0u;
   out[k++] = 10u;
   out[k++] = full_gl2 ? ACD_PM4_GFX12_GCR_CNTL : ACD_PM4_GFX12_GCR_CNTL_L0_ONLY;
   if (!is_compute) {
      out[k++] = ACD_PM4_PFP_SYNC_ME;
      out[k++] = 0u;
   }

   for (uint32_t i = 0u; i < n_ibs; i++) {
      if (ibs[i].va_start == 0ull || (ibs[i].va_start & 3ull) != 0ull || !acd_canon_bits_ok(ibs[i].va_start))
         return 0u;
      if (ibs[i].ib_bytes == 0u || (ibs[i].ib_bytes & 3u) != 0u || (ibs[i].ib_bytes >> 2) > 0xFFFFFu)
         return 0u;
      out[k++] = ACD_PM4_INDIRECT_BUFFER;
      out[k++] = (uint32_t)(ibs[i].va_start & 0xFFFFFFFCull);
      out[k++] = (uint32_t)(ibs[i].va_start >> 32);
      out[k++] = ib_flags | (ibs[i].ib_bytes >> 2);
   }

   if (has_user_fence)
      k += emit_release_mem64(out + k, user_fence_va, user_fence_val);

   k += emit_release_mem64(out + k, seq_fence_va, seq_fence_val);

   while (k < aligned_dw)
      out[k++] = ACD_PM4_NOP1;

   return k;
}

uint32_t
acd_umq_build_submit_dwords(uint32_t *out, uint32_t cap, uint32_t queue_type,
                            const struct rdna4n_cs_ib *ibs, uint32_t n_ibs,
                            bool has_user_fence, uint64_t user_fence_va, uint64_t user_fence_val,
                            uint64_t seq_fence_va, uint64_t seq_fence_val)
{
   return acd_umq_build_submit_dwords_ex(out, cap, queue_type, ibs, n_ibs, has_user_fence, user_fence_va,
                                         user_fence_val, seq_fence_va, seq_fence_val,
                                         ACD_UMQ_SUBMIT_F_FULL_GL2_SYNC);
}

static void
umq_bo_destroy(struct acd_umq_mgr *m, struct acd_umq_bo *b)
{
   if (!b || !m)
      return;
   if (b->cpu && b->handle) {
      (void)acd_kext_bo_unmap(m->kext, b->handle, b->cpu);
      b->cpu = NULL;
      b->cpu_size = 0;
   }
   if (b->gpu_va && b->handle) {
      struct drm_amdgpu_gem_va unmap = {
         .handle = b->handle,
         .operation = AMDGPU_VA_OP_UNMAP,
         .flags = 0,
         .va_address = b->gpu_va,
         .offset_in_bo = 0,
         .map_size = b->size,
      };
      (void)acd_kext_gem_va(m->kext, &unmap);
      b->gpu_va = 0;
   }
   if (b->va_handle) {
      (void)amdgpu_va_range_free(b->va_handle);
      b->va_handle = NULL;
   }
   if (b->handle) {
      (void)acd_kext_bo_free(m->kext, b->handle);
      b->handle = 0;
   }
   b->size = 0;
}

static int
umq_bo_alloc(struct acd_umq_mgr *m, uint64_t bytes, bool cpu_map, struct acd_umq_bo *out)
{
   memset(out, 0, sizeof(*out));
   struct rdna4n_gem_create_in cin = {
      .bo_size = bytes,
      .alignment = 4096u,
      .domains = RDNA4N_GEM_DOMAIN_GTT,
      .domain_flags = RDNA4N_GEM_CPU_ACCESS_REQUIRED,
   };
   struct acd_bo_created created = {0};
   int r = acd_kext_bo_create(m->kext, &cin, &created);
   if (r)
      return r;
   out->handle = created.handle;
   out->size = created.size;

   uint64_t va = 0;
   r = amdgpu_va_range_alloc2(m->va_mgr, amdgpu_gpu_va_range_general, out->size, 4096u, 0, &va, &out->va_handle, 0);
   if (r) {
      umq_bo_destroy(m, out);
      return r;
   }
   /* Kernel UMQ requires low-canonical user VAs (< 0x0000800000000000). */
   if (va == 0ull || va >= 0x0000800000000000ull || out->size > 0x0000800000000000ull - va) {
      umq_bo_destroy(m, out);
      return -ENOMEM;
   }

   struct drm_amdgpu_gem_va map = {
      .handle = out->handle,
      .operation = AMDGPU_VA_OP_MAP,
      .flags = ACD_UMQ_VM_FLAGS,
      .va_address = va,
      .offset_in_bo = 0,
      .map_size = out->size,
   };
   r = acd_kext_gem_va(m->kext, &map);
   if (r) {
      umq_bo_destroy(m, out);
      return r;
   }
   out->gpu_va = va;

   if (cpu_map) {
      r = acd_kext_bo_map(m->kext, out->handle, false, &out->cpu, &out->cpu_size);
      if (r || !out->cpu || out->cpu_size < out->size) {
         umq_bo_destroy(m, out);
         return r ? r : -EIO;
      }
      memset(out->cpu, 0, out->size);
   }
   return 0;
}

void
acd_umq_mgr_init(struct acd_umq_mgr *m, struct acd_kext *kext, struct amdgpu_va_manager *va_mgr,
                 uint32_t info_flags)
{
   memset(m, 0, sizeof(*m));
   pthread_mutex_init(&m->init_lock, NULL);
   for (uint32_t i = 0; i < ACD_UMQ_NUM_QUEUES; i++) {
      pthread_mutex_init(&m->q[i].lock, NULL);
      m->q[i].queue_type = i;
      m->q[i].needs_full_gl2_sync = true;
   }
   m->kext = kext;
   m->va_mgr = va_mgr;
   m->enabled = (kext != NULL && va_mgr != NULL) && acd_umq_should_enable(info_flags);
   m->l2_coherence_opt = acd_umq_l2_coherence_opt_enabled();
}

static void
umq_drain_queue(struct acd_umq_mgr *m, struct acd_umq_queue *q)
{
   const uint64_t target = __atomic_load_n(&q->emitted_seq, __ATOMIC_ACQUIRE);
   if (!q->active || target == 0ull || q->hung)
      return;
   const uint64_t t0 = acd_kext_now_ns(m->kext);
   for (unsigned iter = 0; iter < 2500u; iter++) {
      const uint64_t cur = __atomic_load_n(q->fence_cpu, __ATOMIC_ACQUIRE);
      if (cur >= target) {
         __atomic_store_n(&q->last_retired, cur, __ATOMIC_RELEASE);
         return;
      }
      if (acd_kext_now_ns(m->kext) - t0 >= ACD_UMQ_TEARDOWN_NS) {
         __atomic_store_n(&q->last_retired, cur, __ATOMIC_RELEASE);
         return;
      }
      acd_sleep_us(200u);
   }
   __atomic_store_n(&q->last_retired, __atomic_load_n(q->fence_cpu, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
}

void
acd_umq_mgr_teardown(struct acd_umq_mgr *m)
{
   if (!m || !m->kext)
      return;

   pthread_mutex_lock(&m->init_lock);
   for (uint32_t i = 0; i < ACD_UMQ_NUM_QUEUES; i++) {
      struct acd_umq_queue *q = &m->q[i];
      pthread_mutex_lock(&q->lock);
      if (q->active)
         umq_drain_queue(m, q);
      pthread_mutex_unlock(&q->lock);
   }

   /* Unmap exclusive BAR2 doorbell page before destroying UMQs so no ring kick can race teardown. */
   if (m->doorbell_page) {
      (void)acd_kext_unmap_umq_doorbell(m->kext, m->doorbell_page);
      m->doorbell_page = NULL;
      m->doorbell_size = 0;
   }

   for (uint32_t i = 0; i < ACD_UMQ_NUM_QUEUES; i++) {
      struct acd_umq_queue *q = &m->q[i];
      pthread_mutex_lock(&q->lock);
      if (q->active && q->queue_id) {
         const uint64_t cur = q->fence_cpu ? __atomic_load_n(q->fence_cpu, __ATOMIC_ACQUIRE) : 0ull;
         if (cur > q->last_retired)
            __atomic_store_n(&q->last_retired, cur, __ATOMIC_RELEASE);
         (void)acd_kext_umq_destroy(m->kext, q->queue_id);
      }
      q->active = false;
      q->failed = false;
      q->queue_id = 0;
      q->doorbell_page_index = 0;
      q->doorbell_in_page_offset = 0;
      q->doorbell_dword_offset = 0;
      q->ring_cpu = NULL;
      q->rptr_cpu = NULL;
      q->wptr_cpu = NULL;
      q->fence_cpu = NULL;
      q->wptr = 0;
      __atomic_store_n(&q->needs_full_gl2_sync, true, __ATOMIC_RELEASE);
      /* Release UMQ BOs/VAs only AFTER UMQ_DESTROY unpins them in the kernel. */
      umq_bo_destroy(m, &q->eop_bo);
      umq_bo_destroy(m, &q->ctrl_bo);
      umq_bo_destroy(m, &q->ring_bo);
      pthread_mutex_unlock(&q->lock);
   }
   pthread_mutex_unlock(&m->init_lock);
}

void
acd_umq_mgr_fini(struct acd_umq_mgr *m)
{
   if (!m)
      return;
   acd_umq_mgr_teardown(m);
   for (uint32_t i = 0; i < ACD_UMQ_NUM_QUEUES; i++)
      pthread_mutex_destroy(&m->q[i].lock);
   pthread_mutex_destroy(&m->init_lock);
}

int
acd_umq_ensure_queue(struct acd_umq_mgr *m, uint32_t queue_type)
{
   if (!m || !m->enabled || queue_type >= ACD_UMQ_NUM_QUEUES)
      return -EOPNOTSUPP;

   struct acd_umq_queue *q = &m->q[queue_type];
   if (__atomic_load_n(&q->active, __ATOMIC_ACQUIRE))
      return 0;
   if (__atomic_load_n(&q->failed, __ATOMIC_ACQUIRE))
      return -EOPNOTSUPP;

   pthread_mutex_lock(&m->init_lock);
   pthread_mutex_lock(&q->lock);
   if (q->active) {
      pthread_mutex_unlock(&q->lock);
      pthread_mutex_unlock(&m->init_lock);
      return 0;
   }
   if (q->failed || q->hung) {
      pthread_mutex_unlock(&q->lock);
      pthread_mutex_unlock(&m->init_lock);
      return -EOPNOTSUPP;
   }

   int r = umq_bo_alloc(m, ACD_UMQ_RING_BYTES, true, &q->ring_bo);
   if (!r)
      r = umq_bo_alloc(m, ACD_UMQ_CTRL_BYTES, true, &q->ctrl_bo);
   if (!r && queue_type == RDNA4N_UMQ_TYPE_COMPUTE)
      r = umq_bo_alloc(m, ACD_UMQ_EOP_BYTES, false, &q->eop_bo);
   if (r) {
      umq_bo_destroy(m, &q->eop_bo);
      umq_bo_destroy(m, &q->ctrl_bo);
      umq_bo_destroy(m, &q->ring_bo);
      q->failed = true;
      pthread_mutex_unlock(&q->lock);
      pthread_mutex_unlock(&m->init_lock);
      fprintf(stderr, "radv-darwin: UMQ(%s) BO/VA setup failed (%d), falling back to kernel submit\n",
              queue_type == RDNA4N_UMQ_TYPE_COMPUTE ? "compute" : "gfx", r);
      return r;
   }

   struct rdna4n_umq_create_in uin = {
      .abi = RDNA4N_ABI_VERSION,
      .queue_type = queue_type,
      .ring_size_bytes = ACD_UMQ_RING_BYTES,
      .flags = 0,
      .ring_gpu_va = q->ring_bo.gpu_va,
      .rptr_gpu_va = q->ctrl_bo.gpu_va + ACD_UMQ_OFF_RPTR,
      .wptr_gpu_va = q->ctrl_bo.gpu_va + ACD_UMQ_OFF_WPTR,
      .eop_gpu_va = (queue_type == RDNA4N_UMQ_TYPE_COMPUTE) ? q->eop_bo.gpu_va : 0ull,
      .reserved = 0,
   };
   struct rdna4n_umq_create_out uout = {0};
   r = acd_kext_umq_create(m->kext, &uin, &uout);
   if (r) {
      umq_bo_destroy(m, &q->eop_bo);
      umq_bo_destroy(m, &q->ctrl_bo);
      umq_bo_destroy(m, &q->ring_bo);
      q->failed = true;
      pthread_mutex_unlock(&q->lock);
      pthread_mutex_unlock(&m->init_lock);
      fprintf(stderr, "radv-darwin: UMQ(%s) create failed (%d), falling back to kernel submit\n",
              queue_type == RDNA4N_UMQ_TYPE_COMPUTE ? "compute" : "gfx", r);
      return r;
   }

   if (!m->doorbell_page) {
      void *db = NULL;
      size_t db_sz = 0;
      r = acd_kext_map_umq_doorbell(m->kext, &db, &db_sz);
      if (r) {
         (void)acd_kext_umq_destroy(m->kext, uout.queue_id);
         umq_bo_destroy(m, &q->eop_bo);
         umq_bo_destroy(m, &q->ctrl_bo);
         umq_bo_destroy(m, &q->ring_bo);
         q->failed = true;
         pthread_mutex_unlock(&q->lock);
         pthread_mutex_unlock(&m->init_lock);
         fprintf(stderr, "radv-darwin: UMQ(%s) doorbell map failed (%d), falling back to kernel submit\n",
                 queue_type == RDNA4N_UMQ_TYPE_COMPUTE ? "compute" : "gfx", r);
         return r;
      }
      m->doorbell_page = db;
      m->doorbell_size = db_sz;
   }

   uint8_t *ctrl = (uint8_t *)q->ctrl_bo.cpu;
   q->queue_id = uout.queue_id;
   q->doorbell_page_index = uout.doorbell_page_index;
   q->doorbell_in_page_offset = uout.doorbell_in_page_offset;
   q->doorbell_dword_offset = uout.doorbell_dword_offset;
   q->ring_cpu = (uint32_t *)q->ring_bo.cpu;
   q->rptr_cpu = (volatile uint32_t *)(ctrl + ACD_UMQ_OFF_RPTR);
   q->wptr_cpu = (volatile uint64_t *)(ctrl + ACD_UMQ_OFF_WPTR);
   q->fence_cpu = (volatile uint64_t *)(ctrl + ACD_UMQ_OFF_FENCE);
   /* Preserve monotonic seqno across teardown/re-init so old syncobjs never collide. */
   __atomic_store_n(q->fence_cpu, q->emitted_seq, __ATOMIC_RELEASE);
   q->wptr = 0;
   __atomic_store_n(&q->needs_full_gl2_sync, true, __ATOMIC_RELEASE);
   __atomic_store_n(&q->active, true, __ATOMIC_RELEASE);

   pthread_mutex_unlock(&q->lock);
   pthread_mutex_unlock(&m->init_lock);
   return 0;
}

bool
acd_umq_is_active(struct acd_umq_mgr *m, uint32_t queue_type)
{
   if (!m || queue_type >= ACD_UMQ_NUM_QUEUES)
      return false;
   return __atomic_load_n(&m->q[queue_type].active, __ATOMIC_ACQUIRE);
}

uint64_t
acd_umq_last_seq(struct acd_umq_mgr *m, uint32_t queue_type)
{
   if (!m || queue_type >= ACD_UMQ_NUM_QUEUES)
      return 0ull;
   const uint64_t seq = __atomic_load_n(&m->q[queue_type].emitted_seq, __ATOMIC_ACQUIRE);
   return seq ? (umq_seq_tag(queue_type) | seq) : 0ull;
}

uint64_t
acd_umq_peek_retired(struct acd_umq_mgr *m, uint32_t queue_type)
{
   if (!m || queue_type >= ACD_UMQ_NUM_QUEUES)
      return 0ull;
   struct acd_umq_queue *q = &m->q[queue_type];
   if (__atomic_load_n(&q->hung, __ATOMIC_ACQUIRE))
      return 0ull;
   /* Non-blocking trylock synchronizes with teardown unmapping ctrl_bo without stalling. */
   if (pthread_mutex_trylock(&q->lock) == 0) {
      uint64_t cur = __atomic_load_n(&q->last_retired, __ATOMIC_ACQUIRE);
      if (q->active && q->fence_cpu) {
         const uint64_t live = __atomic_load_n(q->fence_cpu, __ATOMIC_ACQUIRE);
         if (live > cur) {
            umq_note_retired(q, live);
            cur = live;
         }
      }
      pthread_mutex_unlock(&q->lock);
      return cur;
   }
   return __atomic_load_n(&q->last_retired, __ATOMIC_ACQUIRE);
}

void
acd_umq_mark_gl2_dirty(struct acd_umq_mgr *m)
{
   if (!m)
      return;
   for (uint32_t i = 0; i < ACD_UMQ_NUM_QUEUES; i++)
      __atomic_store_n(&m->q[i].needs_full_gl2_sync, true, __ATOMIC_RELEASE);
}

static int
umq_wait_ring_space(struct acd_umq_mgr *m, struct acd_umq_queue *q, uint32_t need_dw)
{
   const uint64_t t0 = acd_kext_now_ns(m->kext);
   for (unsigned iter = 0;; iter++) {
      const uint32_t rptr = __atomic_load_n(q->rptr_cpu, __ATOMIC_ACQUIRE) & ACD_UMQ_RING_MASK;
      const uint32_t used = ((uint32_t)q->wptr - rptr) & ACD_UMQ_RING_MASK;
      const uint32_t free_dw = (ACD_UMQ_RING_DWORDS - 1u) - used;
      if (free_dw >= need_dw + ACD_UMQ_RING_HEADROOM)
         return 0;
      if (acd_kext_now_ns(m->kext) - t0 >= RDNA4N_WAIT_CAP_NS || iter >= 20064u) {
         q->hung = true;
         acd_kext_abort_submissions(m->kext);
         return -ETIME;
      }
      if (iter < 64u)
         umq_cpu_pause();
      else
         acd_sleep_us(100u);
   }
}

int
acd_umq_submit_ex(struct acd_umq_mgr *m, uint32_t queue_type, const struct rdna4n_cs_ib *ibs, uint32_t n_ibs,
                  bool has_user_fence, uint64_t user_fence_va, uint32_t submit_flags, uint64_t *out_seq)
{
   if (!m || !ibs || n_ibs == 0u || !out_seq || queue_type >= ACD_UMQ_NUM_QUEUES)
      return -EINVAL;
   *out_seq = 0;

   for (uint32_t i = 0; i < n_ibs; i++) {
      if (ibs[i].flags & (AMDGPU_IB_FLAG_CE | AMDGPU_IB_FLAG_RESET_GDS_MAX_WAVE_ID | AMDGPU_IB_FLAGS_SECURE |
                          AMDGPU_IB_FLAG_EMIT_MEM_SYNC))
         return -EOPNOTSUPP;
      if (ibs[i].flags & ~(uint32_t)(AMDGPU_IB_FLAG_PREAMBLE | AMDGPU_IB_FLAG_PREEMPT |
                                     AMDGPU_IB_FLAG_TC_WB_NOT_INVALIDATE))
         return -EINVAL;
      if (ibs[i].va_start == 0ull || (ibs[i].va_start & 3ull) != 0ull || !acd_canon_bits_ok(ibs[i].va_start))
         return -EINVAL;
      if (ibs[i].ib_bytes == 0u || (ibs[i].ib_bytes & 3u) != 0u || (ibs[i].ib_bytes >> 2) > 0xFFFFFu)
         return -EINVAL;
   }

   int r = acd_umq_ensure_queue(m, queue_type);
   if (r)
      return r;

   struct acd_umq_queue *q = &m->q[queue_type];
   const uint64_t tag = umq_seq_tag(queue_type);
   const uint64_t fence_va = q->ctrl_bo.gpu_va + ACD_UMQ_OFF_FENCE;

   pthread_mutex_lock(&q->lock);
   if (!q->active || q->hung || !m->doorbell_page) {
      pthread_mutex_unlock(&q->lock);
      return -ECANCELED;
   }

   const bool dirty = __atomic_exchange_n(&q->needs_full_gl2_sync, false, __ATOMIC_ACQ_REL);
   const uint64_t live_retired = q->fence_cpu ? __atomic_load_n(q->fence_cpu, __ATOMIC_ACQUIRE) : 0ull;
   if (live_retired > 0ull)
      umq_note_retired(q, live_retired);
   const bool queue_idle = (q->emitted_seq > 0ull && live_retired >= q->emitted_seq);
   const bool first_chunk_full_gl2 =
      !m->l2_coherence_opt || queue_type != RDNA4N_UMQ_TYPE_COMPUTE || q->emitted_seq == 0ull ||
      (submit_flags & ACD_UMQ_SUBMIT_F_FULL_GL2_SYNC) != 0u || dirty;

   uint32_t pkt[RDNA4N_MAX_IBS * 4u + 40u];
   uint64_t last_tagged = 0;

   for (uint32_t off = 0; off < n_ibs; off += RDNA4N_MAX_IBS) {
      uint32_t n = n_ibs - off;
      if (n > RDNA4N_MAX_IBS)
         n = RDNA4N_MAX_IBS;
      const bool last = (off + n == n_ibs);
      const uint64_t next_raw = q->emitted_seq + 1ull;
      const uint64_t next_tagged = tag | next_raw;
      const bool chunk_full_gl2 = (off == 0u) ? first_chunk_full_gl2
                                              : (!m->l2_coherence_opt || queue_type != RDNA4N_UMQ_TYPE_COMPUTE);
      const uint32_t chunk_flags =
         chunk_full_gl2 ? ACD_UMQ_SUBMIT_F_FULL_GL2_SYNC
                        : ((off == 0u && queue_idle) ? ACD_UMQ_SUBMIT_F_QUEUE_IDLE : 0u);

      const uint32_t ndw = acd_umq_build_submit_dwords_ex(pkt, (uint32_t)(sizeof(pkt) / sizeof(pkt[0])), queue_type,
                                                          ibs + off, n, last && has_user_fence, user_fence_va,
                                                          next_tagged, fence_va, next_raw, chunk_flags);
      if (ndw == 0u) {
         if (off == 0u && dirty)
            __atomic_store_n(&q->needs_full_gl2_sync, true, __ATOMIC_RELEASE);
         pthread_mutex_unlock(&q->lock);
         return -EINVAL;
      }

      r = umq_wait_ring_space(m, q, ndw);
      if (r) {
         if (off == 0u && dirty)
            __atomic_store_n(&q->needs_full_gl2_sync, true, __ATOMIC_RELEASE);
         pthread_mutex_unlock(&q->lock);
         return r;
      }

      for (uint32_t i = 0; i < ndw; i++) {
         q->ring_cpu[q->wptr & ACD_UMQ_RING_MASK] = pkt[i];
         q->wptr++;
      }

      /* Order ring writes -> sysmem wptr write -> BAR2 doorbell MMIO write. */
      umq_mfence();
      *q->wptr_cpu = q->wptr;
      umq_mfence();
      *(volatile uint64_t *)((uint8_t *)m->doorbell_page + q->doorbell_in_page_offset) = q->wptr;

      __atomic_store_n(&q->emitted_seq, next_raw, __ATOMIC_RELEASE);
      last_tagged = next_tagged;
   }

   pthread_mutex_unlock(&q->lock);
   *out_seq = last_tagged;
   return 0;
}

int
acd_umq_submit(struct acd_umq_mgr *m, uint32_t queue_type, const struct rdna4n_cs_ib *ibs, uint32_t n_ibs,
               bool has_user_fence, uint64_t user_fence_va, uint64_t *out_seq)
{
   return acd_umq_submit_ex(m, queue_type, ibs, n_ibs, has_user_fence, user_fence_va, 0u, out_seq);
}

int
acd_umq_wait_seq(struct acd_umq_mgr *m, uint64_t seq, uint64_t rel_ns, bool *busy, uint64_t *retired)
{
   if (!m || !busy || !(seq & ACD_SEQ_RING_UMQ) || seq == RDNA4N_SEQ_LAST)
      return -EINVAL;

   const uint32_t qtype = (seq & RDNA4N_SEQ_RING_COMPUTE) ? RDNA4N_UMQ_TYPE_COMPUTE : RDNA4N_UMQ_TYPE_GFX;
   const uint64_t tag = umq_seq_tag(qtype);
   const uint64_t target = umq_seq_raw(seq);
   struct acd_umq_queue *q = &m->q[qtype];

   if (q->hung)
      return -ECANCELED;
   if (!__atomic_load_n(&q->active, __ATOMIC_ACQUIRE)) {
      const uint64_t lr = __atomic_load_n(&q->last_retired, __ATOMIC_ACQUIRE);
      if (target <= lr) {
         *busy = false;
         if (retired)
            *retired = tag | lr;
         return 0;
      }
      return -ECANCELED;
   }

   const uint64_t emitted = __atomic_load_n(&q->emitted_seq, __ATOMIC_ACQUIRE);
   if (target > emitted)
      return -EINVAL;

   uint64_t cur = __atomic_load_n(q->fence_cpu, __ATOMIC_ACQUIRE);
   if (cur)
      umq_note_retired(q, cur);
   if (target == 0ull || cur >= target) {
      *busy = false;
      if (retired)
         *retired = tag | cur;
      return 0;
   }
   if (rel_ns == 0ull) {
      *busy = true;
      if (retired)
         *retired = tag | cur;
      return 0;
   }

   if (rel_ns > RDNA4N_WAIT_CAP_NS)
      rel_ns = RDNA4N_WAIT_CAP_NS;

   const uint64_t start = acd_kext_now_ns(m->kext);
   const uint64_t fast_poll_ns = rel_ns < ACD_UMQ_FAST_POLL_NS ? rel_ns : ACD_UMQ_FAST_POLL_NS;
   uint64_t next_hang_probe = start + ACD_UMQ_HANG_PROBE_NS;
   bool in_fast_poll = true;
   unsigned yield_iters = 0;
   for (unsigned iter = 0;; iter++) {
      if (!__atomic_load_n(&q->active, __ATOMIC_ACQUIRE)) {
         const uint64_t lr = __atomic_load_n(&q->last_retired, __ATOMIC_ACQUIRE);
         *busy = target > lr;
         if (retired)
            *retired = tag | lr;
         return *busy ? -ECANCELED : 0;
      }
      cur = __atomic_load_n(q->fence_cpu, __ATOMIC_ACQUIRE);
      if (cur >= target) {
         umq_note_retired(q, cur);
         *busy = false;
         if (retired)
            *retired = tag | cur;
         return 0;
      }
      if (in_fast_poll && iter < ACD_UMQ_FAST_POLL_MAX_ITERS && (iter & 15u) != 15u) {
         umq_cpu_pause();
         continue;
      }
      const uint64_t now = acd_kext_now_ns(m->kext);
      const uint64_t elapsed = now >= start ? (now - start) : 0ull;
      if (elapsed >= rel_ns) {
         if (cur)
            umq_note_retired(q, cur);
         *busy = true;
         if (retired)
            *retired = tag | cur;
         return 0;
      }
      if (in_fast_poll) {
         if (elapsed < fast_poll_ns && iter < ACD_UMQ_FAST_POLL_MAX_ITERS) {
            umq_cpu_pause();
            continue;
         }
         in_fast_poll = false;
      }
      if (now >= next_hang_probe) {
         next_hang_probe = now + ACD_UMQ_HANG_PROBE_NS;
         struct rdna4n_info info;
         if (acd_kext_query_info(m->kext, &info) == 0 && (info.flags & RDNA4N_INFO_HUNG)) {
            q->hung = true;
            acd_kext_abort_submissions(m->kext);
            return -ETIME;
         }
      }
      if (elapsed < 150000ull && yield_iters < 64u) {
         yield_iters++;
         sched_yield();
      } else if (elapsed < 1000000ull) {
         acd_sleep_us(20u);
      } else if (elapsed < 5000000ull) {
         acd_sleep_us(50u);
      } else {
         acd_sleep_us(200u);
      }
   }
}

int
acd_umq_wait_deadline(struct acd_umq_mgr *m, uint64_t seq, uint64_t abs_deadline_ns, bool *busy)
{
   if (!m || !busy)
      return -EINVAL;
   for (;;) {
      const uint64_t slice = acd_wait_slice_ns(abs_deadline_ns, acd_kext_now_ns(m->kext));
      int r = acd_umq_wait_seq(m, seq, slice, busy, NULL);
      if (r)
         return r;
      if (!*busy)
         return 0;
      if (acd_wait_expired(abs_deadline_ns, acd_kext_now_ns(m->kext))) {
         *busy = true;
         return 0;
      }
   }
}
