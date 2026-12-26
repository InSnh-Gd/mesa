/*
 * SPDX-License-Identifier: MIT
 *
 * Darwin backend of the ac_drm_* layer.  See ac_darwin_drm.h.
 */

#include "ac_darwin_drm.h"
#include "ac_darwin_kext.h"
#include "ac_darwin_budget.h"
#include "ac_darwin_umq.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "common/amd_family.h"
#include "common/amdgpu_devices.h"
#include "util/macros.h"
#include "util/u_math.h"
#include "util/u_sync_provider.h"
#include "drm-uapi/drm.h"

/* Kernel-facing DRM version reported to RADV: the minimum the amdgpu winsys
 * accepts (ac_query_gpu_info refuses anything older). */
#define ACD_DRM_MAJOR AC_AMDGPU_DRM_MAJOR
#define ACD_DRM_MINOR AC_AMDGPU_DRM_MINOR

static const struct acd_chip {
   const char *name;
   uint32_t gc_version;
   const char *marketing;
} acd_chips[] = {
   {"gfx1201", 0x0c0001, "AMD Radeon RX 9070 XT"},
   {"gfx1200", 0x0c0000, "AMD Radeon RX 9060 XT"},
};

#define ACD_METADATA_MAX 256
/* How long a submit blocks on a dependency that was never submitted (WAIT_FOR_SUBMIT). */
#define ACD_CS_DEP_TIMEOUT_NS (60ull * 1000000000ull)

/* A BO is a kext handle plus what only Mesa keeps: the create args, a cached CPU map
 * and the metadata blob (GEM_METADATA never reaches the kernel).  In the HOST_BO
 * stand-in the memory is anonymous host memory and there is no kext. */
struct amdgpu_bo {
   uint64_t size;
   uint32_t handle;
   uint32_t placed_domain;
   uint32_t placed_bits;
   struct rdna4n_gem_create_in create;
   void *cpu;
   size_t cpu_size;
   uint32_t cpu_refs;
   bool host; /* HOST_BO stand-in memory */
   bool userptr; /* ABI 1.9 import of the caller's own memory: cpu is the caller's pointer (never unmapped through the kext) */
   uint64_t mapped_va;
   uint64_t mapped_size;
   uint64_t meta_flags, meta_tiling;
   uint32_t meta_size;
   uint8_t meta[ACD_METADATA_MAX];
};

/* Everything that belongs to the ONE native kext client of this process: the connection, the VA space
 * (the kernel has one page-table tree per client), the BO table and the syncobj handle space.  Several
 * acd_devices (RADV's throw-away device for the physical-device query, vulkaninfo's second VkDevice, ...)
 * share one core, so the kext's one-client rule (contract D4) never trips inside a process.  The last
 * device to go closes the connection. */
struct acd_core {
   int refcount;
   const struct acd_chip *chip;
   const struct amdgpu_device *canned;
   struct drm_amdgpu_info_device device_info;
   const char *marketing;
   uint64_t vram_bytes;
   uint32_t gb_addr_config; /* live GB_ADDR_CONFIG from kext QueryInfo/ReadRegs */
   uint32_t abi_major; /* ABI major the kernel reported */
   uint32_t minor; /* ABI minor the kernel reported */
   uint32_t info_flags; /* rdna4n_info.flags snapshot at handshake */
   bool has_vm_prt; /* ABI 1.13+: rdna4n_info.flags & RDNA4N_CAP_VM_PRT */
   bool has_gfx12_dcc; /* rdna4n_info.flags & RDNA4N_CAP_GFX12_DCC */
   bool has_async_compute; /* rdna4n_info.flags & RDNA4N_CAP_ASYNC_COMPUTE */
   bool has_async_sdma; /* ABI 1.17+: rdna4n_info.flags & RDNA4N_CAP_ASYNC_SDMA and SDMA_QUERY passed */
   bool has_timestamp; /* ABI 1.16+: rdna4n_info.flags & RDNA4N_CAP_TIMESTAMP and initial probe passed */
   uint64_t last_compute_seq; /* highest compute-tagged seqno submitted on this core (atomic) */
   uint64_t last_sdma_seq; /* highest SDMA-tagged seqno submitted on this core (atomic) */
   struct rdna4n_sdma_query_out sdma_info;
   struct rdna4n_video_info video;
   uint64_t last_vcn_seq;
   bool shared; /* the process-wide core (false: the private HOST_BO stand-in core) */
   struct acd_kext *kext; /* NULL in the HOST_BO stand-in */
   struct amdgpu_va_manager *va_mgr;
   struct acd_umq_mgr umq;
   pthread_mutex_t pm4_lock;
   uint64_t last_pm4_kern_seq[ACD_UMQ_NUM_QUEUES];
   uint32_t gang_link_handle;
   uint64_t gang_link_val;
   uint32_t active_ctxs;
   struct util_sync_provider *sync; /* master; every device holds a clone */
   pthread_mutex_t bo_lock;
   uint32_t max_bos;
   struct amdgpu_bo **bos; /* [max_bos], indexed by kext handle (1..max_bos-1) */
};

struct acd_device {
   bool host_bo; /* S1a stand-in */
   uint32_t next_bo_handle;
   const struct amdgpu_device *canned;
   struct acd_core *core;
   struct util_sync_provider *sync; /* this device's clone of core->sync */
   uint32_t next_ctx_id;
};

static pthread_mutex_t g_core_lock = PTHREAD_MUTEX_INITIALIZER;
static struct acd_core *g_core;

#define ACD_KERNEL_STUB(what)                                                                     \
   do {                                                                                           \
      fprintf(stderr, "radv-darwin: kernel stub '%s' -> -ENODEV (no kernel driver, S1a)\n", what); \
      return -ENODEV;                                                                             \
   } while (0)

static const struct amdgpu_device *
find_canned(const char *name)
{
   for (uint32_t i = 0; i < num_amdgpu_devices; i++) {
      if (!strcmp(amdgpu_devices[i].name, name))
         return &amdgpu_devices[i];
   }
   return NULL;
}

static int
acd_select_chip(struct acd_core *c, uint32_t gc_version, bool native)
{
   const char *forced = getenv("RADV_DARWIN_CHIP");
   for (uint32_t i = 0; i < ARRAY_SIZE(acd_chips); i++) {
      if (forced ? !strcmp(forced, acd_chips[i].name)
                 : acd_chips[i].gc_version == (gc_version ? gc_version : 0x0c0001)) {
         c->chip = &acd_chips[i];
         break;
      }
   }
   if (!c->chip) {
      if (forced)
         fprintf(stderr, "radv-darwin: invalid RADV_DARWIN_CHIP '%s'\n", forced);
      else
         fprintf(stderr, "radv-darwin: unsupported GC version 0x%06x\n", gc_version);
      return -ENODEV;
   }
   if (native && !gc_version)
      fprintf(stderr, "radv-darwin: pre-Navi44 kext reports GC version 0; assuming gfx1201 unless overridden\n");
   if (native && forced && gc_version != c->chip->gc_version)
      fprintf(stderr, "radv-darwin: warning: RADV_DARWIN_CHIP=%s overrides GC version 0x%06x\n",
              forced, gc_version);
   c->canned = find_canned(c->chip->name);
   if (!c->canned)
      return -ENODEV;
   c->device_info = c->canned->dev;
   c->marketing = c->chip->marketing;
   return 0;
}

static const char *
acd_pci_marketing_name(uint32_t device_id, uint32_t rev)
{
   switch (device_id) {
   case 0x7550:
      switch (rev) {
      case 0xc0: return "AMD Radeon RX 9070 XT";
      case 0xc2: return "AMD Radeon RX 9070 GRE";
      case 0xc3: return "AMD Radeon RX 9070";
      default: return "AMD Radeon RX 9070/XT";
      }
   case 0x7590:
      switch (rev) {
      case 0xc1: return "AMD Radeon RX 9060 XT LP";
      case 0xc7: return "AMD Radeon RX 9060";
      default: return "AMD Radeon RX 9060 XT";
      }
   case 0x7551:
      switch (rev) {
      case 0xc1: return "AMD Radeon AI PRO R9700S";
      case 0xc8: return "AMD Radeon AI PRO R9600D";
      default: return "AMD Radeon AI PRO R9700";
      }
   default:
      return "AMD Radeon RDNA 4";
   }
}

/* kext / UMQ wait callback for the sync provider: -ETIME means "hung". */
static int
acd_backend_wait_seq(void *ctx, uint64_t seq, uint64_t rel_ns, bool *busy, uint64_t *retired)
{
   struct acd_core *c = ctx;
   if (seq != RDNA4N_SEQ_LAST && (seq & ACD_SEQ_RING_UMQ))
      return acd_umq_wait_seq(&c->umq, seq, rel_ns, busy, retired);
   struct acd_wait_status st = {0};
   int r = acd_kext_wait_seq(c->kext, seq, rel_ns, busy, &st);
   if (!r)
      *retired = st.retired;
   return r;
}

static uint64_t
acd_backend_peek_retired(void *ctx, uint32_t ring)
{
   struct acd_core *c = ctx;
   switch (ring) {
   case ACD_RING_GFX:
      return acd_kext_peek_retired(c->kext, ACD_KEXT_RING_GFX);
   case ACD_RING_COMPUTE:
      return acd_kext_peek_retired(c->kext, ACD_KEXT_RING_COMPUTE);
   case ACD_RING_VCN:
      return acd_kext_peek_retired(c->kext, ACD_KEXT_RING_VCN);
   case ACD_RING_UMQ_GFX:
      return acd_umq_peek_retired(&c->umq, RDNA4N_UMQ_TYPE_GFX);
   case ACD_RING_UMQ_COMPUTE:
      return acd_umq_peek_retired(&c->umq, RDNA4N_UMQ_TYPE_COMPUTE);
   case ACD_RING_SDMA:
   default:
      /* Multi-slot SDMA seqnos may complete out of order across slots; never advance a
       * single monotonic watermark past older in-flight SDMA submissions. */
      return 0ull;
   }
}

static int
acd_backend_tl_create(void *ctx, uint64_t initial_value, uint32_t flags, uint32_t *out_khandle)
{
   struct acd_core *c = ctx;
   return acd_kext_timeline_create(c->kext, initial_value, flags, out_khandle);
}

static int
acd_backend_tl_destroy(void *ctx, uint32_t khandle)
{
   struct acd_core *c = ctx;
   return acd_kext_timeline_destroy(c->kext, khandle);
}

static int
acd_backend_tl_query(void *ctx, uint32_t khandle, uint64_t *out_value, uint64_t *out_flags)
{
   struct acd_core *c = ctx;
   return acd_kext_timeline_query(c->kext, khandle, out_value, out_flags);
}

static int
acd_backend_tl_signal(void *ctx, uint32_t khandle, uint64_t value)
{
   struct acd_core *c = ctx;
   return acd_kext_timeline_signal(c->kext, khandle, value, NULL);
}

static int
acd_backend_tl_wait(void *ctx, uint32_t khandle, uint64_t target_value, uint64_t rel_ns, bool *satisfied,
                    uint64_t *current_value)
{
   struct acd_core *c = ctx;
   return acd_kext_timeline_wait(c->kext, khandle, target_value, rel_ns, satisfied, current_value);
}

static bool
env_is_1(const char *name)
{
   const char *v = getenv(name);
   return v && v[0] == '1';
}

