/*
 * SPDX-License-Identifier: MIT
 *
 * Mesa side of the RDNA4 native kext ABI (NATIVE-S1C-ABI.md): the marshaller
 * from DRM_AMDGPU_* commands to the GarnetNativeClient selectors.
 *
 * The transport (IOKit, the in-process mock, or a test double) is a small
 * ops table, so everything in ac_darwin_kext.c is plain C with no IOKit
 * dependency and can be unit-tested against a fake IOConnectCallMethod.
 */
#ifndef AC_DARWIN_KEXT_H
#define AC_DARWIN_KEXT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "drm-uapi/amdgpu_drm.h"
#include "rdna4_native_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Selector numbers, contract section 2. */
enum acd_sel {
   ACD_SEL_HELLO = 0,
   ACD_SEL_QUERY_INFO = 1,
   ACD_SEL_READ_REGS = 2,
   ACD_SEL_BO_CREATE = 3,
   ACD_SEL_BO_FREE = 4,
   ACD_SEL_GEM_VA = 5,
   ACD_SEL_CTX = 6,
   ACD_SEL_SUBMIT = 7,
   ACD_SEL_WAIT_SEQ = 8,
   /* ABI 1.1 (kext 0.0.603) */
   ACD_SEL_SCAN_QUERY = 9,
   ACD_SEL_SCAN_ACQUIRE = 10,
   ACD_SEL_SCAN_REGISTER = 11,
   ACD_SEL_SCAN_PRESENT = 12,
   ACD_SEL_SCAN_STATUS = 13,
   ACD_SEL_SCAN_RELEASE = 14,
   /* ABI 1.9 (kext 0.0.612) */
   ACD_SEL_BO_IMPORT_HOST = 21,
   /* ABI 1.11 (kext 0.0.661, RDNA4 M6 Stage 1b): instance 2's scanout */
   ACD_SEL_SCANX_ACQUIRE = 22,
   ACD_SEL_SCANX_REGISTER = 23,
   ACD_SEL_SCANX_PRESENT = 24,
   ACD_SEL_SCANX_STATUS = 25,
   ACD_SEL_SCANX_RELEASE = 26,
   ACD_SEL_QUERY_VIDEO = 29,
   /* ABI 1.14: WebKit-silent APP selector aliases */
   ACD_SEL_BO_CREATE_APP = 30,
   ACD_SEL_BO_IMPORT_HOST_APP = 31,
   /* ABI 1.16: 64-bit hardware GPU timestamp counter (100 MHz SMUIO Golden TSC) */
   ACD_SEL_QUERY_TIMESTAMP = 32,
   ACD_SEL_BUFFER_COPY_APP = 39,
   /* ABI 1.17+: async SDMA transfer rings (selectors 40..43) and retired shadow slots (44..45) */
   ACD_SEL_SDMA_RING_ALLOC = 40,
   ACD_SEL_SDMA_RING_FREE = 41,
   ACD_SEL_SDMA_SUBMIT = 42,
   ACD_SEL_SDMA_QUERY = 43,
   ACD_SEL_IOSURF_SHADOW_BIND = 44, /* Retired/reserved slot — returns kIOReturnUnsupported */
   ACD_SEL_IOSURF_SHADOW_SEED = 45, /* Retired/reserved slot — returns kIOReturnUnsupported */
   /* ABI 2.0: 64-bit timeline syncobj and MES 12.1 user-mode queues */
   ACD_SEL_TIMELINE_CREATE = 46,
   ACD_SEL_TIMELINE_DESTROY = 47,
   ACD_SEL_TIMELINE_QUERY = 48,
   ACD_SEL_TIMELINE_SIGNAL = 49,
   ACD_SEL_TIMELINE_WAIT = 50,
   ACD_SEL_TIMELINE_WAIT_ASYNC = 51,
   ACD_SEL_TIMELINE_EXPORT = 52,
   ACD_SEL_TIMELINE_IMPORT = 53,
   ACD_SEL_SUBMIT_TIMELINE = 54,
   ACD_SEL_UMQ_CREATE = 55,
   ACD_SEL_UMQ_DESTROY = 56,
   /* ABI 2.1: dual-clock GPU timeline trace ring */
   ACD_SEL_TRACE_CTRL = 57,
   ACD_SEL_TRACE_READ = 58,
   /* ABI 2.2: IOAccelResource2 shared VRAM import & seed/timeline sync */
   ACD_SEL_IOACCEL_RES_IMPORT = 59,
   ACD_SEL_IOACCEL_RES_SYNC_STATE = 60,
};

