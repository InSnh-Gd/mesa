/*
 * SPDX-License-Identifier: MIT
 *
 * Darwin scanout API: VkDevice / VkDeviceMemory -> kext BO handle -> selectors 9..14 (and, ABI 1.11, the instance-2 selectors 22..26 through radv_darwin_rdna4n_call).
 */

#include "radv_darwin_scanout.h"

#include <errno.h>

#include "common/darwin/ac_darwin_drm.h"
#include "common/darwin/ac_darwin_kext.h"
#include "radv_amdgpu_bo.h"
#include "radv_amdgpu_winsys.h"
#include "radv_buffer.h"
#include "radv_device.h"
#include "radv_device_memory.h"
#include "radv_physical_device.h"
#include "tools/radv_debug_nir.h"
#include "util/u_atomic.h"
#include "util/u_math.h"
#include "util/u_memory.h"
#include "vk_drm_syncobj.h"
#include "vk_semaphore.h"

struct acd_kext *ac_drm_darwin_kext(ac_drm_device *dev, uint32_t *abi_minor);

#define API __attribute__((visibility("default")))

static struct acd_kext *
scan_kext(VkDevice _dev)
{
   VK_FROM_HANDLE(radv_device, device, _dev);
   if (!device)
      return NULL;
   struct acd_kext *k = ac_drm_darwin_kext(radv_amdgpu_winsys(device->ws)->dev, NULL);
   return (k && acd_kext_abi_at_least(k, 1u, 1u)) ? k : NULL;
}

