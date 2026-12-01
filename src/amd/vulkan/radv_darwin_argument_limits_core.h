/*
 * SPDX-License-Identifier: MIT
 *
 * Shared pure constants and arithmetic used by RADV's physical-device
 * properties and the Darwin read-only argument-limit export.
 */

#ifndef RADV_DARWIN_ARGUMENT_LIMITS_CORE_H
#define RADV_DARWIN_ARGUMENT_LIMITS_CORE_H

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "radv_constants.h"
#include "darwin/radv_darwin_argument_limits.h"

#define RADV_DARWIN_MAX_SAMPLER_ALLOCATIONS (64u * 1024u)
#define RADV_DARWIN_MAX_STORAGE_BUFFER_RANGE UINT32_MAX
#define RADV_DARWIN_MAX_UAB_DESCRIPTORS_ALL_POOLS (UINT32_MAX / 64u)
#define RADV_DARWIN_MAX_FRAGMENT_OUTPUT_ATTACHMENTS 8u
#define RADV_DARWIN_MAX_FRAGMENT_DUAL_SRC_ATTACHMENTS 1u

/* The complete pipeline layout must be addressable by a signed 32-bit int. */
static inline uint32_t
radv_darwin_max_descriptor_set_size(void)
{
   const uint64_t numerator =
      (UINT64_C(1) << 31) - 16 * MAX_DYNAMIC_BUFFERS - MAX_INLINE_UNIFORM_BLOCK_SIZE * MAX_INLINE_UNIFORM_BLOCK_COUNT;
   const uint64_t denominator = 32 /* uniform buffer alignment */ + 32 /* storage buffer alignment */ +
                                32 /* largest sampler with an image */ + 64 /* sampled image */ +
                                64 /* storage image */;
   return numerator / denominator;
}

/* vram_bytes must be the native usable VRAM pool size (vram.usable_heap_size). */
static inline uint64_t
radv_darwin_max_allocation_size_from_vram(uint64_t vram_bytes)
{
   /* 32 GiB ceiling matches RDNA 4's max VRAM SKU (Radeon AI PRO R9700) while keeping
    * hardware 32-bit SRD range (maxStorageBufferRange = UINT32_MAX) untouched. */
   const uint64_t ceiling = UINT64_C(32) << 30;
   const uint64_t bounded = vram_bytes < ceiling ? vram_bytes : ceiling;
   return bounded > RADV_MAX_MEMORY_ALLOCATION_SIZE ? bounded : RADV_MAX_MEMORY_ALLOCATION_SIZE;
}

static inline int
radv_darwin_fix_vram_size(uint64_t vram_bytes, uint64_t *fixed)
{
   const uint64_t alignment = UINT64_C(256) << 20;
   if (!fixed || vram_bytes > UINT64_MAX - (alignment - 1))
      return 0;
   *fixed = (vram_bytes + alignment - 1) & ~(alignment - 1);
   return 1;
}

/* Native snapshots report the physical total. ac_gpu_info.c rounds that value
 * up to 256 MiB before publishing vram_size_kb, so the opened physical device
 * is already aligned here. The second alignment is idempotent and keeps the
 * pre-open export on exactly the same path as a later full open.
 */
static inline uint64_t
radv_darwin_max_allocation_size_from_native_vram(uint64_t vram_bytes)
{
   uint64_t fixed_vram = 0;
   if (!radv_darwin_fix_vram_size(vram_bytes, &fixed_vram))
      return 0;
   return radv_darwin_max_allocation_size_from_vram(fixed_vram);
}

static inline int
radv_darwin_gc_for_device(uint32_t device_id, uint32_t *gc_version)
{
   switch (device_id) {
   case 0x7590:
      if (gc_version)
         *gc_version = 0x0c0000;
      return 1;
   case 0x7550:
   case 0x7551:
      if (gc_version)
         *gc_version = 0x0c0001;
      return 1;
   default:
      return 0;
   }
}

static inline int
radv_darwin_validate_facts(const struct radv_darwin_host_facts_v1 *facts)
{
   if (!facts)
      return 0;

   const uint32_t known = RADV_DARWIN_FACT_VENDOR_ID | RADV_DARWIN_FACT_DEVICE_ID | RADV_DARWIN_FACT_GC_VERSION |
                          RADV_DARWIN_FACT_VRAM_BYTES | RADV_DARWIN_FACT_NATIVE_ABI | RADV_DARWIN_FACT_KEXT_BUILD;
   if (facts->struct_size != sizeof(*facts) || (facts->valid_flags & ~known) || facts->reserved[0] ||
       facts->reserved[1])
      return -EINVAL;

   if ((facts->valid_flags & RADV_DARWIN_FACT_VENDOR_ID) && facts->vendor_id != 0x1002)
      return -EINVAL;

   uint32_t expected_gc = 0;
   if ((facts->valid_flags & RADV_DARWIN_FACT_DEVICE_ID) && !radv_darwin_gc_for_device(facts->device_id, &expected_gc))
      return -EINVAL;
   if ((facts->valid_flags & RADV_DARWIN_FACT_GC_VERSION) && facts->gc_version != 0x0c0000 &&
       facts->gc_version != 0x0c0001)
      return -EINVAL;
   if ((facts->valid_flags & RADV_DARWIN_FACT_DEVICE_ID) && (facts->valid_flags & RADV_DARWIN_FACT_GC_VERSION) &&
       facts->gc_version != expected_gc)
      return -EINVAL;

   if ((facts->valid_flags & RADV_DARWIN_FACT_VRAM_BYTES) && !facts->vram_bytes)
      return -EINVAL;
   return 0;
}