static inline bool
acd_abi_at_least(uint32_t major, uint32_t minor, uint32_t req_major, uint32_t req_minor)
{
   return major > req_major || (major == req_major && minor >= req_minor);
}

/* The first ABI minor with RDNA4N_SEL_QUERY_TIMESTAMP / RDNA4N_CAP_TIMESTAMP. */
#define ACD_ABI_MINOR_TIMESTAMP 16

/* The first ABI minor with WebKit-silent APP selector aliases (30, 31, 39). */
#define ACD_ABI_MINOR_WEBKIT_SAFE_APP 14

/* The first ABI minor with GFX12 sparse/PRT VM support (RDNA4N_CAP_VM_PRT, CLEAR/REPLACE/PRT). */
#define ACD_ABI_MINOR_VM_PRT 13

/* The first ABI minor with selectors 22..26 (the monitor B's scanout, M6 Stage 1b). */
#define ACD_ABI_MINOR_SCANX 11

/* The first ABI minor with BoImportHost (selector 21): RADV's VK_EXT_external_memory_host needs it. */
#define ACD_ABI_MINOR_IMPORT_HOST 9

/* IOReturn values, contract section 1.1 (numeric, so this file needs no IOKit). */
#define ACD_KR_SUCCESS          0x00000000u
#define ACD_KR_BAD_ARGUMENT     0xe00002c2u
#define ACD_KR_NOT_FOUND        0xe00002f0u
#define ACD_KR_UNSUPPORTED      0xe00002c7u
#define ACD_KR_NO_MEMORY        0xe00002bdu
#define ACD_KR_NO_RESOURCES     0xe00002beu
#define ACD_KR_NOT_READY        0xe00002d8u
#define ACD_KR_EXCLUSIVE_ACCESS 0xe00002c5u
#define ACD_KR_NOT_PRIVILEGED   0xe00002c1u
#define ACD_KR_NOT_PERMITTED    0xe00002e2u
#define ACD_KR_TIMEOUT          0xe00002d6u
#define ACD_KR_ABORTED          0xe00002ebu
#define ACD_KR_BUSY             0xe00002d5u /* second ScanoutAcquire */

#define ACD_TIMEOUT_INFINITE    0xffffffffffffffffull /* == AMDGPU_TIMEOUT_INFINITE */
#define ACD_GB_ADDR_CONFIG_GFX1201 0x08200545u
#define ACD_GB_ADDR_CONFIG_REG     0x263eu
#define ACD_MIN_BOS                256u
#define ACD_MAX_BOS_CAP            65536u

#define ACD_KEXT_RING_GFX          0u
#define ACD_KEXT_RING_COMPUTE      1u
#define ACD_KEXT_RING_VCN          2u
#define ACD_KEXT_RING_SDMA         3u
#define ACD_KEXT_NUM_RINGS         4u

struct acd_kext_ops {
   /* IOConnectCallMethod; returns the kern_return_t / IOReturn. */
   int (*call)(void *ctx, uint32_t sel, const uint64_t *scalar_in, uint32_t n_scalar_in,
               const void *struct_in, size_t struct_in_size, uint64_t *scalar_out,
               uint32_t *n_scalar_out, void *struct_out, size_t *struct_out_size);
   /* IOConnectMapMemory64(conn, handle, ...) / IOConnectUnmapMemory64; kern_return_t. */
   int (*map)(void *ctx, uint32_t handle, bool write_combine, void **addr, size_t *size);
   int (*unmap)(void *ctx, uint32_t handle, void *addr);
   /* IOServiceClose. */
   void (*close)(void *ctx);
   /* CLOCK_MONOTONIC in ns; NULL = clock_gettime. */
   uint64_t (*now_ns)(void *ctx);
   /* Borrowed IOKit io_connect_t (mach_port_t); NULL for mock/test doubles. */
   uint32_t (*get_conn)(void *ctx);
};

struct acd_kext;

/* Takes ownership of ctx (ops->close is called at destroy). */
struct acd_kext *acd_kext_create(const struct acd_kext_ops *ops, void *ctx);
void acd_kext_destroy(struct acd_kext *k);

/* Backend selection: RADV_DARWIN_MOCK=1 gives the in-process mock, otherwise the
 * IOKit transport (IOServiceOpen of GarnetDriver, type 'GRNT'). Logs one clear
 * stderr line and returns -errno on failure. */