/* Hello, live checks and the info snapshot; every failure is one clear stderr line. */
static int
acd_native_handshake(struct acd_core *c)
{
   struct acd_kext *kext = c->kext;
   struct acd_hello h;
   int r = acd_kext_hello(kext, &h);
   if (r) {
      fprintf(stderr, "radv-darwin: native kext Hello failed (%d %s): the kext refused native mode "
                      "(ABI mismatch, S1b gate not passed, device lost earlier, or not root)\n",
              r, strerror(-r));
      return r < 0 ? r : -ENODEV;
   }
   c->abi_major = h.abi;
   c->minor = h.minor;
   if (h.abi != RDNA4N_ABI_VERSION) {
      fprintf(stderr, "radv-darwin: kext ABI %u != Mesa ABI %u\n", h.abi, RDNA4N_ABI_VERSION);
      return -ENODEV;
   }
   if (h.max_ibs != RDNA4N_MAX_IBS || !acd_hello_vmid_ok(h.vmid))
      fprintf(stderr, "radv-darwin: note: kext reports max_ibs %u vmid %u (contract: %u / 0 or 8..15)\n",
              h.max_ibs, h.vmid, RDNA4N_MAX_IBS);

   struct rdna4n_info info;
   r = acd_kext_query_info(kext, &info);
   if (r) {
      fprintf(stderr, "radv-darwin: QueryInfo failed: %d\n", r);
      return r;
   }
   if (!acd_max_bos_valid(info.max_bos)) {
      fprintf(stderr, "radv-darwin: invalid kext max_bos %u (expected %u..%u)\n",
              info.max_bos, ACD_MIN_BOS, ACD_MAX_BOS_CAP);
      return -EIO;
   }
   c->max_bos = info.max_bos;
   c->info_flags = info.flags;
   c->has_vm_prt = (info.flags & RDNA4N_CAP_VM_PRT) != 0;
   c->has_gfx12_dcc = (info.flags & RDNA4N_CAP_GFX12_DCC) != 0;
   c->has_async_compute = (info.flags & RDNA4N_CAP_ASYNC_COMPUTE) != 0;
   if (info.flags & RDNA4N_CAP_TIMESTAMP) {
      uint64_t ts = 0;
      c->has_timestamp = acd_kext_query_timestamp(kext, &ts) == 0;
   }
   if (info.flags & RDNA4N_CAP_VCN_UNIFIED) {
      struct drm_amdgpu_info_video_caps caps;
      if (acd_kext_query_video(kext, &c->video) ||
          (!acd_video_caps(&c->video, false, &caps) && !acd_video_caps(&c->video, true, &caps)))
         memset(&c->video, 0, sizeof(c->video));
   }
   if (info.flags & RDNA4N_CAP_ASYNC_SDMA) {
      if (acd_kext_sdma_query(kext, &c->sdma_info) == 0 &&
          c->sdma_info.num_queues > 0 && c->sdma_info.sdma_instances > 0) {
         const uint32_t max_q = (c->sdma_info.sdma_instances >= 2u) ? 4u : 2u;
         if (c->sdma_info.num_queues > max_q)
            c->sdma_info.num_queues = max_q;
         c->has_async_sdma = true;
      }
   }

   r = acd_select_chip(c, info.gc_version, true);
   if (r)
      return r;

   uint32_t canned_gb = 0;
   for (uint32_t i = 0; i < c->canned->mmr_reg_count; i++) {
      const uint32_t *triple = &c->canned->mmr_regs[i * 3];
      if (triple[0] == ACD_GB_ADDR_CONFIG_REG) {
         canned_gb = triple[2];
         break;
      }
   }

   /* GB_ADDR_CONFIG: the tiling layout the canned info and S1d's image assume. QueryInfo carries the live value
    * (rdna4n_info.gb_addr_config); ReadRegs is root-only and refused for a user-application (G4 APP) session, so it is
    * only the fallback for a kernel that left the field 0. */
   uint32_t gb = info.gb_addr_config;
   if (!gb) {
      r = acd_kext_read_regs(kext, ACD_GB_ADDR_CONFIG_REG, 1, &gb);
      if (r) {
         fprintf(stderr, "radv-darwin: ReadRegs(GB_ADDR_CONFIG) failed: %d\n", r);
         return r;
      }
   }
   const bool accept_live_gb = (info.flags & RDNA4N_CAP_CHIP_INFO) && acd_gb_addr_config_valid(gb);
   if (gb != canned_gb && !accept_live_gb && !env_is_1("RADV_DARWIN_ALLOW_ADDRCFG")) {
      fprintf(stderr, "radv-darwin: live GB_ADDR_CONFIG 0x%08x != canned %s 0x%08x (set "
                      "RADV_DARWIN_ALLOW_ADDRCFG=1 to override)\n",
              gb, c->canned->name, canned_gb);
      return -ENODEV;
   }
   c->gb_addr_config = gb;

   if (info.flags & RDNA4N_CAP_CHIP_INFO) {
      struct acd_chip_info chip;
      r = acd_kext_query_chip_info(kext, &chip);
      if (r) {
         fprintf(stderr, "radv-darwin: QueryInfo chip geometry failed: %d\n", r);
         return r;
      }
      r = acd_apply_chip_info(&c->device_info, &chip, gb);
      if (r) {
         fprintf(stderr, "radv-darwin: invalid chip geometry (device 0x%04x rev 0x%02x cus %u): %d\n",
                 chip.device_id, chip.pci_rev, chip.cu_count, r);
         return r;
      }
      c->marketing = acd_pci_marketing_name(chip.device_id, chip.pci_rev);
      c->vram_bytes = chip.vram_bytes;
   }

   /* Intersect the canned VA ranges with the kernel's allowed ranges so a kernel
    * that reserves extra low/high VA space (e.g. kVaFirst=0x40000 for VCN5 IBs)
    * narrows the client VA window instead of failing handshake. */
   struct drm_amdgpu_info_device *di = &c->device_info;
   const uint64_t va_align = di->virtual_address_alignment ? di->virtual_address_alignment : 4096ull;
   uint64_t low_start = MAX2(di->virtual_address_offset, info.va_low_first);
   low_start = (low_start + va_align - 1ull) & ~(va_align - 1ull);
   uint64_t low_end = MIN2(di->virtual_address_max,
                           info.va_low_last == UINT64_MAX ? UINT64_MAX : info.va_low_last + 1ull);
   low_end &= ~(va_align - 1ull);
   if (low_start < info.va_low_first || low_start >= low_end || low_end - 1ull > info.va_low_last) {
      fprintf(stderr, "radv-darwin: canned low VA range [0x%llx,0x%llx) has no valid overlap with kernel's "
                      "[0x%llx,0x%llx]\n",
              (unsigned long long)di->virtual_address_offset, (unsigned long long)di->virtual_address_max,
              (unsigned long long)info.va_low_first, (unsigned long long)info.va_low_last);
      return -ENODEV;
   }
   di->virtual_address_offset = low_start;
   di->virtual_address_max = low_end;

   if (di->high_va_offset) {
      uint64_t high_start = MAX2(di->high_va_offset, info.va_high_first);
      high_start = (high_start + va_align - 1ull) & ~(va_align - 1ull);
      uint64_t high_end = MIN2(di->high_va_max,
                               info.va_high_last == UINT64_MAX ? UINT64_MAX : info.va_high_last + 1ull);
      high_end &= ~(va_align - 1ull);
      if (high_start < info.va_high_first || high_start >= high_end || high_end - 1ull > info.va_high_last) {
         fprintf(stderr, "radv-darwin: canned high VA range [0x%llx,0x%llx) has no valid overlap with kernel's "
                         "[0x%llx,0x%llx]\n",
                 (unsigned long long)di->high_va_offset, (unsigned long long)di->high_va_max,
                 (unsigned long long)info.va_high_first, (unsigned long long)info.va_high_last);
         return -ENODEV;
      }
      di->high_va_offset = high_start;
      di->high_va_max = high_end;
   }

   static bool logged;
   if (!logged) {
      logged = true;
      fprintf(stderr, "radv-darwin: native kext: ABI %u.%u, build %u, VMID %u, max %u IBs/submit, max %u BOs, "
                      "GB_ADDR_CONFIG 0x%08x, chip %s, GC 0x%06x, VRAM %llu MiB visible + %llu MiB hi, GTT cap %llu MiB, UMQ %s\n",
              h.abi, h.minor, h.build, h.vmid, h.max_ibs, c->max_bos, gb, c->chip->name, info.gc_version,
              (unsigned long long)(info.vram_vis_total >> 20),
              (unsigned long long)(info.vram_hi_total >> 20), (unsigned long long)(info.gtt_cap >> 20),
              acd_umq_should_enable(info.flags) ? "on" : "off");
   }
   return 0;
}

struct acd_kext *
acd_device_kext(acd_device_handle dev, uint32_t *abi_minor)
{
   if (abi_minor)
      *abi_minor = dev->core->minor;
   return dev->core->kext;
}

/* Builds the core: connection (unless the HOST_BO stand-in), handshake, VA manager, master provider. */
static int
acd_core_create(bool host_bo, struct acd_core **out)
{
   struct acd_core *c = calloc(1, sizeof(*c));
   if (!c)
      return -ENOMEM;
   pthread_mutex_init(&c->bo_lock, NULL);
   pthread_mutex_init(&c->pm4_lock, NULL);
   c->refcount = 1;

   int r;
   if (host_bo) {
      c->max_bos = RDNA4N_MAX_BOS;
      r = acd_select_chip(c, 0, false);
   } else {
      r = acd_kext_open(&c->kext);
      if (r == 0)
         r = acd_native_handshake(c);
      if (r == 0) {
         c->bos = calloc(c->max_bos, sizeof(*c->bos));
         if (!c->bos)
            r = -ENOMEM;
      }
   }
   if (r) {
      free(c->bos);
      acd_kext_destroy(c->kext);
      pthread_mutex_destroy(&c->pm4_lock);
      pthread_mutex_destroy(&c->bo_lock);
      free(c);
      return r;
   }

   struct acd_sync_backend be = {
      .wait_seq = acd_backend_wait_seq,
      .peek_retired = acd_backend_peek_retired,
      .ctx = c,
   };
   if (c->kext && (c->info_flags & RDNA4N_CAP_TIMELINE_SYNCOBJ)) {
      be.tl_create = acd_backend_tl_create;
      be.tl_destroy = acd_backend_tl_destroy;
      be.tl_query = acd_backend_tl_query;
      be.tl_signal = acd_backend_tl_signal;
      be.tl_wait = acd_backend_tl_wait;
   }
   c->sync = acd_sync_provider_create(c->kext ? &be : NULL);
   c->va_mgr = amdgpu_va_manager_alloc();
   if (!c->sync || !c->va_mgr) {
      free(c->va_mgr);
      if (c->sync)
         c->sync->finalize(c->sync);
      free(c->bos);
      acd_kext_destroy(c->kext);
      pthread_mutex_destroy(&c->pm4_lock);
      pthread_mutex_destroy(&c->bo_lock);
      free(c);
      return -ENOMEM;
   }

   const struct drm_amdgpu_info_device *di = &c->device_info;
   /* gfx12: RADV needs half of the VA range reserved for PRT, as on Linux. */
   amdgpu_va_manager_init2(c->va_mgr, di->virtual_address_offset, di->virtual_address_max, di->high_va_offset,
                           di->high_va_max, di->virtual_address_alignment, AMDGPU_VA_MGR_RESERVE_HALF_VA_FOR_PRT);
   acd_umq_mgr_init(&c->umq, c->kext, c->va_mgr, c->info_flags);
   *out = c;
   return 0;
}

static void
acd_core_destroy(struct acd_core *c)
{
   acd_umq_mgr_fini(&c->umq);
   amdgpu_va_manager_deinit(c->va_mgr);
   free(c->va_mgr);
   /* BOs RADV leaked: the kext frees them at close; only the Mesa side is released here. */
   if (c->bos) {
      for (uint32_t i = 0; i < c->max_bos; i++)
         free(c->bos[i]);
      free(c->bos);
   }
   if (c->gang_link_handle != 0u) {
      (void)acd_kext_timeline_destroy(c->kext, c->gang_link_handle);
      c->gang_link_handle = 0u;
   }
   acd_kext_destroy(c->kext); /* IOServiceClose */
   c->sync->finalize(c->sync); /* clones keep the syncobj state alive as long as they need it */
   pthread_mutex_destroy(&c->pm4_lock);
   pthread_mutex_destroy(&c->bo_lock);
   free(c);
}

int
acd_device_initialize(uint32_t *drm_major, uint32_t *drm_minor, acd_device_handle *out)
{
   struct acd_device *dev = calloc(1, sizeof(*dev));
   if (!dev)
      return -ENOMEM;

   const bool mock = env_is_1("RADV_DARWIN_MOCK");
   dev->host_bo = env_is_1("RADV_DARWIN_HOST_BO") && !mock;

   int r = 0;
   if (dev->host_bo) {
      r = acd_core_create(true, &dev->core); /* private, no kext */
   } else {
      pthread_mutex_lock(&g_core_lock);
      if (g_core) {
         g_core->refcount++;
         dev->core = g_core;
      } else {
         r = acd_core_create(false, &g_core);
         if (r == 0) {
            g_core->shared = true;
            dev->core = g_core;
         }
      }
      pthread_mutex_unlock(&g_core_lock);
   }
   if (r) {
      free(dev);
      return r;
   }

   dev->canned = dev->core->canned;
   dev->sync = dev->core->sync->clone(dev->core->sync);
   if (!dev->sync) {
      acd_device_deinitialize(dev);
      return -ENOMEM;
   }

   dev->next_bo_handle = 1;
   dev->next_ctx_id = 1;
   *drm_major = ACD_DRM_MAJOR;
   *drm_minor = (!dev->host_bo && dev->core->has_gfx12_dcc) ? 60 : ACD_DRM_MINOR;
   *out = dev;
   return 0;
}

void
acd_device_deinitialize(acd_device_handle dev)
{
   /* dev->sync is finalized by ac_drm_device_deinitialize() (only reached here directly on the failure path) */
   struct acd_core *c = dev->core;
   bool last;
   if (c->shared) {
      pthread_mutex_lock(&g_core_lock);
      last = --c->refcount == 0;
      if (last)
         g_core = NULL;
      pthread_mutex_unlock(&g_core_lock);
   } else {
      last = true;
   }
   if (last)
      acd_core_destroy(c);
   free(dev);
}

struct util_sync_provider *
acd_device_get_sync_provider(acd_device_handle dev)
{
   return dev->sync;
}

const char *
acd_get_marketing_name(acd_device_handle dev)
{
   return dev->core->marketing;
}

int
acd_query_sw_info(acd_device_handle dev, enum amdgpu_sw_info info, void *value)
{
   switch (info) {
   case amdgpu_sw_info_address32_hi:
      *(uint32_t *)value = (dev->core->device_info.high_va_offset ? dev->core->device_info.high_va_offset
                                                                  : dev->core->device_info.virtual_address_offset) >> 32;
      return 0;
   case amdgpu_sw_info_address_prt_wa_control_bit:
      return amdgpu_va_manager_query_sw_info(dev->core->va_mgr, amdgpu_va_manager_sw_info_address_prt_wa_control_bit,
                                             value);
   }
   return -EINVAL;
}

int
acd_va_range_alloc(acd_device_handle dev, enum amdgpu_gpu_va_range va_range_type, uint64_t size,
                   uint64_t va_base_alignment, uint64_t va_base_required, uint64_t *va_base_allocated,
                   amdgpu_va_handle *va_range_handle, uint64_t flags)
{
   return amdgpu_va_range_alloc2(dev->core->va_mgr, va_range_type, size, va_base_alignment, va_base_required,
                                 va_base_allocated, va_range_handle, flags);
}

int
acd_va_range_query(acd_device_handle dev, enum amdgpu_gpu_va_range type, uint64_t *start, uint64_t *end)
{
   if (type != amdgpu_gpu_va_range_general)
      return -EINVAL;
   *start = dev->core->device_info.virtual_address_offset;
   *end = dev->core->device_info.virtual_address_max;
   return 0;
}

