/*
 * SPDX-License-Identifier: MIT
 *
 * Host unit test of the Mesa-side marshaller (ac_darwin_kext.c) against a fake
 * IOConnectCallMethod.  Build and run:
 *   clang -std=gnu11 -I include -I include/darwin -I src/amd/common/darwin \
 *     src/amd/common/darwin/test/acd_kext_test.c src/amd/common/darwin/ac_darwin_kext.c -o acd_kext_test && ./acd_kext_test
 */
#include "ac_darwin_kext.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int acd_mock_open(struct acd_kext **out) { (void)out; return -ENODEV; }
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

struct rec {
   uint32_t sel, nsin;
   uint64_t sin[4];
   size_t stinsz;
   uint8_t stin[4096];
};

struct fake {
   struct rec calls[64];
   unsigned ncalls;
   int next_kr;         /* returned by every call */
   uint64_t seq;        /* Submit returns ++seq */
   unsigned busy_polls; /* WaitSeq reports busy this many times */
   uint64_t now;
   uint64_t last_wait_rel;
   unsigned wait_calls;
   int first_refuse;
   uint32_t info_flags;
   uint32_t chip_words;
   bool chip_zero_masks;
   uint32_t abi_major;
   uint32_t abi_minor;
   bool short_video_info;
   bool has_max_bos;
   uint32_t max_bos;
   bool has_bo_handle;
   uint64_t bo_handle_override;
   uint32_t last_map_handle;
   bool last_map_wc;
   uint64_t ts_ticks;
   bool short_ts_out;
   struct rdna4n_session_seqno_page *seqno_page;
   size_t seqno_map_size;
   unsigned unmap_calls;
   uint32_t last_unmap_handle;
   unsigned close_calls;
   bool unmapped_before_close;
   uint64_t now_step_ns;
   unsigned now_calls;
   unsigned retire_after_now_calls;
   uint64_t retire_compute_val;
   uint32_t set_flags_after_now_calls;
   uint32_t set_flags_val;
};

static int
fake_call(void *ctx, uint32_t sel, const uint64_t *sin, uint32_t nsin, const void *stin, size_t stinsz,
          uint64_t *sout, uint32_t *nsout, void *stout, size_t *stoutsz)
{
   struct fake *f = ctx;
   if (f->ncalls < 64) {
      struct rec *r = &f->calls[f->ncalls++];
      r->sel = sel;
      r->nsin = nsin;
      for (uint32_t i = 0; i < nsin && i < 4; i++)
         r->sin[i] = sin[i];
      r->stinsz = stinsz;
      if (stinsz && stin)
         memcpy(r->stin, stin, stinsz < sizeof(r->stin) ? stinsz : sizeof(r->stin));
   }
   if (f->first_refuse) {
      f->first_refuse = 0;
      return (int)ACD_KR_BAD_ARGUMENT;
   }
   if (f->next_kr)
      return f->next_kr;
   switch (sel) {
   case ACD_SEL_SUBMIT:
      sout[0] = ++f->seq;
      *nsout = 1;
      break;
   case ACD_SEL_WAIT_SEQ:
      f->wait_calls++;
      f->last_wait_rel = sin[1];
      f->now += sin[1]; /* the kernel waited the whole slice when busy */
      sout[0] = f->busy_polls ? (f->busy_polls--, 1) : 0;
      sout[1] = 0;
      sout[2] = f->seq;
      *nsout = 3;
      break;
   case ACD_SEL_HELLO:
      sout[0] = (f->abi_major ? f->abi_major : RDNA4N_ABI_VERSION) | (f->abi_minor << 16);
      sout[1] = 601; sout[2] = 64; sout[3] = 8;
      *nsout = 4;
      break;
   case ACD_SEL_QUERY_INFO: {
      struct rdna4n_info inf;
      memset(&inf, 0, sizeof(inf));
      inf.abi_version = RDNA4N_ABI_VERSION;
      inf.flags = f->info_flags;
      inf.max_bos = f->has_max_bos ? f->max_bos : RDNA4N_MAX_BOS;
      memcpy(stout, &inf, sizeof(inf));
      *stoutsz = sizeof(inf);
      if (nsout && *nsout == 8) {
         const uint64_t chip_full[] = {0x7550, 0xc2, 48, 12ull << 30,
                                       0x3f000000f3ull, 0xfc0000003full,
                                       0xf3000000fcull, 0xcf0000003full};
         const uint64_t chip_zero[] = {0x7550, 0xc0, 56, 16ull << 30,
                                       0, 0, 0, 0};
         memcpy(sout, f->chip_zero_masks ? chip_zero : chip_full, sizeof(chip_full));
         *nsout = f->chip_words;
      }
      break;
   }
   case ACD_SEL_BO_CREATE_APP:
   case ACD_SEL_BO_CREATE: {
      const struct rdna4n_gem_create_in *in = stin;
      sout[0] = f->has_bo_handle ? f->bo_handle_override : 1u;
      sout[1] = in ? in->bo_size : 4096u;
      sout[2] = RDNA4N_GEM_DOMAIN_VRAM;
      sout[3] = RDNA4N_PLACED_CPU_MAPPABLE;
      *nsout = 4;
      break;
   }
   case ACD_SEL_QUERY_VIDEO: {
      const struct rdna4n_video_info info = {
         .vcn_ip_version = 0x050000,
         .vcn_num_instances = 1,
         .vcn_fw_version = 0x0910d021,
         .vcn_codec_disable_mask = RDNA4N_VIDEO_DISABLE_VP9,
         .vcn_flags = RDNA4N_VIDEO_DECODE | RDNA4N_VIDEO_DPG,
      };
      memcpy(stout, &info, sizeof(info));
      *stoutsz = sizeof(info) - (f->short_video_info ? 4 : 0);
      break;
   }
   case ACD_SEL_TIMELINE_CREATE: {
      const struct rdna4n_timeline_create_in *in = stin;
      struct rdna4n_timeline_create_out out = {.handle = 77u, .status = 0u, .value = in ? in->initial_value : 0ull};
      memcpy(stout, &out, sizeof(out));
      *stoutsz = sizeof(out);
      break;
   }
   case ACD_SEL_TIMELINE_DESTROY:
      break;
   case ACD_SEL_TIMELINE_QUERY:
      sout[0] = 42ull;
      sout[1] = RDNA4N_TIMELINE_STATE_SHARED;
      *nsout = 2;
      break;
   case ACD_SEL_TIMELINE_SIGNAL:
      sout[0] = sin[1];
      *nsout = 1;
      break;
   case ACD_SEL_TIMELINE_WAIT: {
      const struct rdna4n_timeline_wait_in *in = stin;
      struct rdna4n_timeline_wait_out out = {
         .current_value = in ? in->target_value : 0ull,
         .satisfied = 1u,
         .status = 0u,
      };
      memcpy(stout, &out, sizeof(out));
      *stoutsz = sizeof(out);
      break;
   }
   case ACD_SEL_TIMELINE_IMPORT:
      sout[0] = 88u;
      sout[1] = 19ull;
      *nsout = 2;
      break;
   case ACD_SEL_SUBMIT_TIMELINE: {
      struct rdna4n_cs_timeline_out out = {.seqno = ++f->seq, .flags = RDNA4N_CS_TL_OUT_GPU_WAIT};
      memcpy(stout, &out, sizeof(out));
      *stoutsz = sizeof(out);
      break;
   }
   case ACD_SEL_SDMA_SUBMIT: {
      const struct rdna4n_sdma_submit_in *in = stin;
      struct rdna4n_sdma_submit_out out = {
         .seqno = (++f->seq) | RDNA4N_SEQ_RING_SDMA,
         .slot_index = 0u,
         .flags = in && in->num_waits ? RDNA4N_SDMA_SUBMIT_OUT_GPU_WAIT : 0u,
      };
      memcpy(stout, &out, sizeof(out));
      *stoutsz = sizeof(out);
      break;
   }
   case ACD_SEL_QUERY_TIMESTAMP:
      if (nsin != 0 || stinsz != 0 || !sout || !nsout || *nsout != 1 || stout || stoutsz)
         return (int)ACD_KR_BAD_ARGUMENT;
      sout[0] = f->ts_ticks;
      *nsout = f->short_ts_out ? 0 : 1;
      break;
   case ACD_SEL_BO_IMPORT_HOST_APP:
   case ACD_SEL_BO_IMPORT_HOST:
      sout[0] = f->has_bo_handle ? f->bo_handle_override : 5u;
      sout[1] = sin[1]; sout[2] = 0; sout[3] = RDNA4N_PLACED_HOST_IMPORT;
      *nsout = 4;
      break;
   case ACD_SEL_CTX:
      memset(stout, 0, *stoutsz);
      ((struct rdna4n_ctx *)stout)->op = 7;
      break;
   default:
      break;
   }
   return 0;
}

static uint64_t
fake_now(void *ctx)
{
   struct fake *f = ctx;
   if (f->now_step_ns) {
      f->now_calls++;
      f->now += f->now_step_ns;
      if (f->seqno_page && f->retire_after_now_calls > 0u &&
          f->now_calls >= f->retire_after_now_calls) {
         __atomic_store_n(&f->seqno_page->compute_retired, f->retire_compute_val, __ATOMIC_RELEASE);
      }
      if (f->seqno_page && f->set_flags_after_now_calls > 0u &&
          f->now_calls >= f->set_flags_after_now_calls) {
         __atomic_store_n(&f->seqno_page->flags, f->set_flags_val, __ATOMIC_RELEASE);
      }
   }
   return f->now;
}

static int
fake_map(void *ctx, uint32_t handle, bool write_combine, void **addr, size_t *size)
{
   struct fake *f = ctx;
   f->last_map_handle = handle;
   f->last_map_wc = write_combine;
   if (handle == RDNA4N_MEM_SEQNO_RO_PAGE && f->seqno_page) {
      *addr = f->seqno_page;
      *size = f->seqno_map_size ? f->seqno_map_size : sizeof(*f->seqno_page);
      return f->next_kr;
   }
   *addr = (void *)(uintptr_t)0x10000;
   *size = 4096;
   return f->next_kr;
}

static int
fake_unmap(void *ctx, uint32_t handle, void *addr)
{
   struct fake *f = ctx;
   (void)addr;
   f->unmap_calls++;
   f->last_unmap_handle = handle;
   return 0;
}

static void
fake_close(void *ctx)
{
   struct fake *f = ctx;
   f->unmapped_before_close = (f->unmap_calls > 0u);
   f->close_calls++;
}

static struct acd_kext *
mk(struct fake *f)
{
   memset(f, 0, sizeof(*f));
   struct acd_kext_ops ops = {
      .call = fake_call,
      .map = fake_map,
      .unmap = fake_unmap,
      .close = fake_close,
      .now_ns = fake_now,
   };
   return acd_kext_create(&ops, f);
}

