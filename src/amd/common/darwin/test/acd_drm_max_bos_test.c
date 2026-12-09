/*
 * SPDX-License-Identifier: MIT
 *
 * Host end-to-end test of dynamic max_bos sizing across ac_darwin_drm.c,
 * ac_darwin_kext.c, and ac_darwin_mock.c. Build and run:
 *   clang -std=gnu11 -Wall -Wextra -Werror -Wno-unused-parameter \
 *     -DUTIL_ARCH_LITTLE_ENDIAN=1 -DUTIL_ARCH_BIG_ENDIAN=0 -DDETECT_OS_POSIX=1 \
 *     -I include -I include/darwin -I src -I src/amd -I src/amd/common/darwin \
 *     src/amd/common/darwin/test/acd_drm_max_bos_test.c \
 *     src/amd/common/darwin/ac_darwin_drm.c \
 *     src/amd/common/darwin/ac_darwin_kext.c \
 *     src/amd/common/darwin/ac_darwin_mock.c \
 *     src/amd/common/darwin/ac_darwin_sync.c \
 *     src/amd/common/darwin/ac_darwin_umq.c \
 *     src/amd/common/darwin/amdgpu_vamgr.c \
 *     src/amd/common/amdgpu_devices.c \
 *     -lpthread -o acd_drm_max_bos_test && ./acd_drm_max_bos_test
 */
#include "ac_darwin_drm.h"
#include "ac_darwin_kext.h"
#include "vulkan/radv_darwin_timestamp_gate.h"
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

static int
check_metadata_roundtrip(acd_device_handle dev, uint32_t handle, uint64_t tag)
{
   struct drm_amdgpu_gem_metadata m;
   memset(&m, 0, sizeof(m));
   m.handle = handle;
   m.op = AMDGPU_GEM_METADATA_OP_SET_METADATA;
   m.data.flags = tag;
   m.data.tiling_info = tag ^ 0x55aa55aaull;
   m.data.data_size_bytes = 8;
   m.data.data[0] = (uint32_t)handle;
   m.data.data[1] = (uint32_t)(tag & 0xffffffffu);
   int r = acd_ioctl(dev, DRM_AMDGPU_GEM_METADATA, &m, sizeof(m));
   if (r)
      return r;

   memset(&m, 0, sizeof(m));
   m.handle = handle;
   m.op = AMDGPU_GEM_METADATA_OP_GET_METADATA;
   r = acd_ioctl(dev, DRM_AMDGPU_GEM_METADATA, &m, sizeof(m));
   if (r)
      return r;
   if (m.data.flags != tag || m.data.tiling_info != (tag ^ 0x55aa55aaull) ||
       m.data.data_size_bytes != 8 || m.data.data[0] != handle ||
       m.data.data[1] != (uint32_t)(tag & 0xffffffffu))
      return -EIO;
   return 0;
}

static int
check_metadata_missing(acd_device_handle dev, uint32_t handle)
{
   struct drm_amdgpu_gem_metadata m;
   memset(&m, 0, sizeof(m));
   m.handle = handle;
   m.op = AMDGPU_GEM_METADATA_OP_GET_METADATA;
   return acd_ioctl(dev, DRM_AMDGPU_GEM_METADATA, &m, sizeof(m));
}

