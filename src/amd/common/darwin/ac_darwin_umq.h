/*
 * SPDX-License-Identifier: MIT
 *
 * GFX12 MES 12.1 User-Mode Queue (UMQ) direct ring submission for RADV on macOS.
 *
 * Default-ON when the kernel advertises RDNA4N_CAP_MES_UMQ, unless disabled by
 * GARNET_NO_UMQ=1 (or GARNET_UMQ=0). Falls back seamlessly to RDNA4N_SEL_SUBMIT
 * if queue creation fails (NoResources, Unsupported, etc.) or for VCN/SDMA IPs.
 */
#ifndef AC_DARWIN_UMQ_H
#define AC_DARWIN_UMQ_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ac_darwin_kext.h"
#include "amdgpu.h"
#include "amdgpu_vamgr_internal.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ACD_UMQ_RING_BYTES        (64u * 1024u)
#define ACD_UMQ_RING_DWORDS       (ACD_UMQ_RING_BYTES / 4u)
#define ACD_UMQ_RING_MASK         (ACD_UMQ_RING_DWORDS - 1u)
#define ACD_UMQ_CTRL_BYTES        4096u
#define ACD_UMQ_EOP_BYTES         4096u
#define ACD_UMQ_OFF_RPTR          0x000u
#define ACD_UMQ_OFF_WPTR          0x040u
#define ACD_UMQ_OFF_FENCE         0x080u
#define ACD_UMQ_RPTR_BLOCK_DWORDS 8u
#define ACD_UMQ_NUM_QUEUES        2u

/* Mesa-internal seqno tag bit distinguishing UMQ seqnos from kernel WaitSeq seqnos. */
#define ACD_SEQ_RING_UMQ          (1ull << 59)

/* GFX12 PM4 Type-3 packet encodings for unprivileged UMQ rings. */
#define ACD_PM4_NOP1                      0xFFFF1000u
#define ACD_PM4_HDP_FLUSH                 0xC0009500u
#define ACD_PM4_EVENT_WRITE               0xC0004600u
#define ACD_PM4_EVENT_CS_PARTIAL_FLUSH    0x00000407u
#define ACD_PM4_ACQUIRE_MEM               0xC0065800u
#define ACD_PM4_GFX12_GCR_CNTL            0x0001C181u
#define ACD_PM4_GFX12_GCR_CNTL_L0_ONLY    0x00010181u
#define ACD_PM4_PFP_SYNC_ME               0xC0004200u
#define ACD_PM4_INDIRECT_BUFFER           0xC0023F00u
#define ACD_PM4_IB_INHERIT_VMID_PFP       (1u << 22)
#define ACD_PM4_IB_VALID                  (1u << 23)
#define ACD_PM4_IB_INHERIT_VMID_MEC       (1u << 30)
#define ACD_PM4_RELEASE_MEM               0xC0064900u
#define ACD_PM4_RM_DW1                    (0x14u | (5u << 8) | (1u << 21) | (1u << 22) | (3u << 25))
#define ACD_PM4_RM_DW2_64                 (2u << 29)

/* Submission flags for acd_umq_build_submit_dwords_ex / acd_umq_submit_ex. */
#define ACD_UMQ_SUBMIT_F_FULL_GL2_SYNC    (1u << 0)
#define ACD_UMQ_SUBMIT_F_QUEUE_IDLE       (1u << 1)

struct acd_umq_bo {
   uint32_t handle;
   uint64_t size;
   uint64_t gpu_va;
   amdgpu_va_handle va_handle;
   void *cpu;
   size_t cpu_size;
};

struct acd_umq_queue {
   pthread_mutex_t lock;
   bool active;
   bool failed;
   bool hung;
   uint32_t queue_type;
   uint32_t queue_id;
   uint32_t doorbell_page_index;
   uint32_t doorbell_in_page_offset;
   uint32_t doorbell_dword_offset;
   struct acd_umq_bo ring_bo;
   struct acd_umq_bo ctrl_bo;
   struct acd_umq_bo eop_bo;
   uint32_t *ring_cpu;
   volatile uint32_t *rptr_cpu;
   volatile uint64_t *wptr_cpu;
   volatile uint64_t *fence_cpu;
   uint64_t wptr;
   uint64_t emitted_seq;
   uint64_t last_retired;
   bool needs_full_gl2_sync;
};