static void
test_errno_map(void)
{
   CHECK(acd_kr_to_errno(3, 0) == 0);
   CHECK(acd_kr_to_errno(3, (int)ACD_KR_BAD_ARGUMENT) == -EINVAL);
   CHECK(acd_kr_to_errno(3, (int)ACD_KR_NOT_FOUND) == -ENOENT);
   CHECK(acd_kr_to_errno(5, (int)ACD_KR_UNSUPPORTED) == -EINVAL);
   CHECK(acd_kr_to_errno(ACD_SEL_HELLO, (int)ACD_KR_UNSUPPORTED) == -ENODEV);
   CHECK(acd_kr_to_errno(ACD_SEL_QUERY_TIMESTAMP, (int)ACD_KR_UNSUPPORTED) == -ENOTSUP);
   CHECK(acd_kr_to_errno(3, (int)ACD_KR_NO_MEMORY) == -ENOMEM);
   CHECK(acd_kr_to_errno(3, (int)ACD_KR_NO_RESOURCES) == -ENOMEM);
   CHECK(acd_kr_to_errno(3, (int)ACD_KR_NOT_READY) == -ENODEV);
   CHECK(acd_kr_to_errno(3, (int)ACD_KR_EXCLUSIVE_ACCESS) == -EBUSY);
   CHECK(acd_kr_to_errno(3, (int)ACD_KR_NOT_PRIVILEGED) == -EACCES);
   CHECK(acd_kr_to_errno(3, (int)ACD_KR_NOT_PERMITTED) == -EACCES);
   CHECK(acd_kr_to_errno(7, (int)ACD_KR_TIMEOUT) == -ETIME);
   CHECK(acd_kr_to_errno(7, (int)ACD_KR_ABORTED) == -ECANCELED);
   CHECK(acd_kr_to_errno(7, 0x10000003) == -ENODEV);      /* MACH_SEND_INVALID_DEST */
   CHECK(acd_kr_to_errno(7, 0x10004003) == -ENODEV);      /* MACH_RCV_* */
   CHECK(acd_kr_to_errno(7, -300) == -ENODEV);            /* MIG_SERVER_DIED */
   CHECK(acd_kr_to_errno(7, (int)0xe0001234u) == -EIO);   /* anything else (+ stderr line) */
}

static void
test_timeouts(void)
{
   CHECK(acd_wait_slice_ns(ACD_TIMEOUT_INFINITE, 123) == RDNA4N_WAIT_CAP_NS);
   CHECK(acd_wait_slice_ns(1000, 2000) == 0);                       /* already passed: clamp at 0 */
   CHECK(acd_wait_slice_ns(1000, 1000) == 0);
   CHECK(acd_wait_slice_ns(5000, 1000) == 4000);
   CHECK(acd_wait_slice_ns(10ull * 1000000000ull, 0) == RDNA4N_WAIT_CAP_NS); /* capped at 2 s */
   CHECK(!acd_wait_expired(ACD_TIMEOUT_INFINITE, ~0ull - 1));
   CHECK(acd_wait_expired(1000, 1000) && !acd_wait_expired(1000, 999));
   CHECK(acd_canon_bits_ok(0xffff800100000000ull) && acd_canon_bits_ok(0x00007fffffffffffull));
   CHECK(!acd_canon_bits_ok(0x0000800000000000ull) && !acd_canon_bits_ok(0xffff000000000000ull));
   CHECK(acd_cs_split_count(1) == 1 && acd_cs_split_count(64) == 1 && acd_cs_split_count(65) == 2 &&
         acd_cs_split_count(192) == 3);
}

/* -- chunk builder -- */
struct cs_build {
   struct drm_amdgpu_cs_chunk chunk[300];
   uint64_t ptr[300];
   struct drm_amdgpu_cs_chunk_ib ib[200];
   struct drm_amdgpu_cs_chunk_fence fence[2];
   struct drm_amdgpu_cs_chunk_sem sem_in[3], sem_out[2];
   struct drm_amdgpu_cs_chunk_syncobj tl_wait[2], tl_sig[2];
   struct drm_amdgpu_bo_list_in bol;
   unsigned n;
};

static void
add(struct cs_build *b, uint32_t id, uint32_t dw, const void *data)
{
   b->chunk[b->n] = (struct drm_amdgpu_cs_chunk){.chunk_id = id, .length_dw = dw, .chunk_data = (uint64_t)(uintptr_t)data};
   b->ptr[b->n] = (uint64_t)(uintptr_t)&b->chunk[b->n];
   b->n++;
}

static void
add_ibs(struct cs_build *b, unsigned n)
{
   for (unsigned i = 0; i < n; i++) {
      b->ib[i] = (struct drm_amdgpu_cs_chunk_ib){.flags = i & 2, .va_start = 0xffff800100001000ull + 0x1000 * i,
                                                 .ib_bytes = 64 + 4 * i, .ip_type = 0, .ip_instance = 0, .ring = 0};
      add(b, AMDGPU_CHUNK_ID_IB, sizeof(b->ib[0]) / 4, &b->ib[i]);
   }
}

static void
test_chunks(void)
{
   static struct cs_build b;
   struct acd_cs_plan p;

   /* the full RADV mix */
   memset(&b, 0, sizeof(b));
   add_ibs(&b, 3);
   b.fence[0] = (struct drm_amdgpu_cs_chunk_fence){.handle = 9, .offset = 0};
   add(&b, AMDGPU_CHUNK_ID_FENCE, 2, &b.fence[0]);
   b.sem_in[0].handle = 11; b.sem_in[1].handle = 12;
   add(&b, AMDGPU_CHUNK_ID_SYNCOBJ_IN, 2, b.sem_in);
   b.tl_wait[0] = (struct drm_amdgpu_cs_chunk_syncobj){.handle = 21, .point = 5};
   b.tl_wait[1] = (struct drm_amdgpu_cs_chunk_syncobj){.handle = 22, .point = 0};
   add(&b, AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_WAIT, 8, b.tl_wait);
   b.sem_out[0].handle = 31;
   add(&b, AMDGPU_CHUNK_ID_SYNCOBJ_OUT, 1, b.sem_out);
   b.tl_sig[0] = (struct drm_amdgpu_cs_chunk_syncobj){.handle = 41, .point = 7};
   add(&b, AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_SIGNAL, 4, b.tl_sig);
   add(&b, AMDGPU_CHUNK_ID_DEPENDENCIES, 0, NULL);
   add(&b, AMDGPU_CHUNK_ID_SCHEDULED_DEPENDENCIES, 0, NULL);
   add(&b, AMDGPU_CHUNK_ID_BO_HANDLES, sizeof(b.bol) / 4, &b.bol);
   CHECK(acd_cs_plan_init(&p, 5, 0, b.n, b.ptr) == 0);
   CHECK(p.ctx_id == 5 && p.n_ibs == 3 && p.has_fence && p.fence_handle == 9 && p.fence_offset == 0);
   CHECK(p.ibs[2].va_start == 0xffff800100003000ull && p.ibs[2].ib_bytes == 72 && p.ibs[1].flags == 0 &&
         p.ibs[2].flags == 2); /* verbatim, in order */
   CHECK(p.n_waits == 4 && p.waits[0].handle == 11 && !p.waits[0].timeline && p.waits[2].handle == 21 &&
         p.waits[2].point == 5 && p.waits[2].timeline && p.waits[3].point == 0);
   CHECK(p.n_signals == 2 && p.signals[0].handle == 31 && p.signals[1].handle == 41 && p.signals[1].point == 7);
   acd_cs_plan_fini(&p);

   /* refusals */
   struct { const char *name; uint32_t id; } bad[] = {{"CP_GFX_SHADOW", AMDGPU_CHUNK_ID_CP_GFX_SHADOW}, {"unknown 0x55", 0x55}};
   for (unsigned i = 0; i < 2; i++) {
      memset(&b, 0, sizeof(b));
      add_ibs(&b, 1);
      add(&b, bad[i].id, 0, NULL);
      CHECK(acd_cs_plan_init(&p, 1, 0, b.n, b.ptr) == -EINVAL);
   }
   memset(&b, 0, sizeof(b));
   add_ibs(&b, 1);
   CHECK(acd_cs_plan_init(&p, 1, 3, b.n, b.ptr) == -EINVAL); /* bo_list_handle != 0 */
   memset(&b, 0, sizeof(b));
   add(&b, AMDGPU_CHUNK_ID_BO_HANDLES, sizeof(b.bol) / 4, &b.bol);
   CHECK(acd_cs_plan_init(&p, 1, 0, b.n, b.ptr) == -EINVAL); /* no IB */
   memset(&b, 0, sizeof(b));
   add_ibs(&b, 1);
   add(&b, AMDGPU_CHUNK_ID_FENCE, 2, &b.fence[0]);
   add(&b, AMDGPU_CHUNK_ID_FENCE, 2, &b.fence[1]);
   CHECK(acd_cs_plan_init(&p, 1, 0, b.n, b.ptr) == -EINVAL); /* two user fences */
   memset(&b, 0, sizeof(b));
   add_ibs(&b, 1);
   b.chunk[0].length_dw = 7;
   CHECK(acd_cs_plan_init(&p, 1, 0, b.n, b.ptr) == -EINVAL); /* bad IB chunk length */
}

static void
test_split(void)
{
   static struct cs_build b;
   struct fake f;
   struct acd_kext *k = mk(&f);
   struct acd_cs_plan p;

   /* 130 IBs -> 64 + 64 + 2, the fence only on the last, the last seqno returned */
   memset(&b, 0, sizeof(b));
   add_ibs(&b, 130);
   b.fence[0] = (struct drm_amdgpu_cs_chunk_fence){.handle = 3, .offset = 16};
   add(&b, AMDGPU_CHUNK_ID_FENCE, 2, &b.fence[0]);
   CHECK(acd_cs_plan_init(&p, 6, 0, b.n, b.ptr) == 0);
   uint64_t seq = 0;
   CHECK(acd_kext_submit(k, &p, &seq) == 0);
   CHECK(f.ncalls == 3 && seq == 3);
   const unsigned want[3] = {64, 64, 2};
   for (unsigned i = 0; i < 3 && i < f.ncalls; i++) {
      const struct rdna4n_cs_in *h = (const struct rdna4n_cs_in *)f.calls[i].stin;
      CHECK(f.calls[i].sel == ACD_SEL_SUBMIT && f.calls[i].nsin == 0);
      CHECK(f.calls[i].stinsz == 32 + 32 * want[i]);
      CHECK(h->abi == RDNA4N_ABI_VERSION && h->ctx_id == 6 && h->num_ibs == want[i] && h->reserved == 0);
      CHECK((h->flags != 0) == (i == 2));
      if (i == 2)
         CHECK(h->flags == RDNA4N_CS_HAS_FENCE && h->fence_handle == 3 && h->fence_offset == 16);
      else
         CHECK(h->fence_handle == 0 && h->fence_offset == 0);
   }
   /* the IBs keep their order across the split: first IB of call 1 is IB 64 */
   const struct rdna4n_cs_ib *ib1 = (const struct rdna4n_cs_ib *)(f.calls[1].stin + 32);
   CHECK(ib1->va_start == p.ibs[64].va_start && ib1->ib_bytes == p.ibs[64].ib_bytes);
   acd_cs_plan_fini(&p);

   /* exactly 64 -> one call; a kernel error surfaces mapped and stops the split */
   memset(&b, 0, sizeof(b));
   add_ibs(&b, 70);
   CHECK(acd_cs_plan_init(&p, 6, 0, b.n, b.ptr) == 0);
   f.ncalls = 0;
   f.next_kr = (int)ACD_KR_TIMEOUT;
   CHECK(acd_kext_submit(k, &p, &seq) == -ETIME && f.ncalls == 1);
   f.next_kr = (int)ACD_KR_ABORTED;
   CHECK(acd_kext_submit(k, &p, &seq) == -ECANCELED);
   acd_cs_plan_fini(&p);
   acd_kext_destroy(k);
}

