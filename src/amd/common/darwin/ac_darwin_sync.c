/*
 * SPDX-License-Identifier: MIT
 *
 * Userspace sync provider for the Darwin ac_drm backend: binary and timeline
 * syncobjs kept entirely in this process (there is no DRM syncobj on macOS).
 *
 * S1c: a payload is signalled either by the CPU (signal / timeline_signal /
 * CREATE_SIGNALED) or by a kext sequence number.  A submit attaches the seqno
 * it got back to each SYNCOBJ_OUT / TIMELINE_SIGNAL (handle, point); the point
 * counts as signalled once WaitSeq reports that seqno retired.  A point that is
 * neither signalled nor attached is "not yet submitted": waits block
 * (WAIT_FOR_SUBMIT semantics) until a submit attaches it or the CPU signals it.
 * sync_file and fd import/export are not available (-ENOSYS).
 */

#include <errno.h>
#include <stdint.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "drm-uapi/drm.h"
#include "ac_darwin_drm.h"
#include "ac_darwin_umq.h"
#include "rdna4_native_abi.h"
#include "util/u_sync_provider.h"

/* Longest slice of one backend wait: a CPU signal or a new attach is noticed within it. */
#define ACD_SYNC_POLL_NS 20000000ull

struct acd_tl_entry {
   uint64_t point;
   uint64_t seq[ACD_NUM_RINGS]; /* per-ring pending seqnos (both nonzero for gang submits) */
   uint32_t ring_mask;          /* original producer ring mask when attached */
};

struct acd_syncobj {
   bool in_use;
   bool bin_cpu;                       /* binary payload signalled (CPU, or retired seqno(s) folded in) */
   uint64_t bin_seq[ACD_NUM_RINGS];    /* binary payload pending per ring (0 = none) */
   uint32_t bin_retired_mask;          /* rings already folded out of bin_seq */
   uint32_t last_ring_mask;            /* producer ring mask for bin_cpu (0 = CPU / unknown) */
   uint64_t point;                     /* highest signalled timeline point (CPU, or retired seqno(s) folded in) */
   uint32_t last_tl_ring_mask;         /* producer ring mask for highest folded timeline point (0 = CPU / kernel) */
   struct acd_tl_entry *tl;            /* timeline points pending on kernel seqnos */
   uint32_t tl_n, tl_cap;
   uint32_t khandle;                   /* non-zero: kernel ABI 2.0 timeline syncobj handle */
};

/* State shared by a provider and its clones (vk_device owns a clone; the handle space is common). */
struct acd_sync {
   int refcount;
   pthread_mutex_t mtx;
   pthread_cond_t cond;
   struct acd_syncobj *objs;
   uint32_t count;
   struct acd_sync_backend be;
   uint64_t known_retired[ACD_NUM_RINGS]; /* highest raw seqno known retired per ring (atomic) */
};

struct acd_sync_handle {
   struct util_sync_provider base;
   struct acd_sync *st;
};

/* The provider ops follow the DRM provider's convention (util_sync_provider_drm): -1 with errno set.
 * vk_drm_syncobj.c tests `errno == ETIME` after a failed wait. */
#define SYNC_FAIL(e) (errno = (e), -1)

enum pstate { P_DONE, P_PENDING, P_UNSUBMITTED };

static inline uint32_t
seq_ring(uint64_t seq)
{
   if (seq == RDNA4N_SEQ_LAST)
      return ACD_RING_GFX;
   if (seq & ACD_SEQ_RING_UMQ)
      return (seq & RDNA4N_SEQ_RING_COMPUTE) ? ACD_RING_UMQ_COMPUTE : ACD_RING_UMQ_GFX;
   if (seq & RDNA4N_SEQ_RING_SDMA)
      return ACD_RING_SDMA;
   if (seq & RDNA4N_SEQ_RING_VCN)
      return ACD_RING_VCN;
   return (seq & RDNA4N_SEQ_RING_COMPUTE) ? ACD_RING_COMPUTE : ACD_RING_GFX;
}

static inline uint64_t
seq_raw(uint64_t seq)
{
   return seq & ~(RDNA4N_SEQ_RING_COMPUTE | RDNA4N_SEQ_RING_VCN | RDNA4N_SEQ_RING_SDMA | ACD_SEQ_RING_UMQ);
}

static uint32_t
pending_mask(const uint64_t seq[ACD_NUM_RINGS])
{
   uint32_t mask = 0;
   for (uint32_t ring = 0; ring < ACD_NUM_RINGS; ring++) {
      if (seq[ring])
         mask |= 1u << ring;
   }
   return mask;
}

static uint64_t
next_pending_seq(const uint64_t seq[ACD_NUM_RINGS], uint32_t *cursor, uint64_t *slice)
{
   const uint32_t mask = pending_mask(seq);
   if ((mask & (mask - 1)) && *slice > 1000000ull)
      *slice = 1000000ull;
   for (uint32_t candidate = 0; candidate < ACD_NUM_RINGS; candidate++) {
      const uint32_t ring = *cursor;
      *cursor = (ring + 1) % ACD_NUM_RINGS;
      if (seq[ring])
         return seq[ring];
   }
   return 0;
}

