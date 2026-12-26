/*
 * SPDX-License-Identifier: MIT
 *
 * Darwin backend of the ac_drm_* layer (ac_linux_drm.c), for RADV on macOS.
 *
 * There is no DRM node and no libdrm on macOS.  Device-info queries are answered
 * from the canned gfx1201 table (amd/common/amdgpu_devices.c, the table the Linux
 * drm-shim serves) except memory sizes; the VA manager and syncobjs live in
 * userspace; BOs, VA mappings, contexts, submits and waits are marshalled to the
 * kext's native client (ac_darwin_kext.c, contract NATIVE-S1C-ABI.md).
 *
 * Backends (acd_device_initialize):
 *   default                  IOServiceOpen(GarnetDriver, 'GRNT'); fails cleanly if absent
 *   RADV_DARWIN_MOCK=1       in-process mock of the kext (no GPU)
 *   RADV_DARWIN_HOST_BO=1    S1a stand-in: host-memory BOs, no kext, kernel stubs
 */
#ifndef AC_DARWIN_DRM_H
#define AC_DARWIN_DRM_H

#include <stdbool.h>
#include <stdint.h>

#include "drm-uapi/amdgpu_drm.h"
#include "amdgpu.h"

#define ACD_RING_GFX         0u
#define ACD_RING_COMPUTE     1u
#define ACD_RING_VCN         2u
#define ACD_RING_UMQ_GFX     3u
#define ACD_RING_UMQ_COMPUTE 4u
#define ACD_RING_SDMA        5u
#define ACD_NUM_RINGS        6u

/* Capability bit 24: kernel supports selector 54 timeline waits/signals for SDMA batches. */
#ifndef RDNA4N_CAP_SDMA_TIMELINE
#define RDNA4N_CAP_SDMA_TIMELINE (1u << 24)
#endif
#ifndef RDNA4N_INFO_F_SDMA_TIMELINE
#define RDNA4N_INFO_F_SDMA_TIMELINE RDNA4N_CAP_SDMA_TIMELINE
#endif