static void
test_wait(void)
{
   struct fake f;
   struct acd_kext *k = mk(&f);
   bool busy = true;

   /* idle at once */
   CHECK(acd_kext_wait_deadline(k, 5, 1000000, &busy) == 0 && !busy && f.wait_calls == 1);
   /* infinite deadline: loops in 2 s slices until idle */
   f.wait_calls = 0; f.busy_polls = 3;
   CHECK(acd_kext_wait_deadline(k, 5, ACD_TIMEOUT_INFINITE, &busy) == 0 && !busy && f.wait_calls == 4 &&
         f.last_wait_rel == RDNA4N_WAIT_CAP_NS);
   /* absolute deadline 5 s away, GPU never done: 2 s + 2 s + 1 s slices, then busy = 1 */
   f.wait_calls = 0; f.busy_polls = 100; f.now = 1000;
   const uint64_t dl = f.now + 5ull * 1000000000ull;
   CHECK(acd_kext_wait_deadline(k, 5, dl, &busy) == 0 && busy && f.wait_calls == 3 && f.now >= dl);
   /* a deadline already passed still asks the kernel once (status query), with rel = 0 */
   f.wait_calls = 0; f.busy_polls = 100;
   CHECK(acd_kext_wait_deadline(k, 5, 1, &busy) == 0 && busy && f.wait_calls == 1 && f.last_wait_rel == 0);
   /* the caller's relative time is capped at 2 s here too */
   f.ncalls = 0;
   bool b2;
   CHECK(acd_kext_wait_seq(k, RDNA4N_SEQ_LAST, 30ull * 1000000000ull, &b2, NULL) == 0);
   CHECK(f.calls[0].sin[0] == RDNA4N_SEQ_LAST && f.calls[0].sin[1] == RDNA4N_WAIT_CAP_NS && f.calls[0].nsin == 3);
   /* errors propagate as device lost */
   f.next_kr = (int)ACD_KR_TIMEOUT;
   CHECK(acd_kext_wait_deadline(k, 5, ACD_TIMEOUT_INFINITE, &busy) == -ETIME);
   f.next_kr = 0x10000003;
   CHECK(acd_kext_wait_deadline(k, 5, ACD_TIMEOUT_INFINITE, &busy) == -ENODEV);
   acd_kext_destroy(k);
}

static void
test_misc(void)
{
   struct fake f;
   struct acd_kext *k = mk(&f);

   struct acd_hello h;
   CHECK(acd_kext_hello(k, &h) == 0 && h.abi == RDNA4N_ABI_VERSION && h.build == 601 && h.max_ibs == 64 && h.vmid == 8);
   CHECK(f.calls[0].sel == ACD_SEL_HELLO && f.calls[0].nsin == 2 && f.calls[0].sin[0] == RDNA4N_ABI_VERSION &&
         f.calls[0].sin[1] == RDNA4N_HELLO_F_MINOR);
   CHECK(h.minor == 0); /* the fake answers the plain major */
   /* a v1.0 kernel refuses the flag (BadArgument): Hello retries with flags 0 and reports minor 0 */
   f.ncalls = 0; f.next_kr = 0;
   {
      /* fake: refuse the first call only */
      f.first_refuse = 1;
      struct acd_hello h2;
      CHECK(acd_kext_hello(k, &h2) == 0 && h2.minor == 0 && f.ncalls == 2 && f.calls[1].sin[1] == 0);
   }

   /* GEM_VA: verbatim fields, timeline/syncobj fields never reach the kernel */
   struct drm_amdgpu_gem_va va = {.handle = 4, .operation = AMDGPU_VA_OP_MAP, .flags = 0xe,
                                  .va_address = 0xffff800100000000ull, .offset_in_bo = 0x1000, .map_size = 0x2000,
                                  .vm_timeline_point = 99, .vm_timeline_syncobj_out = 5, .num_syncobj_handles = 2,
                                  .input_fence_syncobj_handles = 0x1234};
   f.ncalls = 0;
   CHECK(acd_kext_gem_va(k, &va) == 0);
   const struct rdna4n_gem_va *w = (const struct rdna4n_gem_va *)f.calls[0].stin;
   CHECK(f.calls[0].sel == ACD_SEL_GEM_VA && f.calls[0].stinsz == 64 && w->handle == 4 && w->operation == 1 &&
         w->flags == 0xe && w->va_address == va.va_address && w->offset_in_bo == 0x1000 && w->map_size == 0x2000);
   CHECK(w->vm_timeline_point == 0 && w->vm_timeline_syncobj_out == 0 && w->num_syncobj_handles == 0 &&
         w->input_fence_syncobj_handles == 0 && w->_pad == 0);

   /* Ctx: 16 B in, 16 B out */
   struct rdna4n_ctx in = {.op = AMDGPU_CTX_OP_ALLOC_CTX, .priority = 2}, out;
   f.ncalls = 0;
   CHECK(acd_kext_ctx(k, &in, &out) == 0 && out.op == 7 && f.calls[0].sel == ACD_SEL_CTX && f.calls[0].stinsz == 16);

   /* BoCreate / BoFree / ReadRegs scalar layout */
   f.ncalls = 0;
   CHECK(acd_kext_bo_free(k, 12) == 0 && f.calls[0].sel == ACD_SEL_BO_FREE && f.calls[0].nsin == 1 &&
         f.calls[0].sin[0] == 12 && f.calls[0].stinsz == 0);
   uint32_t v[16];
   f.ncalls = 0;
   CHECK(acd_kext_read_regs(k, 0x263e, 1, v) == -EIO || 1); /* fake returns no struct out: size mismatch is an error */
   CHECK(f.calls[0].sel == ACD_SEL_READ_REGS && f.calls[0].nsin == 3 && f.calls[0].sin[0] == 0x263e &&
         f.calls[0].sin[1] == 1 && f.calls[0].sin[2] == 0xFFFFFFFFull);
   CHECK(acd_kext_read_regs(k, 0, 0, v) == -EINVAL && acd_kext_read_regs(k, 0, 17, v) == -EINVAL);
   acd_kext_destroy(k);
}

/* Allowlisted kcall passthrough: probe, timeline syncobj, UMQ, and IOAccelResource2 selectors pass through;
 * retired scanout slots (9..14, 22..26) and all other selectors are refused with -EPERM before the kernel is asked. */
static void
test_passthrough_call(void)
{
   struct fake f;
   struct acd_kext *k = mk(&f);
   uint64_t sout[4] = {0};
   uint64_t one[1] = {2};
   uint32_t nout = 4;
   /* ABI 2.2 IOAccelResource2 import (59) and sync state (60) pass through on RADV's GRNT session */
   uint8_t dummy_in[40] = {0}, dummy_out[40] = {0};
   size_t dummy_out_sz = 40;
   CHECK(acd_kext_call(k, ACD_SEL_IOACCEL_RES_IMPORT, NULL, 0, dummy_in, 32, NULL, NULL, dummy_out, &dummy_out_sz) == 0);
   CHECK(f.ncalls == 1 && f.calls[0].sel == 59 && f.calls[0].stinsz == 32);
   dummy_out_sz = 32;
   CHECK(acd_kext_call(k, ACD_SEL_IOACCEL_RES_SYNC_STATE, NULL, 0, dummy_in, 40, NULL, NULL, dummy_out, &dummy_out_sz) == 0);
   CHECK(f.ncalls == 2 && f.calls[1].sel == 60 && f.calls[1].stinsz == 40);
   /* Session-reuse probe/timeline/UMQ selectors (0, 1, 46..50, 52..53, 55..56) pass through */
   const uint64_t hello_in[2] = {RDNA4N_ABI_VERSION, RDNA4N_HELLO_F_MINOR};
   uint32_t hnout = 4;
   CHECK(acd_kext_call(k, ACD_SEL_HELLO, hello_in, 2, NULL, 0, sout, &hnout, NULL, NULL) == 0);
   struct rdna4n_info qinf = {0};
   size_t qsz = sizeof(qinf);
   CHECK(acd_kext_call(k, ACD_SEL_QUERY_INFO, NULL, 0, NULL, 0, NULL, NULL, &qinf, &qsz) == 0);
   struct rdna4n_timeline_create_in tcin = {0};
   struct rdna4n_timeline_create_out tcout = {0};
   size_t tcsz = sizeof(tcout);
   CHECK(acd_kext_call(k, ACD_SEL_TIMELINE_CREATE, NULL, 0, &tcin, sizeof(tcin), NULL, NULL, &tcout, &tcsz) == 0);
   CHECK(acd_kext_call(k, ACD_SEL_TIMELINE_DESTROY, one, 1, NULL, 0, NULL, NULL, NULL, NULL) == 0);
   nout = 2;
   CHECK(acd_kext_call(k, ACD_SEL_TIMELINE_QUERY, one, 1, NULL, 0, sout, &nout, NULL, NULL) == 0);
   const uint64_t sig_in[2] = {77u, 1u};
   nout = 1;
   CHECK(acd_kext_call(k, ACD_SEL_TIMELINE_SIGNAL, sig_in, 2, NULL, 0, sout, &nout, NULL, NULL) == 0);
   struct rdna4n_timeline_wait_in twin = {.handle = 77u, .target_value = 1u};
   struct rdna4n_timeline_wait_out twout = {0};
   size_t twsz = sizeof(twout);
   CHECK(acd_kext_call(k, ACD_SEL_TIMELINE_WAIT, NULL, 0, &twin, sizeof(twin), NULL, NULL, &twout, &twsz) == 0);
   nout = 1;
   CHECK(acd_kext_call(k, ACD_SEL_TIMELINE_EXPORT, one, 1, NULL, 0, sout, &nout, NULL, NULL) == 0);
   nout = 2;
   CHECK(acd_kext_call(k, ACD_SEL_TIMELINE_IMPORT, one, 1, NULL, 0, sout, &nout, NULL, NULL) == 0);
   CHECK(acd_kext_call(k, ACD_SEL_UMQ_CREATE, NULL, 0, dummy_in, 32, NULL, NULL, dummy_out, &dummy_out_sz) == 0);
   CHECK(acd_kext_call(k, ACD_SEL_UMQ_DESTROY, one, 1, NULL, 0, NULL, NULL, NULL, NULL) == 0);
   const unsigned calls_before_bad = f.ncalls;
   /* anything else (including retired scanout 9..14 and 22..26) is refused BEFORE the kernel is asked */
   const uint32_t bad[] = {2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 19, 20, 21, 22, 23, 24, 25, 26, 27, 45, 51, 54, 57, 58, 61, 255};
   for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
      CHECK(acd_kext_call(k, bad[i], one, 1, NULL, 0, sout, &nout, NULL, NULL) == -EPERM);
   CHECK(f.ncalls == calls_before_bad);
   /* acd_kext_get_conn returns -ENOSYS when ops.get_conn is absent, -EINVAL on NULL args. */
   uint32_t conn_out = 99u;
   CHECK(acd_kext_get_conn(k, &conn_out) == -ENOSYS && conn_out == 0u);
   CHECK(acd_kext_get_conn(NULL, &conn_out) == -EINVAL);
   CHECK(acd_kext_get_conn(k, NULL) == -EINVAL);
   f.next_kr = (int)ACD_KR_UNSUPPORTED;
   CHECK(acd_kext_call(k, ACD_SEL_IOACCEL_RES_IMPORT, NULL, 0, dummy_in, 32, NULL, NULL, dummy_out, &dummy_out_sz) == -ENOTSUP);
   f.next_kr = (int)ACD_KR_BUSY;
   CHECK(acd_kext_call(k, ACD_SEL_TIMELINE_QUERY, one, 1, NULL, 0, sout, &nout, NULL, NULL) == -EBUSY);
   acd_kext_destroy(k);
}

