/*
 * SPDX-License-Identifier: MIT
 *
 * Darwin scanout API: VkDevice / VkDeviceMemory -> kext BO handle -> selectors 9..14 (and, ABI 1.11, the instance-2 selectors 22..26 through radv_darwin_rdna4n_call).
 */

#include "radv_darwin_scanout.h"

#include <errno.h>

#include "common/darwin/ac_darwin_kext.h"
#include "radv_amdgpu_bo.h"
#include "radv_amdgpu_winsys.h"
#include "radv_device.h"
#include "radv_device_memory.h"

struct acd_kext *ac_drm_darwin_kext(ac_drm_device *dev, uint32_t *abi_minor);

#define API __attribute__((visibility("default")))

static struct acd_kext *
scan_kext(VkDevice _dev)
{
   VK_FROM_HANDLE(radv_device, device, _dev);
   if (!device)
      return NULL;
   uint32_t minor = 0;
   struct acd_kext *k = ac_drm_darwin_kext(radv_amdgpu_winsys(device->ws)->dev, &minor);
   return (k && minor >= 1) ? k : NULL;
}

static struct acd_kext *
scanx_kext(VkDevice _dev)
{
   VK_FROM_HANDLE(radv_device, device, _dev);
   if (!device)
      return NULL;
   uint32_t minor = 0;
   struct acd_kext *k = ac_drm_darwin_kext(radv_amdgpu_winsys(device->ws)->dev, &minor);
   return (k && minor >= ACD_ABI_MINOR_SCANX) ? k : NULL;
}

/* ABI 1.11 (RDNA4 M6 Stage 1b): the instance-2 (monitor B) scanout selectors 22..26 on the SAME RDNA4N connection. A thin passthrough: any other selector is -EPERM
 * (this is not a general escape hatch), a kernel older than ABI 1.11 is -ENOSYS (the caller keeps instance 2 OFF). The kernel refuses everything else. */
API int
radv_darwin_rdna4n_call(VkDevice dev, uint32_t sel, const uint64_t *sin, uint32_t nsin, const void *stin, size_t stinsz,
                      uint64_t *sout, uint32_t *nsout, void *stout, size_t *stoutsz)
{
   struct acd_kext *k = scanx_kext(dev);
   if (!k)
      return -ENOSYS;
   return acd_kext_call(k, sel, sin, nsin, stin, stinsz, sout, nsout, stout, stoutsz);
}

/* The kext BO handle behind a VkDeviceMemory (the bundle builds the rdna4n_scan_reg of selector 23 with it). -EINVAL: no BO. */
API int
radv_darwin_rdna4n_bo_handle(VkDevice dev, VkDeviceMemory _mem, uint32_t *handle)
{
   struct acd_kext *k = scanx_kext(dev);
   if (!k)
      return -ENOSYS;
   VK_FROM_HANDLE(radv_device_memory, mem, _mem);
   if (!mem || !mem->bo || !handle)
      return -EINVAL;
   *handle = radv_amdgpu_winsys_bo(mem->bo)->bo_handle;
   return 0;
}

API int
radv_darwin_set_service_class(const char *cls)
{
   return acd_kext_set_service_class(cls);
}

API int
radv_darwin_scanout_query(VkDevice dev, struct rdna4n_scan_query *q)
{
   struct acd_kext *k = scan_kext(dev);
   return k ? acd_kext_scan_query(k, q) : -ENOSYS;
}

API int
radv_darwin_scanout_acquire(VkDevice dev, uint64_t *console_mc, uint64_t *frame_count)
{
   struct acd_kext *k = scan_kext(dev);
   if (!k)
      return -ENOSYS;
   uint64_t c = 0, f = 0;
   int r = acd_kext_scan_acquire(k, &c, &f);
   if (!r) {
      if (console_mc)
         *console_mc = c;
      if (frame_count)
         *frame_count = f;
   }
   return r;
}

API int
radv_darwin_scanout_register(VkDevice _dev, VkDeviceMemory _mem, uint64_t offset, uint32_t pitch_bytes,
                             uint32_t width, uint32_t height, uint32_t *slot, uint64_t *slot_mc)
{
   struct acd_kext *k = scan_kext(_dev);
   if (!k)
      return -ENOSYS;
   VK_FROM_HANDLE(radv_device_memory, mem, _mem);
   if (!mem || !mem->bo)
      return -EINVAL;
   const struct rdna4n_scan_reg reg = {
      .handle = radv_amdgpu_winsys_bo(mem->bo)->bo_handle,
      .offset = offset,
      .pitch_bytes = pitch_bytes,
      .height = height,
      .width = width,
      .format = RDNA4N_SCAN_FMT_ARGB8888,
   };
   uint32_t s = 0;
   uint64_t mc = 0;
   int r = acd_kext_scan_register(k, &reg, &s, &mc);
   if (!r) {
      if (slot)
         *slot = s;
      if (slot_mc)
         *slot_mc = mc;
   }
   return r;
}