int acd_kext_open(struct acd_kext **out);

/* G6 (sandboxed applications): the IOService class the 'GRNT' connection is opened on. The default, "GarnetDriver", is what WindowServer, root tools and
 * command-line programs use. A sandboxed application's profile admits user clients only on a service that conforms to IOAccelerator, so the Metal bundle sets
 * "GarnetAccelerator" (the aux kext's accelerator) for the APP class, before the Vulkan instance is created. Only these two names are accepted (-EINVAL
 * otherwise, and the previous value stays). Process-wide; the setter is not meant to be called while a connection is being opened. */
#define ACD_SERVICE_BRINGUP     "GarnetDriver"
#define ACD_SERVICE_ACCELERATOR "GarnetAccelerator"
int acd_kext_set_service_class(const char *cls);
const char *acd_kext_service_class(void);
void acd_kext_set_accel_route(struct acd_kext *k, bool is_accel_route);
uint32_t acd_kext_select_app_selector(uint32_t sel, bool is_accel_route, uint32_t abi_major, uint32_t abi_minor);
bool acd_kext_abi_at_least(const struct acd_kext *k, uint32_t req_major, uint32_t req_minor);
int acd_kext_open_iokit(struct acd_kext **out);      /* ac_darwin_iokit.c */
int acd_mock_open(struct acd_kext **out);            /* ac_darwin_mock.c */

/* Error mapping, contract section 1.1. Logs the "sel %u -> 0x%08x" line for unknown codes. */
int acd_kr_to_errno(uint32_t sel, int kr);

/* Pure helpers (unit-tested). */
uint64_t acd_wait_slice_ns(uint64_t abs_deadline_ns, uint64_t now_ns);
bool acd_wait_expired(uint64_t abs_deadline_ns, uint64_t now_ns);
uint32_t acd_canon_bits_ok(uint64_t va); /* 1 if bits 63..47 are all equal */
bool acd_hello_vmid_ok(uint32_t vmid);
bool acd_gb_addr_config_valid(uint32_t gb);
bool acd_max_bos_valid(uint32_t max_bos);
uint32_t acd_kext_max_bos(const struct acd_kext *k);

struct acd_hello {
   uint32_t abi, build, max_ibs, vmid;
   uint32_t minor; /* ABI minor the kernel reported (0 on a v1.0 kernel) */
};

int acd_kext_hello(struct acd_kext *k, struct acd_hello *out);
int acd_kext_query_info(struct acd_kext *k, struct rdna4n_info *info);
struct acd_chip_info {
   uint32_t device_id, pci_rev, cu_count;
   uint64_t vram_bytes, se_masks[4];
};
int acd_kext_query_chip_info(struct acd_kext *k, struct acd_chip_info *chip);
int acd_apply_chip_info(struct drm_amdgpu_info_device *dev, const struct acd_chip_info *chip,
                        uint32_t gb_addr_config);
int acd_kext_query_video(struct acd_kext *k, struct rdna4n_video_info *info);
bool acd_video_caps(const struct rdna4n_video_info *video, bool encode, struct drm_amdgpu_info_video_caps *caps);
bool acd_kext_has_timestamp(struct acd_kext *k);
int acd_kext_query_timestamp(struct acd_kext *k, uint64_t *ticks);
int acd_kext_read_regs(struct acd_kext *k, uint32_t dword_offset, uint32_t count, uint32_t *vals);

struct acd_bo_created {
   uint32_t handle;
   uint64_t size;
   uint32_t domain; /* placed: 2 GTT / 4 VRAM */
   uint32_t bits;   /* RDNA4N_PLACED_* */
};
int acd_kext_bo_create(struct acd_kext *k, const struct rdna4n_gem_create_in *in, struct acd_bo_created *out);
int acd_kext_bo_free(struct acd_kext *k, uint32_t handle);

struct acd_bo_imported {
   uint32_t handle;
   uint64_t size;
   uint64_t gpu_va; /* only when the import mapped (this backend never asks: RADV owns the VA space) */
   uint32_t bits;   /* RDNA4N_PLACED_* */
};
/* ABI 1.9, selector 21: import [host, host + size) of THIS process (4 KiB aligned, at most 64 MiB; 256 MiB per client) as a system-memory
 * BO with no GPU VA yet (GemVa MAP maps it). The BO is freed with acd_kext_bo_free. Needs hello.minor >= ACD_ABI_MINOR_IMPORT_HOST. */