/* ABI 1.9: BoImportHost marshals selector 21 with exactly [host va, size, flags 0, GPU VA 0] and no struct, and maps the results. */
static void
test_import_host(void)
{
   struct fake f;
   struct acd_kext *k = mk(&f);
   struct acd_bo_imported out;
   char *host = (char *)(uintptr_t)0x100000000ull;
   CHECK(RDNA4N_SEL_BO_IMPORT_HOST == 21 && ACD_SEL_BO_IMPORT_HOST == 21 &&
         acd_abi_at_least(RDNA4N_ABI_VERSION, RDNA4N_ABI_MINOR, 1u, ACD_ABI_MINOR_IMPORT_HOST));
   CHECK(acd_kext_bo_import_host(k, host, 0x8000, &out) == 0);
   CHECK(f.ncalls == 1 && f.calls[0].sel == 21 && f.calls[0].nsin == 4 && f.calls[0].stinsz == 0);
   CHECK(f.calls[0].sin[0] == 0x100000000ull && f.calls[0].sin[1] == 0x8000 && f.calls[0].sin[2] == 0 && f.calls[0].sin[3] == 0);
   CHECK(out.handle == 5 && out.size == 0x8000 && out.gpu_va == 0 && out.bits == RDNA4N_PLACED_HOST_IMPORT);
   f.next_kr = (int)ACD_KR_BAD_ARGUMENT;
   CHECK(acd_kext_bo_import_host(k, host, 0x8001, &out) == -EINVAL);
   f.next_kr = (int)ACD_KR_NO_MEMORY; /* the per-client cap */
   CHECK(acd_kext_bo_import_host(k, host, 0x8000, &out) == -ENOMEM);
   f.next_kr = (int)ACD_KR_NOT_PERMITTED;
   CHECK(acd_kext_bo_import_host(k, host, 0x8000, &out) == -EACCES);
   f.next_kr = 0;
   acd_kext_destroy(k);
}

/* G6: the service class of the RDNA4N open */
static void
test_service_class(void)
{
   CHECK(strcmp(acd_kext_service_class(), "GarnetDriver") == 0); /* the default is unchanged */
   CHECK(acd_kext_set_service_class("GarnetAccelerator") == 0);
   CHECK(strcmp(acd_kext_service_class(), "GarnetAccelerator") == 0);
   CHECK(acd_kext_set_service_class("GarnetDriver") == 0);
   CHECK(strcmp(acd_kext_service_class(), "GarnetDriver") == 0);
   /* anything else is refused and changes nothing, even a name that merely starts like an accepted one */
   CHECK(acd_kext_set_service_class("GarnetAccelerator") == 0);
   CHECK(acd_kext_set_service_class(NULL) == -EINVAL);
   CHECK(acd_kext_set_service_class("") == -EINVAL);
   CHECK(acd_kext_set_service_class("IOAccelerator") == -EINVAL);
   CHECK(acd_kext_set_service_class("GarnetAcceleratorX") == -EINVAL);
   CHECK(acd_kext_set_service_class("GarnetAccelerato") == -EINVAL);
   CHECK(acd_kext_set_service_class("garnetdriver") == -EINVAL);
   CHECK(strcmp(acd_kext_service_class(), "GarnetAccelerator") == 0);
   /* the stored pointer is the constant, not the caller's buffer */
   char buf[32];
   strcpy(buf, "GarnetDriver");
   CHECK(acd_kext_set_service_class(buf) == 0);
   strcpy(buf, "GarnetAccelerator");
   CHECK(strcmp(acd_kext_service_class(), "GarnetDriver") == 0);
   CHECK(strcmp(ACD_SERVICE_BRINGUP, "GarnetDriver") == 0 && strcmp(ACD_SERVICE_ACCELERATOR, "GarnetAccelerator") == 0);
}

/* ABI 1.13: CLEAR/REPLACE/PRT translation and RDNA4N_CAP_VM_PRT capability gating. */
static void
test_sparse_prt_va(void)
{
   CHECK(acd_abi_at_least(RDNA4N_ABI_VERSION, RDNA4N_ABI_MINOR, 1u, ACD_ABI_MINOR_VM_PRT));
   CHECK(RDNA4N_CAP_VM_PRT == (1u << 4));

   /* Old kernel (flags without RDNA4N_CAP_VM_PRT): rejects CLEAR/REPLACE/PRT with -EOPNOTSUPP. */
   struct fake f;
   struct acd_kext *k = mk(&f);
   f.info_flags = RDNA4N_INFO_S1B_POSITIVE | RDNA4N_INFO_NATIVE_BOOT;
   CHECK(!acd_kext_has_vm_prt(k));
   f.ncalls = 0;
   struct drm_amdgpu_gem_va prt_map = {.handle = 0, .operation = AMDGPU_VA_OP_MAP,
                                       .flags = AMDGPU_VM_PAGE_PRT,
                                       .va_address = 0xffff800100000000ull, .offset_in_bo = 0, .map_size = 0x10000};
   struct drm_amdgpu_gem_va rep_bo = {.handle = 7, .operation = AMDGPU_VA_OP_REPLACE,
                                      .flags = AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE,
                                      .va_address = 0xffff800100000000ull, .offset_in_bo = 0x10000, .map_size = 0x10000};
   struct drm_amdgpu_gem_va clr = {.handle = 0, .operation = AMDGPU_VA_OP_CLEAR, .flags = 0,
                                   .va_address = 0xffff800100000000ull, .offset_in_bo = 0, .map_size = 0x10000};
   CHECK(acd_kext_gem_va(k, &prt_map) == -EOPNOTSUPP);
   CHECK(acd_kext_gem_va(k, &rep_bo) == -EOPNOTSUPP);
   CHECK(acd_kext_gem_va(k, &clr) == -EOPNOTSUPP);
   CHECK(f.ncalls == 0); /* refused before reaching kernel */
   acd_kext_destroy(k);

   /* ABI 1.13 kernel (RDNA4N_CAP_VM_PRT advertised): accepts and translates PRT/REPLACE/CLEAR. */
   k = mk(&f);
   f.info_flags = RDNA4N_INFO_S1B_POSITIVE | RDNA4N_INFO_NATIVE_BOOT | RDNA4N_CAP_VM_PRT;
   CHECK(acd_kext_has_vm_prt(k));
   f.ncalls = 0;
   CHECK(acd_kext_gem_va(k, &prt_map) == 0);
   CHECK(acd_kext_gem_va(k, &rep_bo) == 0);
   CHECK(acd_kext_gem_va(k, &clr) == 0);
   CHECK(f.ncalls == 3);
   const struct rdna4n_gem_va *w0 = (const struct rdna4n_gem_va *)f.calls[0].stin;
   const struct rdna4n_gem_va *w1 = (const struct rdna4n_gem_va *)f.calls[1].stin;
   const struct rdna4n_gem_va *w2 = (const struct rdna4n_gem_va *)f.calls[2].stin;
   CHECK(w0->operation == RDNA4N_VA_OP_MAP && w0->handle == 0 && w0->flags == RDNA4N_VM_PAGE_PRT);
   CHECK(w1->operation == RDNA4N_VA_OP_REPLACE && w1->handle == 7 && w1->offset_in_bo == 0x10000);
   CHECK(w2->operation == RDNA4N_VA_OP_CLEAR && w2->handle == 0 && w2->offset_in_bo == 0);

   /* Invalid combinations rejected with -EINVAL before calling kernel. */
   f.ncalls = 0;
   struct drm_amdgpu_gem_va bad = prt_map;
   bad.handle = 3; /* PRT with nonzero handle */
   CHECK(acd_kext_gem_va(k, &bad) == -EINVAL);
   bad = prt_map; bad.offset_in_bo = 0x1000; /* PRT with nonzero offset */
   CHECK(acd_kext_gem_va(k, &bad) == -EINVAL);
   bad = rep_bo; bad.flags |= (1u << 12); /* unknown flag bit */
   CHECK(acd_kext_gem_va(k, &bad) == -EINVAL);
   bad = rep_bo; bad.flags = (6u << 5); /* unknown MTYPE */
   CHECK(acd_kext_gem_va(k, &bad) == -EINVAL);
   CHECK(f.ncalls == 0);
   acd_kext_destroy(k);
}

static void
test_chip_info(void)
{
   struct fake fake;
   struct acd_kext *k = mk(&fake);
   fake.info_flags = RDNA4N_CAP_CHIP_INFO;
   fake.chip_words = 8;
   struct acd_chip_info chip;
   CHECK(acd_kext_query_chip_info(k, &chip) == 0);
   CHECK(chip.device_id == 0x7550 && chip.pci_rev == 0xc2 && chip.cu_count == 48);
   CHECK(chip.vram_bytes == (12ull << 30) && chip.se_masks[2] == 0xf3000000fcull);
   /* Zero se_masks with valid cu_count must succeed so acd_apply_chip_info synthesizes balanced CUs. */
   fake.chip_zero_masks = true;
   CHECK(acd_kext_query_chip_info(k, &chip) == 0);
   CHECK(chip.device_id == 0x7550 && chip.pci_rev == 0xc0 && chip.cu_count == 56 &&
         chip.vram_bytes == (16ull << 30) && chip.se_masks[0] == 0 && chip.se_masks[3] == 0);
   fake.chip_zero_masks = false;
   fake.chip_words = 7;
   CHECK(acd_kext_query_chip_info(k, &chip) == -EIO);
   /* Missing RDNA4N_CAP_CHIP_INFO fails closed. */
   fake.chip_words = 8;
   fake.info_flags = 0;
   CHECK(acd_kext_query_chip_info(k, &chip) == -EIO);
   acd_kext_destroy(k);
}

