/*
 * SPDX-License-Identifier: MIT
 *
 * Per-session VRAM budget (kext ABI 1.10, rdna4n_info.reserved[3..7]). Pure helpers so the
 * host test can drive them without a kext. Totals and usages stay physical; the budget only
 * bounds Private max_allocation headroom. No per-session held bytes and no visible subcap are
 * reported (see rdna4_native_abi.h); callers must not invent them and must clamp conservatively.
 * All helpers are no-ops / "not valid" when RDNA4N_BUDGET_VALID is clear (WindowServer's
 * session and older kexts report zeros): then max_allocation is the real free bytes.
 */
#ifndef AC_DARWIN_BUDGET_H
#define AC_DARWIN_BUDGET_H

#include <stdbool.h>
#include <stdint.h>

#include "drm-uapi/amdgpu_drm.h"
#include "rdna4_native_abi.h"

static inline bool
acd_budget_valid(const struct rdna4n_info *k)
{
   return (k->reserved[RDNA4N_INFO_R_BUDGET_FLAGS] & RDNA4N_BUDGET_VALID) != 0;
}

static inline uint64_t
acd_budget_cap(const struct rdna4n_info *k)
{
   return (uint64_t)k->reserved[RDNA4N_INFO_R_BUDGET_CAP_LO] |
          ((uint64_t)k->reserved[RDNA4N_INFO_R_BUDGET_CAP_HI] << 32);
}

static inline uint64_t
acd_budget_avail(const struct rdna4n_info *k)
{
   return (uint64_t)k->reserved[RDNA4N_INFO_R_BUDGET_AVAIL_LO] |
          ((uint64_t)k->reserved[RDNA4N_INFO_R_BUDGET_AVAIL_HI] << 32);
}

/* Budget only bounds new Private allocations via max_allocation. Totals, usable sizes and
 * heap usages are left at the physical pool values the caller already filled in; this helper
 * never shrinks them to the shared cap and never synthesizes usage as cap - avail. Returns
 * whether a budget applies; even when it does not, max_allocation is set to the real free
 * bytes so WindowServer sessions also report a truthful headroom. */
static inline bool
acd_apply_budget(struct drm_amdgpu_memory_info *m, const struct rdna4n_info *k, uint64_t vram_total,
                 uint64_t vram_free)
{
   uint64_t avail = vram_free < vram_total ? vram_free : vram_total;
   bool valid = acd_budget_valid(k);
   if (valid) {
      uint64_t a = acd_budget_avail(k);
      uint64_t cap = acd_budget_cap(k);
      /* Defensive clamps only: the kernel already reports
       * avail = min(cap - held_by_all_nonWS, pool_free). A stale snapshot must not exceed
       * the current free bytes, the pool total, or the shared cap. */
      if (a > cap)
         a = cap;
      if (a > vram_free)
         a = vram_free;
      if (a > vram_total)
         a = vram_total;
      avail = a;
   }
   m->vram.max_allocation = avail;
   return valid;
}

/* Share available headroom once across disjoint local heaps. Usage is the
 * caller's allocation counter and never becomes cap - available. */
static inline void
acd_clamp_local_budget(uint32_t count, uint32_t local_mask, const uint64_t *sizes,
                       const uint64_t *usage, uint64_t *budget, uint64_t available)
{
   unsigned __int128 total = 0;
   for (uint32_t i = 0; i < count; ++i) {
      if (!(local_mask & (UINT32_C(1) << i)))
         continue;
      uint64_t used = usage[i] < sizes[i] ? usage[i] : sizes[i];
      uint64_t current = budget[i] < sizes[i] ? budget[i] : sizes[i];
      budget[i] = current < used ? used : current;
      total += budget[i] - used;
   }
   if (total <= available)
      return;
   for (uint32_t i = 0; i < count; ++i) {
      if (!(local_mask & (UINT32_C(1) << i)))
         continue;
      uint64_t used = usage[i] < sizes[i] ? usage[i] : sizes[i];
      uint64_t extra = (uint64_t)((unsigned __int128)(budget[i] - used) * available / total);
      budget[i] = used + extra;
   }
}

#endif