/* ---- AMDGPU_INFO: canned, the same nine ids the Linux drm-shim answers ---- */

static void
info_read_mmr_reg(const struct amdgpu_device *d, uint32_t reg, uint32_t count, uint32_t instance,
                  uint32_t *vals)
{
   for (uint32_t i = 0; i < count; i++) {
      bool found = false;
      uint32_t val = 0;
      for (uint32_t j = 0; j < d->mmr_reg_count; j++) {
         const uint32_t *triple = &d->mmr_regs[j * 3];
         if (triple[0] == reg + i && triple[1] == instance) {
            val = triple[2];
            found = true;
            break;
         }
      }
      if (!found)
         fprintf(stderr, "radv-darwin: canned mmr reg 0x%04x instance 0x%x unknown, returning 0\n", reg + i,
                 instance);
      vals[i] = val;
   }
}

/* AMDGPU_INFO_MEMORY and the usage queries come from the kernel (contract section 7). */
static int
acd_info_memory(struct acd_device *dev, const struct drm_amdgpu_info *info, void *out)
{
   struct rdna4n_info k;
   int r = acd_kext_query_info(dev->core->kext, &k);
   if (r)
      return r;

   const uint64_t vram_total = k.vram_vis_total + k.vram_hi_total;
   const uint64_t vram_free = k.vram_vis_free + k.vram_hi_free;
   switch (info->query) {
   case AMDGPU_INFO_VRAM_USAGE:
      *(uint64_t *)out = vram_total - vram_free;
      return 0;
   case AMDGPU_INFO_VIS_VRAM_USAGE:
      *(uint64_t *)out = k.vram_vis_total - k.vram_vis_free;
      return 0;
   case AMDGPU_INFO_GTT_USAGE:
      *(uint64_t *)out = k.gtt_used;
      return 0;
   default:
      break;
   }

   struct drm_amdgpu_memory_info *m = out;
   memset(m, 0, sizeof(*m));
   m->vram.total_heap_size = dev->core->vram_bytes ? dev->core->vram_bytes : vram_total;
   m->vram.usable_heap_size = vram_total;
   m->vram.heap_usage = vram_total - vram_free;
   m->vram.max_allocation = vram_free;
   m->cpu_accessible_vram.total_heap_size = k.vram_vis_total;
   m->cpu_accessible_vram.usable_heap_size = k.vram_vis_total;
   m->cpu_accessible_vram.heap_usage = k.vram_vis_total - k.vram_vis_free;
   m->cpu_accessible_vram.max_allocation = k.vram_vis_total * 3 / 4;
   /* ABI 1.10: the per-session VRAM budget only bounds Private max_allocation headroom.
    * Totals (vram_total, vis_total) and usages stay physical; no second shrink to the shared
    * cap and no cap-avail fake usage. Without a budget max is the real free bytes. */
   acd_apply_budget(m, &k, vram_total, vram_free);
   /* Visible headroom never exceeds the real visible free bytes nor the shared
    * allowance (vram.max above). The 64 MiB app-visible subcap itself is enforced
    * by the kernel on native; Mesa only reports a conservative headroom here and
    * never invents per-session held bytes. Totals/usages stay physical. */
   {
      uint64_t vis_max = k.vram_vis_total * 3 / 4;
      if (vis_max > k.vram_vis_free)
         vis_max = k.vram_vis_free;
      if (vis_max > m->vram.max_allocation)
         vis_max = m->vram.max_allocation;
      m->cpu_accessible_vram.max_allocation = vis_max;
   }
   m->gtt.total_heap_size = k.gtt_cap;
   m->gtt.usable_heap_size = k.gtt_cap;
   m->gtt.heap_usage = k.gtt_used;
   m->gtt.max_allocation = k.gtt_max_bo;
   return 0;
}

static int
acd_info(struct acd_device *dev, const struct drm_amdgpu_info *info)
{
   const struct amdgpu_device *d = dev->canned;
   void *out = (void *)(uintptr_t)info->return_pointer;

   switch (info->query) {
   case AMDGPU_INFO_ACCEL_WORKING:
      *(uint32_t *)out = 1;
      return 0;
   case AMDGPU_INFO_HW_IP_INFO:
      if (info->query_hw_ip.type == AMDGPU_HW_IP_GFX)
         *(struct drm_amdgpu_info_hw_ip *)out = d->hw_ip_gfx;
      else if (info->query_hw_ip.type == AMDGPU_HW_IP_COMPUTE) {
         *(struct drm_amdgpu_info_hw_ip *)out = d->hw_ip_compute;
         /* Expose compute ring 0 only when the kernel advertises RDNA4N_CAP_ASYNC_COMPUTE. */
         if (dev->core->kext)
            ((struct drm_amdgpu_info_hw_ip *)out)->available_rings = dev->core->has_async_compute ? 1u : 0u;
      } else if (info->query_hw_ip.type == AMDGPU_HW_IP_DMA) {
         if (info->return_size < sizeof(struct drm_amdgpu_info_hw_ip))
            return -EINVAL;
         struct drm_amdgpu_info_hw_ip *ip = out;
         *ip = (struct drm_amdgpu_info_hw_ip){0};
         if (dev->core->has_async_sdma) {
            const uint32_t v = dev->core->sdma_info.sdma_ip_version ? dev->core->sdma_info.sdma_ip_version : 0x070000u;
            const uint32_t n = dev->core->sdma_info.num_queues;
            ip->hw_ip_version_major = (v >> 16) & 0xFFu;
            ip->hw_ip_version_minor = (v >> 8) & 0xFFu;
            ip->ib_start_alignment = 256u;
            ip->ib_size_alignment = 4u;
            ip->available_rings = (n >= 32u) ? 0xFFFFFFFFu : ((1u << n) - 1u);
            ip->ip_discovery_version = v;
         }
      } else if (info->query_hw_ip.type == AMDGPU_HW_IP_VCN_ENC) {
         if (info->return_size < sizeof(struct drm_amdgpu_info_hw_ip) || info->query_hw_ip.ip_instance)
            return -EINVAL;
         struct drm_amdgpu_info_hw_ip *ip = out;
         const struct rdna4n_video_info *video = &dev->core->video;
         *ip = (struct drm_amdgpu_info_hw_ip){0};
         if (video->vcn_num_instances) {
            ip->hw_ip_version_major = video->vcn_ip_version >> 16;
            ip->hw_ip_version_minor = (video->vcn_ip_version >> 8) & 0xff;
            ip->ip_discovery_version = video->vcn_ip_version;
            ip->ib_start_alignment = 256;
            ip->ib_size_alignment = 4;
            ip->available_rings = 1;
         }
      }
      return 0;
   case AMDGPU_INFO_HW_IP_COUNT:
      *(uint32_t *)out = info->query_hw_ip.type == AMDGPU_HW_IP_VCN_ENC ? !!dev->core->video.vcn_num_instances :
                         info->query_hw_ip.type == AMDGPU_HW_IP_VCN_DEC ? 0 :
                         info->query_hw_ip.type == AMDGPU_HW_IP_DMA
                            ? (dev->core->has_async_sdma ? dev->core->sdma_info.sdma_instances : 0u)
                            : 1;
      return 0;
   case AMDGPU_INFO_FW_VERSION:
      if (info->query_fw.fw_type == AMDGPU_INFO_FW_GFX_ME)
         *(struct drm_amdgpu_info_firmware *)out = d->fw_gfx_me;
      else if (info->query_fw.fw_type == AMDGPU_INFO_FW_GFX_PFP)
         *(struct drm_amdgpu_info_firmware *)out = d->fw_gfx_pfp;
      else if (info->query_fw.fw_type == AMDGPU_INFO_FW_GFX_MEC)
         *(struct drm_amdgpu_info_firmware *)out = d->fw_gfx_mec;
      else if (info->query_fw.fw_type == AMDGPU_INFO_FW_SDMA) {
         if (info->return_size < sizeof(struct drm_amdgpu_info_firmware))
            return -EINVAL;
         if (!dev->core->has_async_sdma)
            return -ENOTSUP;
         *(struct drm_amdgpu_info_firmware *)out = (struct drm_amdgpu_info_firmware){.ver = 1u, .feature = 0u};
      } else if (info->query_fw.fw_type == AMDGPU_INFO_FW_VCN) {
         if (info->return_size < sizeof(struct drm_amdgpu_info_firmware))
            return -EINVAL;
         *(struct drm_amdgpu_info_firmware *)out = (struct drm_amdgpu_info_firmware){ .ver = dev->core->video.vcn_fw_version };
      }
      return 0;
   case AMDGPU_INFO_READ_MMR_REG:
      info_read_mmr_reg(d, info->read_mmr_reg.dword_offset, info->read_mmr_reg.count,
                        info->read_mmr_reg.instance, out);
      if (dev->core && dev->core->gb_addr_config &&
          info->read_mmr_reg.dword_offset <= ACD_GB_ADDR_CONFIG_REG &&
          info->read_mmr_reg.count > ACD_GB_ADDR_CONFIG_REG - info->read_mmr_reg.dword_offset) {
         ((uint32_t *)out)[ACD_GB_ADDR_CONFIG_REG - info->read_mmr_reg.dword_offset] =
            dev->core->gb_addr_config;
      }
      return 0;
   case AMDGPU_INFO_DEV_INFO:
      *(struct drm_amdgpu_info_device *)out = dev->core->device_info;
      return 0;
   case AMDGPU_INFO_VRAM_GTT: {
      /* ac_drm_query_heap_info first queries this; without it every heap query
       * fails and VK_EXT_memory_budget stays full. Native reports the live pools
       * (vram = vis + high, visible = vis, gtt = cap); the canned stand-in keeps
       * its synthetic totals. Usages still come from the *_USAGE queries. */
      struct drm_amdgpu_info_vram_gtt *vg = out;
      if (dev->core->kext) {
         struct rdna4n_info k;
         int r = acd_kext_query_info(dev->core->kext, &k);
         if (r)
            return r;
         vg->vram_size = dev->core->vram_bytes ? dev->core->vram_bytes : k.vram_vis_total + k.vram_hi_total;
         vg->vram_cpu_accessible_size = k.vram_vis_total;
         vg->gtt_size = k.gtt_cap;
      } else {
         vg->vram_size = d->mem.vram.total_heap_size;
         vg->vram_cpu_accessible_size = d->mem.cpu_accessible_vram.total_heap_size;
         vg->gtt_size = d->mem.gtt.total_heap_size;
      }
      return 0;
   }
   case AMDGPU_INFO_MEMORY:
      if (dev->core->kext)
         return acd_info_memory(dev, info, out);
      {
         struct drm_amdgpu_memory_info *m = out;
         *m = d->mem;
         /* as drm-shim: keep only total_heap_size, no usage */
         m->vram.usable_heap_size = m->vram.total_heap_size;
         m->vram.heap_usage = 0;
         m->vram.max_allocation = m->vram.total_heap_size * 3 / 4;
         m->cpu_accessible_vram.usable_heap_size = m->cpu_accessible_vram.total_heap_size;
         m->cpu_accessible_vram.heap_usage = 0;
         m->cpu_accessible_vram.max_allocation = m->cpu_accessible_vram.total_heap_size * 3 / 4;
         m->gtt.usable_heap_size = m->gtt.total_heap_size;
         m->gtt.heap_usage = 0;
         m->gtt.max_allocation = m->gtt.total_heap_size * 3 / 4;
         return 0;
      }
   case AMDGPU_INFO_VRAM_USAGE:
   case AMDGPU_INFO_VIS_VRAM_USAGE:
   case AMDGPU_INFO_GTT_USAGE:
      if (dev->core->kext)
         return acd_info_memory(dev, info, out);
      return -EINVAL;
   case AMDGPU_INFO_VIDEO_CAPS:
      if (info->return_size < sizeof(struct drm_amdgpu_info_video_caps) || info->video_cap.type > AMDGPU_INFO_VIDEO_CAPS_ENCODE)
         return -EINVAL;
      acd_video_caps(&dev->core->video, info->video_cap.type == AMDGPU_INFO_VIDEO_CAPS_ENCODE, out);
      return 0;
   case AMDGPU_INFO_TIMESTAMP: {
      if (info->return_size < sizeof(uint64_t) || !out)
         return -EINVAL;
      if (!dev->core->kext || !dev->core->has_timestamp)
         return -ENOTSUP;
      uint64_t ticks = 0;
      int r = acd_kext_query_timestamp(dev->core->kext, &ticks);
      if (r)
         return r;
      *(uint64_t *)out = ticks;
      return 0;
   }
   case AMDGPU_INFO_MAX_IBS: {
      if (!out || info->return_size == 0)
         return -EINVAL;
      uint32_t max_ibs[16] = {0};
      max_ibs[AMDGPU_HW_IP_GFX] = RDNA4N_MAX_IBS;
      if (dev->host_bo || dev->core->has_async_compute)
         max_ibs[AMDGPU_HW_IP_COMPUTE] = RDNA4N_MAX_IBS;
      if (dev->core->video.vcn_num_instances)
         max_ibs[AMDGPU_HW_IP_VCN_ENC] = RDNA4N_MAX_IBS;
      if (dev->core->has_async_sdma)
         max_ibs[AMDGPU_HW_IP_DMA] = RDNA4N_MAX_IBS;
      const size_t n = info->return_size < sizeof(max_ibs) ? info->return_size : sizeof(max_ibs);
      memcpy(out, max_ibs, n);
      return 0;
   }
   default:
      /* the drm-shim also answers -EINVAL here */
      return -EINVAL;
   }
}

/* ---- BO table (handle -> Mesa-side state) ---- */

static struct amdgpu_bo *
bo_lookup(struct acd_device *dev, uint32_t handle)
{
   struct amdgpu_bo *b = NULL;
   if (handle && dev->core->bos && handle < dev->core->max_bos) {
      pthread_mutex_lock(&dev->core->bo_lock);
      b = dev->core->bos[handle];
      pthread_mutex_unlock(&dev->core->bo_lock);
   }
   return b;
}