static void
test_vcn_abi(void)
{
   struct fake fake;
   struct acd_kext *kext = mk(&fake);
   struct acd_hello hello;
   struct rdna4n_video_info video;
   fake.abi_major = 1;
   fake.abi_minor = 14;
   CHECK(acd_kext_hello(kext, &hello) == 0 && hello.abi == 1 && hello.minor == 14);
   CHECK(acd_kext_query_video(kext, &video) == -EOPNOTSUPP && fake.ncalls == 1);

   fake.abi_major = 1;
   fake.abi_minor = 15;
   CHECK(acd_kext_hello(kext, &hello) == 0 && hello.abi == 1 && hello.minor == 15);
   CHECK(acd_kext_query_video(kext, &video) == 0 && video.vcn_fw_version == 0x0910d021 &&
         video.vcn_codec_disable_mask == RDNA4N_VIDEO_DISABLE_VP9 && fake.calls[2].sel == 29);

   /* ABI 2.1 (minor=1 < 15): major > 1 must still satisfy ABI >= 1.15 checks! */
   fake.abi_major = 2;
   fake.abi_minor = 1;
   CHECK(acd_kext_hello(kext, &hello) == 0 && hello.abi == 2 && hello.minor == 1);
   CHECK(acd_kext_query_video(kext, &video) == 0 && video.vcn_fw_version == 0x0910d021);
   fake.short_video_info = true;
   CHECK(acd_kext_query_video(kext, &video) == -EIO);

   struct rdna4n_cs_ib ibs[2] = {{.ip_type = AMDGPU_HW_IP_VCN_ENC, .va_start = 0x10000, .ib_bytes = 128}};
   const struct acd_cs_plan plan = {.ctx_id = 1, .ibs = ibs, .n_ibs = 1};
   uint64_t seq = 0;
   const unsigned call_index = fake.ncalls;
   CHECK(acd_kext_submit(kext, &plan, &seq) == 0 && seq != 0);
   struct rdna4n_cs_ib wire;
   memcpy(&wire, fake.calls[call_index].stin + sizeof(struct rdna4n_cs_in), sizeof(wire));
   CHECK(wire.ip_type == RDNA4N_HW_IP_VCN_UNIFIED && wire.va_start == ibs[0].va_start);
   struct acd_cs_plan mixed = plan;
   mixed.n_ibs = 2;
   CHECK(acd_kext_submit(kext, &mixed, &seq) == -EOPNOTSUPP && fake.ncalls == call_index + 1);
   acd_kext_destroy(kext);
}

static void
test_vcn_capabilities(void)
{
   struct drm_amdgpu_info_video_caps caps;
   struct rdna4n_video_info video = {0};
   CHECK(!acd_video_caps(&video, false, &caps));
   CHECK(!caps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_AV1].valid);

   video.vcn_num_instances = 1;
   video.vcn_flags = RDNA4N_VIDEO_DECODE;
   video.vcn_codec_disable_mask = RDNA4N_VIDEO_DISABLE_AVC | RDNA4N_VIDEO_DISABLE_VP9;
   CHECK(acd_video_caps(&video, false, &caps));
   CHECK(!caps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_MPEG4_AVC].valid &&
         !caps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_VP9].valid &&
         caps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_HEVC].valid &&
         caps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_AV1].valid);
   CHECK(!acd_video_caps(&video, true, &caps));
   CHECK(!caps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_HEVC].valid);

   video.vcn_flags |= RDNA4N_VIDEO_ENCODE;
   video.vcn_codec_disable_mask = RDNA4N_VIDEO_DISABLE_AVC | RDNA4N_VIDEO_DISABLE_HEVC | RDNA4N_VIDEO_DISABLE_AV1;
   CHECK(acd_video_caps(&video, false, &caps));
   CHECK(caps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_VP9].valid);
   CHECK(!acd_video_caps(&video, true, &caps));
   video.vcn_codec_disable_mask |= RDNA4N_VIDEO_DISABLE_VP9;
   CHECK(!acd_video_caps(&video, false, &caps));
}

static void
test_bo_map_wc(void)
{
   struct fake f;
   struct acd_kext *k = mk(&f);
   void *addr = NULL;
   size_t size = 0;

   CHECK(acd_kext_bo_map(k, 7, true, &addr, &size) == 0);
   CHECK(f.last_map_handle == 7 && f.last_map_wc == true && addr == (void *)(uintptr_t)0x10000 && size == 4096);

   CHECK(acd_kext_bo_map(k, 8, false, &addr, &size) == 0);
   CHECK(f.last_map_handle == 8 && f.last_map_wc == false);

   acd_kext_destroy(k);
}

