/*
 * SPDX-License-Identifier: MIT
 *
 * In-process mock of the kext's GarnetNativeClient (RADV_DARWIN_MOCK=1).
 * RADV_DARWIN_MOCK_GC=gfx1200 selects GC 12.0.0; the default is GC 12.0.1.
 *
 * It implements the selectors of NATIVE-S1C-ABI.md with the kernel's own
 * argument validation (exact scalar counts and struct sizes, canonical VAs,
 * overlap refusal, IB coverage by EXEC mappings, fence bounds, ctx table,
 * seqno rules), keeps BOs in host memory, and "retires" every Submit at once
 * (RADV_DARWIN_MOCK_LAG_MS=n delays retirement to exercise the wait loops).
 * The user fence is written into the fence BO.  Nothing executes the IBs, so
 * buffer contents produced by the GPU are NOT reproduced: this proves the
 * marshalling, not the hardware.
 */

#include "ac_darwin_kext.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MOCK_MAX_MAPS 4096
#define MOCK_VIS_TOTAL (168ull << 20)
#define MOCK_HI_TOTAL (15ull << 30)
#define MOCK_GTT_CAP (512ull << 20)
#define MOCK_GTT_MAX_BO (64ull << 20)
#define MOCK_PT_CAP (32ull << 20)
#define MOCK_VA_MASK ((1ull << 48) - 1)

struct mock_bo {
   bool used;
   uint8_t *mem;
   uint64_t size;
   uint32_t domain;
   uint32_t bits;
};

struct mock_map {
   bool used;
   uint32_t handle;
   uint64_t va; /* stripped to 48 bits */
   uint64_t size;
   uint64_t off;
   uint32_t flags;
};

struct mock {
   pthread_mutex_t lock;
   bool hello;
   uint32_t max_bos;
   struct mock_bo *bo; /* [max_bos], handles 1..max_bos-1 */
   struct mock_map maps[MOCK_MAX_MAPS];
   bool ctx[RDNA4N_MAX_CTX + 1];
   uint64_t vis_used, hi_used, gtt_used;
   uint64_t emitted, retired_at_submit, last_submit_ns;
   uint64_t comp_seq, sdma_seq;
   uint32_t sdma_slots_mask;
   uint64_t lag_ns;
   uint64_t submits;
   /* scanout model (ABI 1.1): a 60 Hz OTG frame counter from a timer, VUPDATE-latched flips */
   uint64_t t0_ns;
   bool scan_acq;
   uint64_t scan_acq_frame, scan_synced_frame;
   struct {
      bool used;
      uint32_t handle;
      uint64_t mc;
      uint64_t latched_frame;
      uint32_t presents, latches;
   } sslot[RDNA4N_SCAN_MAX_SLOTS];
   int front, pending;      /* slot index or -1 */
   uint64_t pending_frame;  /* frame count at program */
   uint64_t s_presents, s_latched, s_replaced, s_repeats, s_vupdates, s_refused, first_latch_ns, last_latch_ns;
   bool hang_mode; /* RADV_DARWIN_MOCK_HANG=1: the first WaitSeq on a submitted seq reports the hang */
   bool hung;
   /* UMQ model (ABI 2.0/2.1) */
   struct {
      bool active;
      uint32_t queue_id;
      uint32_t queue_type;
      uint32_t doorbell_in_page_offset;
   } umq[2];
   uint32_t next_umq_id;
   uint8_t *umq_doorbell;
};

static pthread_mutex_t g_open_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_open;

