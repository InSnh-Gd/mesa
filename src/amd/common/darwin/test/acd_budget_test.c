/*
 * SPDX-License-Identifier: MIT
 * Host test of acd_apply_budget (ac_darwin_budget.h). Build and run:
 *   clang -std=gnu11 -I include -I include/darwin -I src/amd/common/darwin \
 *     src/amd/common/darwin/test/acd_budget_test.c -o acd_budget_test && ./acd_budget_test
 *
 * Budget semantics under test: heap totals/usages stay at the physical pool values;
 * only vram.max_allocation carries the shared headroom (avail when a budget applies,
 * otherwise the real free bytes). No cap-avail fake usage, no shrinking to the cap.
 */
#include "ac_darwin_budget.h"

#include <stdio.h>
#include <string.h>

static int failures, checks;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define GiB (1ull << 30)

static void
set64(struct rdna4n_info *k, uint32_t lo, uint32_t hi, uint64_t v)
{
   k->reserved[lo] = (uint32_t)v;
   k->reserved[hi] = (uint32_t)(v >> 32);
}

int
main(void)
{
   const uint64_t vis = 256ull << 20, total = 16 * GiB, free = 12 * GiB;
   struct rdna4n_info k;
   struct drm_amdgpu_memory_info m, ref;

   /* flag clear: totals/usages untouched, max falls back to the real free bytes */
   memset(&k, 0, sizeof(k));
   set64(&k, RDNA4N_INFO_R_BUDGET_CAP_LO, RDNA4N_INFO_R_BUDGET_CAP_HI, 4 * GiB);
   set64(&k, RDNA4N_INFO_R_BUDGET_AVAIL_LO, RDNA4N_INFO_R_BUDGET_AVAIL_HI, 3 * GiB);
   memset(&m, 0, sizeof(m));
   m.vram.total_heap_size = m.vram.usable_heap_size = total;
   m.vram.heap_usage = total - free;
   m.vram.max_allocation = 0xdeadbeefu;
   m.cpu_accessible_vram.total_heap_size = m.cpu_accessible_vram.usable_heap_size = vis;
   m.cpu_accessible_vram.heap_usage = 1 * GiB;
   ref = m;
   CHECK(!acd_apply_budget(&m, &k, total, free) && !acd_budget_valid(&k));
   CHECK(m.vram.total_heap_size == ref.vram.total_heap_size &&
         m.vram.usable_heap_size == ref.vram.usable_heap_size &&
         m.vram.heap_usage == ref.vram.heap_usage);
   CHECK(m.cpu_accessible_vram.total_heap_size == vis &&
         m.cpu_accessible_vram.usable_heap_size == vis &&
         m.cpu_accessible_vram.heap_usage == 1 * GiB);
   CHECK(m.vram.max_allocation == free);

   /* flag set: cap 4 GiB (above the 32-bit range), 3 GiB available; totals/usages stay physical */
   memset(&k, 0, sizeof(k));
   k.reserved[RDNA4N_INFO_R_BUDGET_FLAGS] = RDNA4N_BUDGET_VALID | RDNA4N_BUDGET_APP;
   set64(&k, RDNA4N_INFO_R_BUDGET_CAP_LO, RDNA4N_INFO_R_BUDGET_CAP_HI, 4 * GiB);
   set64(&k, RDNA4N_INFO_R_BUDGET_AVAIL_LO, RDNA4N_INFO_R_BUDGET_AVAIL_HI, 3 * GiB);
   memset(&m, 0, sizeof(m));
   m.vram.total_heap_size = m.vram.usable_heap_size = total;
   m.vram.heap_usage = total - free;
   m.cpu_accessible_vram.total_heap_size = m.cpu_accessible_vram.usable_heap_size = vis;
   CHECK(acd_apply_budget(&m, &k, total, free));
   CHECK(m.vram.total_heap_size == total && m.vram.usable_heap_size == total);
   CHECK(m.vram.heap_usage == total - free);
   CHECK(m.vram.max_allocation == 3 * GiB);
   CHECK(m.cpu_accessible_vram.total_heap_size == vis && m.cpu_accessible_vram.usable_heap_size == vis);

   /* avail smaller than before -> max follows avail; usage still physical, never cap-avail */
   set64(&k, RDNA4N_INFO_R_BUDGET_AVAIL_LO, RDNA4N_INFO_R_BUDGET_AVAIL_HI, 1ull << 20);
   CHECK(acd_apply_budget(&m, &k, total, free));
   CHECK(m.vram.max_allocation == (1ull << 20));
   CHECK(m.vram.heap_usage == total - free);
   CHECK(m.vram.total_heap_size == total);

   /* stale avail above cap clamps to cap (shared allowance); totals never shrink */
   set64(&k, RDNA4N_INFO_R_BUDGET_AVAIL_LO, RDNA4N_INFO_R_BUDGET_AVAIL_HI, 15 * GiB);
   CHECK(acd_apply_budget(&m, &k, total, free));
   CHECK(m.vram.max_allocation == 4 * GiB);
   set64(&k, RDNA4N_INFO_R_BUDGET_CAP_LO, RDNA4N_INFO_R_BUDGET_CAP_HI, 4 * GiB);
   set64(&k, RDNA4N_INFO_R_BUDGET_AVAIL_LO, RDNA4N_INFO_R_BUDGET_AVAIL_HI, 5 * GiB);
   CHECK(acd_apply_budget(&m, &k, total, free));
   CHECK(m.vram.max_allocation == 4 * GiB);
   CHECK(m.vram.total_heap_size == total && m.vram.heap_usage == total - free);

   /* cap below the visible pool must not shrink the visible heap; max still follows avail */
   set64(&k, RDNA4N_INFO_R_BUDGET_CAP_LO, RDNA4N_INFO_R_BUDGET_CAP_HI, 100ull << 20);
   set64(&k, RDNA4N_INFO_R_BUDGET_AVAIL_LO, RDNA4N_INFO_R_BUDGET_AVAIL_HI, 40ull << 20);
   CHECK(acd_apply_budget(&m, &k, total, free));
   CHECK(m.cpu_accessible_vram.total_heap_size == vis);
   CHECK(m.vram.total_heap_size == total);
   CHECK(m.vram.max_allocation == (40ull << 20));

   /* cap above total: max still bounded by free/total, totals stay physical */
   set64(&k, RDNA4N_INFO_R_BUDGET_CAP_LO, RDNA4N_INFO_R_BUDGET_CAP_HI, 64 * GiB);
   set64(&k, RDNA4N_INFO_R_BUDGET_AVAIL_LO, RDNA4N_INFO_R_BUDGET_AVAIL_HI, 15 * GiB);
   CHECK(acd_apply_budget(&m, &k, total, free));
   CHECK(m.vram.total_heap_size == total);
   CHECK(m.vram.max_allocation == free);

   /* Two disjoint local heaps share 3 GiB once. Host memory is untouched. */
   const uint64_t sizes[] = { 12 * GiB, 4 * GiB, 32 * GiB };
   uint64_t usages[] = { 2 * GiB, GiB, 2 * GiB };
   uint64_t budgets[] = { 12 * GiB, 4 * GiB, 30 * GiB };
   acd_clamp_local_budget(3, 3, sizes, usages, budgets, 3 * GiB);
   CHECK(budgets[0] - usages[0] + budgets[1] - usages[1] <= 3 * GiB);
   CHECK(budgets[0] >= usages[0] && budgets[1] >= usages[1]);
   CHECK(budgets[2] == 30 * GiB && usages[0] == 2 * GiB && usages[1] == GiB);
   acd_clamp_local_budget(3, 3, sizes, usages, budgets, 0);
   CHECK(budgets[0] == usages[0] && budgets[1] == usages[1]);
   budgets[0] = budgets[1] = 0;
   acd_clamp_local_budget(3, 3, sizes, usages, budgets, GiB);
   CHECK(budgets[0] == usages[0] && budgets[1] == usages[1]);
   const uint64_t huge_sizes[] = { UINT64_MAX, UINT64_MAX };
   uint64_t huge_usage[] = { 0, 0 };
   uint64_t huge_budget[] = { UINT64_MAX, UINT64_MAX };
   acd_clamp_local_budget(2, 3, huge_sizes, huge_usage, huge_budget, 4 * GiB);
   CHECK(huge_budget[0] + huge_budget[1] == 4 * GiB);
   /* Exhaustive small budgets exercise rounding and already-held allocations. */
   for (uint64_t available = 0; available < 100; ++available) {
      uint64_t sz[] = { 71, 29 }, us[] = { 21, 9 }, bu[] = { 71, 29 };
      acd_clamp_local_budget(2, 3, sz, us, bu, available);
      CHECK(bu[0] >= us[0] && bu[1] >= us[1]);
      CHECK(bu[0] <= sz[0] && bu[1] <= sz[1]);
      CHECK(bu[0] - us[0] + bu[1] - us[1] <= available);
   }

   printf("acd_budget_test: %d checks, %d failures\n", checks, failures);
   return failures != 0;
}