API int
radv_darwin_scanout_present(VkDevice dev, uint32_t slot, uint64_t out[3])
{
   struct acd_kext *k = scan_kext(dev);
   if (!k)
      return -ENOSYS;
   uint64_t o[3] = {0};
   int r = acd_kext_scan_present(k, slot, o);
   if (!r && out)
      for (int i = 0; i < 3; i++)
         out[i] = o[i];
   return r;
}

API int
radv_darwin_scanout_status(VkDevice dev, struct rdna4n_scan_status *st)
{
   struct acd_kext *k = scan_kext(dev);
   return k ? acd_kext_scan_status(k, st) : -ENOSYS;
}

API int
radv_darwin_scanout_release(VkDevice dev, uint64_t out[2])
{
   struct acd_kext *k = scan_kext(dev);
   if (!k)
      return -ENOSYS;
   uint64_t o[2] = {0};
   int r = acd_kext_scan_release(k, o);
   if (!r && out) {
      out[0] = o[0];
      out[1] = o[1];
   }
   return r;
}

static int
buffer_kext(VkDevice _dev, struct acd_kext **k)
{
   VK_FROM_HANDLE(radv_device, device, _dev);
   if (!device)
      return -EINVAL;
   if (vk_device_is_lost_no_report(&device->vk))
      return -ECANCELED;
   *k = ac_drm_darwin_kext(radv_amdgpu_winsys(device->ws)->dev, NULL);
   return *k ? 0 : -ENOSYS;
}

static int
buffer_handle(VkDevice _dev, VkDeviceMemory _mem, uint64_t offset, uint64_t size, uint32_t *handle)
{
   VK_FROM_HANDLE(radv_device, device, _dev);
   VK_FROM_HANDLE(radv_device_memory, mem, _mem);
   if (device && mem && mem->vk.base.device == &device->vk && mem->bo &&
       radv_amdgpu_winsys_bo(mem->bo)->children)
      return -ENOSYS;
   if (!device || !mem || mem->vk.base.device != &device->vk || !mem->bo || mem->bo->is_virtual ||
       mem->vk.host_ptr || mem->vk.import_handle_type || !size || size > RDNA4N_BUFFER_MAX_BYTES ||
       ((offset | size) & 3) || offset > mem->alloc_size || size > mem->alloc_size - offset ||
       offset > mem->bo->size || size > mem->bo->size - offset)
      return -EINVAL;
   *handle = radv_amdgpu_winsys_bo(mem->bo)->bo_handle;
   return *handle ? 0 : -EINVAL;
}

API int
radv_darwin_buffer_copy(VkDevice dev, VkDeviceMemory src, uint64_t src_offset,
                        VkDeviceMemory dst, uint64_t dst_offset, uint64_t size, uint64_t *seq)
{
   if (!seq)
      return -EINVAL;
   *seq = 0;
   struct acd_kext *k = NULL;
   int r = buffer_kext(dev, &k);
   if (r)
      return r;
   struct rdna4n_buffer_op op = {.src_offset = src_offset, .dst_offset = dst_offset, .length = size};
   r = buffer_handle(dev, src, src_offset, size, &op.src_handle);
   if (!r)
      r = buffer_handle(dev, dst, dst_offset, size, &op.dst_handle);
   return r ? r : acd_kext_buffer_op(k, &op, false, seq);
}

API int
radv_darwin_buffer_fill(VkDevice dev, VkDeviceMemory dst, uint64_t dst_offset,
                        uint64_t size, uint32_t pattern, uint64_t *seq)
{
   if (!seq)
      return -EINVAL;
   *seq = 0;
   struct acd_kext *k = NULL;
   int r = buffer_kext(dev, &k);
   if (r)
      return r;
   struct rdna4n_buffer_op op = {.dst_offset = dst_offset, .length = size, .pattern = pattern};
   r = buffer_handle(dev, dst, dst_offset, size, &op.dst_handle);
   return r ? r : acd_kext_buffer_op(k, &op, true, seq);
}

API int
radv_darwin_buffer_wait(VkDevice dev, uint64_t seq, uint64_t timeout_ns, bool *busy)
{
   if (!busy)
      return -EINVAL;
   *busy = true;
   struct acd_kext *k = NULL;
   int r = buffer_kext(dev, &k);
   return r ? r : acd_kext_buffer_wait(k, seq, timeout_ns, busy);
}