int acd_kext_bo_import_host(struct acd_kext *k, void *host, uint64_t size, struct acd_bo_imported *out);
int acd_kext_bo_map(struct acd_kext *k, uint32_t handle, bool write_combine, void **addr, size_t *size);
int acd_kext_bo_unmap(struct acd_kext *k, uint32_t handle, void *addr);

/* ABI 2.0+: MES 12.1 user-mode queues (selectors 55..56) and exclusive BAR2 Page >= 1 doorbell map. */
int acd_kext_umq_create(struct acd_kext *k, const struct rdna4n_umq_create_in *in, struct rdna4n_umq_create_out *out);
int acd_kext_umq_destroy(struct acd_kext *k, uint32_t queue_id);
int acd_kext_map_umq_doorbell(struct acd_kext *k, void **addr, size_t *size);
int acd_kext_unmap_umq_doorbell(struct acd_kext *k, void *addr);

/* ABI 2.0+: kernel 64-bit timeline syncobjs (selectors 46..50, 53..54). */
int acd_kext_timeline_create(struct acd_kext *k, uint64_t initial_value, uint32_t flags, uint32_t *out_handle);
int acd_kext_timeline_destroy(struct acd_kext *k, uint32_t handle);
int acd_kext_timeline_query(struct acd_kext *k, uint32_t handle, uint64_t *out_value, uint64_t *out_flags);
int acd_kext_timeline_signal(struct acd_kext *k, uint32_t handle, uint64_t value, uint64_t *out_new_value);
int acd_kext_timeline_wait(struct acd_kext *k, uint32_t handle, uint64_t target_value, uint64_t rel_ns,
                           bool *satisfied, uint64_t *current_value);
int acd_kext_timeline_import(struct acd_kext *k, uint64_t export_token, uint32_t *out_handle, uint64_t *out_value);
int acd_kext_submit_timeline(struct acd_kext *k, uint32_t ctx_id, const struct rdna4n_cs_ib *ibs, uint32_t n_ibs,
                             bool has_fence, uint32_t fence_handle, uint32_t fence_offset,
                             const struct rdna4n_timeline_dep *waits, uint32_t n_waits,
                             const struct rdna4n_timeline_dep *signals, uint32_t n_signals,
                             uint64_t timeout_ns, struct rdna4n_cs_timeline_out *out);

/* Pure validation & translation of drm_amdgpu_gem_va -> rdna4n_gem_va.
 * Rejects CLEAR/REPLACE/PRT with -EOPNOTSUPP when has_vm_prt is false (ABI <= 1.12 kernels),
 * and validates operation/handle/offset/flags/alignment/canonical-VA against ABI 1.13 rules. */
int acd_kext_translate_gem_va(const struct drm_amdgpu_gem_va *va, bool has_vm_prt,
                              struct rdna4n_gem_va *out);
/* True when the kernel advertised RDNA4N_CAP_VM_PRT in QueryInfo.flags (cached per connection). */
bool acd_kext_has_vm_prt(struct acd_kext *k);
/* Marshals a drm_amdgpu_gem_va (timeline/syncobj fields are zeroed on the wire). */
int acd_kext_gem_va(struct acd_kext *k, const struct drm_amdgpu_gem_va *va);
int acd_kext_ctx(struct acd_kext *k, const struct rdna4n_ctx *in, struct rdna4n_ctx *out);

/* ---- CS ---- */
struct acd_cs_sync {
   uint32_t handle;
   uint64_t point;
   bool timeline;
};

struct acd_cs_plan {
   uint32_t ctx_id;
   struct rdna4n_cs_ib *ibs; /* copied verbatim from the IB chunks, in order */
   uint32_t n_ibs;
   bool has_fence;
   uint32_t fence_handle;
   uint32_t fence_offset; /* bytes */
   uint32_t ring_mask;
   struct acd_cs_sync *waits;
   uint32_t n_waits;
   struct acd_cs_sync *signals;
   uint32_t n_signals;
};

/* ABI 1.17+: async SDMA transfer rings (selectors 40..43). */
int acd_kext_sdma_query(struct acd_kext *k, struct rdna4n_sdma_query_out *out);
int acd_kext_sdma_ring_alloc(struct acd_kext *k, const struct rdna4n_sdma_ring_alloc_in *in,
                             struct rdna4n_sdma_ring_alloc_out *out);