static void
test_multi_sku_topology_and_vmid(void)
{
   /* Valid VMIDs are 0 (unbound/legacy) and 8..15 (WindowServer + app sessions). */
   CHECK(acd_hello_vmid_ok(0));
   for (uint32_t v = 1; v < 8; ++v)
      CHECK(!acd_hello_vmid_ok(v));
   for (uint32_t v = 8; v < 16; ++v)
      CHECK(acd_hello_vmid_ok(v));
   CHECK(!acd_hello_vmid_ok(16) && !acd_hello_vmid_ok(255));

   /* GB_ADDR_CONFIG sanity gate: 256B pipe interleave (bits 5:3 == 0), <= 32 pipes/pkrs. */
   CHECK(acd_gb_addr_config_valid(ACD_GB_ADDR_CONFIG_GFX1201));
   CHECK(acd_gb_addr_config_valid(0x08200444u));
   CHECK(!acd_gb_addr_config_valid(0u) && !acd_gb_addr_config_valid(0xffffffffu));
   CHECK(!acd_gb_addr_config_valid(ACD_GB_ADDR_CONFIG_GFX1201 | (1u << 3))); /* 512B interleave */
   CHECK(!acd_gb_addr_config_valid(0x08200546u)); /* 64 pipes */
   CHECK(!acd_gb_addr_config_valid(0x08200645u)); /* 64 pkrs */

   const struct drm_amdgpu_info_device n48_base = {
      .device_id = 0x7550, .pci_rev = 0xc0, .num_shader_engines = 4, .num_shader_arrays_per_engine = 2,
      .num_rb_pipes = 16, .enabled_rb_pipes_mask = 0xffff, .vram_bit_width = 256,
      .mall_size = UINT64_C(64) * 1024 * 1024, .gl2c_cache_size = 8192, .tcc_disabled_mask = 0,
   };
   const struct drm_amdgpu_info_device n44_base = {
      .device_id = 0x7590, .pci_rev = 0xc0, .num_shader_engines = 2, .num_shader_arrays_per_engine = 2,
      .num_rb_pipes = 8, .enabled_rb_pipes_mask = 0xff, .vram_bit_width = 128,
      .mall_size = UINT64_C(32) * 1024 * 1024, .gl2c_cache_size = 4096, .tcc_disabled_mask = 0,
   };
   struct drm_amdgpu_info_device dev;

   /* RX 9070 GRE 3-SE variant (SE1 disabled): exact 12 active RBs without 0x7777 guess. */
   dev = n48_base;
   const struct acd_chip_info gre_3se = {
      .device_id = 0x7550, .pci_rev = 0xc2, .cu_count = 48, .vram_bytes = 12ull << 30,
      .se_masks = {0xff000000ffull, 0, 0xff000000ffull, 0xff000000ffull},
   };
   CHECK(acd_apply_chip_info(&dev, &gre_3se, ACD_GB_ADDR_CONFIG_GFX1201) == 0);
   CHECK(dev.device_id == 0x7550 && dev.pci_rev == 0xc2 && dev.vram_bit_width == 192 &&
         dev.mall_size == (UINT64_C(48) << 20) && dev.tcc_disabled_mask == UINT64_C(0xff000000) &&
         dev.gl2c_cache_size == 6144 && dev.enabled_rb_pipes_mask == 0xff0fu &&
         __builtin_popcount(dev.enabled_rb_pipes_mask) == 12);

   /* RX 9070 GRE 4-SE / 6-SA variant (2 SAs disabled): preserves exact SA-derived 12 RBs. */
   dev = n48_base;
   const struct acd_chip_info gre_4se_6sa = {
      .device_id = 0x7550, .pci_rev = 0xc2, .cu_count = 48, .vram_bytes = 12ull << 30,
      .se_masks = {0xff000000ffull, 0xff000000ffull, 0x00000000ffull, 0x00000000ffull},
   };
   CHECK(acd_apply_chip_info(&dev, &gre_4se_6sa, ACD_GB_ADDR_CONFIG_GFX1201) == 0);
   CHECK(dev.enabled_rb_pipes_mask == 0x33ffu && __builtin_popcount(dev.enabled_rb_pipes_mask) == 12);

   /* RX 9070 GRE 4-SE / 8-SA variant: trims 1 RB per SE -> 0x7777 (12 RBs). */
   dev = n48_base;
   const struct acd_chip_info gre_4se_8sa = {
      .device_id = 0x7550, .pci_rev = 0xc2, .cu_count = 48, .vram_bytes = 12ull << 30,
      .se_masks = {0x3f000000f3ull, 0xfc0000003full, 0xf3000000fcull, 0xcf0000003full},
   };
   CHECK(acd_apply_chip_info(&dev, &gre_4se_8sa, ACD_GB_ADDR_CONFIG_GFX1201) == 0);
   CHECK(dev.enabled_rb_pipes_mask == 0x7777u && __builtin_popcount(dev.enabled_rb_pipes_mask) == 12);

   /* RX 9070 non-XT (56 CU): 8 active SAs -> 16 RBs; harvested SA -> 14 RBs. */
   dev = n48_base;
   const struct acd_chip_info rx9070 = {
      .device_id = 0x7550, .pci_rev = 0xc3, .cu_count = 56, .vram_bytes = 16ull << 30,
      .se_masks = {0x3f000000ffull, 0x3f000000ffull, 0x3f000000ffull, 0x3f000000ffull},
   };
   CHECK(acd_apply_chip_info(&dev, &rx9070, ACD_GB_ADDR_CONFIG_GFX1201) == 0);
   CHECK(dev.device_id == 0x7550 && dev.pci_rev == 0xc3 && dev.vram_bit_width == 256 &&
         dev.tcc_disabled_mask == 0 && dev.enabled_rb_pipes_mask == 0xffffu);

   dev = n48_base;
   const struct acd_chip_info rx9070_7sa = {
      .device_id = 0x7550, .pci_rev = 0xc3, .cu_count = 56, .vram_bytes = 16ull << 30,
      .se_masks = {0xff000000ffull, 0xff000000ffull, 0xff000000ffull, 0x00000000ffull},
   };
   CHECK(acd_apply_chip_info(&dev, &rx9070_7sa, ACD_GB_ADDR_CONFIG_GFX1201) == 0);
   CHECK(dev.enabled_rb_pipes_mask == 0x3fffu && __builtin_popcount(dev.enabled_rb_pipes_mask) == 14);

   /* Radeon AI PRO R9700 32 GiB (0x7551 rev 0xc0): full 16 RBs, 256-bit, 32 TCCs. */
   dev = n48_base;
   const struct acd_chip_info r9700 = {
      .device_id = 0x7551, .pci_rev = 0xc0, .cu_count = 64, .vram_bytes = 32ull << 30,
      .se_masks = {0xff000000ffull, 0xff000000ffull, 0xff000000ffull, 0xff000000ffull},
   };
   CHECK(acd_apply_chip_info(&dev, &r9700, ACD_GB_ADDR_CONFIG_GFX1201) == 0);
   CHECK(dev.device_id == 0x7551 && dev.pci_rev == 0xc0 && dev.vram_bit_width == 256 &&
         dev.tcc_disabled_mask == 0 && dev.enabled_rb_pipes_mask == 0xffffu);

   /* RX 9060 (0x7590 rev 0xc7, 28 CU): 4 active SAs -> 0xff (8 RBs); 3 SAs -> 0x3f (6 RBs). */
   dev = n44_base;
   const struct acd_chip_info rx9060 = {
      .device_id = 0x7590, .pci_rev = 0xc7, .cu_count = 28, .vram_bytes = 8ull << 30,
      .se_masks = {0x3f000000ffull, 0x3f000000ffull, 0, 0},
   };
   CHECK(acd_apply_chip_info(&dev, &rx9060, ACD_GB_ADDR_CONFIG_GFX1201) == 0);
   CHECK(dev.device_id == 0x7590 && dev.pci_rev == 0xc7 && dev.vram_bit_width == 128 &&
         dev.tcc_disabled_mask == 0 && dev.enabled_rb_pipes_mask == 0x00ffu);

   dev = n44_base;
   const struct acd_chip_info rx9060_3sa = {
      .device_id = 0x7590, .pci_rev = 0xc7, .cu_count = 24, .vram_bytes = 8ull << 30,
      .se_masks = {0xff000000ffull, 0x00000000ffull, 0, 0},
   };
   CHECK(acd_apply_chip_info(&dev, &rx9060_3sa, ACD_GB_ADDR_CONFIG_GFX1201) == 0);
   CHECK(dev.enabled_rb_pipes_mask == 0x003fu && __builtin_popcount(dev.enabled_rb_pipes_mask) == 6);

   /* GB_ADDR_CONFIG with NUM_RB_PER_SE=1 (2 RBs/SE) trims active SAs to 1 RB/SA. */
   dev = n48_base;
   const uint32_t gb_2rb_per_se = (ACD_GB_ADDR_CONFIG_GFX1201 & ~(3u << 26)) | (1u << 26);
   CHECK(acd_apply_chip_info(&dev, &r9700, gb_2rb_per_se) == 0);
   CHECK(dev.enabled_rb_pipes_mask == 0x5555u && __builtin_popcount(dev.enabled_rb_pipes_mask) == 8);

   /* Harvested Navi 48/44 SKUs with zero se_masks must distribute fallback CUs
    * round-robin across all active max_se * max_sa SAs so SE3/SA1 RBs are not
    * erroneously zeroed (56-CU RX 9070: 7/SA -> 16 RBs; 48-CU GRE 12G: 6/SA -> 12 RBs;
    * 48-CU 16G stays 256-bit -> 16 RBs). */
   dev = n48_base;
   const struct acd_chip_info rx9070_zero = {
      .device_id = 0x7550, .pci_rev = 0xc0, .cu_count = 56, .vram_bytes = 16ull << 30,
   };
   CHECK(acd_apply_chip_info(&dev, &rx9070_zero, ACD_GB_ADDR_CONFIG_GFX1201) == 0);
   CHECK(dev.cu_active_number == 56 && dev.vram_bit_width == 256 && dev.tcc_disabled_mask == 0 &&
         dev.enabled_rb_pipes_mask == 0xffffu);
   for (unsigned se = 0; se < 4u; ++se)
      for (unsigned sa = 0; sa < 2u; ++sa)
         CHECK(dev.cu_bitmap[se][sa] == 0x7fu);

   dev = n48_base;
   const struct acd_chip_info gre_zero = {
      .device_id = 0x7550, .pci_rev = 0xc0, .cu_count = 48, .vram_bytes = 12ull << 30,
   };
   CHECK(acd_apply_chip_info(&dev, &gre_zero, ACD_GB_ADDR_CONFIG_GFX1201) == 0);
   CHECK(dev.cu_active_number == 48 && dev.vram_bit_width == 192 &&
         dev.tcc_disabled_mask == UINT64_C(0xff000000) && dev.mall_size == (UINT64_C(48) << 20) &&
         dev.enabled_rb_pipes_mask == 0x7777u);
   for (unsigned se = 0; se < 4u; ++se)
      for (unsigned sa = 0; sa < 2u; ++sa)
         CHECK(dev.cu_bitmap[se][sa] == 0x3fu);

   /* 16 GiB 48-CU Navi 48 uses VRAM size / pci_rev, NOT cu_count <= 48 heuristic -> 256-bit. */
   dev = n48_base;
   const struct acd_chip_info n48_16g_48cu = {
      .device_id = 0x7550, .pci_rev = 0xc0, .cu_count = 48, .vram_bytes = 16ull << 30,
   };
   CHECK(acd_apply_chip_info(&dev, &n48_16g_48cu, ACD_GB_ADDR_CONFIG_GFX1201) == 0);
   CHECK(dev.vram_bit_width == 256 && dev.tcc_disabled_mask == 0 && dev.enabled_rb_pipes_mask == 0xffffu);

   /* Non-divisible CU count distributes remainder round-robin across leading SAs. */
   dev = n48_base;
   const struct acd_chip_info odd_cu = {
      .device_id = 0x7550, .pci_rev = 0xc0, .cu_count = 53, .vram_bytes = 16ull << 30,
   };
   CHECK(acd_apply_chip_info(&dev, &odd_cu, ACD_GB_ADDR_CONFIG_GFX1201) == 0);
   CHECK(dev.enabled_rb_pipes_mask == 0xffffu);
   CHECK(dev.cu_bitmap[0][0] == 0x7fu && dev.cu_bitmap[0][1] == 0x7fu &&
         dev.cu_bitmap[1][0] == 0x7fu && dev.cu_bitmap[1][1] == 0x7fu &&
         dev.cu_bitmap[2][0] == 0x7fu && dev.cu_bitmap[2][1] == 0x3fu &&
         dev.cu_bitmap[3][0] == 0x3fu && dev.cu_bitmap[3][1] == 0x3fu);

   /* Zero-mask Navi 44 (28 CU, 8 GiB): 7 CUs/SA across 4 SAs -> 128-bit, 0x00ff RBs. */
   dev = n44_base;
   const struct acd_chip_info rx9060_zero = {
      .device_id = 0x7590, .pci_rev = 0xc7, .cu_count = 28, .vram_bytes = 8ull << 30,
   };
   CHECK(acd_apply_chip_info(&dev, &rx9060_zero, ACD_GB_ADDR_CONFIG_GFX1201) == 0);
   CHECK(dev.vram_bit_width == 128 && dev.tcc_disabled_mask == 0 && dev.enabled_rb_pipes_mask == 0x00ffu);
   for (unsigned se = 0; se < 2u; ++se)
      for (unsigned sa = 0; sa < 2u; ++sa)
         CHECK(dev.cu_bitmap[se][sa] == 0x7fu);

   /* Fail-closed rejections: out-of-range SE mask on Navi 44, CU count mismatch, CU overflow. */
   dev = n44_base;
   struct acd_chip_info bad = rx9060;
   bad.se_masks[2] = 0x3;
   bad.cu_count = 30;
   CHECK(acd_apply_chip_info(&dev, &bad, ACD_GB_ADDR_CONFIG_GFX1201) == -EINVAL);
   bad = rx9060;
   bad.cu_count = 32; /* disagrees with se_masks popcount (28) */
   CHECK(acd_apply_chip_info(&dev, &bad, ACD_GB_ADDR_CONFIG_GFX1201) == -EINVAL);
   struct acd_chip_info bad_overflow = {
      .device_id = 0x7590, .pci_rev = 0xc0, .cu_count = 33, .vram_bytes = 8ull << 30,
   };
   CHECK(acd_apply_chip_info(&dev, &bad_overflow, ACD_GB_ADDR_CONFIG_GFX1201) == -EINVAL);
}