static void
run_capacity_case(uint32_t max_bos, const uint32_t *probe_handles, unsigned n_probes)
{
   char buf[32];
   snprintf(buf, sizeof(buf), "%u", max_bos);
   CHECK(setenv("RADV_DARWIN_MOCK", "1", 1) == 0);
   CHECK(setenv("RADV_DARWIN_MOCK_MAX_BOS", buf, 1) == 0);

   uint32_t maj = 0, min = 0;
   acd_device_handle dev = NULL;
   CHECK(acd_device_initialize(&maj, &min, &dev) == 0 && dev != NULL);
   if (!dev)
      return;

   struct acd_kext *k = acd_device_kext(dev, NULL);
   CHECK(k != NULL && acd_kext_max_bos(k) == max_bos);

   uint64_t va_start = 0, va_end = 0;
   CHECK(acd_va_range_query(dev, amdgpu_gpu_va_range_general, &va_start, &va_end) == 0);
   CHECK(va_start == 0x40000ull && va_end == 0x800000000000ull);

   const uint32_t usable = max_bos - 1;
   amdgpu_bo_handle *bos = calloc(usable, sizeof(*bos));
   CHECK(bos != NULL);
   if (!bos) {
      acd_device_deinitialize(dev);
      return;
   }

   struct amdgpu_bo_alloc_request req = {
      .alloc_size = 4096,
      .phys_alignment = 4096,
      .preferred_heap = AMDGPU_GEM_DOMAIN_VRAM,
      .flags = 0,
   };
   for (uint32_t i = 0; i < usable; i++) {
      int r = acd_bo_alloc(dev, &req, &bos[i]);
      if (r != 0) {
         CHECK(r == 0);
         break;
      }
      uint32_t h = 0;
      CHECK(acd_bo_export(dev, bos[i], amdgpu_bo_handle_type_kms, &h) == 0 && h == i + 1);
   }

   /* Table is full: one more allocation must fail with -ENOMEM. */
   amdgpu_bo_handle extra = NULL;
   CHECK(acd_bo_alloc(dev, &req, &extra) == -ENOMEM && extra == NULL);

   /* Probe handles inside [1, max_bos-1] round-trip through dev->core->bos[]. */
   for (unsigned p = 0; p < n_probes; p++) {
      const uint32_t h = probe_handles[p];
      CHECK(check_metadata_roundtrip(dev, h, 0x10000000ull + h) == 0);
   }

   /* Out-of-bounds handles (0, max_bos, max_bos + 1) must be rejected cleanly. */
   CHECK(check_metadata_missing(dev, 0) == -ENOENT);
   CHECK(check_metadata_missing(dev, max_bos) == -ENOENT);
   CHECK(check_metadata_missing(dev, max_bos + 1) == -ENOENT);
   CHECK(check_metadata_missing(dev, UINT32_MAX) == -ENOENT);

   /* Free all except the highest handle, verify lookup rejects freed handles, then let
    * acd_device_deinitialize exercise acd_core_destroy's dynamic bos[] teardown too. */
   for (uint32_t i = 0; i + 1 < usable; i++)
      CHECK(acd_bo_free(dev, bos[i]) == 0);
   CHECK(check_metadata_missing(dev, 1) == -ENOENT);
   if (usable > 8192)
      CHECK(check_metadata_missing(dev, 8192) == -ENOENT);
   CHECK(check_metadata_roundtrip(dev, usable, 0x20000000ull + usable) == 0);

   free(bos);
   struct util_sync_provider *sync = acd_device_get_sync_provider(dev);
   if (sync)
      sync->finalize(sync);
   acd_device_deinitialize(dev);
}