/* ---- DRM_AMDGPU_* command emulation ---- */

static int
acd_cmd_gem_va(struct acd_device *dev, struct drm_amdgpu_gem_va *va)
{
   /* Validate and capability-gate before waiting on input fences so unsupported
    * CLEAR/REPLACE/PRT requests on older kernels fail fast instead of blocking. */
   struct rdna4n_gem_va checked;
   int r = acd_kext_translate_gem_va(va, dev->core->has_vm_prt, &checked);
   if (r)
      return r;
   if (va->num_syncobj_handles && !va->input_fence_syncobj_handles)
      return -EINVAL;

   /* Mesa consumes the syncobj fields (contract 7): the wait first, the signal after. */
   if (va->num_syncobj_handles && va->input_fence_syncobj_handles) {
      r = dev->sync->wait(dev->sync, (uint32_t *)(uintptr_t)va->input_fence_syncobj_handles,
                          va->num_syncobj_handles, INT64_MAX,
                          DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, NULL);
      if (r)
         return -errno; /* provider ops return -1 with errno set */
   }
   const uint32_t out_handle = va->vm_timeline_syncobj_out;
   uint64_t point = va->vm_timeline_point;

   r = acd_kext_gem_va(dev->core->kext, va);
   if (r)
      return r;

   bool need_gl2_dirty = true;
   /* Track simple offset-0 BO mappings so UMQ submits can resolve user-fence GPU VAs. */
   if (va->handle && !(va->flags & AMDGPU_VM_PAGE_PRT) && dev->core->bos && va->handle < dev->core->max_bos) {
      pthread_mutex_lock(&dev->core->bo_lock);
      struct amdgpu_bo *bo = dev->core->bos[va->handle];
      if (bo) {
         need_gl2_dirty = acd_umq_gem_va_needs_gl2_dirty(va->operation, va->flags, bo->cpu != NULL, bo->userptr);
         if ((va->operation == AMDGPU_VA_OP_MAP || va->operation == AMDGPU_VA_OP_REPLACE) &&
             va->offset_in_bo == 0) {
            bo->mapped_va = va->va_address;
            bo->mapped_size = va->map_size;
         } else if (va->operation == AMDGPU_VA_OP_UNMAP && bo->mapped_va == va->va_address) {
            bo->mapped_va = 0;
            bo->mapped_size = 0;
         }
      }
      pthread_mutex_unlock(&dev->core->bo_lock);
   } else if (va->operation == AMDGPU_VA_OP_CLEAR && dev->core->bos) {
      pthread_mutex_lock(&dev->core->bo_lock);
      for (uint32_t h = 1; h < dev->core->max_bos; h++) {
         struct amdgpu_bo *bo = dev->core->bos[h];
         if (bo && bo->mapped_va &&
             va->va_address < bo->mapped_va + bo->mapped_size &&
             bo->mapped_va < va->va_address + va->map_size) {
            bo->mapped_va = 0;
            bo->mapped_size = 0;
         }
      }
      pthread_mutex_unlock(&dev->core->bo_lock);
   }
   if (need_gl2_dirty)
      acd_umq_mark_gl2_dirty(&dev->core->umq);

   /* MAP/UNMAP/CLEAR/REPLACE are synchronous in the kernel: signal binary (point == 0) or timeline point. */
   if (out_handle) {
      int sr = point ? dev->sync->timeline_signal(dev->sync, &out_handle, &point, 1)
                     : dev->sync->signal(dev->sync, &out_handle, 1);
      if (sr)
         return -errno;
   }
   return 0;
}

static bool
bo_resolve_fence_va(struct acd_device *dev, uint32_t handle, uint32_t offset, uint64_t *out_va)
{
   if (!handle || !dev->core->bos || handle >= dev->core->max_bos || (offset & 7u) != 0u)
      return false;
   bool ok = false;
   pthread_mutex_lock(&dev->core->bo_lock);
   struct amdgpu_bo *bo = dev->core->bos[handle];
   if (bo && bo->mapped_va && (uint64_t)offset + 8ull <= bo->mapped_size) {
      *out_va = bo->mapped_va + offset;
      ok = (*out_va & 7ull) == 0ull;
   }
   pthread_mutex_unlock(&dev->core->bo_lock);
   return ok;
}

static int
acd_wait_ktl_deadline(struct acd_kext *k, uint32_t khandle, uint64_t target_value, uint64_t abs_deadline_ns)
{
   for (;;) {
      const uint64_t now = acd_kext_now_ns(k);
      const uint64_t slice = acd_wait_slice_ns(abs_deadline_ns, now);
      bool sat = false;
      int r = acd_kext_timeline_wait(k, khandle, target_value, slice, &sat, NULL);
      if (r)
         return r;
      if (sat)
         return 0;
      if (acd_wait_expired(abs_deadline_ns, acd_kext_now_ns(k)))
         return -ETIME;
   }
}