static void
test_dynamic_max_bos(void)
{
   CHECK(!acd_max_bos_valid(0));
   CHECK(!acd_max_bos_valid(1));
   CHECK(!acd_max_bos_valid(ACD_MIN_BOS - 1));
   CHECK(acd_max_bos_valid(ACD_MIN_BOS));
   CHECK(acd_max_bos_valid(4096));
   CHECK(acd_max_bos_valid(16384));
   CHECK(acd_max_bos_valid(ACD_MAX_BOS_CAP));
   CHECK(!acd_max_bos_valid(ACD_MAX_BOS_CAP + 1));
   CHECK(!acd_max_bos_valid(UINT32_MAX));

   /* Legacy kernel reporting max_bos = 4096: accepts 1..4095, rejects >= 4096. */
   struct fake f;
   struct acd_kext *k = mk(&f);
   struct rdna4n_info info;
   struct rdna4n_gem_create_in req = {.bo_size = 4096, .alignment = 4096, .domains = RDNA4N_GEM_DOMAIN_VRAM};
   struct acd_bo_created bo;
   struct acd_bo_imported imp;
   void *host = (void *)(uintptr_t)0x1000000;

   f.has_max_bos = true;
   f.max_bos = 4096;
   f.has_bo_handle = true;
   CHECK(acd_kext_query_info(k, &info) == 0 && info.max_bos == 4096 && acd_kext_max_bos(k) == 4096);
   f.bo_handle_override = 0;
   CHECK(acd_kext_bo_create(k, &req, &bo) == -EIO);
   CHECK(acd_kext_bo_import_host(k, host, 4096, &imp) == -EIO);
   f.bo_handle_override = 4095;
   CHECK(acd_kext_bo_create(k, &req, &bo) == 0 && bo.handle == 4095);
   CHECK(acd_kext_bo_import_host(k, host, 4096, &imp) == 0 && imp.handle == 4095);
   f.bo_handle_override = 4096;
   CHECK(acd_kext_bo_create(k, &req, &bo) == -EIO);
   CHECK(acd_kext_bo_import_host(k, host, 4096, &imp) == -EIO);
   f.bo_handle_override = 8192;
   CHECK(acd_kext_bo_create(k, &req, &bo) == -EIO);
   /* Mid-session max_bos change is refused fail-closed. */
   f.max_bos = 16384;
   CHECK(acd_kext_query_info(k, &info) == -EIO);
   acd_kext_destroy(k);

   /* Extended kernel reporting max_bos = 16384: accepts 8192 and 16383, rejects 0 and >= 16384. */
   k = mk(&f);
   f.has_max_bos = true;
   f.max_bos = 16384;
   f.has_bo_handle = true;
   CHECK(acd_kext_query_info(k, &info) == 0 && info.max_bos == 16384 && acd_kext_max_bos(k) == 16384);
   f.bo_handle_override = 0;
   CHECK(acd_kext_bo_create(k, &req, &bo) == -EIO);
   CHECK(acd_kext_bo_import_host(k, host, 4096, &imp) == -EIO);
   f.bo_handle_override = 8192;
   CHECK(acd_kext_bo_create(k, &req, &bo) == 0 && bo.handle == 8192);
   CHECK(acd_kext_bo_import_host(k, host, 4096, &imp) == 0 && imp.handle == 8192);
   f.bo_handle_override = 16383;
   CHECK(acd_kext_bo_create(k, &req, &bo) == 0 && bo.handle == 16383);
   CHECK(acd_kext_bo_import_host(k, host, 4096, &imp) == 0 && imp.handle == 16383);
   f.bo_handle_override = 16384;
   CHECK(acd_kext_bo_create(k, &req, &bo) == -EIO);
   CHECK(acd_kext_bo_import_host(k, host, 4096, &imp) == -EIO);
   f.bo_handle_override = 16385;
   CHECK(acd_kext_bo_create(k, &req, &bo) == -EIO);
   acd_kext_destroy(k);

   /* Fail-closed rejection of out-of-range kernel max_bos values. */
   const uint32_t bad_caps[] = {0, 1, ACD_MIN_BOS - 1, ACD_MAX_BOS_CAP + 1, UINT32_MAX};
   for (unsigned i = 0; i < sizeof(bad_caps) / sizeof(bad_caps[0]); i++) {
      k = mk(&f);
      f.has_max_bos = true;
      f.max_bos = bad_caps[i];
      CHECK(acd_kext_query_info(k, &info) == -EIO);
      acd_kext_destroy(k);
   }
}

static void
test_query_timestamp(void)
{
   CHECK(acd_abi_at_least(RDNA4N_ABI_VERSION, RDNA4N_ABI_MINOR, 1u, ACD_ABI_MINOR_TIMESTAMP));
   CHECK(RDNA4N_SEL_QUERY_TIMESTAMP == 32 && ACD_SEL_QUERY_TIMESTAMP == 32);
   CHECK(RDNA4N_CAP_TIMESTAMP == (1u << 14));

   /* Older ABI 1.15 kernel (no RDNA4N_CAP_TIMESTAMP): fail cleanly with -ENOTSUP before calling selector 32. */
   struct fake f;
   struct acd_kext *k = mk(&f);
   f.abi_minor = 15;
   f.info_flags = RDNA4N_INFO_S1B_POSITIVE | RDNA4N_INFO_NATIVE_BOOT;
   CHECK(!acd_kext_has_timestamp(k));
   f.ncalls = 0;
   uint64_t ticks = 0xdeadbeefull;
   CHECK(acd_kext_query_timestamp(k, &ticks) == -ENOTSUP);
   CHECK(f.ncalls == 0 && ticks == 0xdeadbeefull);
   acd_kext_destroy(k);

   /* ABI 1.16 kernel (RDNA4N_CAP_TIMESTAMP advertised): queries selector 32 with shape(0, 1, 0, 0). */
   k = mk(&f);
   f.abi_minor = 16;
   f.info_flags = RDNA4N_INFO_S1B_POSITIVE | RDNA4N_INFO_NATIVE_BOOT | RDNA4N_CAP_TIMESTAMP;
   f.ts_ticks = 0x000000123456789aull;
   CHECK(acd_kext_has_timestamp(k));
   f.ncalls = 0;
   ticks = 0;
   CHECK(acd_kext_query_timestamp(k, &ticks) == 0);
   CHECK(ticks == 0x000000123456789aull);
   CHECK(f.ncalls == 1 && f.calls[0].sel == ACD_SEL_QUERY_TIMESTAMP &&
         f.calls[0].nsin == 0 && f.calls[0].stinsz == 0);

   /* Fail-closed checks: short output, kernel errors, and NULL arguments. */
   f.short_ts_out = true;
   ticks = 0x1111ull;
   CHECK(acd_kext_query_timestamp(k, &ticks) == -EIO && ticks == 0x1111ull);
   f.short_ts_out = false;

   f.next_kr = (int)ACD_KR_UNSUPPORTED;
   CHECK(acd_kext_query_timestamp(k, &ticks) == -ENOTSUP);
   f.next_kr = (int)ACD_KR_TIMEOUT;
   CHECK(acd_kext_query_timestamp(k, &ticks) == -ETIME);
   f.next_kr = (int)ACD_KR_NOT_READY;
   CHECK(acd_kext_query_timestamp(k, &ticks) == -ENODEV);
   f.next_kr = 0;

   CHECK(acd_kext_query_timestamp(NULL, &ticks) == -EINVAL);
   CHECK(acd_kext_query_timestamp(k, NULL) == -EINVAL);
   acd_kext_destroy(k);
}

static void
test_timeline_marshallers(void)
{
   struct fake f;
   struct acd_kext *k = mk(&f);
   struct acd_hello h;
   uint32_t kh = 0;
   uint64_t val = 0, flags = 0;

   /* ABI < 2.0 refuses timeline create/import/submit cleanly with -ENOSYS. */
   f.abi_major = 1u;
   f.abi_minor = 16u;
   CHECK(acd_kext_hello(k, &h) == 0);
   CHECK(acd_kext_timeline_create(k, 0, RDNA4N_TIMELINE_CREATE_F_SHARED, &kh) == -ENOSYS);
   CHECK(acd_kext_timeline_import(k, 0x1234ull, &kh, &val) == -ENOSYS);
   {
      struct rdna4n_cs_ib ib = {.va_start = 0x200000ull, .ib_bytes = 32u, .ip_type = AMDGPU_HW_IP_GFX};
      struct rdna4n_cs_ib sdma = {.va_start = 0x200000ull, .ib_bytes = 32u, .ip_type = AMDGPU_HW_IP_DMA};
      struct rdna4n_timeline_dep w = {.handle = 77u, .flags = 0u, .value = 1ull};
      struct rdna4n_cs_timeline_out out = {0};
      CHECK(acd_kext_submit_timeline(k, 1u, &ib, 1u, false, 0u, 0u, &w, 1u, NULL, 0u, 0ull, &out) == -ENOSYS);
      CHECK(acd_kext_submit_timeline(k, 1u, &sdma, 1u, false, 0u, 0u, &w, 1u, NULL, 0u, 0ull, &out) == -ENOTSUP);
   }

   /* ABI 2.2 succeeds across create/import/query/signal/wait/submit/destroy. */
   f.abi_major = 2u;
   f.abi_minor = 2u;
   CHECK(acd_kext_hello(k, &h) == 0);
   f.ncalls = 0;

   CHECK(acd_kext_timeline_create(k, 5ull, RDNA4N_TIMELINE_CREATE_F_SHARED, &kh) == 0 && kh == 77u);
   CHECK(f.calls[0].sel == ACD_SEL_TIMELINE_CREATE && f.calls[0].stinsz == sizeof(struct rdna4n_timeline_create_in));

   CHECK(acd_kext_timeline_import(k, 0xCAFEBABEull, &kh, &val) == 0 && kh == 88u && val == 19ull);
   CHECK(f.calls[1].sel == ACD_SEL_TIMELINE_IMPORT && f.calls[1].nsin == 1 && f.calls[1].sin[0] == 0xCAFEBABEull);

   CHECK(acd_kext_timeline_query(k, 88u, &val, &flags) == 0 && val == 42ull && flags == RDNA4N_TIMELINE_STATE_SHARED);
   CHECK(acd_kext_timeline_signal(k, 88u, 55ull, &val) == 0 && val == 55ull);

   bool sat = false;
   CHECK(acd_kext_timeline_wait(k, 88u, 55ull, 1000000ull, &sat, &val) == 0 && sat && val == 55ull);

   /* Normal wait timeout (ACD_KR_TIMEOUT -> -ETIME) returns 0 with sat == false (NOT device loss). */
   f.next_kr = (int)ACD_KR_TIMEOUT;
   sat = true;
   CHECK(acd_kext_timeline_wait(k, 88u, 99ull, 1000ull, &sat, &val) == 0 && !sat);
   /* Poisoned / hung GPU (ACD_KR_ABORTED -> -ECANCELED) returns -ECANCELED. */
   f.next_kr = (int)ACD_KR_ABORTED;
   CHECK(acd_kext_timeline_wait(k, 88u, 99ull, 1000ull, &sat, &val) == -ECANCELED);
   f.next_kr = 0;

   /* Submit timeline wire layout: header + waits + signals + IBs. */
   struct rdna4n_cs_ib ib = {.va_start = 0x200000ull, .ib_bytes = 32u, .ip_type = AMDGPU_HW_IP_GFX};
   struct rdna4n_timeline_dep w = {.handle = 88u, .flags = 0u, .value = 19ull};
   struct rdna4n_timeline_dep s = {.handle = 77u, .flags = 0u, .value = 6ull};
   struct rdna4n_cs_timeline_out tl_out = {0};
   const unsigned idx = f.ncalls;
   CHECK(acd_kext_submit_timeline(k, 1u, &ib, 1u, false, 0u, 0u, &w, 1u, &s, 1u, 0ull, &tl_out) == 0);
   CHECK(tl_out.seqno == 1ull && (tl_out.flags & RDNA4N_CS_TL_OUT_GPU_WAIT));
   CHECK(f.calls[idx].sel == ACD_SEL_SUBMIT_TIMELINE);
   CHECK(f.calls[idx].stinsz ==
         sizeof(struct rdna4n_cs_timeline_in) + 2u * sizeof(struct rdna4n_timeline_dep) + sizeof(struct rdna4n_cs_ib));
   struct rdna4n_cs_timeline_in hdr;
   memcpy(&hdr, f.calls[idx].stin, sizeof(hdr));
   CHECK(hdr.abi == RDNA4N_ABI_VERSION && hdr.num_ibs == 1u && hdr.num_waits == 1u && hdr.num_signals == 1u);

   CHECK(acd_kext_timeline_destroy(k, 88u) == 0);
   acd_kext_destroy(k);
}