static void
test_timestamp_info(void)
{
   const char *chips[] = {"gfx1201", "gfx1200"};
   for (unsigned i = 0; i < 2; i++) {
      CHECK(setenv("RADV_DARWIN_MOCK", "1", 1) == 0);
      CHECK(setenv("RADV_DARWIN_MOCK_MAX_BOS", "4096", 1) == 0);
      CHECK(setenv("RADV_DARWIN_MOCK_GC", chips[i], 1) == 0);
      CHECK(unsetenv("RADV_DARWIN_MOCK_NO_TIMESTAMP") == 0);

      uint32_t maj = 0, min = 0;
      acd_device_handle dev = NULL;
      CHECK(acd_device_initialize(&maj, &min, &dev) == 0 && dev != NULL);
      if (!dev)
         continue;

      CHECK(acd_device_has_timestamp(dev));

      struct drm_amdgpu_info_device dinfo;
      memset(&dinfo, 0, sizeof(dinfo));
      struct drm_amdgpu_info req = {
         .return_pointer = (uintptr_t)&dinfo,
         .return_size = sizeof(dinfo),
         .query = AMDGPU_INFO_DEV_INFO,
      };
      CHECK(acd_ioctl(dev, DRM_AMDGPU_INFO, &req, sizeof(req)) == 0);
      /* 100 MHz SMUIO Golden TSC -> 100,000 kHz -> timestampPeriod = 10.0 ns. */
      CHECK(dinfo.gpu_counter_freq == 100000u);

      /* ABI 1.16+ with valid Golden TSC enables calibrated timestamps, EXT_present_timing, and AMD_anti_lag. */
      CHECK(radv_timestamp_extensions_supported(true, acd_device_has_timestamp(dev),
                                                dinfo.gpu_counter_freq, true, false));
      /* Missing GPU clock probe (freq == 0) must still fail closed even on ABI 1.16+. */
      CHECK(!radv_timestamp_extensions_supported(true, acd_device_has_timestamp(dev),
                                                 0, true, false));

      uint64_t ts1 = 0, ts2 = 0;
      req = (struct drm_amdgpu_info){
         .return_pointer = (uintptr_t)&ts1,
         .return_size = sizeof(ts1),
         .query = AMDGPU_INFO_TIMESTAMP,
      };
      CHECK(acd_ioctl(dev, DRM_AMDGPU_INFO, &req, sizeof(req)) == 0);
      req.return_pointer = (uintptr_t)&ts2;
      CHECK(acd_ioctl(dev, DRM_AMDGPU_INFO, &req, sizeof(req)) == 0);
      CHECK(ts2 >= ts1);

      /* Reject undersized buffer or NULL output pointer. */
      req.return_size = 4;
      CHECK(acd_ioctl(dev, DRM_AMDGPU_INFO, &req, sizeof(req)) == -EINVAL);
      req.return_size = sizeof(ts2);
      req.return_pointer = 0;
      CHECK(acd_ioctl(dev, DRM_AMDGPU_INFO, &req, sizeof(req)) == -EINVAL);

      struct util_sync_provider *sync = acd_device_get_sync_provider(dev);
      if (sync)
         sync->finalize(sync);
      acd_device_deinitialize(dev);
   }

   /* Older ABI 1.15 kernel (no RDNA4N_CAP_TIMESTAMP): initializes cleanly, disables timestamps with -ENOTSUP. */
   CHECK(setenv("RADV_DARWIN_MOCK", "1", 1) == 0);
   CHECK(setenv("RADV_DARWIN_MOCK_MAX_BOS", "4096", 1) == 0);
   CHECK(setenv("RADV_DARWIN_MOCK_NO_TIMESTAMP", "1", 1) == 0);
   CHECK(unsetenv("RADV_DARWIN_MOCK_GC") == 0);
   uint32_t maj = 0, min = 0;
   acd_device_handle dev = NULL;
   CHECK(acd_device_initialize(&maj, &min, &dev) == 0 && dev != NULL);
   if (dev) {
      CHECK(!acd_device_has_timestamp(dev));

      struct drm_amdgpu_info_device dinfo;
      memset(&dinfo, 0, sizeof(dinfo));
      struct drm_amdgpu_info dev_req = {
         .return_pointer = (uintptr_t)&dinfo,
         .return_size = sizeof(dinfo),
         .query = AMDGPU_INFO_DEV_INFO,
      };
      CHECK(acd_ioctl(dev, DRM_AMDGPU_INFO, &dev_req, sizeof(dev_req)) == 0);
      CHECK(dinfo.gpu_counter_freq == 100000u);
      /* ABI <= 1.15 lacks RDNA4N_CAP_TIMESTAMP: AMD_anti_lag & calibrated timestamps must be disabled
       * even though gpu_counter_freq is populated. */
      CHECK(!radv_timestamp_extensions_supported(true, acd_device_has_timestamp(dev),
                                                 dinfo.gpu_counter_freq, true, false));

      uint64_t ts = 0xfeedfaceull;
      struct drm_amdgpu_info req = {
         .return_pointer = (uintptr_t)&ts,
         .return_size = sizeof(ts),
         .query = AMDGPU_INFO_TIMESTAMP,
      };
      CHECK(acd_ioctl(dev, DRM_AMDGPU_INFO, &req, sizeof(req)) == -ENOTSUP);
      CHECK(ts == 0xfeedfaceull);
      struct util_sync_provider *sync = acd_device_get_sync_provider(dev);
      if (sync)
         sync->finalize(sync);
      acd_device_deinitialize(dev);
   }
   CHECK(unsetenv("RADV_DARWIN_MOCK_NO_TIMESTAMP") == 0);

   /* Non-Darwin and Raven-family boundary checks for the shared gate. */
   CHECK(radv_timestamp_extensions_supported(false, false, 0, true, false));
   CHECK(!radv_timestamp_extensions_supported(false, false, 0, true, true));
   CHECK(!radv_timestamp_extensions_supported(false, true, 100000u, false, false));
}

int
main(void)
{
   /* Legacy ABI compat: max_bos = 4096 (handles 1..4095). */
   const uint32_t legacy_probes[] = {1, 2048, 4095};
   run_capacity_case(4096, legacy_probes, 3);

   /* Extended BO table: max_bos = 16384 (handles > 4095, including 8192 and 16383). */
   const uint32_t ext_probes[] = {1, 4095, 4096, 8192, 16383};
   run_capacity_case(16384, ext_probes, 5);

   /* Invalid RADV_DARWIN_MOCK_MAX_BOS must fail closed. */
   uint32_t maj = 0, min = 0;
   acd_device_handle dev = NULL;
   CHECK(setenv("RADV_DARWIN_MOCK", "1", 1) == 0);
   CHECK(setenv("RADV_DARWIN_MOCK_MAX_BOS", "255", 1) == 0);
   CHECK(acd_device_initialize(&maj, &min, &dev) == -EINVAL && dev == NULL);
   CHECK(setenv("RADV_DARWIN_MOCK_MAX_BOS", "65537", 1) == 0);
   CHECK(acd_device_initialize(&maj, &min, &dev) == -EINVAL && dev == NULL);

   test_timestamp_info();

   printf("acd_drm_max_bos_test: %d checks, %d failures\n", checks, failures);
   return failures != 0;
}
