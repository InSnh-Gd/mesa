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

static int
wait_seq(void *context, uint64_t seq, uint64_t timeout, bool *busy, uint64_t *retired)
{
   struct queue_progress *progress = context;
   const uint32_t ring = (seq & RDNA4N_SEQ_RING_VCN) ? ACD_RING_VCN :
                         (seq & RDNA4N_SEQ_RING_COMPUTE) ? ACD_RING_COMPUTE : ACD_RING_GFX;
   const uint64_t tags = seq & (RDNA4N_SEQ_RING_VCN | RDNA4N_SEQ_RING_COMPUTE);
   (void)timeout;
   progress->requested = seq;
   *busy = (seq & ~tags) > progress->complete[ring];
   *retired = tags | progress->complete[ring];
   return 0;
}

int
main(void)
{
   struct queue_progress progress = {0};
   struct acd_sync_backend backend = {.wait_seq = wait_seq, .ctx = &progress};
   struct util_sync_provider *sync = acd_sync_provider_create(&backend);
   assert(sync);
   uint32_t video = 0, timeline = 0;
   assert(sync->create(sync, 0, &video) == 0);
   assert(sync->create(sync, 0, &timeline) == 0);

   const uint64_t seq = RDNA4N_SEQ_RING_VCN | 5;
   assert(acd_sync_cs_attach(sync, video, 0, seq) == 0);
   assert(sync->transfer(sync, timeline, 10, video, 0, 0) == 0);
   assert(acd_sync_cs_wait_ready(sync, 1u << ACD_RING_VCN, timeline, 10, 0) == 0);
   assert(progress.requested == 0);

   progress.complete[ACD_RING_GFX] = 99;
   progress.complete[ACD_RING_COMPUTE] = 99;
   assert(acd_sync_cs_wait_ready(sync, 1u << ACD_RING_GFX, timeline, 10, 0) == -ETIME);
   assert(progress.requested == seq);
   progress.complete[ACD_RING_VCN] = 5;
   assert(acd_sync_cs_wait_ready(sync, 1u << ACD_RING_COMPUTE, timeline, 10, 0) == 0);

   const uint64_t compute = RDNA4N_SEQ_RING_COMPUTE | 100;
   assert(acd_sync_cs_attach(sync, timeline, 11, compute) == 0);
   assert(acd_sync_cs_wait_ready(sync, 1u << ACD_RING_VCN, timeline, 11, 0) == -ETIME);
   assert(progress.requested == compute);
   progress.complete[ACD_RING_COMPUTE] = 100;
   assert(acd_sync_cs_wait_ready(sync, 1u << ACD_RING_VCN, timeline, 11, 0) == 0);

   sync->finalize(sync);
   puts("acd_vcn_sync_test: PASS");
   return 0;
}
