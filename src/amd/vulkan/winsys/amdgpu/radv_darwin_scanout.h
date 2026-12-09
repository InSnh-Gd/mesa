/*
 * SPDX-License-Identifier: MIT
 *
 * Darwin-only C API exported by libvulkan_radeon.dylib for native scanout (kext ABI 1.1, selectors 9..14).
 * Present goes through the SAME per-process RDNA4N connection the Darwin winsys owns (decision D-S2-1).
 * Look the functions up with dlsym on the ICD library.  All return 0 or -errno
 * (-ENOSYS: not a native kext / ABI minor < 1; -EINVAL: VkDeviceMemory has no BO handle).
 * The structs are those of rdna4_native_abi.h.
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

/* Live plane geometry (valid before acquire). */
int radv_darwin_scanout_query(VkDevice dev, struct rdna4n_scan_query *q);
/* Takes the plane. *console_mc and *frame_count may be NULL. Second call: -EBUSY. */
int radv_darwin_scanout_acquire(VkDevice dev, uint64_t *console_mc, uint64_t *frame_count);
/* Registers `mem` (must be visible-pool VRAM: a HOST_VISIBLE|DEVICE_LOCAL allocation) at byte `offset` as a scanout buffer.
 * width/height/pitch_bytes must equal the live plane (query: plane_w, plane_h, pitch_px*4); format is ARGB8888/B8G8R8A8. */
int radv_darwin_scanout_register(VkDevice dev, VkDeviceMemory mem, uint64_t offset, uint32_t pitch_bytes,
                                 uint32_t width, uint32_t height, uint32_t *slot, uint64_t *slot_mc);
/* out[0] present id, [1] target frame, [2] VUPDATE count at program (out may be NULL). */
int radv_darwin_scanout_present(VkDevice dev, uint32_t slot, uint64_t out[3]);
int radv_darwin_scanout_status(VkDevice dev, struct rdna4n_scan_status *st);
/* Restores the console; out[0] = restore verified, [1] plane MC after (out may be NULL). Idempotent. */
int radv_darwin_scanout_release(VkDevice dev, uint64_t out[2]);

/* ABI 1.11 (RDNA4 M6 Stage 1b): the instance-2 (the monitor B's) scanout selectors 22..26 through the SAME connection. radv_darwin_rdna4n_call passes selectors 22..26 ONLY (anything else: -EPERM; a
 * kernel with ABI minor < 11: -ENOSYS, and the caller must keep instance 2 OFF). The argument conventions are kcall's: scalar in / out words, one optional struct in and out. radv_darwin_rdna4n_bo_handle returns
 * the kernel BO handle of a VkDeviceMemory (for rdna4n_scan_reg). The six exports above are unchanged. */
int radv_darwin_rdna4n_call(VkDevice dev, uint32_t sel, const uint64_t *sin, uint32_t nsin, const void *stin, size_t stinsz,
                          uint64_t *sout, uint32_t *nsout, void *stout, size_t *stoutsz);
int radv_darwin_rdna4n_bo_handle(VkDevice dev, VkDeviceMemory mem, uint32_t *handle);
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
