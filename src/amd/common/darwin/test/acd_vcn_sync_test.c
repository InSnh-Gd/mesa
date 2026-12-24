#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdio.h>

#include "ac_darwin_drm.h"
#include "rdna4_native_abi.h"
#include "util/u_sync_provider.h"

struct queue_progress {
   uint64_t complete[ACD_NUM_RINGS];
   uint64_t requested;
};

struct kernel_timeline {
   uint64_t value;
   uint32_t signals;
};

struct test_backend {
   struct queue_progress progress;
   struct kernel_timeline ktl;
   uint64_t auto_complete_after_waits;
   uint64_t wait_calls;
};

static int
tl_signal(void *context, uint32_t khandle, uint64_t value)
{
   struct test_backend *b = context;
   (void)khandle;
   b->ktl.signals++;
   if (value > b->ktl.value)
      b->ktl.value = value;
   return 0;
}

static int
tl_query(void *context, uint32_t khandle, uint64_t *out_value, uint64_t *out_flags)
{
   struct test_backend *b = context;
   (void)khandle;
   *out_value = b->ktl.value;
   *out_flags = 0u;
   return 0;
}

static int
tl_wait(void *context, uint32_t khandle, uint64_t target_value, uint64_t rel_ns, bool *satisfied,
        uint64_t *current_value)
{
   struct test_backend *b = context;
   (void)khandle;
   (void)rel_ns;
   *current_value = b->ktl.value;
   *satisfied = b->ktl.value >= target_value;
   return 0;
}

static int
wait_seq(void *context, uint64_t seq, uint64_t timeout, bool *busy, uint64_t *retired)
{
   struct test_backend *b = context;
   struct queue_progress *progress = &b->progress;
   const uint32_t ring = (seq & RDNA4N_SEQ_RING_VCN) ? ACD_RING_VCN :
                         (seq & RDNA4N_SEQ_RING_COMPUTE) ? ACD_RING_COMPUTE : ACD_RING_GFX;
   const uint64_t tags = seq & (RDNA4N_SEQ_RING_VCN | RDNA4N_SEQ_RING_COMPUTE);
   (void)timeout;
   progress->requested = seq;
   b->wait_calls++;
   if (b->auto_complete_after_waits && b->wait_calls >= b->auto_complete_after_waits) {
      const uint64_t raw = seq & ~tags;
      if (raw > progress->complete[ring])
         progress->complete[ring] = raw;
   }
   *busy = (seq & ~tags) > progress->complete[ring];
   *retired = tags | progress->complete[ring];
   return 0;
}