static inline int
radv_darwin_fill_argument_limits_v1(const struct radv_darwin_host_facts_v1 *facts,
                                    struct radv_darwin_argument_limits_v1 *out, const char *build_identity,
                                    uint32_t api_version, uint32_t driver_version, uint32_t driver_id)
{
   if (!out || !build_identity)
      return -EINVAL;
   memset(out, 0, sizeof(*out));
   if (!build_identity[0] || strlen(build_identity) >= sizeof(out->build_identity))
      return -EINVAL;
   int result = radv_darwin_validate_facts(facts);
   if (result)
      return result;

   const uint32_t descriptor_size = radv_darwin_max_descriptor_set_size();
   out->struct_size = sizeof(*out);
   out->abi_version = RADV_DARWIN_ARGUMENT_LIMITS_ABI;
   out->flags =
      RADV_DARWIN_LIMITS_READ_ONLY | RADV_DARWIN_LIMITS_NO_VULKAN_OBJECT | RADV_DARWIN_LIMITS_NO_PIPELINE_UUID;
   out->valid_flags = RADV_DARWIN_LIMITS_VALID_STABLE_CORE;
   snprintf(out->build_identity, sizeof(out->build_identity), "%s", build_identity);

   out->api_version = api_version;
   out->driver_version = driver_version;
   out->driver_id = driver_id;
   out->max_descriptor_set_size = descriptor_size;
   out->max_sampler_allocations = RADV_DARWIN_MAX_SAMPLER_ALLOCATIONS;
   out->max_bound_descriptor_sets = MAX_SETS;
   out->max_per_set_descriptors = RADV_MAX_PER_SET_DESCRIPTORS;
   out->max_storage_buffer_range = RADV_DARWIN_MAX_STORAGE_BUFFER_RANGE;
   out->max_uab_descriptors_all_pools = RADV_DARWIN_MAX_UAB_DESCRIPTORS_ALL_POOLS;

   out->max_per_stage_descriptor_samplers = descriptor_size;
   out->max_per_stage_descriptor_uniform_buffers = descriptor_size;
   out->max_per_stage_descriptor_storage_buffers = descriptor_size;
   out->max_per_stage_descriptor_sampled_images = descriptor_size;
   out->max_per_stage_descriptor_storage_images = descriptor_size;
   out->max_per_stage_descriptor_input_attachments = descriptor_size;
   out->max_per_stage_resources = descriptor_size;

   out->max_descriptor_set_samplers = descriptor_size;
   out->max_descriptor_set_uniform_buffers = descriptor_size;
   out->max_descriptor_set_uniform_buffers_dynamic = MAX_DYNAMIC_UNIFORM_BUFFERS;
   out->max_descriptor_set_storage_buffers = descriptor_size;
   out->max_descriptor_set_storage_buffers_dynamic = MAX_DYNAMIC_STORAGE_BUFFERS;
   out->max_descriptor_set_sampled_images = descriptor_size;
   out->max_descriptor_set_storage_images = descriptor_size;
   out->max_descriptor_set_input_attachments = descriptor_size;

   out->max_per_stage_descriptor_update_after_bind_samplers = descriptor_size;
   out->max_per_stage_descriptor_update_after_bind_uniform_buffers = descriptor_size;
   out->max_per_stage_descriptor_update_after_bind_storage_buffers = descriptor_size;
   out->max_per_stage_descriptor_update_after_bind_sampled_images = descriptor_size;
   out->max_per_stage_descriptor_update_after_bind_storage_images = descriptor_size;
   out->max_per_stage_descriptor_update_after_bind_input_attachments = descriptor_size;
   out->max_per_stage_update_after_bind_resources = descriptor_size;

   out->max_descriptor_set_update_after_bind_samplers = descriptor_size;
   out->max_descriptor_set_update_after_bind_uniform_buffers = descriptor_size;
   out->max_descriptor_set_update_after_bind_uniform_buffers_dynamic = MAX_DYNAMIC_UNIFORM_BUFFERS;
   out->max_descriptor_set_update_after_bind_storage_buffers = descriptor_size;
   out->max_descriptor_set_update_after_bind_storage_buffers_dynamic = MAX_DYNAMIC_STORAGE_BUFFERS;
   out->max_descriptor_set_update_after_bind_sampled_images = descriptor_size;
   out->max_descriptor_set_update_after_bind_storage_images = descriptor_size;
   out->max_descriptor_set_update_after_bind_input_attachments = descriptor_size;
   out->max_update_after_bind_descriptors_in_all_pools = RADV_DARWIN_MAX_UAB_DESCRIPTORS_ALL_POOLS;

   out->max_fragment_combined_output_resources = descriptor_size;
   out->max_color_attachments = MAX_RTS;
   out->max_fragment_output_attachments = RADV_DARWIN_MAX_FRAGMENT_OUTPUT_ATTACHMENTS;
   out->max_fragment_dual_src_attachments = RADV_DARWIN_MAX_FRAGMENT_DUAL_SRC_ATTACHMENTS;

   if (facts && (facts->valid_flags & RADV_DARWIN_FACT_VRAM_BYTES)) {
      const uint64_t memory_limit = radv_darwin_max_allocation_size_from_native_vram(facts->vram_bytes);
      if (!memory_limit)
         return -EINVAL;
      out->max_memory_allocation_size = memory_limit;
      out->max_buffer_size = memory_limit;
      out->valid_flags |= RADV_DARWIN_LIMITS_VALID_MEMORY;
   }
   return 0;
}

#endif