struct acd_umq_mgr {
   pthread_mutex_t init_lock;
   struct acd_kext *kext;
   struct amdgpu_va_manager *va_mgr;
   bool enabled;
   bool l2_coherence_opt;
   void *doorbell_page;
   size_t doorbell_size;
   struct acd_umq_queue q[ACD_UMQ_NUM_QUEUES];
};

/* Env & capability policy: default-ON when RDNA4N_CAP_MES_UMQ is set unless GARNET_NO_UMQ=1 or GARNET_UMQ=0. */
bool acd_umq_env_enabled(void);
bool acd_umq_should_enable(uint32_t info_flags);
/* Default-ON unless GARNET_UMQ_L2_COHERENCE_OPT=0: preserves GL2 on consecutive same-queue compute submits. */
bool acd_umq_l2_coherence_opt_enabled(void);
/* True when a GEM_VA update may leave stale or host-written GL2 lines for future compute UMQ submits. */
bool acd_umq_gem_va_needs_gl2_dirty(uint32_t operation, uint64_t vm_flags,
                                    bool bo_has_cpu_map, bool bo_is_userptr);

/* Pure GFX12 UMQ ring packet builders (8-dword RPTR_BLOCK aligned). Return emitted dwords or 0 on error. */
uint32_t acd_umq_build_submit_dwords_ex(uint32_t *out, uint32_t cap, uint32_t queue_type,
                                        const struct rdna4n_cs_ib *ibs, uint32_t n_ibs,
                                        bool has_user_fence, uint64_t user_fence_va, uint64_t user_fence_val,
                                        uint64_t seq_fence_va, uint64_t seq_fence_val, uint32_t submit_flags);
uint32_t acd_umq_build_submit_dwords(uint32_t *out, uint32_t cap, uint32_t queue_type,
                                     const struct rdna4n_cs_ib *ibs, uint32_t n_ibs,
                                     bool has_user_fence, uint64_t user_fence_va, uint64_t user_fence_val,
                                     uint64_t seq_fence_va, uint64_t seq_fence_val);

void acd_umq_mgr_init(struct acd_umq_mgr *m, struct acd_kext *kext, struct amdgpu_va_manager *va_mgr,
                      uint32_t info_flags);
void acd_umq_mgr_teardown(struct acd_umq_mgr *m);
void acd_umq_mgr_fini(struct acd_umq_mgr *m);

/* Lazily allocates BOs/VAs (with EXECUTABLE PTEs), registers UMQ, and maps the exclusive BAR2 doorbell page. */
int acd_umq_ensure_queue(struct acd_umq_mgr *m, uint32_t queue_type);
bool acd_umq_is_active(struct acd_umq_mgr *m, uint32_t queue_type);
uint64_t acd_umq_last_seq(struct acd_umq_mgr *m, uint32_t queue_type);
uint64_t acd_umq_peek_retired(struct acd_umq_mgr *m, uint32_t queue_type);
void acd_umq_mark_gl2_dirty(struct acd_umq_mgr *m);

int acd_umq_submit_ex(struct acd_umq_mgr *m, uint32_t queue_type, const struct rdna4n_cs_ib *ibs, uint32_t n_ibs,
                      bool has_user_fence, uint64_t user_fence_va, uint32_t submit_flags, uint64_t *out_seq);
int acd_umq_submit(struct acd_umq_mgr *m, uint32_t queue_type, const struct rdna4n_cs_ib *ibs, uint32_t n_ibs,
                   bool has_user_fence, uint64_t user_fence_va, uint64_t *out_seq);
int acd_umq_wait_seq(struct acd_umq_mgr *m, uint64_t seq, uint64_t rel_ns, bool *busy, uint64_t *retired);
int acd_umq_wait_deadline(struct acd_umq_mgr *m, uint64_t seq, uint64_t abs_deadline_ns, bool *busy);

#ifdef __cplusplus
}
#endif

#endif /* AC_DARWIN_UMQ_H */