static struct acd_kext *
scanx_kext(VkDevice _dev)
{
   VK_FROM_HANDLE(radv_device, device, _dev);
   if (!device)
      return NULL;
   struct acd_kext *k = ac_drm_darwin_kext(radv_amdgpu_winsys(device->ws)->dev, NULL);
   return (k && acd_kext_abi_at_least(k, 1u, ACD_ABI_MINOR_SCANX)) ? k : NULL;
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
radv_darwin_rdna4n_get_conn(VkDevice _dev, uint32_t *out_conn)
{
   if (!out_conn)
      return -EINVAL;
   *out_conn = 0u;
   VK_FROM_HANDLE(radv_device, device, _dev);
   if (!device)
      return -EINVAL;
   struct acd_kext *k = ac_drm_darwin_kext(radv_amdgpu_winsys(device->ws)->dev, NULL);
   if (!k)
      return -ENOSYS;
   return acd_kext_get_conn(k, out_conn);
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

API VkResult
radv_darwin_import_vram_bo(VkDevice _dev, uint32_t bo_handle, uint64_t bo_size,
                           bool writable, VkDeviceMemory *out_mem)
{
   if (!out_mem)
      return VK_ERROR_INVALID_EXTERNAL_HANDLE;
   *out_mem = VK_NULL_HANDLE;

   VK_FROM_HANDLE(radv_device, device, _dev);
   if (!device)
      return VK_ERROR_INVALID_EXTERNAL_HANDLE;

   struct radv_amdgpu_winsys *ws = radv_amdgpu_winsys(device->ws);
   struct acd_kext *k = ac_drm_darwin_kext(ws->dev, NULL);
   if (!k)
      return VK_ERROR_FEATURE_NOT_PRESENT;

   const struct radv_physical_device *pdev = radv_device_physical(device);
   const uint32_t max_bos = acd_kext_max_bos(k);
   if (bo_handle == 0u || bo_handle >= max_bos || bo_size == 0ull || (bo_size & 4095ull) != 0ull ||
       bo_size > pdev->vk.properties.maxMemoryAllocationSize)
      return VK_ERROR_INVALID_EXTERNAL_HANDLE;

   ac_drm_bo buf_handle = {0};
   int r = ac_drm_darwin_bo_import_handle(ws->dev, bo_handle, bo_size, &buf_handle);
   if (r == -ENOMEM) {
      (void)acd_kext_bo_free(k, bo_handle);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   if (r)
      return VK_ERROR_INVALID_EXTERNAL_HANDLE;

   struct radv_amdgpu_winsys_bo *bo = CALLOC_STRUCT(radv_amdgpu_winsys_bo);
   if (!bo) {
      (void)ac_drm_bo_free(ws->dev, buf_handle);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   uint64_t vm_align = MAX2(4096ull, ws->info.gart_page_size);
   if (bo_size >= ws->info.pte_fragment_size)
      vm_align = MAX2(vm_align, ws->info.pte_fragment_size);
   if (ws->info.gfx_level >= GFX9) {
      unsigned msb = util_last_bit64(bo_size);
      uint64_t msb_align = msb ? 1ull << (msb - 1) : 0;
      vm_align = MAX2(vm_align, msb_align);
   }

   uint64_t va = 0;
   amdgpu_va_handle va_handle = NULL;
   r = ac_drm_va_range_alloc(ws->dev, amdgpu_gpu_va_range_general, bo_size, vm_align, 0,
                             &va, &va_handle, AMDGPU_VA_RANGE_HIGH);
   if (r) {
      FREE(bo);
      (void)ac_drm_bo_free(ws->dev, buf_handle);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }

   const uint64_t vm_flags = AMDGPU_VM_PAGE_READABLE | (writable ? AMDGPU_VM_PAGE_WRITEABLE : 0ull);
   r = ac_drm_bo_va_op_raw(ws->dev, bo_handle, 0, bo_size, va, vm_flags, AMDGPU_VA_OP_MAP);
   if (r) {
      ac_drm_va_range_free(va_handle);
      FREE(bo);
      (void)ac_drm_bo_free(ws->dev, buf_handle);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }

   bo->base.va = va;
   bo->base.size = bo_size;
   bo->base.initial_domain = RADEON_DOMAIN_VRAM;
   bo->base.vram_no_cpu_access = true;
   bo->base.is_local = false;
   bo->base.is_virtual = false;
   bo->base.use_global_list = false;
   bo->base.gfx12_allow_dcc = false;
   bo->base.obj_id = (uintptr_t)(buf_handle.abo);
   bo->va_handle = va_handle;
   bo->bo = buf_handle;
   bo->bo_handle = bo_handle;
   bo->flags = RADEON_FLAG_NO_CPU_ACCESS | (writable ? 0u : RADEON_FLAG_READ_ONLY);
   bo->priority = RADV_BO_PRIORITY_APPLICATION_MAX / 2;
   bo->cpu_map = NULL;

   p_atomic_add(&ws->alloc_tracker->allocated_vram, align64(bo->base.size, ws->info.gart_page_size));

   uint32_t mem_type_idx = 0;
   bool found_type = false;
   for (uint32_t i = 0; i < pdev->memory_properties.memoryTypeCount; i++) {
      if (pdev->memory_domains[i] == RADEON_DOMAIN_VRAM &&
          (pdev->memory_flags[i] & RADEON_FLAG_NO_CPU_ACCESS)) {
         mem_type_idx = i;
         found_type = true;
         break;
      }
   }
   if (!found_type) {
      for (uint32_t i = 0; i < pdev->memory_properties.memoryTypeCount; i++) {
         if (pdev->memory_domains[i] == RADEON_DOMAIN_VRAM) {
            mem_type_idx = i;
            break;
         }
      }
   }

   const VkMemoryAllocateInfo alloc_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = bo_size,
      .memoryTypeIndex = mem_type_idx,
   };
   struct radv_device_memory *mem =
      vk_device_memory_create(&device->vk, &alloc_info, NULL, sizeof(*mem));
   if (!mem) {
      device->ws->buffer_destroy(device->ws, &bo->base);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   mem->bo = &bo->base;
   mem->image = NULL;
   mem->buffer = NULL;
   mem->heap_index = pdev->memory_properties.memoryTypes[mem_type_idx].heapIndex;
   mem->alloc_size = bo_size;

   if (device->overallocation_disallowed) {
      mtx_lock(&device->overallocation_mutex);
      device->allocated_memory_size[mem->heap_index] += mem->alloc_size;
      mtx_unlock(&device->overallocation_mutex);
   }

   radv_va_validation_update_page(device, radv_buffer_get_va(mem->bo), mem->alloc_size, true);

   VkResult res = device->ws->buffer_make_resident(device->ws, mem->bo, true);
   if (res != VK_SUCCESS) {
      radv_free_memory(device, NULL, mem);
      return res;
   }

   *out_mem = radv_device_memory_to_handle(mem);
   return VK_SUCCESS;
}

API int
radv_darwin_import_timeline_syncobj_v1(VkDevice _dev, uint64_t export_token, VkSemaphore *out_sem)
{
   if (!out_sem)
      return -EINVAL;
   *out_sem = VK_NULL_HANDLE;
   if (export_token == 0ull)
      return -EINVAL;

   VK_FROM_HANDLE(radv_device, device, _dev);
   if (!device)
      return -EINVAL;

   struct radv_amdgpu_winsys *ws = radv_amdgpu_winsys(device->ws);
   struct acd_kext *k = ac_drm_darwin_kext(ws->dev, NULL);
   if (!k || !acd_kext_abi_at_least(k, 2u, 0u))
      return -ENOSYS;

   const struct vk_sync_type *sync_type = &radv_device_physical(device)->syncobj_sync_type;
   if (!(sync_type->features & VK_SYNC_FEATURE_TIMELINE))
      return -ENOSYS;

   uint32_t khandle = 0u;
   uint64_t cur_val = 0ull;
   int r = acd_kext_timeline_import(k, export_token, &khandle, &cur_val);
   if (r)
      return r;

   uint32_t local_syncobj = 0u;
   r = acd_sync_register_khandle(device->vk.sync, khandle, cur_val, &local_syncobj);
   if (r) {
      (void)acd_kext_timeline_destroy(k, khandle);
      return r;
   }

   const size_t size = offsetof(struct vk_semaphore, permanent) + sync_type->size;
   struct vk_semaphore *sem = vk_object_zalloc(&device->vk, NULL, size, VK_OBJECT_TYPE_SEMAPHORE);
   if (!sem) {
      (void)device->vk.sync->destroy(device->vk.sync, local_syncobj);
      return -ENOMEM;
   }

   sem->type = VK_SEMAPHORE_TYPE_TIMELINE;
   sem->permanent.type = sync_type;
   sem->permanent.flags = VK_SYNC_IS_TIMELINE | VK_SYNC_IS_SHARED;
   struct vk_drm_syncobj *sobj = container_of(&sem->permanent, struct vk_drm_syncobj, base);
   sobj->syncobj = local_syncobj;

   *out_sem = vk_semaphore_to_handle(sem);
   return 0;
}

API int
radv_darwin_export_timeline_syncobj_v1(VkDevice _dev, VkSemaphore _sem, uint32_t *out_syncobj_handle)
{
   if (!out_syncobj_handle)
      return -EINVAL;
   *out_syncobj_handle = 0u;

   VK_FROM_HANDLE(radv_device, device, _dev);
   VK_FROM_HANDLE(vk_semaphore, sem, _sem);
   if (!device || !sem || sem->type != VK_SEMAPHORE_TYPE_TIMELINE)
      return -EINVAL;

   struct vk_sync *sync = vk_semaphore_get_active_sync(sem);
   if (!sync || !vk_sync_type_is_drm_syncobj(sync->type))
      return -EINVAL;

   struct radv_amdgpu_winsys *ws = radv_amdgpu_winsys(device->ws);
   struct acd_kext *k = ac_drm_darwin_kext(ws->dev, NULL);
   if (!k || !acd_kext_abi_at_least(k, 2u, 0u))
      return -ENOSYS;

   struct vk_drm_syncobj *sobj = container_of(sync, struct vk_drm_syncobj, base);
   return acd_sync_export_khandle(device->vk.sync, sobj->syncobj, out_syncobj_handle);
}