int
main(void)
{
   struct test_backend tb = {0};
   struct queue_progress *progress = &tb.progress;
   struct kernel_timeline *ktl = &tb.ktl;
   struct acd_sync_backend backend = {.wait_seq = wait_seq, .ctx = &tb};
   struct util_sync_provider *sync = acd_sync_provider_create(&backend);
   assert(sync);
   uint32_t video = 0, timeline = 0;
   assert(sync->create(sync, 0, &video) == 0);
   assert(sync->create(sync, 0, &timeline) == 0);

   const uint64_t seq = RDNA4N_SEQ_RING_VCN | 5;
   assert(acd_sync_cs_attach(sync, video, 0, seq) == 0);
   assert(sync->transfer(sync, timeline, 10, video, 0, 0) == 0);
   assert(acd_sync_cs_wait_ready(sync, 1u << ACD_RING_VCN, timeline, 10, 0) == 0);
   assert(progress->requested == 0);

   progress->complete[ACD_RING_GFX] = 99;
   progress->complete[ACD_RING_COMPUTE] = 99;
   assert(acd_sync_cs_wait_ready(sync, 1u << ACD_RING_GFX, timeline, 10, 0) == -ETIME);
   assert(progress->requested == seq);
   progress->complete[ACD_RING_VCN] = 5;
   assert(acd_sync_cs_wait_ready(sync, 1u << ACD_RING_COMPUTE, timeline, 10, 0) == 0);

   const uint64_t compute = RDNA4N_SEQ_RING_COMPUTE | 100;
   assert(acd_sync_cs_attach(sync, timeline, 11, compute) == 0);
   assert(acd_sync_cs_wait_ready(sync, 1u << ACD_RING_VCN, timeline, 11, 0) == -ETIME);
   assert(progress->requested == compute);
   progress->complete[ACD_RING_COMPUTE] = 100;
   assert(acd_sync_cs_wait_ready(sync, 1u << ACD_RING_VCN, timeline, 11, 0) == 0);

   /* Zero-CS transfers onto a kernel-backed timeline (an exported VkSemaphore, or the
    * swapchain present-id timeline waited by vkWaitForPresentKHR) must advance the kernel
    * value: cross-process consumers only observe the kernel timeline, never our local point. */
   backend.tl_signal = tl_signal;
   backend.tl_query = tl_query;
   backend.tl_wait = tl_wait;
   struct util_sync_provider *ksync = acd_sync_provider_create(&backend);
   assert(ksync);
   uint32_t kdst = 0, cpu_src = 0;
   assert(acd_sync_register_khandle(ksync, 77u, 0ull, &kdst) == 0 && kdst != 0u);
   assert(ksync->create(ksync, DRM_SYNCOBJ_CREATE_SIGNALED, &cpu_src) == 0);
   assert(ksync->transfer(ksync, kdst, 5, cpu_src, 0, 0) == 0);
   assert(ktl->signals == 1u && ktl->value == 5ull);
   uint64_t kpoint = 0;
   assert(ksync->query(ksync, &kdst, &kpoint, 1, 0) == 0 && kpoint == 5ull);
   /* Re-transferring an already-reached point stays idempotent and does not re-signal. */
   assert(ksync->transfer(ksync, kdst, 5, cpu_src, 0, 0) == 0);
   assert(ktl->signals == 1u && ktl->value == 5ull);
   /* A later point advances the kernel timeline again, and never regresses it. */
   assert(ksync->transfer(ksync, kdst, 9, cpu_src, 0, 0) == 0);
   assert(ktl->signals == 2u && ktl->value == 9ull);
   assert(ksync->transfer(ksync, kdst, 7, cpu_src, 0, 0) == 0);
   assert(ktl->signals == 2u && ktl->value == 9ull);
   /* GPU-pending sources after their seqno retired are signalled just the same. */
   uint32_t gpu_src = 0, kdst2 = 0;
   assert(ksync->create(ksync, 0, &gpu_src) == 0);
   assert(acd_sync_register_khandle(ksync, 78u, 0ull, &kdst2) == 0 && kdst2 != 0u);
   assert(acd_sync_cs_attach(ksync, gpu_src, 0, 42ull) == 0); /* GFX seqnos carry no ring tag */
   progress->complete[ACD_RING_GFX] = 42;
   assert(ksync->transfer(ksync, kdst2, 3, gpu_src, 0, 0) == 0);
   assert(ktl->signals == 3u && ktl->value == 9ull);

   /* GPU-pending source still in flight MUST wait for retirement before advancing kernel timeline. */
   uint32_t inflight_src = 0, kdst3 = 0;
   assert(ksync->create(ksync, 0, &inflight_src) == 0);
   assert(acd_sync_register_khandle(ksync, 79u, 0ull, &kdst3) == 0 && kdst3 != 0u);
   assert(acd_sync_cs_attach(ksync, inflight_src, 0, 50ull) == 0);
   tb.wait_calls = 0;
   tb.auto_complete_after_waits = 2;
   assert(ksync->transfer(ksync, kdst3, 12, inflight_src, 0, 0) == 0);
   assert(tb.wait_calls == 2 && progress->complete[ACD_RING_GFX] == 50ull);
   assert(ktl->signals == 4u && ktl->value == 12ull);
   tb.auto_complete_after_waits = 0;

   /* DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE (VK_SYNC_WAIT_PENDING):
    * - Unsubmitted point returns ETIME immediately on zero timeout.
    * - Submitted but still in-flight (P_PENDING) point succeeds immediately WITHOUT calling wait_seq.
    * - Normal wait (without WAIT_AVAILABLE) on the same in-flight point still returns ETIME. */
   uint32_t avail_tl = 0;
   uint64_t pt20 = 20ull;
   assert(ksync->create(ksync, 0, &avail_tl) == 0);
   errno = 0;
   assert(ksync->timeline_wait(ksync, &avail_tl, &pt20, 1, 0,
                               DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL |
                               DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT |
                               DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE, NULL) == -1 && errno == ETIME);
   assert(acd_sync_cs_attach(ksync, avail_tl, 20ull, 60ull) == 0);
   tb.wait_calls = 0;
   assert(ksync->timeline_wait(ksync, &avail_tl, &pt20, 1, 0,
                               DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL |
                               DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT |
                               DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE, NULL) == 0);
   assert(tb.wait_calls == 0);
   errno = 0;
   assert(ksync->timeline_wait(ksync, &avail_tl, &pt20, 1, 0,
                               DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL |
                               DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, NULL) == -1 && errno == ETIME);
   assert(tb.wait_calls > 0);
   ksync->finalize(ksync);

   sync->finalize(sync);
   puts("acd_vcn_sync_test: PASS");
   return 0;
}