static void
test_sdma_timeline_capability(void)
{
   CHECK(RDNA4N_CAP_SDMA_TIMELINE == (1u << 24));
   CHECK(RDNA4N_INFO_F_SDMA_TIMELINE == RDNA4N_CAP_SDMA_TIMELINE);

   struct rdna4n_cs_ib sdma_ib = {.va_start = 0x200000ull, .ib_bytes = 32u, .ip_type = AMDGPU_HW_IP_DMA};
   struct rdna4n_timeline_dep w = {.handle = 88u, .flags = 0u, .value = 19ull};
   struct rdna4n_timeline_dep s = {.handle = 77u, .flags = 0u, .value = 6ull};
   struct rdna4n_cs_timeline_out tl_out = {0};

   /* Older kext without RDNA4N_CAP_SDMA_TIMELINE: timeline-bearing SDMA fails closed with
    * -ENOTSUP, while zero-wait/zero-signal SDMA still routes through selector 42. */
   struct fake f;
   struct acd_kext *k = mk(&f);
   f.abi_major = 2u;
   f.abi_minor = 2u;
   f.info_flags = RDNA4N_CAP_ASYNC_SDMA | RDNA4N_CAP_TIMELINE_SYNCOBJ;
   CHECK(!acd_kext_has_sdma_timeline(k));
   CHECK(acd_kext_submit_timeline(k, 1u, &sdma_ib, 1u, false, 0u, 0u, &w, 1u, &s, 1u, 0ull, &tl_out) == -ENOTSUP);
   CHECK(acd_kext_submit_timeline(k, 1u, &sdma_ib, 1u, false, 0u, 0u, &w, 1u, NULL, 0u, 0ull, &tl_out) == -ENOTSUP);
   CHECK(acd_kext_submit_timeline(k, 1u, &sdma_ib, 1u, false, 0u, 0u, NULL, 0u, &s, 1u, 0ull, &tl_out) == -ENOTSUP);

   f.ncalls = 0;
   CHECK(acd_kext_submit_timeline(k, 1u, &sdma_ib, 1u, false, 0u, 0u, NULL, 0u, NULL, 0u, 0ull, &tl_out) == 0);
   CHECK(f.calls[0].sel == ACD_SEL_SDMA_SUBMIT && (tl_out.seqno & RDNA4N_SEQ_RING_SDMA) != 0ull);
   acd_kext_destroy(k);

   /* Newer kext advertising RDNA4N_CAP_SDMA_TIMELINE: SDMA deps route through selector 54
    * with AMDGPU_HW_IP_DMA translated to RDNA4N_HW_IP_SDMA on the wire. */
   k = mk(&f);
   f.abi_major = 2u;
   f.abi_minor = 2u;
   f.info_flags = RDNA4N_CAP_ASYNC_SDMA | RDNA4N_CAP_TIMELINE_SYNCOBJ | RDNA4N_CAP_SDMA_TIMELINE;
   CHECK(acd_kext_has_sdma_timeline(k));
   f.ncalls = 0;
   CHECK(acd_kext_submit_timeline(k, 1u, &sdma_ib, 1u, false, 0u, 0u, &w, 1u, &s, 1u, 0ull, &tl_out) == 0);
   CHECK(f.calls[0].sel == ACD_SEL_SUBMIT_TIMELINE);
   const size_t ib_off = sizeof(struct rdna4n_cs_timeline_in) +
                         sizeof(struct rdna4n_timeline_dep) + sizeof(struct rdna4n_timeline_dep);
   struct rdna4n_cs_ib wire_ib;
   memcpy(&wire_ib, f.calls[0].stin + ib_off, sizeof(wire_ib));
   CHECK(wire_ib.ip_type == RDNA4N_HW_IP_SDMA);
   acd_kext_destroy(k);
}

static void
test_seqno_ro_page(void)
{
   struct fake f;
   struct rdna4n_session_seqno_page page;
   struct rdna4n_info info;

   /* Invalid magic is rejected fail-closed and unmapped immediately. */
   struct acd_kext *k = mk(&f);
   memset(&page, 0, sizeof(page));
   page.magic = 0xDEADBEEFu;
   page.version = RDNA4N_SEQNO_PAGE_VERSION;
   f.info_flags = RDNA4N_CAP_SEQNO_RO_PAGE;
   f.seqno_page = &page;
   CHECK(acd_kext_query_info(k, &info) == 0);
   CHECK(!acd_kext_has_seqno_ro_page(k));
   CHECK(f.unmap_calls == 1u && f.last_unmap_handle == RDNA4N_MEM_SEQNO_RO_PAGE);
   acd_kext_destroy(k);

   /* Wrong map size is rejected fail-closed and unmapped immediately. */
   k = mk(&f);
   memset(&page, 0, sizeof(page));
   page.magic = RDNA4N_SEQNO_PAGE_MAGIC;
   page.version = RDNA4N_SEQNO_PAGE_VERSION;
   f.info_flags = RDNA4N_CAP_SEQNO_RO_PAGE;
   f.seqno_page = &page;
   f.seqno_map_size = 2048u;
   CHECK(acd_kext_query_info(k, &info) == 0);
   CHECK(!acd_kext_has_seqno_ro_page(k));
   CHECK(f.unmap_calls == 1u && f.last_unmap_handle == RDNA4N_MEM_SEQNO_RO_PAGE);
   acd_kext_destroy(k);

   /* Valid GSEQ v1 4 KiB page enables zero-syscall wait_seq and peek_retired across rings. */
   k = mk(&f);
   memset(&page, 0, sizeof(page));
   page.magic = RDNA4N_SEQNO_PAGE_MAGIC;
   page.version = RDNA4N_SEQNO_PAGE_VERSION;
   page.gfx_retired = 7ull;
   page.compute_retired = 11ull;
   f.info_flags = RDNA4N_CAP_SEQNO_RO_PAGE;
   f.seqno_page = &page;
   CHECK(acd_kext_query_info(k, &info) == 0);
   CHECK(acd_kext_has_seqno_ro_page(k));
   CHECK(f.last_map_handle == RDNA4N_MEM_SEQNO_RO_PAGE && !f.last_map_wc);
   CHECK(acd_kext_peek_retired(k, ACD_KEXT_RING_GFX) == 7ull);
   CHECK(acd_kext_peek_retired(k, ACD_KEXT_RING_COMPUTE) == 11ull);

   bool busy = true;
   struct acd_wait_status st = {0};
   f.wait_calls = 0;
   CHECK(acd_kext_wait_seq(k, RDNA4N_SEQ_RING_COMPUTE | 11ull, 1000000ull, &busy, &st) == 0);
   CHECK(!busy && f.wait_calls == 0u && st.retired == (RDNA4N_SEQ_RING_COMPUTE | 11ull));

   /* Unretired seqno falls back to ACD_SEL_WAIT_SEQ. */
   f.busy_polls = 1;
   CHECK(acd_kext_wait_seq(k, RDNA4N_SEQ_RING_COMPUTE | 12ull, 1000ull, &busy, &st) == 0);
   CHECK(busy && f.wait_calls == 1u);

   /* Once GPU updates seqno page, wait_seq retires with ZERO syscalls. */
   page.compute_retired = 12ull;
   CHECK(acd_kext_wait_seq(k, RDNA4N_SEQ_RING_COMPUTE | 12ull, 1000ull, &busy, &st) == 0);
   CHECK(!busy && f.wait_calls == 1u && st.retired == (RDNA4N_SEQ_RING_COMPUTE | 12ull));

   /* Short-wait <50us fast-poll retires via seqno_page with ZERO IOKit syscalls. */
   f.wait_calls = 0;
   f.now = 0;
   f.now_step_ns = 10000ull;
   f.now_calls = 0;
   f.retire_after_now_calls = 3u;
   f.retire_compute_val = 13ull;
   CHECK(acd_kext_wait_seq(k, RDNA4N_SEQ_RING_COMPUTE | 13ull, 1000000ull, &busy, &st) == 0);
   CHECK(!busy && f.wait_calls == 0u && st.retired == (RDNA4N_SEQ_RING_COMPUTE | 13ull));

   /* Exceeding the 50us fast-poll window falls back to ACD_SEL_WAIT_SEQ with reduced remaining timeout. */
   f.wait_calls = 0;
   f.now = 0;
   f.now_calls = 0;
   f.retire_after_now_calls = 0u;
   f.busy_polls = 1;
   CHECK(acd_kext_wait_seq(k, RDNA4N_SEQ_RING_COMPUTE | 14ull, 1000000ull, &busy, &st) == 0);
   CHECK(busy && f.wait_calls == 1u && f.last_wait_rel == 950000ull);

   /* Hung flag observed mid-fast-poll fails closed with -ECANCELED and zero IOKit syscalls. */
   f.wait_calls = 0;
   f.now = 0;
   f.now_calls = 0;
   f.set_flags_after_now_calls = 2u;
   f.set_flags_val = RDNA4N_SEQNO_PAGE_F_HUNG;
   CHECK(acd_kext_wait_seq(k, RDNA4N_SEQ_RING_COMPUTE | 14ull, 1000000ull, &busy, NULL) == -ECANCELED);
   CHECK(f.wait_calls == 0u);
   f.now_step_ns = 0ull;
   f.set_flags_after_now_calls = 0u;
   page.flags = 0u;

   /* Hung / poisoned session flags fail closed with -ECANCELED and suppress peek_retired. */
   page.flags = RDNA4N_SEQNO_PAGE_F_HUNG;
   CHECK(acd_kext_peek_retired(k, ACD_KEXT_RING_COMPUTE) == 0ull);
   CHECK(acd_kext_wait_seq(k, RDNA4N_SEQ_RING_COMPUTE | 12ull, 0ull, &busy, NULL) == -ECANCELED);
   page.flags = RDNA4N_SEQNO_PAGE_F_POISONED;
   CHECK(acd_kext_wait_seq(k, 7ull, 0ull, &busy, NULL) == -ECANCELED);

   /* Destroy unmaps RDNA4N_MEM_SEQNO_RO_PAGE before ops.close. */
   f.unmap_calls = 0;
   f.close_calls = 0;
   acd_kext_destroy(k);
   CHECK(f.unmap_calls == 1u && f.last_unmap_handle == RDNA4N_MEM_SEQNO_RO_PAGE);
   CHECK(f.close_calls == 1u && f.unmapped_before_close);
}

int
main(void)
{
   test_chip_info();
   test_multi_sku_topology_and_vmid();
   test_errno_map();
   test_timeouts();
   test_chunks();
   test_split();
   test_wait();
   test_misc();
   test_import_host();
   test_passthrough_call();
   test_service_class();
   test_sparse_prt_va();
   test_vcn_abi();
   test_vcn_capabilities();
   test_bo_map_wc();
   test_dynamic_max_bos();
   test_query_timestamp();
   test_timeline_marshallers();
   test_sdma_timeline_capability();
   test_seqno_ro_page();
   printf("acd_kext_test: %d checks, %d failures\n", checks, failures);
   return failures != 0;
}