static uint64_t
mnow(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint64_t
retired_locked(struct mock *m)
{
   if (m->lag_ns == 0 || mnow() >= m->last_submit_ns + m->lag_ns)
      return m->emitted;
   return m->retired_at_submit;
}

static bool
mock_trace(void)
{
   const char *v = getenv("RADV_DARWIN_TRACE");
   return v && v[0] == '1';
}

/* return a kernel refusal, saying which check fired when tracing */
#define REFUSE(code, why)                                                                          \
   do {                                                                                            \
      if (mock_trace())                                                                            \
         fprintf(stderr, "radv-darwin: mock refuses (line %d): %s\n", __LINE__, why);              \
      return (code);                                                                               \
   } while (0)

static struct mock_bo *
find_bo(struct mock *m, uint32_t h)
{
   if (h == 0 || h >= m->max_bos || !m->bo[h].used)
      return NULL;
   return &m->bo[h];
}

static int
do_bo_create(struct mock *m, const struct rdna4n_gem_create_in *in, uint64_t *sout)
{
   uint64_t size = in->bo_size;
   if (size == 0)
      return ACD_KR_BAD_ARGUMENT;
   size = (size + 4095) & ~4095ull;
   uint64_t align = in->alignment;
   if (align && ((align & (align - 1)) || align > (2ull << 20)))
      return ACD_KR_BAD_ARGUMENT;
   if (align < 4096)
      align = 4096;

   const uint64_t d = in->domains, f = in->domain_flags;
   if (d == 0 || (d & ~(uint64_t)(AMDGPU_GEM_DOMAIN_GTT | AMDGPU_GEM_DOMAIN_VRAM)))
      return ACD_KR_UNSUPPORTED;
   if (f & (AMDGPU_GEM_CREATE_ENCRYPTED | AMDGPU_GEM_CREATE_CP_MQD_GFX9 | AMDGPU_GEM_CREATE_PREEMPTIBLE))
      return ACD_KR_UNSUPPORTED;

   uint32_t domain, bits;
   if (d & AMDGPU_GEM_DOMAIN_VRAM) {
      if (m->vis_used + size <= MOCK_VIS_TOTAL) {
         domain = 4;
         bits = RDNA4N_PLACED_CPU_MAPPABLE | RDNA4N_PLACED_ZEROED;
         m->vis_used += size;
      } else if ((f & AMDGPU_GEM_CREATE_NO_CPU_ACCESS) && !(f & AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED) &&
                 m->hi_used + size <= MOCK_HI_TOTAL) {
         domain = 4;
         bits = RDNA4N_PLACED_HI_POOL;
         m->hi_used += size;
      } else {
         return ACD_KR_NO_MEMORY;
      }
   } else {
      if (size > MOCK_GTT_MAX_BO || m->gtt_used + size > MOCK_GTT_CAP)
         return ACD_KR_NO_MEMORY;
      domain = 2;
      bits = RDNA4N_PLACED_ZEROED;
      m->gtt_used += size;
   }

   uint32_t h = 1;
   while (h < m->max_bos && m->bo[h].used)
      h++;
   if (h >= m->max_bos)
      return ACD_KR_NO_RESOURCES;

   void *mem = NULL;
   if (posix_memalign(&mem, align < sizeof(void *) ? sizeof(void *) : align, size)) {
      return ACD_KR_NO_MEMORY;
   }
   memset(mem, 0, size);
   m->bo[h] = (struct mock_bo){.used = true, .mem = mem, .size = size, .domain = domain, .bits = bits};
   sout[0] = h;
   sout[1] = size;
   sout[2] = domain;
   sout[3] = bits;
   return ACD_KR_SUCCESS;
}

static void
unmap_all_of(struct mock *m, uint32_t h)
{
   for (int i = 0; i < MOCK_MAX_MAPS; i++)
      if (m->maps[i].used && m->maps[i].handle == h)
         m->maps[i].used = false;
}

static int
do_bo_free(struct mock *m, uint32_t h)
{
   struct mock_bo *b = find_bo(m, h);
   if (!b)
      return ACD_KR_NOT_FOUND;
   unmap_all_of(m, h);
   if (b->domain == 2)
      m->gtt_used -= b->size;
   else if (b->bits & RDNA4N_PLACED_HI_POOL)
      m->hi_used -= b->size;
   else
      m->vis_used -= b->size;
   free(b->mem);
   memset(b, 0, sizeof(*b));
   return ACD_KR_SUCCESS;
}

static int
mock_va_carve(struct mock *m, uint64_t va, uint64_t size, bool need_insert)
{
   const uint64_t end = va + size;
   int free_slots = 0, covered = 0, splits = 0;
   for (int i = 0; i < MOCK_MAX_MAPS; i++) {
      if (!m->maps[i].used) {
         free_slots++;
         continue;
      }
      const uint64_t es = m->maps[i].va;
      const uint64_t ee = es + m->maps[i].size;
      if (end <= es || va >= ee)
         continue;
      if (es >= va && ee <= end)
         covered++;
      else if (es < va && ee > end)
         splits++;
   }
   if (free_slots + covered < splits + (need_insert ? 1 : 0))
      return ACD_KR_NO_RESOURCES;

   struct mock_map split_right = {0};
   bool have_split = false;
   for (int i = 0; i < MOCK_MAX_MAPS; i++) {
      if (!m->maps[i].used)
         continue;
      const uint64_t es = m->maps[i].va;
      const uint64_t ee = es + m->maps[i].size;
      if (end <= es || va >= ee)
         continue;
      if (es >= va && ee <= end) {
         m->maps[i].used = false;
      } else if (es < va && ee > end) {
         split_right = m->maps[i];
         split_right.va = end;
         split_right.size = ee - end;
         if (split_right.handle != 0)
            split_right.off += end - es;
         have_split = true;
         m->maps[i].size = va - es;
      } else if (es < va) {
         m->maps[i].size = va - es;
      } else {
         const uint64_t trim = end - es;
         m->maps[i].va = end;
         m->maps[i].size = ee - end;
         if (m->maps[i].handle != 0)
            m->maps[i].off += trim;
      }
   }
   if (have_split) {
      for (int i = 0; i < MOCK_MAX_MAPS; i++) {
         if (!m->maps[i].used) {
            m->maps[i] = split_right;
            return ACD_KR_SUCCESS;
         }
      }
      return ACD_KR_NO_RESOURCES;
   }
   return ACD_KR_SUCCESS;
}

static bool
mock_vm_flags_valid(uint32_t flags)
{
   const uint32_t ok = RDNA4N_VM_DELAY_UPDATE | RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE |
                       RDNA4N_VM_PAGE_EXECUTABLE | RDNA4N_VM_PAGE_PRT | RDNA4N_VM_MTYPE_MASK |
                       RDNA4N_VM_PAGE_NOALLOC;
   return (flags & ~ok) == 0 && ((flags & RDNA4N_VM_MTYPE_MASK) >> 5) <= 5u;
}

static int
do_gem_va(struct mock *m, const struct rdna4n_gem_va *v)
{
   if (v->_pad || v->vm_timeline_point || v->vm_timeline_syncobj_out || v->num_syncobj_handles ||
       v->input_fence_syncobj_handles)
      REFUSE(ACD_KR_BAD_ARGUMENT, "nonzero pad or timeline fields");
   if (v->operation != RDNA4N_VA_OP_MAP && v->operation != RDNA4N_VA_OP_UNMAP &&
       v->operation != RDNA4N_VA_OP_CLEAR && v->operation != RDNA4N_VA_OP_REPLACE)
      REFUSE(ACD_KR_BAD_ARGUMENT, "unknown va operation");
   const bool prt = (v->flags & RDNA4N_VM_PAGE_PRT) != 0;
   if (v->operation == RDNA4N_VA_OP_MAP || v->operation == RDNA4N_VA_OP_REPLACE) {
      if (!mock_vm_flags_valid(v->flags))
         REFUSE(ACD_KR_BAD_ARGUMENT, "invalid vm flags");
      if (prt) {
         if (v->handle != 0 || v->offset_in_bo != 0)
            REFUSE(ACD_KR_BAD_ARGUMENT, "prt requires handle==0 and offset==0");
      } else if (v->handle == 0) {
         REFUSE(ACD_KR_BAD_ARGUMENT, "non-prt requires handle!=0");
      }
   } else if (v->operation == RDNA4N_VA_OP_CLEAR) {
      if (!mock_vm_flags_valid(v->flags) || (prt && v->handle != 0) || v->offset_in_bo != 0)
         REFUSE(ACD_KR_BAD_ARGUMENT, "invalid clear args");
   } else if (prt) {
      if (!mock_vm_flags_valid(v->flags) || v->handle != 0 || v->offset_in_bo != 0)
         REFUSE(ACD_KR_BAD_ARGUMENT, "invalid prt unmap args");
   } else if (v->handle == 0) {
      REFUSE(ACD_KR_BAD_ARGUMENT, "unmap requires handle!=0");
   }

   if (!acd_canon_bits_ok(v->va_address))
      REFUSE(ACD_KR_BAD_ARGUMENT, "non-canonical va");
   const uint64_t va = v->va_address & MOCK_VA_MASK;
   if ((v->va_address | v->offset_in_bo | v->map_size) & 4095 || v->map_size == 0)
      REFUSE(ACD_KR_BAD_ARGUMENT, "unaligned va/offset/size or zero size");
   if (va < 0x10000 || v->map_size > (1ull << 48) || va > (1ull << 48) - v->map_size)
      REFUSE(ACD_KR_BAD_ARGUMENT, "va out of range");
   if ((va >> 47) != ((va + v->map_size - 1) >> 47))
      REFUSE(ACD_KR_BAD_ARGUMENT, "va straddles canonical seam");

   struct mock_bo *b = NULL;
   if (v->operation != RDNA4N_VA_OP_CLEAR && !prt) {
      b = find_bo(m, v->handle);
      if (!b)
         REFUSE(ACD_KR_NOT_FOUND, "bo not found");
      if (v->offset_in_bo > b->size || v->map_size > b->size - v->offset_in_bo)
         REFUSE(ACD_KR_BAD_ARGUMENT, "offset+size exceeds bo size");
   }

   if (v->operation == RDNA4N_VA_OP_MAP) {
      int freei = -1;
      for (int i = 0; i < MOCK_MAX_MAPS; i++) {
         if (!m->maps[i].used) {
            if (freei < 0)
               freei = i;
            continue;
         }
         if (va < m->maps[i].va + m->maps[i].size && m->maps[i].va < va + v->map_size)
            REFUSE(ACD_KR_BAD_ARGUMENT, "va map overlap");
      }
      if (freei < 0)
         REFUSE(ACD_KR_NO_RESOURCES, "va map table full");
      m->maps[freei] = (struct mock_map){.used = true,
                                         .handle = prt ? 0u : v->handle,
                                         .va = va,
                                         .size = v->map_size,
                                         .off = prt ? 0ull : v->offset_in_bo,
                                         .flags = prt ? RDNA4N_VM_PAGE_PRT : v->flags};
      return ACD_KR_SUCCESS;
   }
   if (v->operation == RDNA4N_VA_OP_REPLACE) {
      int kr = mock_va_carve(m, va, v->map_size, true);
      if (kr)
         return kr;
      for (int i = 0; i < MOCK_MAX_MAPS; i++) {
         if (!m->maps[i].used) {
            m->maps[i] = (struct mock_map){.used = true,
                                           .handle = prt ? 0u : v->handle,
                                           .va = va,
                                           .size = v->map_size,
                                           .off = prt ? 0ull : v->offset_in_bo,
                                           .flags = prt ? RDNA4N_VM_PAGE_PRT : v->flags};
            return ACD_KR_SUCCESS;
         }
      }
      return ACD_KR_NO_RESOURCES;
   }
   if (v->operation == RDNA4N_VA_OP_CLEAR)
      return mock_va_carve(m, va, v->map_size, false);

   for (int i = 0; i < MOCK_MAX_MAPS; i++) {
      if (m->maps[i].used && m->maps[i].handle == (prt ? 0u : v->handle) && m->maps[i].va == va &&
          m->maps[i].size == v->map_size && (!prt || (m->maps[i].flags & RDNA4N_VM_PAGE_PRT))) {
         m->maps[i].used = false;
         return ACD_KR_SUCCESS;
      }
   }
   REFUSE(ACD_KR_BAD_ARGUMENT, "unmap entry not found");
}

static bool
ib_covered(struct mock *m, uint64_t va_canon, uint64_t bytes)
{
   uint64_t cur = va_canon & MOCK_VA_MASK;
   const uint64_t end = cur + bytes;
   while (cur < end) {
      bool ok = false;
      for (int i = 0; i < MOCK_MAX_MAPS; i++) {
         const struct mock_map *mp = &m->maps[i];
         if (mp->used && mp->handle != 0 && !(mp->flags & RDNA4N_VM_PAGE_PRT) &&
             (mp->flags & AMDGPU_VM_PAGE_EXECUTABLE) && cur >= mp->va && cur < mp->va + mp->size) {
            cur = mp->va + mp->size < end ? mp->va + mp->size : end;
            ok = true;
            break;
         }
      }
      if (!ok)
         return false;
   }
   return true;
}

static int
do_submit(struct mock *m, const uint8_t *in, size_t insz, uint64_t *seq_out)
{
   if (m->hung)
      return ACD_KR_ABORTED;
   if (insz < sizeof(struct rdna4n_cs_in))
      REFUSE(ACD_KR_BAD_ARGUMENT, "if (insz < sizeof(struct rdna4n_cs_in))");
   struct rdna4n_cs_in h;
   memcpy(&h, in, sizeof(h));
   if (h.abi != RDNA4N_ABI_VERSION || h.num_ibs < 1 || h.num_ibs > RDNA4N_MAX_IBS ||
       insz != sizeof(h) + (size_t)h.num_ibs * sizeof(struct rdna4n_cs_ib) || h.reserved != 0 ||
       (h.flags & ~RDNA4N_CS_HAS_FENCE))
      REFUSE(ACD_KR_BAD_ARGUMENT, "if (h.abi != RDNA4N_ABI_VERSION || h.num_ibs < 1 || h.num_ibs > RDNA4N_MAX");
   if (h.ctx_id == 0 || h.ctx_id > RDNA4N_MAX_CTX || !m->ctx[h.ctx_id])
      REFUSE(ACD_KR_NOT_FOUND, "if (h.ctx_id == 0 || h.ctx_id > RDNA4N_MAX_CTX || !m->ctx[h.ctx_id])");

   uint32_t first_ip = AMDGPU_HW_IP_GFX;
   for (uint32_t i = 0; i < h.num_ibs; i++) {
      struct rdna4n_cs_ib ib;
      memcpy(&ib, in + sizeof(h) + i * sizeof(ib), sizeof(ib));
      if (i == 0)
         first_ip = ib.ip_type;
      if (ib._pad ||
          (ib.ip_type != AMDGPU_HW_IP_GFX && ib.ip_type != AMDGPU_HW_IP_COMPUTE) ||
          ib.ip_type != first_ip || ib.ip_instance != 0 || ib.ring != 0)
         REFUSE(ACD_KR_BAD_ARGUMENT, "invalid ib ip_type/instance/ring");
      if (ib.ib_bytes == 0 || (ib.ib_bytes & 3) || ib.ib_bytes > 0xFFFFFu * 4)
         REFUSE(ACD_KR_BAD_ARGUMENT, "if (ib.ib_bytes == 0 || (ib.ib_bytes & 3) || ib.ib_bytes > 0xFFFFFu * ");
      if (!acd_canon_bits_ok(ib.va_start) || (ib.va_start & 3))
         REFUSE(ACD_KR_BAD_ARGUMENT, "if (!acd_canon_bits_ok(ib.va_start) || (ib.va_start & 3))");
      if (ib.flags & (AMDGPU_IB_FLAG_CE | AMDGPU_IB_FLAG_RESET_GDS_MAX_WAVE_ID | AMDGPU_IB_FLAGS_SECURE |
                      AMDGPU_IB_FLAG_EMIT_MEM_SYNC))
         REFUSE(ACD_KR_UNSUPPORTED, "if (ib.flags & (AMDGPU_IB_FLAG_CE | AMDGPU_IB_FLAG_RESET_GDS_MAX_WAVE_");
      if (ib.flags & ~(uint32_t)(AMDGPU_IB_FLAG_PREAMBLE | AMDGPU_IB_FLAG_PREEMPT |
                                 AMDGPU_IB_FLAG_TC_WB_NOT_INVALIDATE))
         REFUSE(ACD_KR_BAD_ARGUMENT, "if (ib.flags & ~(uint32_t)(AMDGPU_IB_FLAG_PREAMBLE | AMDGPU_IB_FLAG_PR");
      if (!ib_covered(m, ib.va_start, ib.ib_bytes))
         REFUSE(ACD_KR_BAD_ARGUMENT, "if (!ib_covered(m, ib.va_start, ib.ib_bytes))"); /* an unmapped IB would fault; nothing reaches the ring */
   }

   struct mock_bo *fb = NULL;
   if (h.flags & RDNA4N_CS_HAS_FENCE) {
      fb = find_bo(m, h.fence_handle);
      if (!fb)
         REFUSE(ACD_KR_NOT_FOUND, "if (!fb)");
      if ((h.fence_offset & 7) || (uint64_t)h.fence_offset + 8 > fb->size)
         REFUSE(ACD_KR_BAD_ARGUMENT, "if ((h.fence_offset & 7) || (uint64_t)h.fence_offset + 8 > fb->size)");
   } else if (h.fence_handle || h.fence_offset) {
      REFUSE(ACD_KR_BAD_ARGUMENT, "} else if (h.fence_handle || h.fence_offset) {");
   }

   uint64_t seq;
   if (first_ip == AMDGPU_HW_IP_COMPUTE) {
      seq = (++m->comp_seq) | RDNA4N_SEQ_RING_COMPUTE;
   } else {
      const uint64_t retired_before = retired_locked(m);
      seq = ++m->emitted;
      m->retired_at_submit = retired_before;
      m->last_submit_ns = mnow();
   }
   if (fb)
      memcpy(fb->mem + h.fence_offset, &seq, sizeof(seq));
   m->submits++;
   *seq_out = seq;
   return ACD_KR_SUCCESS;
}

static int
do_wait_seq(struct mock *m, uint64_t target, uint64_t timeout_ns, uint64_t *sout)
{
   pthread_mutex_lock(&m->lock);
   if (target != RDNA4N_SEQ_LAST && (target & (RDNA4N_SEQ_RING_SDMA | RDNA4N_SEQ_RING_COMPUTE))) {
      const bool is_sdma = (target & RDNA4N_SEQ_RING_SDMA) != 0;
      const uint64_t tag = is_sdma ? RDNA4N_SEQ_RING_SDMA : RDNA4N_SEQ_RING_COMPUTE;
      const uint64_t raw = target & ~tag;
      const uint64_t cur = is_sdma ? m->sdma_seq : m->comp_seq;
      if (raw > cur) {
         pthread_mutex_unlock(&m->lock);
         return ACD_KR_BAD_ARGUMENT;
      }
      sout[0] = 0ull;
      sout[1] = cur ? (cur | tag) : 0ull;
      sout[2] = cur ? (cur | tag) : 0ull;
      pthread_mutex_unlock(&m->lock);
      return ACD_KR_SUCCESS;
   }
   const uint64_t emitted = m->emitted;
   if (target == RDNA4N_SEQ_LAST)
      target = emitted;
   if (target > emitted) {
      pthread_mutex_unlock(&m->lock);
      return ACD_KR_BAD_ARGUMENT;
   }
   if (m->hang_mode && target != 0) {
      /* contract 6.3: the detecting call gets Timeout, every later GPU-dependent call Aborted */
      const int kr = m->hung ? ACD_KR_ABORTED : ACD_KR_TIMEOUT;
      if (!m->hung)
         fprintf(stderr, "radv-darwin: mock: HUNG latched (seq emitted %llu retired 0)\n", (unsigned long long)emitted);
      m->hung = true;
      pthread_mutex_unlock(&m->lock);
      return kr;
   }
   if (timeout_ns > RDNA4N_WAIT_CAP_NS)
      timeout_ns = RDNA4N_WAIT_CAP_NS;
   const uint64_t t0 = mnow();
   uint64_t ret;
   for (;;) {
      ret = retired_locked(m);
      if (target == 0 || ret >= target || mnow() - t0 >= timeout_ns)
         break;
      pthread_mutex_unlock(&m->lock);
      usleep(200);
      pthread_mutex_lock(&m->lock);
   }
   sout[0] = (target == 0 || ret >= target) ? 0 : 1;
   sout[1] = ret;
   sout[2] = m->emitted;
   pthread_mutex_unlock(&m->lock);
   return ACD_KR_SUCCESS;
}


/* ---- scanout model ---- */
#define MOCK_SCAN_W 2560u
#define MOCK_SCAN_H 1440u
#define MOCK_SCAN_PITCH_PX 2560u
#define MOCK_SCAN_HZ 60ull

static uint64_t
scan_frame_now(struct mock *m)
{
   return (mnow() - m->t0_ns) * MOCK_SCAN_HZ / 1000000000ull;
}

/* Advance the model to the current frame: every frame boundary is one VUPDATE; a pending flip latches at
 * the first one after its program, later ones with nothing pending are repeats of the front. */
static void
scan_advance(struct mock *m)
{
   if (!m->scan_acq)
      return;
   const uint64_t f = scan_frame_now(m);
   if (f <= m->scan_synced_frame)
      return;
   uint64_t vu = f - m->scan_synced_frame;
   m->s_vupdates += vu;
   if (m->pending >= 0 && f > m->pending_frame) {
      /* one of the vupdates latched the pending flip (the first after program) */
      const int p = m->pending;
      m->sslot[p].latched_frame = m->pending_frame + 1;
      m->sslot[p].latches++;
      m->s_latched++;
      if (!m->first_latch_ns)
         m->first_latch_ns = mnow();
      m->last_latch_ns = mnow();
      m->front = p;
      m->pending = -1;
      vu -= 1;
   }
   if (m->front >= 0)
      m->s_repeats += vu;
   m->scan_synced_frame = f;
}

static int
scan_slot_flags(struct mock *m, int i)
{
   if (i == m->pending)
      return RDNA4N_SCANSLOT_PENDING;
   if (i == m->front)
      return RDNA4N_SCANSLOT_INUSE; /* the front slot is what the hardware is showing */
   return RDNA4N_SCANSLOT_REUSABLE;
}

static int
do_scan(struct mock *m, uint32_t sel, const uint64_t *sin, const void *stin, uint64_t *sout, void *stout)
{
   scan_advance(m);
   switch (sel) {
   case ACD_SEL_SCAN_QUERY: {
      struct rdna4n_scan_query q;
      memset(&q, 0, sizeof(q));
      q.h_active = MOCK_SCAN_W; q.v_active = MOCK_SCAN_H; q.h_total = 2720; q.v_total = 1481;
      q.pitch_px = MOCK_SCAN_PITCH_PX; q.hubp_format = RDNA4N_SCAN_FMT_ARGB8888; q.sw_mode = 0; q.otg = 0;
      q.refresh_mhz = MOCK_SCAN_HZ * 1000; q.pix_clk_khz = 241700; q.dcc_en = 0;
      q.flags = RDNA4N_SCANQ_LIT | RDNA4N_SCANQ_NATIVE | RDNA4N_SCANQ_GEOM_OK | RDNA4N_SCANQ_DTO_VALID |
                (m->scan_acq ? RDNA4N_SCANQ_ACQUIRED : 0);
      q.frame_count = scan_frame_now(m);
      q.console_mc = 0x8000000000ull;
      q.plane_mc = q.earliest_mc = 0x8000000000ull;
      q.acquired = m->scan_acq;
      q.plane_w = MOCK_SCAN_W; q.plane_h = MOCK_SCAN_H;
      memcpy(stout, &q, sizeof(q));
      return ACD_KR_SUCCESS;
   }
   case ACD_SEL_SCAN_ACQUIRE:
      if (sin[0] != 0)
         REFUSE(ACD_KR_BAD_ARGUMENT, "acquire flags != 0");
      if (m->scan_acq)
         return ACD_KR_BUSY;
      m->scan_acq = true;
      m->front = m->pending = -1;
      m->scan_acq_frame = m->scan_synced_frame = scan_frame_now(m);
      sout[0] = 0x8000000000ull;
      sout[1] = m->scan_acq_frame;
      return ACD_KR_SUCCESS;
   case ACD_SEL_SCAN_REGISTER: {
      struct rdna4n_scan_reg r;
      memcpy(&r, stin, sizeof(r));
      if (!m->scan_acq)
         return ACD_KR_NOT_READY;
      if (r.reserved0 || r.format != RDNA4N_SCAN_FMT_ARGB8888)
         REFUSE(ACD_KR_BAD_ARGUMENT, "register reserved/format");
      if (r.width != MOCK_SCAN_W || r.height != MOCK_SCAN_H || r.pitch_bytes != MOCK_SCAN_PITCH_PX * 4)
         REFUSE(ACD_KR_BAD_ARGUMENT, "register geometry != live plane");
      struct mock_bo *b = find_bo(m, r.handle);
      if (!b)
         return ACD_KR_NOT_FOUND;
      if (b->domain != 4 || !(b->bits & RDNA4N_PLACED_CPU_MAPPABLE))
         REFUSE(ACD_KR_BAD_ARGUMENT, "register: BO is not visible-pool VRAM");
      if (r.offset > b->size || (uint64_t)r.pitch_bytes * r.height > b->size - r.offset)
         REFUSE(ACD_KR_BAD_ARGUMENT, "register: offset + pitch*height > BO size");
      const uint64_t mc = 0x9000000000ull + ((uint64_t)r.handle << 28) + r.offset;
      if (mc & 0xFFFF)
         REFUSE(ACD_KR_BAD_ARGUMENT, "register: MC not 64 KiB aligned");
      int fr = -1;
      for (int i = 0; i < (int)RDNA4N_SCAN_MAX_SLOTS; i++) {
         if (m->sslot[i].used && m->sslot[i].mc == mc)
            REFUSE(ACD_KR_BAD_ARGUMENT, "register: slot already registered");
         if (!m->sslot[i].used && fr < 0)
            fr = i;
      }
      if (fr < 0)
         return ACD_KR_NO_RESOURCES;
      m->sslot[fr].used = true;
      m->sslot[fr].handle = r.handle;
      m->sslot[fr].mc = mc;
      sout[0] = fr;
      sout[1] = mc;
      return ACD_KR_SUCCESS;
   }
   case ACD_SEL_SCAN_PRESENT: {
      if (!m->scan_acq)
         return ACD_KR_NOT_READY;
      if (sin[1] != 0 || sin[0] >= RDNA4N_SCAN_MAX_SLOTS || !m->sslot[sin[0]].used) {
         m->s_refused++;
         REFUSE(ACD_KR_BAD_ARGUMENT, "present: bad slot/flags");
      }
      if (m->pending >= 0)
         m->s_replaced++;
      m->pending = (int)sin[0];
      m->pending_frame = scan_frame_now(m);
      m->sslot[sin[0]].presents++;
      m->s_presents++;
      sout[0] = m->s_presents;
      sout[1] = m->pending_frame + 1;
      sout[2] = m->s_vupdates;
      return ACD_KR_SUCCESS;
   }
   case ACD_SEL_SCAN_STATUS: {
      struct rdna4n_scan_status st;
      memset(&st, 0, sizeof(st));
      st.acquired = m->scan_acq;
      st.front_slot = m->front >= 0 ? (uint32_t)m->front : RDNA4N_SCAN_NO_SLOT;
      st.pending_slot = m->pending >= 0 ? (uint32_t)m->pending : RDNA4N_SCAN_NO_SLOT;
      st.frame_count = scan_frame_now(m);
      st.console_mc = st.plane_mc = st.earliest_mc = 0x8000000000ull;
      st.presents = m->s_presents; st.latched = m->s_latched; st.replaced = m->s_replaced;
      st.repeats = m->s_repeats; st.vupdates = m->s_vupdates; st.latch_poll = m->s_latched;
      st.refused = m->s_refused;
      st.first_latch_ns = m->first_latch_ns; st.last_latch_ns = m->last_latch_ns;
      for (int i = 0; i < (int)RDNA4N_SCAN_MAX_SLOTS; i++) {
         st.slot[i].mc = m->sslot[i].mc;
         st.slot[i].latched_frame = m->sslot[i].latched_frame;
         st.slot[i].used = m->sslot[i].used;
         st.slot[i].flags = m->sslot[i].used ? scan_slot_flags(m, i) : 0;
         st.slot[i].presents = m->sslot[i].presents;
         st.slot[i].latches = m->sslot[i].latches;
      }
      memcpy(stout, &st, sizeof(st));
      return ACD_KR_SUCCESS;
   }
   case ACD_SEL_SCAN_RELEASE:
      m->scan_acq = false;
      m->front = m->pending = -1;
      memset(m->sslot, 0, sizeof(m->sslot));
      sout[0] = 1;
      sout[1] = 0x8000000000ull;
      return ACD_KR_SUCCESS;
   }
   return ACD_KR_BAD_ARGUMENT;
}

#define NEED(cond)                                                                                 \
   do {                                                                                           \
      if (!(cond)) {                                                                              \
         kr = ACD_KR_BAD_ARGUMENT;                                                                \
         goto out;                                                                                \
      }                                                                                           \
   } while (0)

static int
mock_call(void *ctx, uint32_t sel, const uint64_t *sin, uint32_t nsin, const void *stin, size_t stinsz,
          uint64_t *sout, uint32_t *nsout, void *stout, size_t *stoutsz)
{
   struct mock *m = ctx;
   int kr = ACD_KR_SUCCESS;
   const uint32_t nout_cap = nsout ? *nsout : 0;
   const size_t sout_cap = stoutsz ? *stoutsz : 0;
   /* the kernel checks scalar counts and struct sizes EXACTLY (contract section 2) */
   const bool no_sin_ptr = nsin && !sin, no_stin = stinsz && !stin;
#define shape(wsic, wsoc, wsis, wsos)                                                              \
   (!no_sin_ptr && !no_stin && nsin == (wsic) && nout_cap == (wsoc) && stinsz == (size_t)(wsis) && \
    sout_cap == (size_t)(wsos) && ((wsoc) == 0 || sout) && ((wsos) == 0 || stout) && ((wsis) == 0 || stin))

   if (sel == ACD_SEL_WAIT_SEQ) { /* takes no lock */
      if (!m->hello)
         return ACD_KR_NOT_READY;
      if (!shape(3, 3, 0, 0))
         return ACD_KR_BAD_ARGUMENT;
      kr = do_wait_seq(m, sin[0], sin[1], sout);
      if (!kr)
         *nsout = 3;
      return kr;
   }

   pthread_mutex_lock(&m->lock);
   if (sel != ACD_SEL_HELLO && !m->hello) {
      kr = ACD_KR_NOT_READY;
      goto out;
   }
   switch (sel) {
   case ACD_SEL_HELLO:
      NEED(shape(2, 4, 0, 0));
      NEED(sin[1] == 0 || sin[1] == RDNA4N_HELLO_F_MINOR); /* any other bit is BadArgument, as flags = 1 in v1.0 */
      if (sin[0] != RDNA4N_ABI_VERSION) {
         kr = ACD_KR_UNSUPPORTED;
         goto out;
      }
      m->hello = true;
      sout[0] = RDNA4N_ABI_VERSION | (sin[1] ? (uint64_t)RDNA4N_ABI_MINOR << 16 : 0);
      sout[1] = 603;
      sout[2] = RDNA4N_MAX_IBS;
      sout[3] = 8;
      *nsout = 4;
      break;
   case ACD_SEL_QUERY_INFO: {
      NEED(shape(0, 0, 0, sizeof(struct rdna4n_info)));
      struct rdna4n_info inf;
      memset(&inf, 0, sizeof(inf));
      inf.abi_version = RDNA4N_ABI_VERSION;
      inf.kext_build = 603;
      inf.reserved[2] = RDNA4N_ABI_MINOR;
      const char *no_ts = getenv("RADV_DARWIN_MOCK_NO_TIMESTAMP");
      const bool has_ts = !(no_ts && no_ts[0] == '1');
      const char *mock_umq = getenv("RADV_DARWIN_MOCK_UMQ");
      const bool has_umq = mock_umq && mock_umq[0] == '1';
      const char *mock_sdma = getenv("RADV_DARWIN_MOCK_ASYNC_SDMA");
      const bool has_sdma = mock_sdma && mock_sdma[0] == '1';
      const char *mock_comp = getenv("RADV_DARWIN_MOCK_ASYNC_COMPUTE");
      const bool has_comp = mock_comp && mock_comp[0] == '1';
      inf.flags = RDNA4N_INFO_S1B_POSITIVE | RDNA4N_INFO_NATIVE_BOOT | RDNA4N_CAP_VM_PRT |
                  (has_ts ? RDNA4N_CAP_TIMESTAMP : 0u) |
                  (has_umq ? RDNA4N_CAP_MES_UMQ : 0u) |
                  (has_sdma ? RDNA4N_CAP_ASYNC_SDMA : 0u) |
                  (has_comp ? RDNA4N_CAP_ASYNC_COMPUTE : 0u);
      inf.vmid = 8;
      inf.gb_addr_config = ACD_GB_ADDR_CONFIG_GFX1201;
      const char *gc = getenv("RADV_DARWIN_MOCK_GC");
      inf.gc_version = gc && !strcmp(gc, "gfx1200") ? 0x0c0000 : 0x0c0001;
      inf.ring_size_dw = 4096;
      inf.max_ibs = RDNA4N_MAX_IBS;
      inf.vram_vis_total = MOCK_VIS_TOTAL;
      inf.vram_vis_free = MOCK_VIS_TOTAL - m->vis_used;
      inf.vram_hi_total = MOCK_HI_TOTAL;
      inf.vram_hi_free = MOCK_HI_TOTAL - m->hi_used;
      inf.gtt_cap = MOCK_GTT_CAP;
      inf.gtt_used = m->gtt_used;
      inf.gtt_max_bo = MOCK_GTT_MAX_BO;
      inf.pt_cap = MOCK_PT_CAP;
      inf.seq_emitted = m->emitted;
      inf.seq_retired = retired_locked(m);
      inf.va_low_first = 0x40000;
      inf.va_low_last = 0x7FFFFFFFFFFFull;
      inf.va_high_first = 0xFFFF800000000000ull;
      inf.va_high_last = 0xFFFFFFFFFFFFFFFFull;
      inf.max_bos = m->max_bos;
      inf.fence_slots = RDNA4N_FENCE_SLOTS;
      memcpy(stout, &inf, sizeof(inf));
      *stoutsz = sizeof(inf);
      break;
   }
   case ACD_SEL_QUERY_TIMESTAMP: {
      NEED(shape(0, 1, 0, 0));
      const char *no_ts = getenv("RADV_DARWIN_MOCK_NO_TIMESTAMP");
      if (no_ts && no_ts[0] == '1') {
         kr = ACD_KR_UNSUPPORTED;
         goto out;
      }
      /* 100 MHz REFCLK / Golden TSC: 1 tick per 10 ns. */
      sout[0] = (mnow() - m->t0_ns) / 10ull;
      *nsout = 1;
      break;
   }
   case ACD_SEL_READ_REGS: {
      NEED(nsin == 3 && nout_cap == 0 && stinsz == 0);
      NEED(sin[1] >= 1 && sin[1] <= 16 && sin[2] == 0xFFFFFFFFull && shape(3, 0, 0, sin[1] * 4));
      uint32_t v[16] = {0};
      for (uint64_t i = 0; i < sin[1]; i++)
         v[i] = (sin[0] + i == ACD_GB_ADDR_CONFIG_REG) ? ACD_GB_ADDR_CONFIG_GFX1201 : 0;
      memcpy(stout, v, sin[1] * 4);
      *stoutsz = sin[1] * 4;
      break;
   }
   case ACD_SEL_BO_CREATE_APP:
   case ACD_SEL_BO_CREATE:
      NEED(shape(0, 4, sizeof(struct rdna4n_gem_create_in), 0));
      kr = do_bo_create(m, stin, sout);
      if (!kr)
         *nsout = 4;
      break;
   case ACD_SEL_BO_FREE:
      NEED(shape(1, 0, 0, 0));
      kr = do_bo_free(m, (uint32_t)sin[0]);
      break;
   case ACD_SEL_GEM_VA:
      NEED(shape(0, 0, sizeof(struct rdna4n_gem_va), 0));
      kr = do_gem_va(m, stin);
      break;
   case ACD_SEL_CTX: {
      NEED(shape(0, 0, sizeof(struct rdna4n_ctx), sizeof(struct rdna4n_ctx)));
      struct rdna4n_ctx in, out;
      memcpy(&in, stin, sizeof(in));
      memset(&out, 0, sizeof(out));
      if (in.op == AMDGPU_CTX_OP_ALLOC_CTX) {
         uint32_t id = 1;
         while (id <= RDNA4N_MAX_CTX && m->ctx[id])
            id++;
         if (id > RDNA4N_MAX_CTX) {
            kr = ACD_KR_NO_RESOURCES;
            goto out;
         }
         m->ctx[id] = true;
         out.op = id; /* out.alloc.ctx_id is dword 0 */
      } else if (in.op == AMDGPU_CTX_OP_FREE_CTX) {
         if (in.ctx_id == 0 || in.ctx_id > RDNA4N_MAX_CTX || !m->ctx[in.ctx_id]) {
            kr = ACD_KR_NOT_FOUND;
            goto out;
         }
         m->ctx[in.ctx_id] = false;
      } else if (in.op == AMDGPU_CTX_OP_QUERY_STATE2) {
         /* not hung: flags 0 */
      } else {
         kr = ACD_KR_BAD_ARGUMENT;
         goto out;
      }
      memcpy(stout, &out, sizeof(out));
      *stoutsz = sizeof(out);
      break;
   }
   case ACD_SEL_SUBMIT:
      NEED(nsin == 0 && nout_cap == 1 && sout && stoutsz == NULL && stinsz >= 64 && stinsz <= 32 + 32 * RDNA4N_MAX_IBS);
      kr = do_submit(m, stin, stinsz, sout);
      if (!kr)
         *nsout = 1;
      break;
   case ACD_SEL_SCAN_QUERY:
      NEED(shape(0, 0, 0, sizeof(struct rdna4n_scan_query)));
      kr = do_scan(m, sel, sin, stin, sout, stout);
      break;
   case ACD_SEL_SCAN_ACQUIRE:
      NEED(shape(1, 2, 0, 0));
      kr = do_scan(m, sel, sin, stin, sout, stout);
      if (!kr)
         *nsout = 2;
      break;
   case ACD_SEL_SCAN_REGISTER:
      NEED(shape(0, 2, sizeof(struct rdna4n_scan_reg), 0));
      kr = do_scan(m, sel, sin, stin, sout, stout);
      if (!kr)
         *nsout = 2;
      break;
   case ACD_SEL_SCAN_PRESENT:
      NEED(shape(2, 3, 0, 0));
      kr = do_scan(m, sel, sin, stin, sout, stout);
      if (!kr)
         *nsout = 3;
      break;
   case ACD_SEL_SCAN_STATUS:
      NEED(shape(0, 0, 0, sizeof(struct rdna4n_scan_status)));
      kr = do_scan(m, sel, sin, stin, sout, stout);
      break;
   case ACD_SEL_SCAN_RELEASE:
      NEED(shape(0, 2, 0, 0));
      kr = do_scan(m, sel, sin, stin, sout, stout);
      if (!kr)
         *nsout = 2;
      break;
   case ACD_SEL_SDMA_QUERY: {
      const char *mock_sdma = getenv("RADV_DARWIN_MOCK_ASYNC_SDMA");
      if (!(mock_sdma && mock_sdma[0] == '1')) {
         kr = ACD_KR_UNSUPPORTED;
         break;
      }
      NEED(shape(0, 0, 0, sizeof(struct rdna4n_sdma_query_out)));
      const char *gc = getenv("RADV_DARWIN_MOCK_GC");
      const bool is_navi44 = gc && !strcmp(gc, "gfx1200");
      struct rdna4n_sdma_query_out q;
      memset(&q, 0, sizeof(q));
      q.abi_version = RDNA4N_ABI_VERSION;
      q.flags = RDNA4N_SDMA_RING_F_DIRECT_USER | RDNA4N_SDMA_RING_F_KERNEL_ASYNC;
      q.sdma_instances = is_navi44 ? 1u : 2u;
      q.num_queues = is_navi44 ? 2u : 4u;
      q.ring_min_bytes = 16384u;
      q.ring_max_bytes = 262144u;
      q.max_wait_deps = RDNA4N_SDMA_MAX_WAIT_DEPS;
      q.sdma_ip_version = is_navi44 ? 0x070000u : 0x070001u;
      memcpy(stout, &q, sizeof(q));
      *stoutsz = sizeof(q);
      break;
   }
   case ACD_SEL_SDMA_RING_ALLOC: {
      const char *mock_sdma = getenv("RADV_DARWIN_MOCK_ASYNC_SDMA");
      if (!(mock_sdma && mock_sdma[0] == '1')) {
         kr = ACD_KR_UNSUPPORTED;
         break;
      }
      NEED(shape(0, 0, sizeof(struct rdna4n_sdma_ring_alloc_in), sizeof(struct rdna4n_sdma_ring_alloc_out)));
      const struct rdna4n_sdma_ring_alloc_in *in = (const struct rdna4n_sdma_ring_alloc_in *)stin;
      const uint32_t mode = in->flags & (RDNA4N_SDMA_RING_F_DIRECT_USER | RDNA4N_SDMA_RING_F_KERNEL_ASYNC);
      if (in->flags != mode || mode == 0u ||
          mode == (RDNA4N_SDMA_RING_F_DIRECT_USER | RDNA4N_SDMA_RING_F_KERNEL_ASYNC)) {
         kr = ACD_KR_BAD_ARGUMENT;
         break;
      }
      if (mode == RDNA4N_SDMA_RING_F_DIRECT_USER &&
          (in->ring_gpu_va == 0ull || (in->ring_gpu_va & 0xFFull) != 0ull ||
           in->wb_gpu_va == 0ull || (in->wb_gpu_va & 0xFFFull) != 0ull)) {
         kr = ACD_KR_BAD_ARGUMENT;
         break;
      }
      if (mode == RDNA4N_SDMA_RING_F_KERNEL_ASYNC &&
          (in->ring_gpu_va != 0ull || in->wb_gpu_va != 0ull)) {
         kr = ACD_KR_BAD_ARGUMENT;
         break;
      }
      const char *gc = getenv("RADV_DARWIN_MOCK_GC");
      const uint32_t max_q = (gc && !strcmp(gc, "gfx1200")) ? 2u : 4u;
      uint32_t slot = RDNA4N_SDMA_SLOT_ANY;
      if (in->preferred_slot != RDNA4N_SDMA_SLOT_ANY) {
         if (in->preferred_slot >= max_q) {
            kr = ACD_KR_UNSUPPORTED;
            break;
         }
         if (m->sdma_slots_mask & (1u << in->preferred_slot)) {
            kr = ACD_KR_BUSY;
            break;
         }
         slot = in->preferred_slot;
      } else {
         for (uint32_t i = 0; i < max_q; i++) {
            if (!(m->sdma_slots_mask & (1u << i))) {
               slot = i;
               break;
            }
         }
      }
      if (slot == RDNA4N_SDMA_SLOT_ANY) {
         kr = ACD_KR_NO_RESOURCES;
         break;
      }
      m->sdma_slots_mask |= (1u << slot);
      static const uint32_t db_dwords[4] = {0x202u, 0x204u, 0x216u, 0x218u};
      struct rdna4n_sdma_ring_alloc_out out;
      memset(&out, 0, sizeof(out));
      out.slot_index = slot;
      out.sdma_instance = slot / 2u;
      out.sdma_queue = (slot % 2u) + 1u;
      out.vmid = 8u;
      out.ring_size_bytes = in->ring_size_bytes;
      out.doorbell_dword_index = db_dwords[slot];
      out.doorbell_bar2_page_offset = ((uint64_t)db_dwords[slot] * 4ull) & ~0xFFFull;
      out.doorbell_page_in_offset = (uint32_t)(((uint64_t)db_dwords[slot] * 4ull) & 0xFFFull);
      out.flags = in->flags;
      out.ring_gpu_va = in->ring_gpu_va ? in->ring_gpu_va : (0x100000ull + (uint64_t)slot * 0x40000ull);
      out.wb_rptr_offset = 0x000u;
      out.wb_wptr_offset = 0x040u;
      out.wb_fence_offset = 0x080u;
      out.wb_timestamp_offset = 0x0C0u;
      memcpy(stout, &out, sizeof(out));
      *stoutsz = sizeof(out);
      break;
   }
   case ACD_SEL_SDMA_RING_FREE: {
      const char *mock_sdma = getenv("RADV_DARWIN_MOCK_ASYNC_SDMA");
      if (!(mock_sdma && mock_sdma[0] == '1')) {
         kr = ACD_KR_UNSUPPORTED;
         break;
      }
      NEED(shape(1, 0, 0, 0));
      const uint32_t slot = (uint32_t)sin[0];
      if (slot >= 4u || !(m->sdma_slots_mask & (1u << slot))) {
         kr = ACD_KR_NOT_FOUND;
         break;
      }
      m->sdma_slots_mask &= ~(1u << slot);
      break;
   }
   case ACD_SEL_SDMA_SUBMIT: {
      const char *mock_sdma = getenv("RADV_DARWIN_MOCK_ASYNC_SDMA");
      if (!(mock_sdma && mock_sdma[0] == '1')) {
         kr = ACD_KR_UNSUPPORTED;
         break;
      }
      if (!stin || stinsz < sizeof(struct rdna4n_sdma_submit_in) + sizeof(struct rdna4n_cs_ib) ||
          !stout || !stoutsz || *stoutsz < sizeof(struct rdna4n_sdma_submit_out)) {
         kr = ACD_KR_BAD_ARGUMENT;
         break;
      }
      const struct rdna4n_sdma_submit_in *hdr = (const struct rdna4n_sdma_submit_in *)stin;
      if (hdr->num_ibs == 0 || hdr->num_ibs > RDNA4N_MAX_IBS ||
          hdr->num_waits > RDNA4N_SDMA_MAX_WAIT_DEPS ||
          stinsz != sizeof(*hdr) + hdr->num_ibs * sizeof(struct rdna4n_cs_ib)) {
         kr = ACD_KR_BAD_ARGUMENT;
         break;
      }
      struct rdna4n_sdma_submit_out out;
      memset(&out, 0, sizeof(out));
      out.seqno = (++m->sdma_seq) | RDNA4N_SEQ_RING_SDMA;
      out.wptr_bytes = m->sdma_seq * 64ull;
      out.slot_index = (hdr->slot_index == RDNA4N_SDMA_SLOT_ANY) ? 0u : hdr->slot_index;
      out.flags = (hdr->num_waits > 0) ? RDNA4N_SDMA_SUBMIT_OUT_GPU_WAIT : 0u;
      memcpy(stout, &out, sizeof(out));
      *stoutsz = sizeof(out);
      break;
   }
   case ACD_SEL_UMQ_CREATE: {
      NEED(shape(0, 0, sizeof(struct rdna4n_umq_create_in), sizeof(struct rdna4n_umq_create_out)));
      const char *fail_umq = getenv("RADV_DARWIN_MOCK_UMQ_FAIL");
      if (fail_umq && fail_umq[0] == '1') {
         kr = ACD_KR_NO_RESOURCES;
         goto out;
      }
      struct rdna4n_umq_create_in uin;
      memcpy(&uin, stin, sizeof(uin));
      if (uin.abi != RDNA4N_ABI_VERSION) {
         kr = ACD_KR_UNSUPPORTED;
         goto out;
      }
      if (uin.flags != 0 || uin.reserved != 0 ||
          (uin.queue_type != RDNA4N_UMQ_TYPE_GFX && uin.queue_type != RDNA4N_UMQ_TYPE_COMPUTE) ||
          uin.ring_size_bytes < 16384u || uin.ring_size_bytes > 262144u ||
          (uin.ring_size_bytes & (uin.ring_size_bytes - 1u)) != 0u ||
          (uin.queue_type == RDNA4N_UMQ_TYPE_COMPUTE && uin.eop_gpu_va == 0ull)) {
         kr = ACD_KR_BAD_ARGUMENT;
         goto out;
      }
      if (!ib_covered(m, uin.ring_gpu_va, uin.ring_size_bytes) ||
          !ib_covered(m, uin.rptr_gpu_va, 8ull) ||
          !ib_covered(m, uin.wptr_gpu_va, 8ull) ||
          (uin.eop_gpu_va != 0ull && !ib_covered(m, uin.eop_gpu_va, 4096ull))) {
         kr = ACD_KR_NOT_PERMITTED;
         goto out;
      }
      int slot = -1;
      for (int i = 0; i < 2; i++) {
         if (!m->umq[i].active) {
            slot = i;
            break;
         }
      }
      if (slot < 0) {
         kr = ACD_KR_BUSY;
         goto out;
      }
      const uint32_t page_idx = 1u;
      const uint32_t base_off = (uin.queue_type == RDNA4N_UMQ_TYPE_GFX) ? 0x480u : 0x000u;
      const uint32_t in_page = base_off + (uint32_t)slot * 64u;
      const uint32_t qid = ++m->next_umq_id;
      m->umq[slot].active = true;
      m->umq[slot].queue_id = qid;
      m->umq[slot].queue_type = uin.queue_type;
      m->umq[slot].doorbell_in_page_offset = in_page;
      struct rdna4n_umq_create_out uout = {
         .queue_id = qid,
         .status = 0,
         .doorbell_page_index = page_idx,
         .doorbell_dword_offset = page_idx * 1024u + (in_page >> 2),
         .doorbell_bar2_byte_offset = (uint64_t)page_idx * 4096ull,
         .doorbell_in_page_offset = in_page,
         .map_handle = RDNA4N_MEM_UMQ_DOORBELL_PAGE,
      };
      memcpy(stout, &uout, sizeof(uout));
      *stoutsz = sizeof(uout);
      break;
   }
   case ACD_SEL_UMQ_DESTROY: {
      NEED(shape(1, 0, 0, 0));
      if (sin[0] == 0 || sin[0] > UINT32_MAX) {
         kr = ACD_KR_BAD_ARGUMENT;
         goto out;
      }
      bool found = false;
      for (int i = 0; i < 2; i++) {
         if (m->umq[i].active && m->umq[i].queue_id == (uint32_t)sin[0]) {
            m->umq[i].active = false;
            m->umq[i].queue_id = 0;
            found = true;
            break;
         }
      }
      if (!found)
         kr = ACD_KR_NOT_FOUND;
      break;
   }
   default:
      kr = ACD_KR_BAD_ARGUMENT;
      break;
   }
out:
   pthread_mutex_unlock(&m->lock);
   return kr;
#undef shape
}

static int
mock_map(void *ctx, uint32_t handle, bool write_combine, void **addr, size_t *size)
{
   (void)write_combine;
   struct mock *m = ctx;
   pthread_mutex_lock(&m->lock);
   int kr;
   if (!m->hello) {
      kr = ACD_KR_NOT_READY;
   } else if (handle == RDNA4N_MEM_BAR2_DOORBELL_DENY) {
      kr = ACD_KR_NOT_PERMITTED;
   } else if (handle == RDNA4N_MEM_UMQ_DOORBELL_PAGE) {
      if (!m->umq[0].active && !m->umq[1].active) {
         kr = ACD_KR_NOT_FOUND;
      } else {
         if (!m->umq_doorbell)
            m->umq_doorbell = calloc(1, 4096);
         if (!m->umq_doorbell) {
            kr = ACD_KR_NO_MEMORY;
         } else {
            *addr = m->umq_doorbell;
            *size = 4096;
            kr = ACD_KR_SUCCESS;
         }
      }
   } else {
      struct mock_bo *b = find_bo(m, handle);
      if (!b)
         kr = ACD_KR_NOT_FOUND;
      else if (b->bits & RDNA4N_PLACED_HI_POOL)
         kr = ACD_KR_NOT_PERMITTED;
      else {
         *addr = b->mem;
         *size = b->size;
         kr = ACD_KR_SUCCESS;
      }
   }
   pthread_mutex_unlock(&m->lock);
   return kr;
}

static int
mock_unmap(void *ctx, uint32_t handle, void *addr)
{
   return ACD_KR_SUCCESS;
}

static void
mock_close(void *ctx)
{
   struct mock *m = ctx;
   if (m->bo) {
      for (uint32_t h = 1; h < m->max_bos; h++)
         if (m->bo[h].used)
            free(m->bo[h].mem);
      free(m->bo);
   }
   free(m->umq_doorbell);
   fprintf(stderr, "radv-darwin: mock client closed: %llu submits, %llu seqs\n",
           (unsigned long long)m->submits, (unsigned long long)m->emitted);
   pthread_mutex_destroy(&m->lock);
   free(m);
   pthread_mutex_lock(&g_open_lock);
   g_open = false;
   pthread_mutex_unlock(&g_open_lock);
}

int
acd_mock_open(struct acd_kext **out)
{
   pthread_mutex_lock(&g_open_lock);
   if (g_open) {
      pthread_mutex_unlock(&g_open_lock);
      fprintf(stderr, "radv-darwin: mock: another native client is open (ExclusiveAccess)\n");
      return -EBUSY;
   }
   g_open = true;
   pthread_mutex_unlock(&g_open_lock);

   struct mock *m = calloc(1, sizeof(*m));
   if (!m) {
      pthread_mutex_lock(&g_open_lock);
      g_open = false;
      pthread_mutex_unlock(&g_open_lock);
      return -ENOMEM;
   }
   uint32_t max_bos = RDNA4N_MAX_BOS;
   const char *max_bos_env = getenv("RADV_DARWIN_MOCK_MAX_BOS");
   if (max_bos_env && max_bos_env[0]) {
      char *end = NULL;
      unsigned long v = strtoul(max_bos_env, &end, 10);
      if (!end || *end != '\0' || v > UINT32_MAX || !acd_max_bos_valid((uint32_t)v)) {
         fprintf(stderr, "radv-darwin: mock: invalid RADV_DARWIN_MOCK_MAX_BOS '%s' (expected %u..%u)\n",
                 max_bos_env, ACD_MIN_BOS, ACD_MAX_BOS_CAP);
         free(m);
         pthread_mutex_lock(&g_open_lock);
         g_open = false;
         pthread_mutex_unlock(&g_open_lock);
         return -EINVAL;
      }
      max_bos = (uint32_t)v;
   }
   m->max_bos = max_bos;
   m->bo = calloc(m->max_bos, sizeof(*m->bo));
   if (!m->bo) {
      free(m);
      pthread_mutex_lock(&g_open_lock);
      g_open = false;
      pthread_mutex_unlock(&g_open_lock);
      return -ENOMEM;
   }
   pthread_mutex_init(&m->lock, NULL);
   m->t0_ns = mnow();
   m->front = m->pending = -1;
   const char *hang = getenv("RADV_DARWIN_MOCK_HANG");
   m->hang_mode = hang && hang[0] == '1';
   const char *lag = getenv("RADV_DARWIN_MOCK_LAG_MS");
   if (lag)
      m->lag_ns = strtoull(lag, NULL, 10) * 1000000ull;
   const struct acd_kext_ops ops = {
      .call = mock_call,
      .map = mock_map,
      .unmap = mock_unmap,
      .close = mock_close,
   };
   fprintf(stderr, "radv-darwin: RADV_DARWIN_MOCK=1: in-process mock kext (no GPU, max_bos=%u)\n", m->max_bos);
   *out = acd_kext_create(&ops, m);
   return *out ? 0 : -ENOMEM;
}