static int
acd_cmd_cs(struct acd_device *dev, union drm_amdgpu_cs *cs)
{
   const uint32_t ctx_id = cs->in.ctx_id, bo_list = cs->in.bo_list_handle, num_chunks = cs->in.num_chunks;
   const uint64_t *chunks = (const uint64_t *)(uintptr_t)cs->in.chunks;

   struct acd_cs_plan plan;
   int r = acd_cs_plan_init(&plan, ctx_id, bo_list, num_chunks, chunks);
   if (r)
      return r;

   uint32_t n_gfx = 0, n_comp = 0, n_video = 0, n_sdma = 0;
   for (uint32_t i = 0; i < plan.n_ibs; i++) {
      if (plan.ibs[i].ip_type == AMDGPU_HW_IP_VCN_ENC) {
         if (!dev->core->video.vcn_num_instances) {
            acd_cs_plan_fini(&plan);
            return -EOPNOTSUPP;
         }
         n_video++;
      } else if (plan.ibs[i].ip_type == AMDGPU_HW_IP_DMA) {
         if (!dev->core->has_async_sdma) {
            acd_cs_plan_fini(&plan);
            return -EOPNOTSUPP;
         }
         if (plan.ibs[i].ring >= dev->core->sdma_info.num_queues) {
            acd_cs_plan_fini(&plan);
            return -EINVAL;
         }
         n_sdma++;
      } else if (plan.ibs[i].ip_type == AMDGPU_HW_IP_COMPUTE) {
         n_comp++;
      } else if (plan.ibs[i].ip_type == AMDGPU_HW_IP_GFX) {
         n_gfx++;
      }
   }
   if (n_sdma > 0 && n_sdma != plan.n_ibs) {
      acd_cs_plan_fini(&plan);
      return -EINVAL;
   }
   const bool is_sdma_submit = n_sdma > 0;

   struct rdna4n_timeline_dep kwaits[RDNA4N_TIMELINE_MAX_DEPS];
   struct rdna4n_timeline_dep ksignals[RDNA4N_TIMELINE_MAX_DEPS];
   uint32_t n_kwaits = 0, n_ksignals = 0;
   uint32_t n_local_signals = 0;
   bool kdep_overflow = false;
   if (dev->core->info_flags & RDNA4N_CAP_TIMELINE_SYNCOBJ) {
      for (uint32_t i = 0; i < plan.n_waits; i++) {
         const uint32_t kh = acd_sync_get_khandle(dev->sync, plan.waits[i].handle);
         if (kh && plan.waits[i].point > 0) {
            if (n_kwaits < RDNA4N_TIMELINE_MAX_DEPS) {
               kwaits[n_kwaits++] = (struct rdna4n_timeline_dep){
                  .handle = kh,
                  .flags = 0u,
                  .value = plan.waits[i].point,
               };
            } else {
               kdep_overflow = true;
            }
         }
      }
      for (uint32_t i = 0; i < plan.n_signals; i++) {
         const uint32_t kh = acd_sync_get_khandle(dev->sync, plan.signals[i].handle);
         if (kh && plan.signals[i].point > 0) {
            if (n_ksignals < RDNA4N_TIMELINE_MAX_DEPS) {
               ksignals[n_ksignals++] = (struct rdna4n_timeline_dep){
                  .handle = kh,
                  .flags = 0u,
                  .value = plan.signals[i].point,
               };
            } else {
               kdep_overflow = true;
            }
         } else {
            n_local_signals++;
         }
      }
   }

   const bool use_tl_submit = !is_sdma_submit && (n_kwaits > 0 || n_ksignals > 0) && !kdep_overflow &&
                              n_video == 0 && (n_gfx == plan.n_ibs || n_comp == plan.n_ibs);

   uint64_t user_fence_va = 0;
   const bool fence_va_ok = !plan.has_fence || bo_resolve_fence_va(dev, plan.fence_handle, plan.fence_offset, &user_fence_va);
   const bool umq_candidate = !is_sdma_submit && !use_tl_submit && (n_video == 0) && dev->core->umq.enabled;
   const bool use_umq_gfx = umq_candidate && n_gfx > 0 && fence_va_ok &&
                            acd_umq_ensure_queue(&dev->core->umq, RDNA4N_UMQ_TYPE_GFX) == 0;
   const bool use_umq_comp = umq_candidate && n_comp > 0 && (n_gfx > 0 || fence_va_ok) &&
                             acd_umq_ensure_queue(&dev->core->umq, RDNA4N_UMQ_TYPE_COMPUTE) == 0;

   uint32_t target_ring_mask = 0;
   if (n_sdma > 0)
      target_ring_mask |= 1u << ACD_RING_SDMA;
   if (n_video > 0)
      target_ring_mask |= 1u << ACD_RING_VCN;
   if (n_gfx > 0)
      target_ring_mask |= 1u << (use_umq_gfx ? ACD_RING_UMQ_GFX : ACD_RING_GFX);
   if (n_comp > 0)
      target_ring_mask |= 1u << (use_umq_comp ? ACD_RING_UMQ_COMPUTE : ACD_RING_COMPUTE);

   uint64_t gpu_wait_seqs[RDNA4N_SDMA_MAX_WAIT_DEPS] = {0};
   uint32_t n_gpu_wait_seqs = 0;
   bool comp_umq_full_gl2 = false;

   /* SYNCOBJ_IN / TIMELINE_WAIT: same-ring dependencies are FIFO-ordered in hardware; cross-ring
    * (or gang) dependencies wait for the producer ring's seqno to retire before kicking the consumer.
    * When routing through RDNA4N_SEL_SUBMIT_TIMELINE, kernel-backed timeline waits execute on GPU.
    * For async SDMA, extract submitted ring-tagged seqnos for GPU-side SDMA_OP_POLL_REGMEM waits. */
   if (is_sdma_submit) {
      for (uint32_t i = 0; i < plan.n_waits && !r; i++) {
         bool needs_cpu = false;
         r = acd_sync_cs_extract_wait_seqs(dev->sync, target_ring_mask,
                                           plan.waits[i].handle, plan.waits[i].point,
                                           gpu_wait_seqs, RDNA4N_SDMA_MAX_WAIT_DEPS,
                                           &n_gpu_wait_seqs, &needs_cpu);
         if (!r && needs_cpu)
            r = acd_sync_cs_wait_ready(dev->sync, target_ring_mask, plan.waits[i].handle, plan.waits[i].point,
                                       ACD_CS_DEP_TIMEOUT_NS);
      }
   } else {
      for (uint32_t i = 0; i < plan.n_waits && !r; i++) {
         if (use_tl_submit && plan.waits[i].point > 0 && acd_sync_get_khandle(dev->sync, plan.waits[i].handle))
            continue;
         bool cross_ring = false;
         r = acd_sync_cs_wait_ready_ex(dev->sync, target_ring_mask, plan.waits[i].handle, plan.waits[i].point,
                                       ACD_CS_DEP_TIMEOUT_NS, &cross_ring);
         if (cross_ring)
            comp_umq_full_gl2 = true;
      }
   }

   uint64_t seq = 0, aux_seq = 0;
   bool tl_deferred = false;
   bool pure_comp_umq = false;
   if (!r) {
      if (is_sdma_submit) {
         r = acd_kext_sdma_submit(dev->core->kext, &plan, gpu_wait_seqs, n_gpu_wait_seqs,
                                  RDNA4N_SDMA_SLOT_ANY, &seq);
      } else if (use_tl_submit) {
         bool any_accepted = false;
         struct rdna4n_cs_timeline_out tl_out = {0};
         for (uint32_t off = 0; off < plan.n_ibs && !r; off += RDNA4N_MAX_IBS) {
            uint32_t n = plan.n_ibs - off;
            if (n > RDNA4N_MAX_IBS)
               n = RDNA4N_MAX_IBS;
            const bool first = off == 0;
            const bool last = off + n == plan.n_ibs;
            r = acd_kext_submit_timeline(dev->core->kext, plan.ctx_id, plan.ibs + off, n,
                                         last && plan.has_fence, plan.fence_handle, plan.fence_offset,
                                         first ? kwaits : NULL, first ? n_kwaits : 0u,
                                         last ? ksignals : NULL, last ? n_ksignals : 0u,
                                         0ull, &tl_out);
            if (r) {
               if (any_accepted) {
                  acd_kext_abort_submissions(dev->core->kext);
                  r = -ECANCELED;
               }
               break;
            }
            any_accepted = true;
            seq = tl_out.seqno;
            tl_deferred = (tl_out.flags & RDNA4N_CS_TL_OUT_DEFERRED) != 0u && seq == 0ull;
         }
         /* Rare out-of-order case: if the kernel deferred the job (seq == 0) and local syncobjs
          * (queue_syncobj / VkFence) need completion, drain the deferred dependency cleanly. */
         if (!r && tl_deferred && n_local_signals > 0) {
            const uint64_t dl = acd_kext_now_ns(dev->core->kext) + ACD_CS_DEP_TIMEOUT_NS;
            if (n_ksignals > 0) {
               r = acd_wait_ktl_deadline(dev->core->kext, ksignals[0].handle, ksignals[0].value, dl);
            } else {
               for (uint32_t i = 0; i < n_kwaits && !r; i++)
                  r = acd_wait_ktl_deadline(dev->core->kext, kwaits[i].handle, kwaits[i].value, dl);
               if (!r) {
                  bool busy = false;
                  r = acd_kext_wait_deadline(dev->core->kext, RDNA4N_SEQ_LAST, dl, &busy);
                  if (!r && busy)
                     r = -ETIME;
               }
            }
         }
      } else if (n_video == 0 && n_comp == 0 && n_gfx == plan.n_ibs && use_umq_gfx) {
         r = acd_umq_submit(&dev->core->umq, RDNA4N_UMQ_TYPE_GFX, plan.ibs, plan.n_ibs,
                            plan.has_fence, user_fence_va, &seq);
      } else if (n_video == 0 && n_gfx == 0 && n_comp == plan.n_ibs && use_umq_comp) {
         pure_comp_umq = true;
         r = acd_umq_submit_ex(&dev->core->umq, RDNA4N_UMQ_TYPE_COMPUTE, plan.ibs, plan.n_ibs,
                               plan.has_fence, user_fence_va,
                               comp_umq_full_gl2 ? ACD_UMQ_SUBMIT_F_FULL_GL2_SYNC : 0u, &seq);
      } else if (n_video == 0 && n_gfx > 0 && n_comp > 0 && (use_umq_gfx || use_umq_comp)) {
         struct rdna4n_cs_ib *comp_ibs = malloc((size_t)n_comp * sizeof(*comp_ibs));
         struct rdna4n_cs_ib *gfx_ibs = malloc((size_t)n_gfx * sizeof(*gfx_ibs));
         if (!comp_ibs || !gfx_ibs) {
            r = -ENOMEM;
         } else {
            uint32_t ci = 0, gi = 0;
            for (uint32_t i = 0; i < plan.n_ibs; i++) {
               if (plan.ibs[i].ip_type == AMDGPU_HW_IP_COMPUTE)
                  comp_ibs[ci++] = plan.ibs[i];
               else
                  gfx_ibs[gi++] = plan.ibs[i];
            }
            if (use_umq_comp) {
               r = acd_umq_submit_ex(&dev->core->umq, RDNA4N_UMQ_TYPE_COMPUTE, comp_ibs, n_comp,
                                     false, 0, ACD_UMQ_SUBMIT_F_FULL_GL2_SYNC, &aux_seq);
            } else {
               struct acd_cs_plan cplan = {.ctx_id = plan.ctx_id, .ibs = comp_ibs, .n_ibs = n_comp};
               r = acd_kext_submit(dev->core->kext, &cplan, &aux_seq);
            }
            if (!r) {
               if (use_umq_gfx) {
                  r = acd_umq_submit(&dev->core->umq, RDNA4N_UMQ_TYPE_GFX, gfx_ibs, n_gfx,
                                     plan.has_fence, user_fence_va, &seq);
               } else {
                  struct acd_cs_plan gplan = {
                     .ctx_id = plan.ctx_id,
                     .ibs = gfx_ibs,
                     .n_ibs = n_gfx,
                     .has_fence = plan.has_fence,
                     .fence_handle = plan.fence_handle,
                     .fence_offset = plan.fence_offset,
                  };
                  r = acd_kext_submit(dev->core->kext, &gplan, &seq);
               }
            }
         }
         free(comp_ibs);
         free(gfx_ibs);
      } else {
         r = acd_kext_submit_ex(dev->core->kext, &plan, &seq, &aux_seq);
      }
   }
   if (!r && !pure_comp_umq)
      acd_umq_mark_gl2_dirty(&dev->core->umq);
   if (!r) {
      const uint64_t cseq =
         (aux_seq != 0ull && aux_seq != RDNA4N_SEQ_LAST && !(aux_seq & ACD_SEQ_RING_UMQ) &&
          (aux_seq & RDNA4N_SEQ_RING_COMPUTE) != 0ull) ? aux_seq
         : (seq != 0ull && seq != RDNA4N_SEQ_LAST && !(seq & ACD_SEQ_RING_UMQ) &&
            (seq & RDNA4N_SEQ_RING_COMPUTE) != 0ull) ? seq : 0ull;
      if (cseq) {
         uint64_t cur = __atomic_load_n(&dev->core->last_compute_seq, __ATOMIC_RELAXED);
         while ((cseq & ~RDNA4N_SEQ_RING_COMPUTE) > (cur & ~RDNA4N_SEQ_RING_COMPUTE) &&
                !__atomic_compare_exchange_n(&dev->core->last_compute_seq, &cur, cseq, false,
                                             __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            ;
      }
      if (seq != RDNA4N_SEQ_LAST && (seq & RDNA4N_SEQ_RING_VCN)) {
         uint64_t current = __atomic_load_n(&dev->core->last_vcn_seq, __ATOMIC_RELAXED);
         while (seq > current && !__atomic_compare_exchange_n(&dev->core->last_vcn_seq, &current, seq, false,
                                                              __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            ;
      }
      if (seq != RDNA4N_SEQ_LAST && (seq & RDNA4N_SEQ_RING_SDMA)) {
         uint64_t current = __atomic_load_n(&dev->core->last_sdma_seq, __ATOMIC_RELAXED);
         while ((seq & ~RDNA4N_SEQ_RING_SDMA) > (current & ~RDNA4N_SEQ_RING_SDMA) &&
                !__atomic_compare_exchange_n(&dev->core->last_sdma_seq, &current, seq, false,
                                             __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            ;
      }
   }
   /* If a fallback path (e.g. gang submit) signaled a kernel timeline syncobj, wait for retirement
    * and advance the kernel timeline so cross-process consumers observe the completion. */
   if (!r && !use_tl_submit && n_ksignals > 0) {
      const uint64_t dl = acd_kext_now_ns(dev->core->kext) + ACD_CS_DEP_TIMEOUT_NS;
      bool busy = false;
      if (seq) {
         if (seq & ACD_SEQ_RING_UMQ)
            r = acd_umq_wait_deadline(&dev->core->umq, seq, dl, &busy);
         else
            r = acd_kext_wait_deadline(dev->core->kext, seq, dl, &busy);
         if (!r && busy)
            r = -ETIME;
      }
      if (!r && aux_seq) {
         if (aux_seq & ACD_SEQ_RING_UMQ)
            r = acd_umq_wait_deadline(&dev->core->umq, aux_seq, dl, &busy);
         else
            r = acd_kext_wait_deadline(dev->core->kext, aux_seq, dl, &busy);
         if (!r && busy)
            r = -ETIME;
      }
      for (uint32_t i = 0; i < n_ksignals && !r; i++)
         r = acd_kext_timeline_signal(dev->core->kext, ksignals[i].handle, ksignals[i].value, NULL);
   }
   /* SYNCOBJ_OUT / TIMELINE_SIGNAL: attach both ring seqnos (for gang submits) to each (handle, point). */
   for (uint32_t i = 0; i < plan.n_signals && !r; i++) {
      if (tl_deferred) {
         if (plan.signals[i].point > 0 && acd_sync_get_khandle(dev->sync, plan.signals[i].handle))
            continue; /* kernel timeline tracks deferred completion itself */
         uint32_t sh = plan.signals[i].handle;
         uint64_t pt = plan.signals[i].point;
         int sr = pt ? dev->sync->timeline_signal(dev->sync, &sh, &pt, 1)
                     : dev->sync->signal(dev->sync, &sh, 1);
         if (sr)
            r = -errno;
      } else {
         r = acd_sync_cs_attach_pair(dev->sync, plan.signals[i].handle, plan.signals[i].point, seq, aux_seq);
      }
   }

   acd_cs_plan_fini(&plan);
   if (r && (seq || aux_seq)) {
      acd_kext_abort_submissions(dev->core->kext);
      return -ECANCELED;
   }
   if (r)
      return r;
   memset(&cs->out, 0, sizeof(cs->out));
   cs->out.handle = seq;
   return 0;
}

static int
acd_cmd_ctx(struct acd_device *dev, union drm_amdgpu_ctx *args)
{
   switch (args->in.op) {
   case AMDGPU_CTX_OP_GET_STABLE_PSTATE:
   case AMDGPU_CTX_OP_SET_STABLE_PSTATE:
      /* Mesa-only no-ops (contract 4.1): never reach the kernel. */
      memset(&args->out, 0, sizeof(args->out));
      return 0;
   case AMDGPU_CTX_OP_ALLOC_CTX:
   case AMDGPU_CTX_OP_FREE_CTX:
   case AMDGPU_CTX_OP_QUERY_STATE2: {
      struct rdna4n_ctx in, out;
      memcpy(&in, &args->in, sizeof(in));
      int r = acd_kext_ctx(dev->core->kext, &in, &out);
      if (r)
         return r;
      if (args->in.op == AMDGPU_CTX_OP_ALLOC_CTX) {
         __atomic_add_fetch(&dev->core->active_ctxs, 1u, __ATOMIC_ACQ_REL);
      } else if (args->in.op == AMDGPU_CTX_OP_FREE_CTX) {
         uint32_t rem = __atomic_load_n(&dev->core->active_ctxs, __ATOMIC_ACQUIRE);
         while (rem > 0 && !__atomic_compare_exchange_n(&dev->core->active_ctxs, &rem, rem - 1, false,
                                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            ;
         if (rem == 1)
            acd_umq_mgr_teardown(&dev->core->umq);
      }
      memcpy(&args->out, &out, sizeof(out)); /* out overlays in, layouts identical (contract 2.1) */
      return 0;
   }
   default:
      return -EINVAL;
   }
}

static int
acd_cmd_wait_cs(struct acd_device *dev, union drm_amdgpu_wait_cs *args)
{
   /* in.handle: a seqno, 0 = nothing to wait for, ~0 = the newest; attach ring tag from ip_type if untagged. */
   uint64_t seq = args->in.handle;
   const uint64_t deadline = args->in.timeout;
   if (seq != 0ull && seq != RDNA4N_SEQ_LAST &&
       !(seq & (ACD_SEQ_RING_UMQ | RDNA4N_SEQ_RING_COMPUTE | RDNA4N_SEQ_RING_VCN | RDNA4N_SEQ_RING_SDMA))) {
      if (args->in.ip_type == AMDGPU_HW_IP_COMPUTE)
         seq |= RDNA4N_SEQ_RING_COMPUTE;
      else if (args->in.ip_type == AMDGPU_HW_IP_DMA)
         seq |= RDNA4N_SEQ_RING_SDMA;
      else if (args->in.ip_type == AMDGPU_HW_IP_VCN_ENC || args->in.ip_type == AMDGPU_HW_IP_VCN_DEC)
         seq |= RDNA4N_SEQ_RING_VCN;
   }
   bool busy = false;
   int r;
   if (seq != RDNA4N_SEQ_LAST && (seq & ACD_SEQ_RING_UMQ)) {
      r = acd_umq_wait_deadline(&dev->core->umq, seq, deadline, &busy);
   } else {
      r = acd_kext_wait_deadline(dev->core->kext, seq, deadline, &busy);
      if (!r && !busy && seq == RDNA4N_SEQ_LAST) {
         const uint64_t ugfx = acd_umq_last_seq(&dev->core->umq, RDNA4N_UMQ_TYPE_GFX);
         if (ugfx)
            r = acd_umq_wait_deadline(&dev->core->umq, ugfx, deadline, &busy);
      }
   }
   if (r)
      return r;
   memset(&args->out, 0, sizeof(args->out));
   args->out.status = busy;
   return 0;
}

static int
acd_cmd_gem_wait_idle(struct acd_device *dev, union drm_amdgpu_gem_wait_idle *args)
{
   /* has_vm_always_valid is always true: BO idle = all rings idle. */
   const uint32_t handle = args->in.handle;
   const uint64_t deadline = args->in.timeout;
   bool busy = false;
   int r = acd_kext_wait_deadline(dev->core->kext, RDNA4N_SEQ_LAST, deadline, &busy);
   if (r)
      return r;
   if (!busy && dev->core->has_async_compute) {
      const uint64_t cseq = __atomic_load_n(&dev->core->last_compute_seq, __ATOMIC_ACQUIRE);
      if (cseq)
         r = acd_kext_wait_deadline(dev->core->kext, cseq, deadline, &busy);
      if (r)
         return r;
   }
   if (!busy && dev->core->has_async_sdma) {
      const uint64_t sseq = __atomic_load_n(&dev->core->last_sdma_seq, __ATOMIC_ACQUIRE);
      if (sseq) {
         r = acd_kext_wait_deadline(dev->core->kext, sseq, deadline, &busy);
         if (r)
            return r;
      }
   }
   if (!busy) {
      const uint64_t video = __atomic_load_n(&dev->core->last_vcn_seq, __ATOMIC_ACQUIRE);
      if (video) {
         r = acd_kext_wait_deadline(dev->core->kext, video, deadline, &busy);
         if (r)
            return r;
      }
   }
   if (!busy) {
      const uint64_t ugfx = acd_umq_last_seq(&dev->core->umq, RDNA4N_UMQ_TYPE_GFX);
      if (ugfx) {
         r = acd_umq_wait_deadline(&dev->core->umq, ugfx, deadline, &busy);
         if (r)
            return r;
      }
   }
   if (!busy) {
      const uint64_t ucomp = acd_umq_last_seq(&dev->core->umq, RDNA4N_UMQ_TYPE_COMPUTE);
      if (ucomp) {
         r = acd_umq_wait_deadline(&dev->core->umq, ucomp, deadline, &busy);
         if (r)
            return r;
      }
   }
   struct amdgpu_bo *bo = bo_lookup(dev, handle);
   memset(&args->out, 0, sizeof(args->out));
   args->out.status = busy;
   args->out.domain = bo ? bo->placed_domain : 0;
   return 0;
}

static int
acd_cmd_gem_metadata(struct acd_device *dev, struct drm_amdgpu_gem_metadata *m)
{
   /* Mesa-only (contract 7): SET stores <= 256 B per BO, GET returns it; always succeeds. */
   struct amdgpu_bo *bo = bo_lookup(dev, m->handle);
   if (!bo)
      return -ENOENT;
   if (m->op == AMDGPU_GEM_METADATA_OP_SET_METADATA) {
      if (m->data.data_size_bytes > ACD_METADATA_MAX)
         return -EINVAL;
      bo->meta_flags = m->data.flags;
      bo->meta_tiling = m->data.tiling_info;
      bo->meta_size = m->data.data_size_bytes;
      memcpy(bo->meta, m->data.data, bo->meta_size);
      return 0;
   }
   if (m->op == AMDGPU_GEM_METADATA_OP_GET_METADATA) {
      m->data.flags = bo->meta_flags;
      m->data.tiling_info = bo->meta_tiling;
      m->data.data_size_bytes = bo->meta_size;
      memset(m->data.data, 0, sizeof(m->data.data));
      memcpy(m->data.data, bo->meta, bo->meta_size);
      return 0;
   }
   return -EINVAL;
}

static int
acd_cmd_gem_op(struct acd_device *dev, struct drm_amdgpu_gem_op *op)
{
   struct amdgpu_bo *bo = bo_lookup(dev, op->handle);
   if (!bo)
      return -ENOENT;
   switch (op->op) {
   case AMDGPU_GEM_OP_GET_GEM_CREATE_INFO: {
      /* from the stored create args and the placed size */
      struct drm_amdgpu_gem_create_in *ci = (struct drm_amdgpu_gem_create_in *)(uintptr_t)op->value;
      ci->bo_size = bo->size;
      ci->alignment = bo->create.alignment;
      ci->domains = bo->create.domains;
      ci->domain_flags = bo->create.domain_flags;
      return 0;
   }
   case AMDGPU_GEM_OP_SET_PLACEMENT:
      return 0;
   default:
      return -EINVAL;
   }
}

int
acd_ioctl(acd_device_handle dev, unsigned cmd_index, void *data, unsigned size)
{
   switch (cmd_index) {
   case DRM_AMDGPU_INFO:
      return acd_info(dev, data);

   case DRM_AMDGPU_CTX:
      if (!dev->core->kext) {
         /* HOST_BO stand-in: RADV's context is an id for the seqno space. */
         union drm_amdgpu_ctx *args = data;
         switch (args->in.op) {
         case AMDGPU_CTX_OP_ALLOC_CTX:
            memset(&args->out, 0, sizeof(args->out));
            args->out.alloc.ctx_id = dev->next_ctx_id++;
            return 0;
         case AMDGPU_CTX_OP_FREE_CTX:
            return 0;
         case AMDGPU_CTX_OP_QUERY_STATE2:
         case AMDGPU_CTX_OP_GET_STABLE_PSTATE:
         case AMDGPU_CTX_OP_SET_STABLE_PSTATE:
            memset(&args->out, 0, sizeof(args->out));
            return 0;
         default:
            return -EINVAL;
         }
      }
      return acd_cmd_ctx(dev, data);

   case DRM_AMDGPU_VM:
      /* RESERVE/UNRESERVE_VMID: the VMID is static per client (contract 7). */
      return 0;

   case DRM_AMDGPU_GEM_VA:
      if (dev->host_bo) {
         struct drm_amdgpu_gem_va *va = data;
         if (va->operation == AMDGPU_VA_OP_CLEAR || va->operation == AMDGPU_VA_OP_REPLACE ||
             (va->flags & AMDGPU_VM_PAGE_PRT))
            return -EOPNOTSUPP;
         return 0;
      }
      return acd_cmd_gem_va(dev, data);
   case DRM_AMDGPU_GEM_METADATA:
      if (dev->host_bo)
         ACD_KERNEL_STUB("GEM_METADATA");
      return acd_cmd_gem_metadata(dev, data);
   case DRM_AMDGPU_GEM_OP:
      if (dev->host_bo)
         ACD_KERNEL_STUB("GEM_OP");
      return acd_cmd_gem_op(dev, data);
   case DRM_AMDGPU_GEM_WAIT_IDLE:
      if (dev->host_bo)
         return 0; /* out.status stays 0: idle */
      return acd_cmd_gem_wait_idle(dev, data);
   case DRM_AMDGPU_CS:
      if (dev->host_bo)
         ACD_KERNEL_STUB("CS submit");
      return acd_cmd_cs(dev, data);
   case DRM_AMDGPU_WAIT_CS:
      if (dev->host_bo)
         ACD_KERNEL_STUB("WAIT_CS (fence wait)");
      return acd_cmd_wait_cs(dev, data);
   case DRM_AMDGPU_USERQ:
   case DRM_AMDGPU_USERQ_SIGNAL:
   case DRM_AMDGPU_USERQ_WAIT:
      return -ENODEV; /* contract 7: USERQ* -ENODEV */
   default:
      fprintf(stderr, "radv-darwin: unhandled DRM_AMDGPU command %u -> -ENOSYS\n", cmd_index);
      return -ENOSYS;
   }
}

int
acd_bo_alloc(acd_device_handle dev, struct amdgpu_bo_alloc_request *req, amdgpu_bo_handle *bo)
{
   struct amdgpu_bo *b = calloc(1, sizeof(*b));
   if (!b)
      return -ENOMEM;
   b->create = (struct rdna4n_gem_create_in){.bo_size = req->alloc_size,
                                           .alignment = req->phys_alignment,
                                           .domains = req->preferred_heap,
                                           .domain_flags = req->flags};

   if (dev->host_bo) {
      uint64_t align = req->phys_alignment > 4096 ? req->phys_alignment : 4096;
      uint64_t size = align64(req->alloc_size, 4096);
      if (posix_memalign(&b->cpu, align, size)) {
         free(b);
         return -ENOMEM;
      }
      memset(b->cpu, 0, size);
      b->size = size;
      b->handle = dev->next_bo_handle++;
      b->host = true;
      *bo = b;
      return 0;
   }

   struct acd_bo_created c;
   int r = acd_kext_bo_create(dev->core->kext, &b->create, &c);
   if (r) {
      free(b);
      return r;
   }
   if (c.handle == 0 || !dev->core->bos || c.handle >= dev->core->max_bos) {
      fprintf(stderr, "radv-darwin: kext returned out-of-range BO handle %u (max %u)\n",
              c.handle, dev->core->max_bos);
      (void)acd_kext_bo_free(dev->core->kext, c.handle);
      free(b);
      return -EIO;
   }
   b->handle = c.handle;
   b->size = c.size;
   b->placed_domain = c.domain;
   b->placed_bits = c.bits;

   pthread_mutex_lock(&dev->core->bo_lock);
   const bool dup = dev->core->bos[c.handle] != NULL;
   if (!dup)
      dev->core->bos[c.handle] = b;
   pthread_mutex_unlock(&dev->core->bo_lock);
   if (dup) {
      fprintf(stderr, "radv-darwin: kext returned BO handle %u twice\n", c.handle);
      free(b);
      return -EIO;
   }
   *bo = b;
   return 0;
}

int
acd_bo_export(acd_device_handle dev, amdgpu_bo_handle bo, enum amdgpu_bo_handle_type type,
              uint32_t *shared_handle)
{
   /* Only the kms handle (the kext's own BO handle); dma-buf / flink are not available. */
   if (type == amdgpu_bo_handle_type_kms || type == amdgpu_bo_handle_type_kms_noimport) {
      *shared_handle = bo->handle;
      return 0;
   }
   return -ENOSYS;
}

int
acd_bo_import(acd_device_handle dev, enum amdgpu_bo_handle_type type, uint32_t shared_handle,
              struct amdgpu_bo_import_result *result)
{
   return -ENOSYS;
}

int
acd_bo_free(acd_device_handle dev, amdgpu_bo_handle bo)
{
   if (dev->host_bo) {
      free(bo->cpu);
      free(bo);
      return 0;
   }
   int r = 0;
   void *unmap_cpu = NULL;
   const uint32_t handle = bo->handle;
   bool was_mapped = false;
   pthread_mutex_lock(&dev->core->bo_lock);
   was_mapped = bo->mapped_va != 0ull;
   /* Detach any active CPU mapping under bo_lock so unmap always precedes BoFree (contract 3.4).
    * A userptr BO's cpu is the caller's own pointer: nothing to unmap. */
   if (bo->cpu && !bo->userptr) {
      unmap_cpu = bo->cpu;
      bo->cpu = NULL;
      bo->cpu_size = 0;
      bo->cpu_refs = 0;
   }
   if (dev->core->bos && handle < dev->core->max_bos && dev->core->bos[handle] == bo)
      dev->core->bos[handle] = NULL;
   pthread_mutex_unlock(&dev->core->bo_lock);
   if (unmap_cpu)
      r = acd_kext_bo_unmap(dev->core->kext, handle, unmap_cpu);
   if (was_mapped)
      acd_umq_mark_gl2_dirty(&dev->core->umq);
   int r2 = acd_kext_bo_free(dev->core->kext, handle);
   /* Bounded retry on -EBUSY (transient vmd unmap / UMQ teardown race) to avoid silently orphaning VRAM BOs. */
   for (int attempt = 0; r2 == -EBUSY && attempt < 5; attempt++) {
      struct timespec ts = { 0, 1000000L << attempt }; /* 1, 2, 4, 8, 16 ms = 31 ms max */
      nanosleep(&ts, NULL);
      r2 = acd_kext_bo_free(dev->core->kext, handle);
   }
   if (r2 == -EBUSY) {
      fprintf(stderr, "radv-darwin: acd_bo_free: handle %u remained EBUSY after 5 retries (unmap=%d); BO orphaned in session\n",
              handle, r);
   }
   free(bo);
   return r2 ? r2 : r;
}

int
acd_bo_cpu_map(acd_device_handle dev, amdgpu_bo_handle bo, void **cpu)
{
   if (dev->host_bo) {
      *cpu = bo->cpu;
      return 0;
   }
   /* Map once per BO, cache pointer and size, reference-count map/unmap (contract 3.4). */
   pthread_mutex_lock(&dev->core->bo_lock);
   int r = 0;
   if (!bo->cpu) {
      void *addr = NULL;
      size_t size = 0;
      const bool write_combine = bo->placed_domain == AMDGPU_GEM_DOMAIN_VRAM;
      r = acd_kext_bo_map(dev->core->kext, bo->handle, write_combine, &addr, &size);
      if (!r) {
         bo->cpu = addr;
         bo->cpu_size = size;
      }
   }
   if (!r) {
      bo->cpu_refs++;
      *cpu = bo->cpu;
      acd_umq_mark_gl2_dirty(&dev->core->umq);
   }
   pthread_mutex_unlock(&dev->core->bo_lock);
   return r;
}

int
acd_bo_cpu_unmap(acd_device_handle dev, amdgpu_bo_handle bo)
{
   if (dev->host_bo)
      return 0;
   /* Drop kernel BAR0/GTT CPU mapping when cpu_refs reaches 0 so vmd retain counts
    * do not stay elevated until process teardown (and trigger EBUSY on BoFree).
    * Hold bo_lock across acd_kext_bo_unmap (symmetric with acd_bo_cpu_map) so
    * concurrent map/unmap on the same BO handle cannot race in the kernel. */
   int r = 0;
   pthread_mutex_lock(&dev->core->bo_lock);
   if (bo->cpu_refs > 0)
      bo->cpu_refs--;
   if (bo->cpu_refs == 0 && bo->cpu && !bo->userptr) {
      void *unmap_cpu = bo->cpu;
      uint32_t handle = bo->handle;
      bo->cpu = NULL;
      bo->cpu_size = 0;
      r = acd_kext_bo_unmap(dev->core->kext, handle, unmap_cpu);
   }
   pthread_mutex_unlock(&dev->core->bo_lock);
   return r;
}

/* has_userptr (VK_EXT_external_memory_host) exactly when the kernel reported ABI >= 1.9 through the version query (Hello with the minor flag). */
bool
acd_device_has_userptr(acd_device_handle dev)
{
   return !dev->host_bo && dev->core->kext &&
          acd_abi_at_least(dev->core->abi_major, dev->core->minor, 1u, ACD_ABI_MINOR_IMPORT_HOST);
}

/* Sparse / PRT VM operations require ABI 1.13+ RDNA4N_CAP_VM_PRT advertised in QueryInfo.flags. */
bool
acd_device_has_vm_prt(acd_device_handle dev)
{
   return dev && !dev->host_bo && dev->core && dev->core->kext && dev->core->has_vm_prt;
}

/* Hardware GPU timestamp query requires ABI 1.16+ RDNA4N_CAP_TIMESTAMP and a passing probe. */
bool
acd_device_has_timestamp(acd_device_handle dev)
{
   return dev && !dev->host_bo && dev->core && dev->core->kext && dev->core->has_timestamp;
}

/* SDMA batches with GPU timeline waits/signals require QueryInfo RDNA4N_CAP_SDMA_TIMELINE. */
bool
acd_has_sdma_timeline(acd_device_handle dev)
{
   return dev && !dev->host_bo && dev->core && dev->core->kext &&
          (dev->core->info_flags & RDNA4N_CAP_SDMA_TIMELINE) != 0u;
}

bool
acd_device_has_sdma_timeline(acd_device_handle dev)
{
   return acd_has_sdma_timeline(dev);
}

int
acd_create_bo_from_user_mem(acd_device_handle dev, void *cpu, uint64_t size, amdgpu_bo_handle *bo)
{
   /* An older kernel (ABI < 1.9), the mock or the HOST_BO stand-in: unchanged, not supported. */
   if (!acd_device_has_userptr(dev))
      return -ENOSYS;
   if (!cpu || !size)
      return -EINVAL;

   struct amdgpu_bo *b = calloc(1, sizeof(*b));
   if (!b)
      return -ENOMEM;
   struct acd_bo_imported c;
   int r = acd_kext_bo_import_host(dev->core->kext, cpu, size, &c);
   if (r) {
      free(b);
      return r;
   }
   if (c.handle == 0 || !dev->core->bos || c.handle >= dev->core->max_bos) {
      fprintf(stderr, "radv-darwin: kext returned out-of-range imported BO handle %u (max %u)\n",
              c.handle, dev->core->max_bos);
      (void)acd_kext_bo_free(dev->core->kext, c.handle);
      free(b);
      return -EIO;
   }
   b->handle = c.handle;
   b->size = c.size;
   b->placed_domain = AMDGPU_GEM_DOMAIN_GTT;
   b->placed_bits = c.bits;
   b->userptr = true;
   b->cpu = cpu; /* the pointer the caller gave us is the CPU view of this BO */
   b->cpu_size = (size_t)size;

   pthread_mutex_lock(&dev->core->bo_lock);
   const bool dup = dev->core->bos[c.handle] != NULL;
   if (!dup)
      dev->core->bos[c.handle] = b;
   pthread_mutex_unlock(&dev->core->bo_lock);
   if (dup) {
      fprintf(stderr, "radv-darwin: kext returned BO handle %u twice\n", c.handle);
      (void)acd_kext_bo_free(dev->core->kext, c.handle);
      free(b);
      return -EIO;
   }
   acd_umq_mark_gl2_dirty(&dev->core->umq);
   *bo = b;
   return 0;
}

int
acd_bo_import_handle(acd_device_handle dev, uint32_t bo_handle, uint64_t bo_size, amdgpu_bo_handle *bo)
{
   if (!bo)
      return -EINVAL;
   *bo = NULL;
   if (!dev || dev->host_bo || !dev->core || !dev->core->kext || !dev->core->bos)
      return -ENOSYS;
   if (bo_handle == 0u || bo_handle >= dev->core->max_bos || bo_size == 0ull || (bo_size & 4095ull) != 0ull)
      return -EINVAL;

   struct amdgpu_bo *b = calloc(1, sizeof(*b));
   if (!b)
      return -ENOMEM;

   b->handle = bo_handle;
   b->size = bo_size;
   b->placed_domain = AMDGPU_GEM_DOMAIN_VRAM;
   b->placed_bits = 0u;
   b->create = (struct rdna4n_gem_create_in){
      .bo_size = bo_size,
      .alignment = 4096ull,
      .domains = AMDGPU_GEM_DOMAIN_VRAM,
      .domain_flags = AMDGPU_GEM_CREATE_NO_CPU_ACCESS,
   };

   pthread_mutex_lock(&dev->core->bo_lock);
   const bool dup = dev->core->bos[bo_handle] != NULL;
   if (!dup)
      dev->core->bos[bo_handle] = b;
   pthread_mutex_unlock(&dev->core->bo_lock);
   if (dup) {
      free(b);
      return -EEXIST;
   }
   acd_umq_mark_gl2_dirty(&dev->core->umq);
   *bo = b;
   return 0;
}

int
acd_submit_pm4_timeline(acd_device_handle dev, const struct acd_cs_plan *plan,
                        const struct rdna4n_timeline_dep *waits, uint32_t num_waits,
                        const struct rdna4n_timeline_dep *signals, uint32_t num_signals,
                        uint64_t timeout_ns, struct rdna4n_cs_timeline_out *out)
{
   if (!dev || !dev->core || !plan || !out)
      return -EINVAL;
   memset(out, 0, sizeof(*out));
   struct acd_core *core = dev->core;
   if (!core->kext)
      return -ENODEV;
   if (!plan->ibs || plan->n_ibs == 0u || plan->n_ibs > RDNA4N_MAX_IBS)
      return -EINVAL;
   if (num_waits > RDNA4N_TIMELINE_MAX_DEPS || num_signals > RDNA4N_TIMELINE_MAX_DEPS ||
       (num_waits > 0u && !waits) || (num_signals > 0u && !signals))
      return -EINVAL;

   uint32_t n_gfx = 0u, n_comp = 0u, n_sdma = 0u;
   for (uint32_t i = 0u; i < plan->n_ibs; i++) {
      if (plan->ibs[i].ip_type == AMDGPU_HW_IP_GFX)
         n_gfx++;
      else if (plan->ibs[i].ip_type == AMDGPU_HW_IP_COMPUTE)
         n_comp++;
      else if (plan->ibs[i].ip_type == AMDGPU_HW_IP_DMA ||
               plan->ibs[i].ip_type == RDNA4N_HW_IP_SDMA)
         n_sdma++;
      else
         return -EINVAL;
   }
   const bool is_sdma = n_sdma > 0u;
   if (is_sdma && (n_gfx > 0u || n_comp > 0u || n_sdma != plan->n_ibs))
      return -EINVAL;
   if (!is_sdma && ((n_gfx > 0u && n_comp > 0u) || (n_gfx == 0u && n_comp == 0u)))
      return -EINVAL;

   const bool is_comp = !is_sdma && n_comp > 0u;
   const uint32_t expected_mask = is_sdma ? (1u << ACD_RING_SDMA)
                                          : (is_comp ? (1u << ACD_RING_COMPUTE) : (1u << ACD_RING_GFX));
   if (plan->ring_mask != 0u && plan->ring_mask != expected_mask)
      return -EINVAL;

   const bool has_deps = (num_waits > 0u || num_signals > 0u);
   if (is_sdma && has_deps && !acd_has_sdma_timeline(dev))
      return -ENOTSUP;

   const uint32_t qtype = is_comp ? RDNA4N_UMQ_TYPE_COMPUTE : RDNA4N_UMQ_TYPE_GFX;

   pthread_mutex_lock(&core->pm4_lock);

   /* SDMA batches never share UMQ or the CP timeline queue: zero-dep submits keep the
    * legacy ring path, and timeline-bearing ones use selector 54 when advertised. */
   if (is_sdma) {
      int r;
      if (has_deps) {
         r = acd_kext_submit_timeline(core->kext, plan->ctx_id, plan->ibs, plan->n_ibs,
                                      plan->has_fence, plan->fence_handle, plan->fence_offset,
                                      waits, num_waits, signals, num_signals, timeout_ns, out);
      } else {
         uint64_t seq = 0ull;
         r = acd_kext_sdma_submit(core->kext, plan, NULL, 0u, RDNA4N_SDMA_SLOT_ANY, &seq);
         if (r == 0) {
            out->seqno = seq;
            out->flags = 0u;
         }
      }
      if (r == 0)
         acd_umq_mark_gl2_dirty(&core->umq);
      if (r == 0 && out->seqno != 0ull && out->seqno != RDNA4N_SEQ_LAST &&
          (out->seqno & RDNA4N_SEQ_RING_SDMA) != 0ull) {
         uint64_t cur = __atomic_load_n(&core->last_sdma_seq, __ATOMIC_RELAXED);
         while ((out->seqno & ~RDNA4N_SEQ_RING_SDMA) > (cur & ~RDNA4N_SEQ_RING_SDMA) &&
                !__atomic_compare_exchange_n(&core->last_sdma_seq, &cur, out->seqno, false,
                                             __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            ;
      }
      pthread_mutex_unlock(&core->pm4_lock);
      return r;
   }

   /* Route eligible 0-wait / 0-signal PM4 submissions through Same-VMID UMQ. */
   if (num_waits == 0u && num_signals == 0u && !plan->has_fence && core->umq.enabled) {
      bool had_kern_drain = false;
      if (core->last_pm4_kern_seq[qtype] != 0ull) {
         const uint64_t dl = acd_kext_now_ns(core->kext) + ACD_CS_DEP_TIMEOUT_NS;
         bool busy = false;
         int dr = acd_kext_wait_deadline(core->kext, core->last_pm4_kern_seq[qtype], dl, &busy);
         if (dr || busy) {
            pthread_mutex_unlock(&core->pm4_lock);
            return dr ? dr : -ETIME;
         }
         core->last_pm4_kern_seq[qtype] = 0ull;
         had_kern_drain = true;
      }
      if (acd_umq_ensure_queue(&core->umq, qtype) == 0) {
         uint64_t umq_seq = 0ull;
         int r = acd_umq_submit_ex(&core->umq, qtype, plan->ibs, plan->n_ibs, false, 0ull,
                                   had_kern_drain ? ACD_UMQ_SUBMIT_F_FULL_GL2_SYNC : 0u, &umq_seq);
         if (r == 0) {
            if (qtype != RDNA4N_UMQ_TYPE_COMPUTE)
               acd_umq_mark_gl2_dirty(&core->umq);
            out->seqno = umq_seq;
            out->flags = 0u;
            pthread_mutex_unlock(&core->pm4_lock);
            return 0;
         }
         if (r == -ECANCELED || r == -ETIME) {
            pthread_mutex_unlock(&core->pm4_lock);
            return r;
         }
      }
   }

   /* Switching from UMQ to kernel submit: drain in-flight UMQ work on this queue first. */
   const uint64_t active_umq_seq = acd_umq_last_seq(&core->umq, qtype);
   if (active_umq_seq != 0ull) {
      const uint64_t dl = acd_kext_now_ns(core->kext) + ACD_CS_DEP_TIMEOUT_NS;
      bool busy = false;
      int dr = acd_umq_wait_deadline(&core->umq, active_umq_seq, dl, &busy);
      if (dr || busy) {
         pthread_mutex_unlock(&core->pm4_lock);
         return dr ? dr : -ETIME;
      }
   }

   const bool has_tl = (core->info_flags & RDNA4N_CAP_TIMELINE_SYNCOBJ) != 0u &&
                       acd_kext_abi_at_least(core->kext, 2u, 0u);
   if ((num_waits > 0u || num_signals > 0u) && !has_tl) {
      pthread_mutex_unlock(&core->pm4_lock);
      return -ENOSYS;
   }

   int r;
   if (has_tl) {
      r = acd_kext_submit_timeline(core->kext, plan->ctx_id, plan->ibs, plan->n_ibs,
                                   plan->has_fence, plan->fence_handle, plan->fence_offset,
                                   waits, num_waits, signals, num_signals, timeout_ns, out);
      if (r == 0 && (out->flags & RDNA4N_CS_TL_OUT_DEFERRED) == 0u && out->seqno != 0ull)
         core->last_pm4_kern_seq[qtype] = out->seqno;
   } else {
      uint64_t seq = 0ull;
      r = acd_kext_submit(core->kext, plan, &seq);
      if (r == 0) {
         out->seqno = seq;
         out->flags = 0u;
         if (seq != 0ull)
            core->last_pm4_kern_seq[qtype] = seq;
      }
   }

   if (r == 0)
      acd_umq_mark_gl2_dirty(&core->umq);

   if (r == 0 && is_comp && out->seqno != 0ull && out->seqno != RDNA4N_SEQ_LAST &&
       (out->seqno & RDNA4N_SEQ_RING_COMPUTE) != 0ull) {
      uint64_t cur = __atomic_load_n(&core->last_compute_seq, __ATOMIC_RELAXED);
      while ((out->seqno & ~RDNA4N_SEQ_RING_COMPUTE) > (cur & ~RDNA4N_SEQ_RING_COMPUTE) &&
             !__atomic_compare_exchange_n(&core->last_compute_seq, &cur, out->seqno, false,
                                          __ATOMIC_RELEASE, __ATOMIC_RELAXED))
         ;
   }

   pthread_mutex_unlock(&core->pm4_lock);
   return r;
}

static void
record_pm4_compute_seq(struct acd_core *core, uint64_t seq)
{
   if (seq == 0ull || seq == RDNA4N_SEQ_LAST || (seq & ACD_SEQ_RING_UMQ) != 0ull ||
       (seq & RDNA4N_SEQ_RING_COMPUTE) == 0ull)
      return;
   uint64_t cur = __atomic_load_n(&core->last_compute_seq, __ATOMIC_RELAXED);
   while ((seq & ~RDNA4N_SEQ_RING_COMPUTE) > (cur & ~RDNA4N_SEQ_RING_COMPUTE) &&
          !__atomic_compare_exchange_n(&core->last_compute_seq, &cur, seq, false,
                                       __ATOMIC_RELEASE, __ATOMIC_RELAXED))
      ;
}

static int
drain_pm4_kern_queue(struct acd_core *core, uint32_t qtype, bool *had_drain)
{
   *had_drain = false;
   if (core->last_pm4_kern_seq[qtype] == 0ull)
      return 0;
   const uint64_t dl = acd_kext_now_ns(core->kext) + ACD_CS_DEP_TIMEOUT_NS;
   bool busy = false;
   int dr = acd_kext_wait_deadline(core->kext, core->last_pm4_kern_seq[qtype], dl, &busy);
   if (dr || busy)
      return dr ? dr : -ETIME;
   core->last_pm4_kern_seq[qtype] = 0ull;
   *had_drain = true;
   return 0;
}

static int
drain_pm4_umq_queue(struct acd_core *core, uint32_t qtype)
{
   const uint64_t active_umq_seq = acd_umq_last_seq(&core->umq, qtype);
   if (active_umq_seq == 0ull)
      return 0;
   const uint64_t dl = acd_kext_now_ns(core->kext) + ACD_CS_DEP_TIMEOUT_NS;
   bool busy = false;
   int dr = acd_umq_wait_deadline(&core->umq, active_umq_seq, dl, &busy);
   if (dr || busy)
      return dr ? dr : -ETIME;
   return 0;
}

int
acd_submit_pm4_gang_timeline(acd_device_handle dev, const struct acd_cs_plan *plan,
                             const struct rdna4n_timeline_dep *waits, uint32_t num_waits,
                             const struct rdna4n_timeline_dep *signals, uint32_t num_signals,
                             uint64_t timeout_ns, struct rdna4n_cs_timeline_out *out,
                             uint64_t *out_comp_seqno)
{
   if (!dev || !dev->core || !plan || !out || !out_comp_seqno)
      return -EINVAL;
   memset(out, 0, sizeof(*out));
   *out_comp_seqno = 0ull;
   struct acd_core *core = dev->core;
   if (!core->kext)
      return -ENODEV;
   if (!plan->ibs || plan->n_ibs == 0u || plan->n_ibs > RDNA4N_MAX_IBS)
      return -EINVAL;
   if (num_waits > RDNA4N_TIMELINE_MAX_DEPS || num_signals > RDNA4N_TIMELINE_MAX_DEPS ||
       (num_waits > 0u && !waits) || (num_signals > 0u && !signals))
      return -EINVAL;

   uint32_t n_gfx = 0u, n_comp = 0u;
   for (uint32_t i = 0u; i < plan->n_ibs; i++) {
      if (plan->ibs[i].ip_type == AMDGPU_HW_IP_GFX)
         n_gfx++;
      else if (plan->ibs[i].ip_type == AMDGPU_HW_IP_COMPUTE)
         n_comp++;
      else
         return -EINVAL;
   }
   if (n_gfx == 0u || n_comp == 0u)
      return -EINVAL;

   const uint32_t expected_mask = (1u << ACD_RING_GFX) | (1u << ACD_RING_COMPUTE);
   if (plan->ring_mask != 0u && plan->ring_mask != expected_mask)
      return -EINVAL;
   const bool has_deps = (num_waits > 0u || num_signals > 0u);

   struct rdna4n_cs_ib *comp_ibs = malloc((size_t)n_comp * sizeof(*comp_ibs));
   struct rdna4n_cs_ib *gfx_ibs = malloc((size_t)n_gfx * sizeof(*gfx_ibs));
   if (!comp_ibs || !gfx_ibs) {
      free(comp_ibs);
      free(gfx_ibs);
      return -ENOMEM;
   }
   uint32_t ci = 0u, gi = 0u;
   for (uint32_t i = 0u; i < plan->n_ibs; i++) {
      if (plan->ibs[i].ip_type == AMDGPU_HW_IP_COMPUTE)
         comp_ibs[ci++] = plan->ibs[i];
      else
         gfx_ibs[gi++] = plan->ibs[i];
   }

   pthread_mutex_lock(&core->pm4_lock);

   uint64_t comp_seq = 0ull;
   uint64_t gfx_seq = 0ull;
   uint32_t out_flags = 0u;
   int r = 0;

   const bool has_tl = (core->info_flags & RDNA4N_CAP_TIMELINE_SYNCOBJ) != 0u &&
                       acd_kext_abi_at_least(core->kext, 2u, 0u);
   if (has_deps && !has_tl) {
      r = -ENOSYS;
      goto out_unlock;
   }

   const bool umq_eligible = !plan->has_fence && !has_deps && core->umq.enabled;
   bool use_umq_comp = false;
   bool use_umq_gfx = false;
   bool had_kern_drain_gfx = false;

   if (umq_eligible) {
      bool had_kern_drain_comp = false;
      r = drain_pm4_kern_queue(core, RDNA4N_UMQ_TYPE_COMPUTE, &had_kern_drain_comp);
      if (r == 0)
         r = drain_pm4_kern_queue(core, RDNA4N_UMQ_TYPE_GFX, &had_kern_drain_gfx);
      if (r != 0)
         goto out_unlock;
      (void)had_kern_drain_comp;
      use_umq_comp = (acd_umq_ensure_queue(&core->umq, RDNA4N_UMQ_TYPE_COMPUTE) == 0);
      use_umq_gfx = (acd_umq_ensure_queue(&core->umq, RDNA4N_UMQ_TYPE_GFX) == 0);
   }

   /* If a ring is falling back to KCQ/kernel, drain any in-flight UMQ work on that ring first. */
   if (!use_umq_comp) {
      r = drain_pm4_umq_queue(core, RDNA4N_UMQ_TYPE_COMPUTE);
      if (r != 0)
         goto out_unlock;
   }
   if (!use_umq_gfx) {
      r = drain_pm4_umq_queue(core, RDNA4N_UMQ_TYPE_GFX);
      if (r != 0)
         goto out_unlock;
   }

   if (use_umq_comp || use_umq_gfx) {
      if (use_umq_comp) {
         r = acd_umq_submit_ex(&core->umq, RDNA4N_UMQ_TYPE_COMPUTE, comp_ibs, n_comp,
                               false, 0ull, ACD_UMQ_SUBMIT_F_FULL_GL2_SYNC, &comp_seq);
      } else {
         struct acd_cs_plan cplan = {.ctx_id = plan->ctx_id, .ibs = comp_ibs, .n_ibs = n_comp};
         r = acd_kext_submit(core->kext, &cplan, &comp_seq);
         if (r == 0 && comp_seq != 0ull)
            core->last_pm4_kern_seq[RDNA4N_UMQ_TYPE_COMPUTE] = comp_seq;
      }
      if (r == 0) {
         if (use_umq_gfx) {
            r = acd_umq_submit_ex(&core->umq, RDNA4N_UMQ_TYPE_GFX, gfx_ibs, n_gfx,
                                  false, 0ull,
                                  (had_kern_drain_gfx || !use_umq_comp)
                                     ? ACD_UMQ_SUBMIT_F_FULL_GL2_SYNC : 0u,
                                  &gfx_seq);
         } else {
            struct acd_cs_plan gplan = {
               .ctx_id = plan->ctx_id,
               .ibs = gfx_ibs,
               .n_ibs = n_gfx,
               .has_fence = plan->has_fence,
               .fence_handle = plan->fence_handle,
               .fence_offset = plan->fence_offset,
            };
            r = acd_kext_submit(core->kext, &gplan, &gfx_seq);
            if (r == 0 && gfx_seq != 0ull)
               core->last_pm4_kern_seq[RDNA4N_UMQ_TYPE_GFX] = gfx_seq;
         }
      }
   } else if (has_deps) {
      struct rdna4n_cs_timeline_out comp_out = {0};
      struct rdna4n_cs_timeline_out gfx_out = {0};
      if (core->gang_link_handle == 0u) {
         r = acd_kext_timeline_create(core->kext, 0ull, 0u, &core->gang_link_handle);
         if (r != 0 || core->gang_link_handle == 0u) {
            core->gang_link_handle = 0u;
            r = r ? r : -EIO;
            goto out_unlock;
         }
      }
      /* Chain ACE COMPUTE -> GFX through a monotonic internal timeline syncobj so GFX never races
       * ahead of external waits or ACE completion even when COMPUTE returns DEFERRED. */
      const uint64_t link_pt = ++core->gang_link_val;
      const struct rdna4n_timeline_dep link_dep = {
         .handle = core->gang_link_handle,
         .flags = 0u,
         .value = link_pt,
      };
      r = acd_kext_submit_timeline(core->kext, plan->ctx_id, comp_ibs, n_comp,
                                   false, 0u, 0u,
                                   waits, num_waits, &link_dep, 1u, timeout_ns, &comp_out);
      if (r == 0) {
         comp_seq = comp_out.seqno;
         if ((comp_out.flags & RDNA4N_CS_TL_OUT_DEFERRED) == 0u && comp_seq != 0ull)
            core->last_pm4_kern_seq[RDNA4N_UMQ_TYPE_COMPUTE] = comp_seq;
         r = acd_kext_submit_timeline(core->kext, plan->ctx_id, gfx_ibs, n_gfx,
                                      plan->has_fence, plan->fence_handle, plan->fence_offset,
                                      &link_dep, 1u, signals, num_signals, timeout_ns, &gfx_out);
         if (r == 0) {
            gfx_seq = gfx_out.seqno;
            if ((gfx_out.flags & RDNA4N_CS_TL_OUT_DEFERRED) == 0u && gfx_seq != 0ull)
               core->last_pm4_kern_seq[RDNA4N_UMQ_TYPE_GFX] = gfx_seq;
            out_flags = gfx_out.flags |
                        (comp_out.flags & (RDNA4N_CS_TL_OUT_GPU_WAIT | RDNA4N_CS_TL_OUT_DEFERRED));
         }
      }
   } else {
      r = acd_kext_submit_ex(core->kext, plan, &gfx_seq, &comp_seq);
      if (comp_seq != 0ull)
         core->last_pm4_kern_seq[RDNA4N_UMQ_TYPE_COMPUTE] = comp_seq;
      if (r == 0 && gfx_seq != 0ull)
         core->last_pm4_kern_seq[RDNA4N_UMQ_TYPE_GFX] = gfx_seq;
   }

   /* Always report any launched ACE follower seqno even if the GFX leader subsequently fails,
    * so the caller can drain/retire it safely before freeing shared task-ring or IB memory. */
   if (comp_seq != 0ull) {
      *out_comp_seqno = comp_seq;
      record_pm4_compute_seq(core, comp_seq);
      if ((comp_seq & ACD_SEQ_RING_UMQ) == 0ull)
         acd_umq_mark_gl2_dirty(&core->umq);
   }
   if (r == 0) {
      out->seqno = gfx_seq;
      out->flags = out_flags;
      acd_umq_mark_gl2_dirty(&core->umq);
   }

out_unlock:
   pthread_mutex_unlock(&core->pm4_lock);
   free(comp_ibs);
   free(gfx_ibs);
   return r;
}

int
acd_submit_pm4_plan(acd_device_handle dev, const struct acd_cs_plan *plan, uint64_t *out_seqno)
{
   struct rdna4n_cs_timeline_out out;
   int r = acd_submit_pm4_timeline(dev, plan, NULL, 0u, NULL, 0u, 0ull, &out);
   if (r != 0)
      return r;
   if (out_seqno)
      *out_seqno = out.seqno;
   return 0;
}

int
acd_wait_seqno(acd_device_handle dev, uint64_t seqno, uint64_t timeout_ns, bool *busy)
{
   if (!dev || !dev->core || !busy)
      return -EINVAL;
   *busy = false;
   if (seqno == 0ull)
      return 0;
   struct acd_core *core = dev->core;
   if (!core->kext)
      return -ENODEV;

   uint64_t abs_deadline = ACD_TIMEOUT_INFINITE;
   if (timeout_ns == 0ull) {
      abs_deadline = 0ull;
   } else if (timeout_ns != ACD_TIMEOUT_INFINITE) {
      const uint64_t now = acd_kext_now_ns(core->kext);
      abs_deadline = (timeout_ns > UINT64_MAX - now) ? ACD_TIMEOUT_INFINITE : (now + timeout_ns);
   }

   if (seqno != RDNA4N_SEQ_LAST && (seqno & ACD_SEQ_RING_UMQ) != 0ull) {
      if (timeout_ns == 0ull)
         return acd_umq_wait_seq(&core->umq, seqno, 0ull, busy, NULL);
      return acd_umq_wait_deadline(&core->umq, seqno, abs_deadline, busy);
   }

   int r = (timeout_ns == 0ull) ? acd_kext_wait_seq(core->kext, seqno, 0ull, busy, NULL)
                                : acd_kext_wait_deadline(core->kext, seqno, abs_deadline, busy);
   if (!r && !*busy && seqno == RDNA4N_SEQ_LAST) {
      const uint32_t qtypes[2] = {RDNA4N_UMQ_TYPE_GFX, RDNA4N_UMQ_TYPE_COMPUTE};
      for (unsigned i = 0u; i < 2u && !r && !*busy; i++) {
         const uint64_t useq = acd_umq_last_seq(&core->umq, qtypes[i]);
         if (useq != 0ull) {
            r = (timeout_ns == 0ull) ? acd_umq_wait_seq(&core->umq, useq, 0ull, busy, NULL)
                                     : acd_umq_wait_deadline(&core->umq, useq, abs_deadline, busy);
         }
      }
   }
   return r;
}

uint64_t
acd_peek_retired_seqno(acd_device_handle dev, uint32_t hw_ip_type)
{
   if (!dev || !dev->core)
      return 0ull;
   struct acd_core *core = dev->core;
   if (!core->kext)
      return 0ull;

   switch (hw_ip_type) {
   case AMDGPU_HW_IP_GFX:
      if (acd_umq_is_active(&core->umq, RDNA4N_UMQ_TYPE_GFX)) {
         uint64_t raw = acd_backend_peek_retired(core, ACD_RING_UMQ_GFX);
         return raw ? (ACD_SEQ_RING_UMQ | raw) : 0ull;
      }
      return acd_backend_peek_retired(core, ACD_RING_GFX);

   case AMDGPU_HW_IP_COMPUTE:
      if (acd_umq_is_active(&core->umq, RDNA4N_UMQ_TYPE_COMPUTE)) {
         uint64_t raw = acd_backend_peek_retired(core, ACD_RING_UMQ_COMPUTE);
         return raw ? (ACD_SEQ_RING_UMQ | RDNA4N_SEQ_RING_COMPUTE | raw) : 0ull;
      } else {
         uint64_t raw = acd_backend_peek_retired(core, ACD_RING_COMPUTE);
         return raw ? (RDNA4N_SEQ_RING_COMPUTE | raw) : 0ull;
      }

   case AMDGPU_HW_IP_DMA:
   default:
      return 0ull;
   }
}