int acd_kext_sdma_ring_free(struct acd_kext *k, uint32_t slot_index);
int acd_kext_sdma_submit(struct acd_kext *k, const struct acd_cs_plan *plan,
                         const uint64_t *wait_seqnos, uint32_t num_waits,
                         uint32_t slot_index, uint64_t *last_seqno);

/* Classifies the chunks (contract 4.2). chunks is the array of pointers to
 * struct drm_amdgpu_cs_chunk (drm_amdgpu_cs_in.chunks). Returns 0 or -EINVAL /
 * -ENOMEM. The plan must be released with acd_cs_plan_fini(). */
int acd_cs_plan_init(struct acd_cs_plan *plan, uint32_t ctx_id, uint32_t bo_list_handle,
                     uint32_t num_chunks, const uint64_t *chunks);
void acd_cs_plan_fini(struct acd_cs_plan *plan);

/* Splits into Submits of <= RDNA4N_MAX_IBS IBs (fence on the last only). Returns
 * the last seqno (and, for gang COMPUTE+GFX submits, the compute follower seqno in *aux_seqno). */
int acd_kext_submit(struct acd_kext *k, const struct acd_cs_plan *plan, uint64_t *last_seqno);
int acd_kext_submit_ex(struct acd_kext *k, const struct acd_cs_plan *plan, uint64_t *last_seqno,
                       uint64_t *aux_seqno);
void acd_kext_abort_submissions(struct acd_kext *k);
/* Number of Submit calls a plan of n IBs needs. */
uint32_t acd_cs_split_count(uint32_t n_ibs);

struct acd_wait_status {
   uint64_t retired, emitted;
};
/* One WaitSeq call, relative ns (capped to 2 s here as in the kernel). *busy 0/1. */
int acd_kext_buffer_op(struct acd_kext *k, const struct rdna4n_buffer_op *op, bool fill, uint64_t *seq);
int acd_kext_buffer_wait(struct acd_kext *k, uint64_t seq, uint64_t timeout_ns, bool *busy);

int acd_kext_wait_seq(struct acd_kext *k, uint64_t seq, uint64_t rel_ns, bool *busy,
                      struct acd_wait_status *st);
/* Loops WaitSeq in <= 2 s slices to an absolute CLOCK_MONOTONIC deadline
 * (or ACD_TIMEOUT_INFINITE). *busy = 1 when the deadline passed first. */
int acd_kext_wait_deadline(struct acd_kext *k, uint64_t seq, uint64_t abs_deadline_ns, bool *busy);
/* True when the per-session read-only WB seqno page (0x80000001) is mapped and validated. */
bool acd_kext_has_seqno_ro_page(const struct acd_kext *k);
/* Zero-syscall live retired raw seqno peek for ring (0..ACD_KEXT_NUM_RINGS-1); returns 0 if unavailable or hung. */
uint64_t acd_kext_peek_retired(struct acd_kext *k, uint32_t ring);

/* ---- ABI 1.1 scanout (needs hello.minor >= 1) ---- */
int acd_kext_scan_query(struct acd_kext *k, struct rdna4n_scan_query *q);
int acd_kext_scan_acquire(struct acd_kext *k, uint64_t *console_mc, uint64_t *frame_count);
int acd_kext_scan_register(struct acd_kext *k, const struct rdna4n_scan_reg *reg, uint32_t *slot, uint64_t *mc);
/* out[0] present id, [1] target frame, [2] VUPDATE count at program */
int acd_kext_scan_present(struct acd_kext *k, uint32_t slot, uint64_t out[3]);
int acd_kext_scan_status(struct acd_kext *k, struct rdna4n_scan_status *st);
/* out[0] console restore verified, [1] plane MC after */
int acd_kext_scan_release(struct acd_kext *k, uint64_t out[2]);

/* ABI 1.11: a thin wrapper over kcall for the instance-2 scanout selectors 22..26 ONLY (any other selector is refused with -EPERM before the kernel is asked). The kernel judges everything else
 * (the instance, the latches, the session). Same argument conventions as kcall. */
int acd_kext_call(struct acd_kext *k, uint32_t sel, const uint64_t *sin, uint32_t nsin, const void *stin, size_t stinsz,
                  uint64_t *sout, uint32_t *nsout, void *stout, size_t *stoutsz);

/* Borrowed IOKit io_connect_t behind this kext client (never closed by caller). */
int acd_kext_get_conn(const struct acd_kext *k, uint32_t *out_conn);

uint64_t acd_kext_now_ns(struct acd_kext *k);

#ifdef __cplusplus
}
#endif

#endif
