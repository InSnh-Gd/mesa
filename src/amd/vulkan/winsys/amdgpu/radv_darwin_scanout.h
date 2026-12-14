/*
 * SPDX-License-Identifier: MIT
 *
 * Darwin-only C interop API exported by libvulkan_radeon.dylib for the per-process
 * 'GRNT' IOKit connection (selector passthrough, borrowed connection handle,
 * service-class selection, bounded buffer ops, shared VRAM BO import, and timeline syncobj).
 * Look the functions up with dlsym on the ICD library. All return 0 or -errno
 * (or VkResult for radv_darwin_import_vram_bo).
 */
#ifndef RADV_DARWIN_SCANOUT_H
#define RADV_DARWIN_SCANOUT_H

#include <vulkan/vulkan.h>
#include <stdbool.h>
#include "rdna4_native_abi.h"
#include "radv_darwin_pm4.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Allowlisted kcall passthrough on the device's 'GRNT' connection (probe, timeline syncobj,
 * MES UMQ, and IOAccelResource2 selectors; any other selector returns -EPERM). */
int radv_darwin_rdna4n_call(VkDevice dev, uint32_t sel, const uint64_t *sin, uint32_t nsin, const void *stin, size_t stinsz,
                          uint64_t *sout, uint32_t *nsout, void *stout, size_t *stoutsz);
/* Borrowed 'GRNT' IOKit io_connect_t behind VkDevice (never closed by caller; 0 on success, -errno on error). */
int radv_darwin_rdna4n_get_conn(VkDevice dev, uint32_t *out_conn);

/* G6 (sandboxed applications): choose the IOService the 'GRNT' connection is opened on. cls is "GarnetDriver" (the default: WindowServer, root tools,
 * command-line programs) or "GarnetAccelerator" (the aux kext's IOAccelerator, the only service a sandboxed application's profile lets it open a user client
 * on). Returns 0, or -EINVAL for any other name (the previous choice stays). The Metal bundle calls it, for the APP class only, after dlopen and BEFORE
 * vkCreateInstance (the connection is opened when the physical devices are enumerated); it is process-wide. No VkDevice is needed. */
int radv_darwin_set_service_class(const char *cls);

int radv_darwin_buffer_copy(VkDevice dev, VkDeviceMemory src, uint64_t src_offset,
                            VkDeviceMemory dst, uint64_t dst_offset, uint64_t size, uint64_t *seq);
int radv_darwin_buffer_fill(VkDevice dev, VkDeviceMemory dst, uint64_t dst_offset,
                            uint64_t size, uint32_t pattern, uint64_t *seq);
int radv_darwin_buffer_wait(VkDevice dev, uint64_t seq, uint64_t timeout_ns, bool *busy);

/* ABI 2.2: wrap an already-allocated 'GRNT' session VRAM BO handle (from RDNA4N_SEL_IOACCEL_RES_IMPORT)
 * into a DEVICE_LOCAL VkDeviceMemory with 48-bit GPU VA mapping. Standard vkFreeMemory unmaps VA and
 * calls RDNA4N_SEL_BOFREE(bo_handle). */
VkResult radv_darwin_import_vram_bo(VkDevice dev, uint32_t bo_handle, uint64_t bo_size,
                                    bool writable, VkDeviceMemory *out_mem);

/* ABI 2.0+: import a cross-process 64-bit timeline syncobj token (selector 53) into a timeline
 * VkSemaphore (vkDestroySemaphore releases the kernel handle via selector 47), and export the
 * session-local kernel timeline handle behind a timeline VkSemaphore (lazily promoting via sel 46). */
int radv_darwin_import_timeline_syncobj_v1(VkDevice dev, uint64_t export_token, VkSemaphore *out_sem);
int radv_darwin_export_timeline_syncobj_v1(VkDevice dev, VkSemaphore semaphore,
                                           uint32_t *out_syncobj_handle);

#ifdef __cplusplus
}
#endif

#endif