static inline bool
seq_is_retired(struct acd_sync *s, uint64_t seq)
{
   const uint32_t r = seq_ring(seq);
   const uint64_t raw = seq_raw(seq);
   uint64_t ret = __atomic_load_n(&s->known_retired[r], __ATOMIC_RELAXED);
   if (raw <= ret)
      return true;
   if (s->be.peek_retired) {
      const uint64_t live = s->be.peek_retired(s->be.ctx, r);
      if (live > ret) {
         uint64_t cur = ret;
         while (live > cur &&
                !__atomic_compare_exchange_n(&s->known_retired[r], &cur, live, false,
                                             __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            ;
         return raw <= live;
      }
   }
   return false;
}

static struct acd_sync *
to_sync(struct util_sync_provider *p)
{
   return ((struct acd_sync_handle *)p)->st;
}

static uint64_t
now_mono_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static struct acd_syncobj *
lookup(struct acd_sync *s, uint32_t handle)
{
   if (handle == 0 || handle > s->count || !s->objs[handle - 1].in_use)
      return NULL;
   return &s->objs[handle - 1];
}

static void
note_retired(struct acd_sync *s, uint64_t retired)
{
   const uint32_t r = seq_ring(retired);
   const uint64_t raw = seq_raw(retired);
   uint64_t cur = __atomic_load_n(&s->known_retired[r], __ATOMIC_RELAXED);
   while (raw > cur &&
          !__atomic_compare_exchange_n(&s->known_retired[r], &cur, raw, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
      ;
}

static inline void
pack_seq_pair(uint64_t out[ACD_NUM_RINGS], uint64_t seq0, uint64_t seq1)
{
   memset(out, 0, ACD_NUM_RINGS * sizeof(*out));
   const uint64_t in[2] = {seq0, seq1};
   for (uint32_t i = 0; i < 2; i++) {
      if (!in[i])
         continue;
      const uint32_t r = seq_ring(in[i]);
      if (out[r] == 0 || seq_raw(in[i]) > seq_raw(out[r]))
         out[r] = in[i];
   }
}

/* Fold every attached seqno that is known retired into the plain payload. */
static void
fold(struct acd_sync *s, struct acd_syncobj *o)
{
   if (pending_mask(o->bin_seq)) {
      uint32_t retired_mask = 0u;
      for (uint32_t r = 0; r < ACD_NUM_RINGS; r++)
         if (o->bin_seq[r] && seq_is_retired(s, o->bin_seq[r])) {
            retired_mask |= 1u << r;
            o->bin_seq[r] = 0;
         }
      if (retired_mask)
         o->bin_retired_mask |= retired_mask;
      if (!pending_mask(o->bin_seq)) {
         o->bin_cpu = true;
         o->last_ring_mask = o->bin_retired_mask;
         o->bin_retired_mask = 0u;
      }
   }
   for (uint32_t i = 0; i < o->tl_n;) {
      for (uint32_t r = 0; r < ACD_NUM_RINGS; r++)
         if (o->tl[i].seq[r] && seq_is_retired(s, o->tl[i].seq[r]))
            o->tl[i].seq[r] = 0;
      if (!pending_mask(o->tl[i].seq)) {
         if (o->tl[i].point >= o->point) {
            o->point = o->tl[i].point;
            o->last_tl_ring_mask = o->tl[i].ring_mask;
         }
         o->tl[i] = o->tl[--o->tl_n];
      } else {
         i++;
      }
   }
}

/* Payload state of (o, point); for P_PENDING seq[r] holds the earliest pending seqno on ring r
 * across all entries satisfying >= point (so multi-point cross-ring waits poll every active ring). */
static enum pstate
point_state(struct acd_sync *s, struct acd_syncobj *o, uint64_t point, uint64_t seq[ACD_NUM_RINGS])
{
   fold(s, o);
   memset(seq, 0, ACD_NUM_RINGS * sizeof(*seq));
   if (point == 0) {
      if (o->bin_cpu)
         return P_DONE;
      if (pending_mask(o->bin_seq)) {
         memcpy(seq, o->bin_seq, sizeof(o->bin_seq));
         return P_PENDING;
      }
      return P_UNSUBMITTED;
   }
   if (o->point >= point)
      return P_DONE;
   for (uint32_t i = 0; i < o->tl_n; i++) {
      if (o->tl[i].point < point)
         continue;
      for (uint32_t r = 0; r < ACD_NUM_RINGS; r++) {
         const uint64_t candidate = o->tl[i].seq[r];
         if (candidate && (seq[r] == 0 || seq_raw(candidate) < seq_raw(seq[r])))
            seq[r] = candidate;
      }
   }
   return pending_mask(seq) ? P_PENDING : P_UNSUBMITTED;
}

/* True if an already-queued submission solely on target_ring_mask guarantees (o, point) retires
 * before the next submission on that same single ring by hardware FIFO order. */
static bool
point_satisfied_on_same_ring(const struct acd_syncobj *o, uint64_t point, uint32_t target_ring_mask)
{
   if (target_ring_mask == 0 || (target_ring_mask & (target_ring_mask - 1)))
      return false;
   /* Multi-slot SDMA queues execute concurrently out of order across slots,
    * so SDMA -> SDMA waits must not be elided as single-ring FIFO. */
   if (target_ring_mask == (1u << ACD_RING_SDMA))
      return false;
   if (point == 0)
      return pending_mask(o->bin_seq) == target_ring_mask;
   for (uint32_t i = 0; i < o->tl_n; i++) {
      if (o->tl[i].point >= point && pending_mask(o->tl[i].seq) == target_ring_mask)
         return true;
   }
   return false;
}

/* Clears one individually completed out-of-order SDMA seqno across active syncobjs without
 * advancing known_retired[ACD_RING_SDMA] past older in-flight SDMA submissions. Caller holds s->mtx. */
static void
mark_sdma_seq_done_locked(struct acd_sync *s, uint64_t done_seq)
{
   if (!done_seq)
      return;
   for (uint32_t idx = 0; idx < s->count; idx++) {
      struct acd_syncobj *o = &s->objs[idx];
      if (!o->in_use)
         continue;
      bool touched = false;
      if (o->bin_seq[ACD_RING_SDMA] == done_seq) {
         o->bin_seq[ACD_RING_SDMA] = 0;
         o->bin_retired_mask |= 1u << ACD_RING_SDMA;
         if (!pending_mask(o->bin_seq)) {
            o->bin_cpu = true;
            o->last_ring_mask = o->bin_retired_mask;
            o->bin_retired_mask = 0u;
         }
         touched = true;
      }
      for (uint32_t j = 0; j < o->tl_n; j++) {
         if (o->tl[j].seq[ACD_RING_SDMA] == done_seq) {
            o->tl[j].seq[ACD_RING_SDMA] = 0;
            touched = true;
         }
      }
      if (touched)
         fold(s, o);
   }
}

/* Single-entry lookup for sync_transfer: copies the exact ring pair of one satisfying entry. */
static enum pstate
transfer_state(struct acd_sync *s, struct acd_syncobj *o, uint64_t point, uint64_t seq[ACD_NUM_RINGS])
{
   fold(s, o);
   memset(seq, 0, ACD_NUM_RINGS * sizeof(*seq));
   if (point == 0) {
      if (o->bin_cpu)
         return P_DONE;
      if (pending_mask(o->bin_seq)) {
         memcpy(seq, o->bin_seq, sizeof(o->bin_seq));
         return P_PENDING;
      }
      return P_UNSUBMITTED;
   }
   if (o->point >= point)
      return P_DONE;
   int best = -1;
   for (uint32_t i = 0; i < o->tl_n; i++) {
      if (o->tl[i].point >= point && (best < 0 || o->tl[i].point < o->tl[best].point))
         best = (int)i;
   }
   if (best < 0)
      return P_UNSUBMITTED;
   memcpy(seq, o->tl[best].seq, sizeof(o->tl[best].seq));
   return P_PENDING;
}

static int
backend_wait(struct acd_sync *s, uint64_t seq, uint64_t rel_ns, uint64_t *ooo_sdma_done)
{
   if (ooo_sdma_done)
      *ooo_sdma_done = 0;
   bool busy = false;
   uint64_t retired = 0;
   int r = s->be.wait_seq(s->be.ctx, seq, rel_ns, &busy, &retired);
   if (r == -ETIME)
      r = -ECANCELED; /* the kernel's -ETIME is "device hung", not a wait timeout */
   if (r)
      return r;
   note_retired(s, retired);
   if (!busy) {
      if (seq_ring(seq) == ACD_RING_SDMA) {
         if (ooo_sdma_done)
            *ooo_sdma_done = seq;
      } else {
         note_retired(s, seq);
      }
   }
   return 0;
}

static int
sync_create(struct util_sync_provider *p, uint32_t flags, uint32_t *handle)
{
   struct acd_sync *s = to_sync(p);
   pthread_mutex_lock(&s->mtx);
   uint32_t i;
   for (i = 0; i < s->count && s->objs[i].in_use; i++)
      ;
   if (i == s->count) {
      struct acd_syncobj *n = realloc(s->objs, (s->count + 16) * sizeof(*n));
      if (!n) {
         pthread_mutex_unlock(&s->mtx);
         return SYNC_FAIL(ENOMEM);
      }
      memset(n + s->count, 0, 16 * sizeof(*n));
      s->objs = n;
      s->count += 16;
   }
   free(s->objs[i].tl);
   s->objs[i] = (struct acd_syncobj){.in_use = true, .bin_cpu = !!(flags & DRM_SYNCOBJ_CREATE_SIGNALED)};
   *handle = i + 1;
   pthread_mutex_unlock(&s->mtx);
   return 0;
}

static int
sync_destroy(struct util_sync_provider *p, uint32_t handle)
{
   struct acd_sync *s = to_sync(p);
   uint32_t khandle = 0;
   pthread_mutex_lock(&s->mtx);
   struct acd_syncobj *o = lookup(s, handle);
   if (o) {
      khandle = o->khandle;
      free(o->tl);
      *o = (struct acd_syncobj){0};
   }
   pthread_mutex_unlock(&s->mtx);
   if (khandle && s->be.tl_destroy)
      (void)s->be.tl_destroy(s->be.ctx, khandle);
   return o ? 0 : SYNC_FAIL(EINVAL);
}

static int
sync_handle_to_fd(struct util_sync_provider *p, uint32_t handle, int *out_obj_fd)
{
   return SYNC_FAIL(ENOSYS);
}

static int
sync_fd_to_handle(struct util_sync_provider *p, int obj_fd, uint32_t *handle)
{
   return SYNC_FAIL(ENOSYS);
}

static int
sync_import_sync_file(struct util_sync_provider *p, uint32_t handle, int sync_file_fd)
{
   return SYNC_FAIL(ENOSYS);
}

static int
sync_export_sync_file(struct util_sync_provider *p, uint32_t handle, int *out_sync_file_fd)
{
   return SYNC_FAIL(ENOSYS);
}

/* timeout_nsec is an absolute CLOCK_MONOTONIC time, as in the DRM ioctls (INT64_MAX = forever). */
static int
wait_generic(struct acd_sync *s, uint32_t *handles, const uint64_t *points, unsigned n, int64_t timeout_nsec,
             unsigned flags, uint32_t *first_signaled)
{
   const bool infinite = timeout_nsec == INT64_MAX;
   const bool wait_avail = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE) != 0;
   const uint64_t deadline = infinite ? UINT64_MAX : timeout_nsec < 0 ? 0 : (uint64_t)timeout_nsec;
   bool final_poll = false;
   uint32_t rr = 0;
   uint32_t krr = 0;

   for (;;) {
      unsigned done = 0;
      int first = -1;
      uint64_t pend_min[ACD_NUM_RINGS] = {0};
      uint32_t k_wait_h = 0, k_wait_kh = 0;
      uint64_t k_wait_pt = 0;
      unsigned k_pend_n = 0;

      pthread_mutex_lock(&s->mtx);
      for (unsigned i = 0; i < n; i++) {
         struct acd_syncobj *o = lookup(s, handles[i]);
         if (!o) {
            pthread_mutex_unlock(&s->mtx);
            return SYNC_FAIL(EINVAL);
         }
         const uint64_t pt = points ? points[i] : 0;
         if (o->khandle && pt > 0) {
            fold(s, o);
            bool avail_local = false;
            if (wait_avail && o->point < pt) {
               for (uint32_t j = 0; j < o->tl_n; j++) {
                  if (o->tl[j].point >= pt && pending_mask(o->tl[j].seq)) {
                     avail_local = true;
                     break;
                  }
               }
            }
            if (o->point >= pt || avail_local) {
               done++;
               if (first < 0)
                  first = i;
            } else {
               if (k_pend_n == 0 || k_pend_n == (krr % (k_pend_n + 1))) {
                  k_wait_h = handles[i];
                  k_wait_kh = o->khandle;
                  k_wait_pt = pt;
               }
               k_pend_n++;
            }
            continue;
         }
         uint64_t seq[ACD_NUM_RINGS];
         enum pstate st = point_state(s, o, pt, seq);
         if (st == P_DONE || (wait_avail && st == P_PENDING)) {
            done++;
            if (first < 0)
               first = i;
         } else if (st == P_PENDING) {
            for (uint32_t ring = 0; ring < ACD_NUM_RINGS; ring++) {
               if (seq[ring] && (pend_min[ring] == 0 || seq_raw(seq[ring]) < seq_raw(pend_min[ring])))
                  pend_min[ring] = seq[ring];
            }
         }
      }
      const bool ok = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) ? done == n : done > 0;
      if (ok) {
         pthread_mutex_unlock(&s->mtx);
         if (first_signaled)
            *first_signaled = first < 0 ? 0 : first;
         return 0;
      }

      const uint64_t now = now_mono_ns();
      if (!infinite && now >= deadline) {
         const bool can_poll_ring = pending_mask(pend_min) && s->be.wait_seq;
         const bool can_poll_k = k_pend_n > 0 && s->be.tl_wait;
         if ((can_poll_ring || can_poll_k) && !final_poll) {
            /* Expired (e.g. a zero-timeout status query): poll active rings & kernel timelines once, then re-evaluate. */
            final_poll = true;
            uint32_t poll_h[16];
            uint32_t poll_kh[16];
            uint64_t poll_pt[16];
            unsigned poll_n = 0;
            if (can_poll_k) {
               for (unsigned i = 0; i < n && poll_n < 16; i++) {
                  struct acd_syncobj *o = lookup(s, handles[i]);
                  const uint64_t pt = points ? points[i] : 0;
                  if (o && o->khandle && pt > 0 && o->point < pt) {
                     poll_h[poll_n] = handles[i];
                     poll_kh[poll_n] = o->khandle;
                     poll_pt[poll_n] = pt;
                     poll_n++;
                  }
               }
            }
            pthread_mutex_unlock(&s->mtx);
            if (can_poll_ring) {
               uint64_t ooo_sdma = 0;
               for (uint32_t ring = 0; ring < ACD_NUM_RINGS; ring++) {
                  if (!pend_min[ring])
                     continue;
                  uint64_t done_sdma = 0;
                  int r = backend_wait(s, pend_min[ring], 0, &done_sdma);
                  if (r)
                     return SYNC_FAIL(-r);
                  if (done_sdma)
                     ooo_sdma = done_sdma;
               }
               if (ooo_sdma) {
                  pthread_mutex_lock(&s->mtx);
                  mark_sdma_seq_done_locked(s, ooo_sdma);
                  pthread_mutex_unlock(&s->mtx);
               }
            }
            for (unsigned i = 0; i < poll_n; i++) {
               bool sat = false;
               uint64_t cur_val = 0;
               int r = s->be.tl_wait(s->be.ctx, poll_kh[i], poll_pt[i], 0, &sat, &cur_val);
               if (r)
                  return SYNC_FAIL(-r);
               pthread_mutex_lock(&s->mtx);
               struct acd_syncobj *o = lookup(s, poll_h[i]);
               if (o && o->khandle == poll_kh[i]) {
                  if (cur_val > o->point) {
                     o->point = cur_val;
                     o->last_tl_ring_mask = 0u;
                  }
                  if (sat && poll_pt[i] > o->point) {
                     o->point = poll_pt[i];
                     o->last_tl_ring_mask = 0u;
                  }
               }
               pthread_mutex_unlock(&s->mtx);
            }
            continue;
         }
         pthread_mutex_unlock(&s->mtx);
         return SYNC_FAIL(ETIME);
      }
      /* A single kernel-backed timeline wakes immediately on both GPU completion and CPU
       * tl_signal, so avoid redundant 20 ms round-trips on long compute frames. */
      const bool single_ktl_only =
         (n == 1 && k_pend_n == 1 && !pending_mask(pend_min) && done == 0 && s->be.tl_signal != NULL);
      const uint64_t cap_ns = single_ktl_only ? RDNA4N_WAIT_CAP_NS : ACD_SYNC_POLL_NS;
      uint64_t slice = infinite ? cap_ns : deadline - now;
      if (slice > cap_ns)
         slice = cap_ns;
      if ((k_pend_n > 1 || (k_pend_n > 0 && pending_mask(pend_min))) && slice > 1000000ull)
         slice = 1000000ull;

      const bool wait_k = k_wait_kh != 0 && s->be.tl_wait && (!pending_mask(pend_min) || !s->be.wait_seq || (krr & 1u) == 0u);
      krr++;
      if (wait_k) {
         pthread_mutex_unlock(&s->mtx);
         bool sat = false;
         uint64_t cur_val = 0;
         int r = s->be.tl_wait(s->be.ctx, k_wait_kh, k_wait_pt, slice, &sat, &cur_val);
         if (r)
            return SYNC_FAIL(-r);
         pthread_mutex_lock(&s->mtx);
         struct acd_syncobj *o = lookup(s, k_wait_h);
         if (o && o->khandle == k_wait_kh) {
            if (cur_val > o->point) {
               o->point = cur_val;
               o->last_tl_ring_mask = 0u;
            }
            if (sat && k_wait_pt > o->point) {
               o->point = k_wait_pt;
               o->last_tl_ring_mask = 0u;
            }
         }
         pthread_mutex_unlock(&s->mtx);
      } else if (pending_mask(pend_min) && s->be.wait_seq) {
         /* Wait on the kernel for the earliest pending seqno, without our lock.
          * When both rings are active, alternate short slices so WAIT_ANY wakes promptly on either ring. */
         const uint64_t wait_seq = next_pending_seq(pend_min, &rr, &slice);
         pthread_mutex_unlock(&s->mtx);
         uint64_t done_sdma = 0;
         int r = backend_wait(s, wait_seq, slice, &done_sdma);
         if (r)
            return SYNC_FAIL(-r);
         if (done_sdma) {
            pthread_mutex_lock(&s->mtx);
            mark_sdma_seq_done_locked(s, done_sdma);
            pthread_mutex_unlock(&s->mtx);
         }
      } else {
         /* Nothing pending: only a CPU signal or a submit's attach can change the state. */
         struct timespec dl;
         clock_gettime(CLOCK_REALTIME, &dl);
         uint64_t ns = (uint64_t)dl.tv_nsec + slice;
         dl.tv_sec += ns / 1000000000ull;
         dl.tv_nsec = ns % 1000000000ull;
         pthread_cond_timedwait(&s->cond, &s->mtx, &dl);
         pthread_mutex_unlock(&s->mtx);
      }
   }
}

static int
sync_wait(struct util_sync_provider *p, uint32_t *handles, unsigned num_handles, int64_t timeout_nsec,
          unsigned flags, uint32_t *first_signaled)
{
   return wait_generic(to_sync(p), handles, NULL, num_handles, timeout_nsec, flags, first_signaled);
}

static int
sync_timeline_wait(struct util_sync_provider *p, uint32_t *handles, uint64_t *points, unsigned num_handles,
                   int64_t timeout_nsec, unsigned flags, uint32_t *first_signaled)
{
   return wait_generic(to_sync(p), handles, points, num_handles, timeout_nsec, flags, first_signaled);
}

static int
sync_reset(struct util_sync_provider *p, const uint32_t *handles, uint32_t handle_count)
{
   struct acd_sync *s = to_sync(p);
   pthread_mutex_lock(&s->mtx);
   for (uint32_t i = 0; i < handle_count; i++) {
      struct acd_syncobj *o = lookup(s, handles[i]);
      if (!o) {
         pthread_mutex_unlock(&s->mtx);
         return SYNC_FAIL(EINVAL);
      }
      o->bin_cpu = false;
      memset(o->bin_seq, 0, sizeof(o->bin_seq));
      o->bin_retired_mask = 0u;
      o->last_ring_mask = 0u;
   }
   pthread_mutex_unlock(&s->mtx);
   return 0;
}

static int
sync_signal(struct util_sync_provider *p, const uint32_t *handles, uint32_t handle_count)
{
   struct acd_sync *s = to_sync(p);
   pthread_mutex_lock(&s->mtx);
   for (uint32_t i = 0; i < handle_count; i++) {
      struct acd_syncobj *o = lookup(s, handles[i]);
      if (!o) {
         pthread_mutex_unlock(&s->mtx);
         return SYNC_FAIL(EINVAL);
      }
      o->bin_cpu = true;
      memset(o->bin_seq, 0, sizeof(o->bin_seq));
      o->bin_retired_mask = 0u;
      o->last_ring_mask = 0u;
   }
   pthread_cond_broadcast(&s->cond);
   pthread_mutex_unlock(&s->mtx);
   return 0;
}

static int
sync_timeline_signal(struct util_sync_provider *p, const uint32_t *handles, uint64_t *points,
                     uint32_t handle_count)
{
   struct acd_sync *s = to_sync(p);
   uint32_t *khs = NULL;
   uint32_t kh_stack[16];
   bool any_kh = false;

   if (handle_count > 16) {
      khs = calloc(handle_count, sizeof(*khs));
      if (!khs)
         return SYNC_FAIL(ENOMEM);
   } else if (handle_count > 0) {
      memset(kh_stack, 0, handle_count * sizeof(*kh_stack));
      khs = kh_stack;
   }

   pthread_mutex_lock(&s->mtx);
   for (uint32_t i = 0; i < handle_count; i++) {
      struct acd_syncobj *o = lookup(s, handles[i]);
      if (!o) {
         pthread_mutex_unlock(&s->mtx);
         if (khs && khs != kh_stack)
            free(khs);
         return SYNC_FAIL(EINVAL);
      }
      if (o->khandle && s->be.tl_signal) {
         khs[i] = o->khandle;
         any_kh = true;
      } else if (points[i] > o->point) {
         o->point = points[i];
         o->last_tl_ring_mask = 0u;
      }
   }
   if (!any_kh) {
      pthread_cond_broadcast(&s->cond);
      pthread_mutex_unlock(&s->mtx);
      if (khs && khs != kh_stack)
         free(khs);
      return 0;
   }
   pthread_mutex_unlock(&s->mtx);

   int err = 0;
   for (uint32_t i = 0; i < handle_count; i++) {
      if (!khs[i])
         continue;
      int r = s->be.tl_signal(s->be.ctx, khs[i], points[i]);
      if (r && !err)
         err = r;
   }

   pthread_mutex_lock(&s->mtx);
   for (uint32_t i = 0; i < handle_count; i++) {
      if (!khs[i])
         continue;
      struct acd_syncobj *o = lookup(s, handles[i]);
      if (o && o->khandle == khs[i] && points[i] > o->point) {
         o->point = points[i];
         o->last_tl_ring_mask = 0u;
      }
   }
   pthread_cond_broadcast(&s->cond);
   pthread_mutex_unlock(&s->mtx);
   if (khs && khs != kh_stack)
      free(khs);
   return err ? SYNC_FAIL(-err) : 0;
}

static int
sync_query(struct util_sync_provider *p, uint32_t *handles, uint64_t *points, uint32_t handle_count,
           uint32_t flags)
{
   struct acd_sync *s = to_sync(p);
   uint32_t kh_stack[16];
   uint32_t *khs = NULL;
   bool any_kh = false;

   if (handle_count > 16) {
      khs = calloc(handle_count, sizeof(*khs));
      if (!khs)
         return SYNC_FAIL(ENOMEM);
   } else if (handle_count > 0) {
      memset(kh_stack, 0, handle_count * sizeof(*kh_stack));
      khs = kh_stack;
   }

   /* Refresh the retired seqno once (zero-timeout WaitSeq on the newest pending one) and collect kernel timelines. */
   uint64_t newest[ACD_NUM_RINGS] = {0};
   pthread_mutex_lock(&s->mtx);
   for (uint32_t i = 0; i < handle_count; i++) {
      struct acd_syncobj *o = lookup(s, handles[i]);
      if (!o)
         continue;
      if (o->khandle && s->be.tl_query) {
         khs[i] = o->khandle;
         any_kh = true;
      }
      if (s->be.wait_seq) {
         for (uint32_t j = 0; j < o->tl_n; j++) {
            for (uint32_t ring = 0; ring < ACD_NUM_RINGS; ring++) {
               const uint64_t q = o->tl[j].seq[ring];
               if (q && (newest[ring] == 0 || seq_raw(q) > seq_raw(newest[ring])))
                  newest[ring] = q;
            }
         }
      }
   }
   pthread_mutex_unlock(&s->mtx);

   if (s->be.wait_seq) {
      uint64_t ooo_sdma = 0;
      for (uint32_t ring = 0; ring < ACD_NUM_RINGS; ring++) {
         if (newest[ring] && !seq_is_retired(s, newest[ring])) {
            uint64_t done_sdma = 0;
            int r = backend_wait(s, newest[ring], 0, &done_sdma);
            if (r) {
               if (khs && khs != kh_stack)
                  free(khs);
               return SYNC_FAIL(-r);
            }
            if (done_sdma)
               ooo_sdma = done_sdma;
         }
      }
      if (ooo_sdma) {
         pthread_mutex_lock(&s->mtx);
         mark_sdma_seq_done_locked(s, ooo_sdma);
         pthread_mutex_unlock(&s->mtx);
      }
   }

   if (any_kh) {
      for (uint32_t i = 0; i < handle_count; i++) {
         if (!khs[i])
            continue;
         uint64_t kval = 0, kflags = 0;
         int r = s->be.tl_query(s->be.ctx, khs[i], &kval, &kflags);
         if (r) {
            if (khs && khs != kh_stack)
               free(khs);
            return SYNC_FAIL(-r);
         }
         if (kflags & RDNA4N_TIMELINE_STATE_POISONED) {
            if (khs && khs != kh_stack)
               free(khs);
            return SYNC_FAIL(ECANCELED);
         }
         pthread_mutex_lock(&s->mtx);
         struct acd_syncobj *o = lookup(s, handles[i]);
         if (o && o->khandle == khs[i] && kval > o->point) {
            o->point = kval;
            o->last_tl_ring_mask = 0u;
         }
         pthread_mutex_unlock(&s->mtx);
      }
   }

   if (khs && khs != kh_stack)
      free(khs);

   pthread_mutex_lock(&s->mtx);
   for (uint32_t i = 0; i < handle_count; i++) {
      struct acd_syncobj *o = lookup(s, handles[i]);
      if (!o) {
         pthread_mutex_unlock(&s->mtx);
         return SYNC_FAIL(EINVAL);
      }
      fold(s, o);
      points[i] = o->point;
   }
   pthread_mutex_unlock(&s->mtx);
   return 0;
}

static int
sync_transfer(struct util_sync_provider *p, uint32_t dst_handle, uint64_t dst_point, uint32_t src_handle,
              uint64_t src_point, uint32_t flags)
{
   struct acd_sync *s = to_sync(p);
   pthread_mutex_lock(&s->mtx);
   struct acd_syncobj *dst = lookup(s, dst_handle);
   struct acd_syncobj *src = lookup(s, src_handle);
   if (!dst || !src) {
      pthread_mutex_unlock(&s->mtx);
      return SYNC_FAIL(EINVAL);
   }
   uint64_t seq[ACD_NUM_RINGS];
   enum pstate st = transfer_state(s, src, src_point, seq);
   if (st == P_UNSUBMITTED) {
      /* nothing to transfer yet (the fence does not exist) */
      pthread_mutex_unlock(&s->mtx);
      return SYNC_FAIL(EINVAL);
   }
   const uint32_t src_done_mask = src_point ? src->last_tl_ring_mask : src->last_ring_mask;
   /* A kernel-backed timeline destination is observed directly by cross-process consumers via the
    * kernel timeline value. If the source payload is still GPU-pending, wait for every pending
    * ring seqno to retire BEFORE signalling the kernel timeline so consumers never observe an
    * in-flight frame early. */
   const uint32_t khandle = dst->khandle;
   const bool kernel_dst = khandle && dst_point && s->be.tl_signal;
   if (kernel_dst) {
      dst->last_tl_ring_mask = src_done_mask;
      if (dst_point <= dst->point) {
         /* Already at (or past) this point; nothing to advance. */
         pthread_cond_broadcast(&s->cond);
         pthread_mutex_unlock(&s->mtx);
         return 0;
      }
      pthread_mutex_unlock(&s->mtx);
      if (st == P_PENDING && s->be.wait_seq) {
         for (uint32_t ring = 0; ring < ACD_NUM_RINGS; ring++) {
            if (!seq[ring])
               continue;
            for (;;) {
               uint64_t done_sdma = 0;
               int wr = backend_wait(s, seq[ring], RDNA4N_WAIT_CAP_NS, &done_sdma);
               if (wr)
                  return SYNC_FAIL(-wr);
               if (done_sdma) {
                  pthread_mutex_lock(&s->mtx);
                  mark_sdma_seq_done_locked(s, done_sdma);
                  pthread_mutex_unlock(&s->mtx);
                  break;
               }
               if (seq_is_retired(s, seq[ring]))
                  break;
            }
         }
      }
      int r = s->be.tl_signal(s->be.ctx, khandle, dst_point);
      if (r)
         return SYNC_FAIL(-r);
      pthread_mutex_lock(&s->mtx);
      dst = lookup(s, dst_handle);
      if (dst && dst->khandle == khandle && dst_point > dst->point)
         dst->point = dst_point;
      pthread_cond_broadcast(&s->cond);
      pthread_mutex_unlock(&s->mtx);
      return 0;
   } else if (dst_point) {
      if (st == P_DONE) {
         if (dst_point >= dst->point) {
            dst->point = dst_point;
            dst->last_tl_ring_mask = src_done_mask;
         }
      } else {
         if (dst->tl_n == dst->tl_cap) {
            uint32_t ncap = dst->tl_cap ? dst->tl_cap * 2 : 8;
            struct acd_tl_entry *t = realloc(dst->tl, ncap * sizeof(*t));
            if (!t) {
               pthread_mutex_unlock(&s->mtx);
               return SYNC_FAIL(ENOMEM);
            }
            dst->tl = t;
            dst->tl_cap = ncap;
         }
         struct acd_tl_entry *entry = &dst->tl[dst->tl_n++];
         entry->point = dst_point;
         memcpy(entry->seq, seq, sizeof(entry->seq));
         entry->ring_mask = pending_mask(seq);
      }
   } else if (st == P_DONE) {
      dst->bin_cpu = true;
      memset(dst->bin_seq, 0, sizeof(dst->bin_seq));
      dst->bin_retired_mask = 0u;
      dst->last_ring_mask = src_done_mask;
   } else {
      dst->bin_cpu = false;
      memcpy(dst->bin_seq, seq, sizeof(dst->bin_seq));
      dst->bin_retired_mask = 0u;
      dst->last_ring_mask = 0u;
   }
   pthread_cond_broadcast(&s->cond);
   pthread_mutex_unlock(&s->mtx);
   return 0;
}

static struct util_sync_provider *make_handle(struct acd_sync *st);

static void
sync_finalize(struct util_sync_provider *p)
{
   struct acd_sync_handle *h = (struct acd_sync_handle *)p;
   struct acd_sync *s = h->st;
   free(h);
   if (__atomic_sub_fetch(&s->refcount, 1, __ATOMIC_ACQ_REL) != 0)
      return;
   /* Note: acd_core_destroy closes the kext connection (which drains kernel timeline
    * handles for the session) BEFORE finalizing s, so do not invoke s->be.tl_destroy here. */
   for (uint32_t i = 0; i < s->count; i++)
      free(s->objs[i].tl);
   pthread_cond_destroy(&s->cond);
   pthread_mutex_destroy(&s->mtx);
   free(s->objs);
   free(s);
}

static struct util_sync_provider *
sync_clone(struct util_sync_provider *p)
{
   /* Same handle space: a syncobj created through the device is visible through the clone. */
   struct acd_sync *s = to_sync(p);
   __atomic_add_fetch(&s->refcount, 1, __ATOMIC_RELAXED);
   struct util_sync_provider *c = make_handle(s);
   if (!c)
      __atomic_sub_fetch(&s->refcount, 1, __ATOMIC_RELAXED);
   return c;
}

/* ---- called by the CS path (ac_darwin_drm.c) ---- */

int
acd_sync_cs_wait_ready_ex(struct util_sync_provider *p, uint32_t target_ring_mask, uint32_t handle, uint64_t point,
                          uint64_t timeout_ns, bool *out_cross_ring)
{
   struct acd_sync *s = to_sync(p);
   const uint64_t deadline = now_mono_ns() + timeout_ns;
   bool final_poll = false;
   uint32_t rr = 0;

   if (out_cross_ring)
      *out_cross_ring = false;

   pthread_mutex_lock(&s->mtx);
   for (;;) {
      struct acd_syncobj *o = lookup(s, handle);
      if (!o) {
         pthread_mutex_unlock(&s->mtx);
         return -EINVAL;
      }
      if (o->khandle && point > 0) {
         if (out_cross_ring)
            *out_cross_ring = true;
         fold(s, o);
         if (o->point >= point) {
            pthread_mutex_unlock(&s->mtx);
            return 0;
         }
         if (!s->be.tl_wait) {
            pthread_mutex_unlock(&s->mtx);
            return -ENOSYS;
         }
         const uint32_t kh = o->khandle;
         const uint64_t now = now_mono_ns();
         if (now >= deadline) {
            if (final_poll) {
               pthread_mutex_unlock(&s->mtx);
               return -ETIME;
            }
            final_poll = true;
            pthread_mutex_unlock(&s->mtx);
            bool sat = false;
            uint64_t cur_val = 0;
            int r = s->be.tl_wait(s->be.ctx, kh, point, 0, &sat, &cur_val);
            if (r)
               return r;
            pthread_mutex_lock(&s->mtx);
            struct acd_syncobj *o2 = lookup(s, handle);
            if (o2 && o2->khandle == kh) {
               if (cur_val > o2->point) {
                  o2->point = cur_val;
                  o2->last_tl_ring_mask = 0u;
               }
               if (sat && point > o2->point) {
                  o2->point = point;
                  o2->last_tl_ring_mask = 0u;
               }
            }
            continue;
         }
         const uint64_t cap_ns = s->be.tl_signal ? RDNA4N_WAIT_CAP_NS : ACD_SYNC_POLL_NS;
         uint64_t slice = deadline - now;
         if (slice > cap_ns)
            slice = cap_ns;
         pthread_mutex_unlock(&s->mtx);
         bool sat = false;
         uint64_t cur_val = 0;
         int r = s->be.tl_wait(s->be.ctx, kh, point, slice, &sat, &cur_val);
         if (r)
            return r;
         pthread_mutex_lock(&s->mtx);
         struct acd_syncobj *o2 = lookup(s, handle);
         if (o2 && o2->khandle == kh) {
            if (cur_val > o2->point) {
               o2->point = cur_val;
               o2->last_tl_ring_mask = 0u;
            }
            if (sat && point > o2->point) {
               o2->point = point;
               o2->last_tl_ring_mask = 0u;
            }
         }
         continue;
      }
      uint64_t seq[ACD_NUM_RINGS];
      enum pstate st = point_state(s, o, point, seq);
      if (st == P_DONE) {
         if (out_cross_ring) {
            const uint32_t prod_mask = (point == 0) ? o->last_ring_mask : o->last_tl_ring_mask;
            if (prod_mask == 0u || prod_mask != target_ring_mask || (prod_mask & (prod_mask - 1u)) != 0u)
               *out_cross_ring = true;
         }
         pthread_mutex_unlock(&s->mtx);
         return 0;
      }
      if (st == P_PENDING) {
         /* Same single ring: hardware FIFO guarantees ordering with zero CPU wait. */
         if (point_satisfied_on_same_ring(o, point, target_ring_mask)) {
            pthread_mutex_unlock(&s->mtx);
            return 0;
         }
         if (out_cross_ring)
            *out_cross_ring = true;
         /* Cross-ring (or gang) dependency: wait for producer ring(s) to retire before submit. */
         if (!s->be.wait_seq) {
            pthread_mutex_unlock(&s->mtx);
            return 0;
         }
         uint64_t wait_rings[ACD_NUM_RINGS];
         memcpy(wait_rings, seq, sizeof(wait_rings));
         if (pending_mask(seq) & ~target_ring_mask) {
            for (uint32_t ring = 0; ring < ACD_NUM_RINGS; ring++) {
               if (ring != ACD_RING_SDMA && target_ring_mask == (1u << ring))
                  wait_rings[ring] = 0;
            }
         }

         const uint64_t now = now_mono_ns();
         if (now >= deadline) {
            if (final_poll) {
               pthread_mutex_unlock(&s->mtx);
               return -ETIME;
            }
            final_poll = true;
            pthread_mutex_unlock(&s->mtx);
            uint64_t ooo_sdma = 0;
            for (uint32_t ring = 0; ring < ACD_NUM_RINGS; ring++) {
               if (!wait_rings[ring])
                  continue;
               uint64_t done_sdma = 0;
               int r = backend_wait(s, wait_rings[ring], 0, &done_sdma);
               if (r)
                  return r;
               if (done_sdma)
                  ooo_sdma = done_sdma;
            }
            pthread_mutex_lock(&s->mtx);
            if (ooo_sdma)
               mark_sdma_seq_done_locked(s, ooo_sdma);
            continue;
         }
         uint64_t slice = deadline - now;
         if (slice > ACD_SYNC_POLL_NS)
            slice = ACD_SYNC_POLL_NS;
         const uint64_t wait_seq = next_pending_seq(wait_rings, &rr, &slice);
         pthread_mutex_unlock(&s->mtx);
         uint64_t done_sdma = 0;
         int r = backend_wait(s, wait_seq, slice, &done_sdma);
         if (r)
            return r;
         pthread_mutex_lock(&s->mtx);
         if (done_sdma)
            mark_sdma_seq_done_locked(s, done_sdma);
         continue;
      }
      const uint64_t now = now_mono_ns();
      if (now >= deadline) {
         pthread_mutex_unlock(&s->mtx);
         return -ETIME;
      }
      uint64_t slice = deadline - now;
      if (slice > 100000000ull)
         slice = 100000000ull;
      struct timespec dl;
      clock_gettime(CLOCK_REALTIME, &dl);
      uint64_t ns = (uint64_t)dl.tv_nsec + slice;
      dl.tv_sec += ns / 1000000000ull;
      dl.tv_nsec = ns % 1000000000ull;
      pthread_cond_timedwait(&s->cond, &s->mtx, &dl);
   }
}

int
acd_sync_cs_wait_ready(struct util_sync_provider *p, uint32_t target_ring_mask, uint32_t handle, uint64_t point,
                       uint64_t timeout_ns)
{
   return acd_sync_cs_wait_ready_ex(p, target_ring_mask, handle, point, timeout_ns, NULL);
}

static bool
merge_wait_seq(uint64_t *out_seqs, uint32_t max_seqs, uint32_t *count, uint64_t seq)
{
   const uint64_t raw = seq_raw(seq);
   if (raw == 0)
      return true;
   const uint32_t ring = seq_ring(seq);
   for (uint32_t i = 0; i < *count; i++) {
      if (ring == ACD_RING_SDMA) {
         /* Multi-slot SDMA seqnos may complete out of order across slots; preserve distinct seqnos. */
         if (out_seqs[i] == seq)
            return true;
      } else if (seq_ring(out_seqs[i]) == ring) {
         if (raw > seq_raw(out_seqs[i]))
            out_seqs[i] = seq;
         return true;
      }
   }
   if (*count >= max_seqs)
      return false;
   out_seqs[(*count)++] = seq;
   return true;
}

static bool
seq_fifo_ordered(uint32_t target_ring_mask, uint64_t seq)
{
   const uint32_t ring = seq_ring(seq);
   if (ring == ACD_RING_SDMA)
      return false;
   return target_ring_mask == (1u << ring);
}

int
acd_sync_cs_extract_wait_seqs(struct util_sync_provider *p, uint32_t target_ring_mask,
                              uint32_t handle, uint64_t point,
                              uint64_t *out_seqs, uint32_t max_seqs,
                              uint32_t *in_out_count, bool *out_needs_cpu_wait)
{
   if (!p || !out_seqs || !in_out_count || !out_needs_cpu_wait)
      return -EINVAL;
   *out_needs_cpu_wait = false;

   struct acd_sync *s = to_sync(p);
   pthread_mutex_lock(&s->mtx);
   struct acd_syncobj *o = lookup(s, handle);
   if (!o) {
      pthread_mutex_unlock(&s->mtx);
      return -ENOENT;
   }
   fold(s, o);

   if (o->khandle && point > 0) {
      if (o->point < point)
         *out_needs_cpu_wait = true;
   } else if (point == 0) {
      if (o->bin_cpu) {
         /* Already satisfied. */
      } else if (!pending_mask(o->bin_seq)) {
         *out_needs_cpu_wait = true;
      } else if (!point_satisfied_on_same_ring(o, 0, target_ring_mask)) {
         for (uint32_t r = 0; r < ACD_NUM_RINGS; r++) {
            const uint64_t sq = o->bin_seq[r];
            if (!sq || seq_is_retired(s, sq) || seq_fifo_ordered(target_ring_mask, sq))
               continue;
            if ((sq & ACD_SEQ_RING_UMQ) || !merge_wait_seq(out_seqs, max_seqs, in_out_count, sq)) {
               *out_needs_cpu_wait = true;
               break;
            }
         }
      }
   } else {
      if (o->point >= point) {
         /* Already satisfied. */
      } else if (!point_satisfied_on_same_ring(o, point, target_ring_mask)) {
         bool found_candidate = false;
         for (uint32_t i = 0; i < o->tl_n; i++) {
            if (o->tl[i].point < point)
               continue;
            found_candidate = true;
            for (uint32_t r = 0; r < ACD_NUM_RINGS; r++) {
               const uint64_t sq = o->tl[i].seq[r];
               if (!sq || seq_is_retired(s, sq) || seq_fifo_ordered(target_ring_mask, sq))
                  continue;
               if ((sq & ACD_SEQ_RING_UMQ) || !merge_wait_seq(out_seqs, max_seqs, in_out_count, sq)) {
                  *out_needs_cpu_wait = true;
                  break;
               }
            }
            if (*out_needs_cpu_wait)
               break;
         }
         if (!found_candidate)
            *out_needs_cpu_wait = true;
      }
   }

   pthread_mutex_unlock(&s->mtx);
   return 0;
}

int
acd_sync_cs_attach_pair(struct util_sync_provider *p, uint32_t handle, uint64_t point, uint64_t seq0, uint64_t seq1)
{
   struct acd_sync *s = to_sync(p);
   uint64_t pair[ACD_NUM_RINGS];
   pack_seq_pair(pair, seq0, seq1);
   pthread_mutex_lock(&s->mtx);
   struct acd_syncobj *o = lookup(s, handle);
   if (!o) {
      pthread_mutex_unlock(&s->mtx);
      return -EINVAL;
   }
   if (point == 0) {
      o->bin_cpu = false;
      memcpy(o->bin_seq, pair, sizeof(o->bin_seq));
      o->bin_retired_mask = 0u;
      o->last_ring_mask = 0u;
   } else {
      fold(s, o);
      if (o->tl_n == o->tl_cap) {
         uint32_t ncap = o->tl_cap ? o->tl_cap * 2 : 8;
         struct acd_tl_entry *t = realloc(o->tl, ncap * sizeof(*t));
         if (!t) {
            pthread_mutex_unlock(&s->mtx);
            return -ENOMEM;
         }
         o->tl = t;
         o->tl_cap = ncap;
      }
      struct acd_tl_entry *entry = &o->tl[o->tl_n++];
      entry->point = point;
      memcpy(entry->seq, pair, sizeof(entry->seq));
      entry->ring_mask = pending_mask(pair);
   }
   pthread_cond_broadcast(&s->cond);
   pthread_mutex_unlock(&s->mtx);
   return 0;
}

int
acd_sync_cs_attach(struct util_sync_provider *p, uint32_t handle, uint64_t point, uint64_t seq)
{
   return acd_sync_cs_attach_pair(p, handle, point, seq, 0);
}

int
acd_sync_register_khandle(struct util_sync_provider *p, uint32_t khandle, uint64_t initial_value,
                          uint32_t *out_handle)
{
   if (!p || !khandle || !out_handle)
      return -EINVAL;
   *out_handle = 0u;
   struct acd_sync *s = to_sync(p);
   pthread_mutex_lock(&s->mtx);
   uint32_t i;
   for (i = 0; i < s->count && s->objs[i].in_use; i++)
      ;
   if (i == s->count) {
      struct acd_syncobj *n = realloc(s->objs, (s->count + 16) * sizeof(*n));
      if (!n) {
         pthread_mutex_unlock(&s->mtx);
         return -ENOMEM;
      }
      memset(n + s->count, 0, 16 * sizeof(*n));
      s->objs = n;
      s->count += 16;
   }
   free(s->objs[i].tl);
   s->objs[i] = (struct acd_syncobj){
      .in_use = true,
      .point = initial_value,
      .khandle = khandle,
   };
   *out_handle = i + 1;
   pthread_mutex_unlock(&s->mtx);
   return 0;
}

int
acd_sync_export_khandle(struct util_sync_provider *p, uint32_t handle, uint32_t *out_khandle)
{
   if (!p || !handle || !out_khandle)
      return -EINVAL;
   *out_khandle = 0u;
   struct acd_sync *s = to_sync(p);

   pthread_mutex_lock(&s->mtx);
   struct acd_syncobj *o = lookup(s, handle);
   if (!o) {
      pthread_mutex_unlock(&s->mtx);
      return -EINVAL;
   }
   if (o->khandle) {
      *out_khandle = o->khandle;
      pthread_mutex_unlock(&s->mtx);
      return 0;
   }
   if (!s->be.tl_create) {
      pthread_mutex_unlock(&s->mtx);
      return -ENOSYS;
   }
   fold(s, o);
   const uint64_t init_val = o->point;
   pthread_mutex_unlock(&s->mtx);

   uint32_t kh = 0u;
   int r = s->be.tl_create(s->be.ctx, init_val, RDNA4N_TIMELINE_CREATE_F_SHARED, &kh);
   if (r)
      return r;

   uint64_t catchup_val = 0ull;
   bool destroy_dup = false;
   pthread_mutex_lock(&s->mtx);
   o = lookup(s, handle);
   if (!o) {
      destroy_dup = true;
      r = -EINVAL;
   } else if (o->khandle) {
      destroy_dup = true;
      *out_khandle = o->khandle;
      r = 0;
   } else {
      o->khandle = kh;
      *out_khandle = kh;
      if (o->point > init_val)
         catchup_val = o->point;
      r = 0;
   }
   pthread_mutex_unlock(&s->mtx);

   if (destroy_dup) {
      if (s->be.tl_destroy)
         (void)s->be.tl_destroy(s->be.ctx, kh);
      return r;
   }
   if (catchup_val > init_val && s->be.tl_signal)
      (void)s->be.tl_signal(s->be.ctx, kh, catchup_val);
   return 0;
}

uint32_t
acd_sync_get_khandle(struct util_sync_provider *p, uint32_t handle)
{
   if (!p || !handle)
      return 0u;
   struct acd_sync *s = to_sync(p);
   pthread_mutex_lock(&s->mtx);
   struct acd_syncobj *o = lookup(s, handle);
   const uint32_t kh = o ? o->khandle : 0u;
   pthread_mutex_unlock(&s->mtx);
   return kh;
}

static struct util_sync_provider *
make_handle(struct acd_sync *st)
{
   struct acd_sync_handle *h = calloc(1, sizeof(*h));
   if (!h)
      return NULL;
   h->st = st;
   h->base = (struct util_sync_provider){
      .create = sync_create,
      .destroy = sync_destroy,
      .handle_to_fd = sync_handle_to_fd,
      .fd_to_handle = sync_fd_to_handle,
      .import_sync_file = sync_import_sync_file,
      .export_sync_file = sync_export_sync_file,
      .wait = sync_wait,
      .reset = sync_reset,
      .signal = sync_signal,
      .timeline_signal = sync_timeline_signal,
      .timeline_wait = sync_timeline_wait,
      .query = sync_query,
      .transfer = sync_transfer,
      .finalize = sync_finalize,
      .clone = sync_clone,
   };
   return &h->base;
}

struct util_sync_provider *
acd_sync_provider_create(const struct acd_sync_backend *be)
{
   struct acd_sync *s = calloc(1, sizeof(*s));
   if (!s)
      return NULL;
   if (be)
      s->be = *be;
   s->refcount = 1;
   pthread_mutex_init(&s->mtx, NULL);
   pthread_cond_init(&s->cond, NULL);
   struct util_sync_provider *p = make_handle(s);
   if (!p) {
      pthread_cond_destroy(&s->cond);
      pthread_mutex_destroy(&s->mtx);
      free(s);
   }
   return p;
}