#ifdef __cplusplus
extern "C" {
#endif

struct util_sync_provider;
struct acd_device;
typedef struct acd_device *acd_device_handle;

int acd_device_initialize(uint32_t *drm_major, uint32_t *drm_minor, acd_device_handle *dev);
void acd_device_deinitialize(acd_device_handle dev);
struct util_sync_provider *acd_device_get_sync_provider(acd_device_handle dev);

/* Emulates the DRM_AMDGPU_* command ioctls that ac_linux_drm.c issues. */
int acd_ioctl(acd_device_handle dev, unsigned cmd_index, void *data, unsigned size);

/* The process's native kext connection (NULL in the HOST_BO stand-in) and the ABI minor it reported. */
struct acd_kext;
struct acd_kext *acd_device_kext(acd_device_handle dev, uint32_t *abi_minor);

const char *acd_get_marketing_name(acd_device_handle dev);
int acd_query_sw_info(acd_device_handle dev, enum amdgpu_sw_info info, void *value);
int acd_va_range_alloc(acd_device_handle dev, enum amdgpu_gpu_va_range va_range_type,
                       uint64_t size, uint64_t va_base_alignment, uint64_t va_base_required,
                       uint64_t *va_base_allocated, amdgpu_va_handle *va_range_handle,
                       uint64_t flags);
int acd_va_range_query(acd_device_handle dev, enum amdgpu_gpu_va_range type, uint64_t *start,
                       uint64_t *end);

/* BO calls (kext-backed; host memory in the HOST_BO stand-in). */
int acd_bo_alloc(acd_device_handle dev, struct amdgpu_bo_alloc_request *req, amdgpu_bo_handle *bo);
int acd_bo_export(acd_device_handle dev, amdgpu_bo_handle bo, enum amdgpu_bo_handle_type type,
                  uint32_t *shared_handle);
int acd_bo_import(acd_device_handle dev, enum amdgpu_bo_handle_type type, uint32_t shared_handle,
                  struct amdgpu_bo_import_result *result);
int acd_bo_free(acd_device_handle dev, amdgpu_bo_handle bo);
int acd_bo_cpu_map(acd_device_handle dev, amdgpu_bo_handle bo, void **cpu);
int acd_bo_cpu_unmap(acd_device_handle dev, amdgpu_bo_handle bo);
int acd_create_bo_from_user_mem(acd_device_handle dev, void *cpu, uint64_t size,
                                amdgpu_bo_handle *bo);
/* ABI 2.2: wrap an already-allocated 'GRNT' session VRAM BO handle (1..max_bos-1) into Mesa's BO table.
 * Caller transfers handle ownership on success (acd_bo_free unmaps/frees it via RDNA4N_SEL_BOFREE). */
int acd_bo_import_handle(acd_device_handle dev, uint32_t bo_handle, uint64_t bo_size,
                         amdgpu_bo_handle *bo);
/* True when the kernel reported ABI >= 1.9 (BoImportHost); RADV's has_userptr / EXT_external_memory_host follow it. */
bool acd_device_has_userptr(acd_device_handle dev);
/* True when the native kernel advertised RDNA4N_CAP_VM_PRT (ABI >= 1.13 CLEAR/REPLACE/PRT); RADV's sparse support follows it. */
bool acd_device_has_vm_prt(acd_device_handle dev);
/* True when the native kernel advertised RDNA4N_CAP_TIMESTAMP (ABI >= 1.16) and timestamp query succeeded. */
bool acd_device_has_timestamp(acd_device_handle dev);
/* True when the native kernel advertised RDNA4N_CAP_SDMA_TIMELINE (SDMA batches accept
 * GPU timeline waits/signals through selector 54). */
bool acd_has_sdma_timeline(acd_device_handle dev);
bool acd_device_has_sdma_timeline(acd_device_handle dev);

/* Unified PM4 Compute/GFX/SDMA submit (routes eligible 0-dep submits through Same-VMID UMQ).
 * SDMA batches with timeline waits/signals require RDNA4N_CAP_SDMA_TIMELINE (-ENOTSUP otherwise);
 * zero-wait/zero-signal SDMA submits keep using the legacy SDMA ring path. */
struct acd_cs_plan;
struct rdna4n_timeline_dep;
struct rdna4n_cs_timeline_out;
int acd_submit_pm4_timeline(acd_device_handle dev, const struct acd_cs_plan *plan,
                            const struct rdna4n_timeline_dep *waits, uint32_t num_waits,
                            const struct rdna4n_timeline_dep *signals, uint32_t num_signals,
                            uint64_t timeout_ns, struct rdna4n_cs_timeline_out *out);
/* Paired COMPUTE+GFX gang PM4 submit (ACE follower launched first, then GFX leader).
 * Returns the GFX leader seqno in out->seqno and the COMPUTE follower seqno in *out_comp_seqno.
 * When waits/signals are non-zero, requires ABI 2.0+ RDNA4N_CAP_TIMELINE_SYNCOBJ (-ENOSYS otherwise)
 * and chains ACE COMPUTE -> GFX via an internal monotonic timeline syncobj (external waits attach
 * to COMPUTE, external signals attach to GFX; zero CPU bubble). */
int acd_submit_pm4_gang_timeline(acd_device_handle dev, const struct acd_cs_plan *plan,
                                 const struct rdna4n_timeline_dep *waits, uint32_t num_waits,
                                 const struct rdna4n_timeline_dep *signals, uint32_t num_signals,
                                 uint64_t timeout_ns, struct rdna4n_cs_timeline_out *out,
                                 uint64_t *out_comp_seqno);
int acd_submit_pm4_plan(acd_device_handle dev, const struct acd_cs_plan *plan, uint64_t *out_seqno);
int acd_wait_seqno(acd_device_handle dev, uint64_t seqno, uint64_t timeout_ns, bool *busy);
/* Lock-free retired seqno peek per IP (tagged with ACD_SEQ_RING_UMQ / RDNA4N_SEQ_RING_COMPUTE).
 * Multi-slot AMDGPU_HW_IP_DMA strictly returns 0ull (out-of-order retirement invariant). */
uint64_t acd_peek_retired_seqno(acd_device_handle dev, uint32_t hw_ip_type);

/* Userspace sync provider (ac_darwin_sync.c). */
struct acd_sync_backend {
   /* Waits for kernel seqno `seq` to retire, at most rel_ns; returns 0 with *busy 0/1 and the
    * retired seqno, or -errno (device lost: -ETIME / -ECANCELED). */
   int (*wait_seq)(void *ctx, uint64_t seq, uint64_t rel_ns, bool *busy, uint64_t *retired);
   /* Optional lock-free live retired raw seqno peek for ring (0..ACD_NUM_RINGS-1); 0 if unavailable. */
   uint64_t (*peek_retired)(void *ctx, uint32_t ring);
   /* Optional ABI 2.0 kernel timeline syncobj ops (NULL when unavailable / mock). */
   int (*tl_create)(void *ctx, uint64_t initial_value, uint32_t flags, uint32_t *out_khandle);
   int (*tl_destroy)(void *ctx, uint32_t khandle);
   int (*tl_query)(void *ctx, uint32_t khandle, uint64_t *out_value, uint64_t *out_flags);
   int (*tl_signal)(void *ctx, uint32_t khandle, uint64_t value);
   int (*tl_wait)(void *ctx, uint32_t khandle, uint64_t target_value, uint64_t rel_ns, bool *satisfied,
                  uint64_t *current_value);
   void *ctx;
};
struct util_sync_provider *acd_sync_provider_create(const struct acd_sync_backend *be);
/* Register an already-imported kernel timeline handle (selector 53) in this sync provider. */
int acd_sync_register_khandle(struct util_sync_provider *p, uint32_t khandle, uint64_t initial_value,
                              uint32_t *out_handle);
/* Return (lazily promoting via selector 46 if needed) the kernel timeline handle behind a syncobj. */
int acd_sync_export_khandle(struct util_sync_provider *p, uint32_t handle, uint32_t *out_khandle);
/* Returns the kernel timeline handle if already backed by one, else 0. */
uint32_t acd_sync_get_khandle(struct util_sync_provider *p, uint32_t handle);
/* CS path: blocks until (handle, point) is CPU-signalled or attached to a seqno
 * (WAIT_FOR_SUBMIT semantics). A point pending on the SAME single ring (target_ring_mask == 1u << ring)
 * is FIFO-ordered in hardware and needs no wait; a point pending on another ring (or before a gang
 * submission spanning both rings) waits for the producer ring's seqno to retire first. */
int acd_sync_cs_wait_ready(struct util_sync_provider *p, uint32_t target_ring_mask, uint32_t handle, uint64_t point, uint64_t timeout_ns);
int acd_sync_cs_wait_ready_ex(struct util_sync_provider *p, uint32_t target_ring_mask, uint32_t handle,
                              uint64_t point, uint64_t timeout_ns, bool *out_cross_ring);
/* CS path (async SDMA): extracts pending ring-tagged seqnos for GPU-side wait emission without CPU blocking.
 * Sets *out_needs_cpu_wait when the syncobj is not yet submitted, kernel-timeline-backed, UMQ-backed, or exceeds max_seqs. */
int acd_sync_cs_extract_wait_seqs(struct util_sync_provider *p, uint32_t target_ring_mask,
                                  uint32_t handle, uint64_t point,
                                  uint64_t *out_seqs, uint32_t max_seqs,
                                  uint32_t *in_out_count, bool *out_needs_cpu_wait);
/* CS path: attaches the returned seqno(s) to (handle, point); point 0 = binary payload.
 * Gang submissions pass both the GFX leader seqno and the compute follower seqno in seq0/seq1. */
int acd_sync_cs_attach(struct util_sync_provider *p, uint32_t handle, uint64_t point, uint64_t seq);
int acd_sync_cs_attach_pair(struct util_sync_provider *p, uint32_t handle, uint64_t point,
                            uint64_t seq0, uint64_t seq1);

#ifdef __cplusplus
}
#endif

#endif
