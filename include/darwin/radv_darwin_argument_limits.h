/*
 * SPDX-License-Identifier: MIT
 *
 * Versioned, read-only RADV limits for the Darwin argument-table allocator.
 * This API does not create a Vulkan instance or device and does not open or
 * query a native connection. Call it with dlopen/dlsym on the same
 * libvulkan_radeon.dylib that will later be opened lazily.
 */

#ifndef RADV_DARWIN_ARGUMENT_LIMITS_H
#define RADV_DARWIN_ARGUMENT_LIMITS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RADV_DARWIN_ARGUMENT_LIMITS_ABI 1u

enum radv_darwin_host_fact_flags {
    RADV_DARWIN_FACT_VENDOR_ID = 1u << 0,
    RADV_DARWIN_FACT_DEVICE_ID = 1u << 1,
    RADV_DARWIN_FACT_GC_VERSION = 1u << 2,
    RADV_DARWIN_FACT_VRAM_BYTES = 1u << 3,
    RADV_DARWIN_FACT_NATIVE_ABI = 1u << 4,
    RADV_DARWIN_FACT_KEXT_BUILD = 1u << 5,
};

enum radv_darwin_argument_limit_flags {
    RADV_DARWIN_LIMITS_READ_ONLY = 1u << 0,
    RADV_DARWIN_LIMITS_NO_VULKAN_OBJECT = 1u << 1,
    RADV_DARWIN_LIMITS_NO_PIPELINE_UUID = 1u << 2,
};

enum radv_darwin_argument_limit_valid_flags {
    RADV_DARWIN_LIMITS_VALID_STABLE_CORE = 1u << 0,
    RADV_DARWIN_LIMITS_VALID_MEMORY = 1u << 1,
};

/*
 * Facts are optional. Unknown valid_flags and nonzero reserved words are
 * rejected. vendor_id/device_id/gc_version use the PCI and native QueryInfo
 * encodings; vram_bytes is the total VRAM heap size from the native snapshot.
 */
struct radv_darwin_host_facts_v1 {
    uint32_t struct_size;
    uint32_t valid_flags;
    uint32_t vendor_id;
    uint32_t device_id;
    uint32_t gc_version;
    uint32_t native_abi_major;
    uint32_t native_abi_minor;
    uint32_t kext_build;
    uint32_t reserved[2];
    uint64_t vram_bytes;
};

/*
 * build_identity is a deterministic build label, not pipelineCacheUUID.
 * pipelineCacheUUID belongs to a fully opened physical device and is
 * deliberately not fabricated or returned by this pre-open API.
 *
 * max_memory_allocation_size and max_buffer_size are valid only when
 * RADV_DARWIN_LIMITS_VALID_MEMORY is set.
 */
struct radv_darwin_argument_limits_v1 {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t flags;
    uint32_t valid_flags;
    char build_identity[64];

    uint32_t api_version;
    uint32_t driver_version;
    uint32_t driver_id;

    uint32_t max_descriptor_set_size;
    uint32_t max_sampler_allocations;
    uint32_t max_bound_descriptor_sets;
    uint32_t max_per_set_descriptors;
    uint32_t max_storage_buffer_range;
    uint32_t max_uab_descriptors_all_pools;

    /* Ordinary limits: samplers, UBOs, SSBOs, sampled images, storage images,
     * input attachments, and (for the per-stage total) non-sampler resources.
     */
    uint32_t max_per_stage_descriptor_samplers;
    uint32_t max_per_stage_descriptor_uniform_buffers;
    uint32_t max_per_stage_descriptor_storage_buffers;
    uint32_t max_per_stage_descriptor_sampled_images;
    uint32_t max_per_stage_descriptor_storage_images;
    uint32_t max_per_stage_descriptor_input_attachments;
    uint32_t max_per_stage_resources;

    uint32_t max_descriptor_set_samplers;
    uint32_t max_descriptor_set_uniform_buffers;
    uint32_t max_descriptor_set_uniform_buffers_dynamic;
    uint32_t max_descriptor_set_storage_buffers;
    uint32_t max_descriptor_set_storage_buffers_dynamic;
    uint32_t max_descriptor_set_sampled_images;
    uint32_t max_descriptor_set_storage_images;
    uint32_t max_descriptor_set_input_attachments;

    /* The Vulkan 1.2 update-after-bind limits apply to the complete pipeline
     * layout, across all stages and all elements of pSetLayouts.
     */
    uint32_t max_per_stage_descriptor_update_after_bind_samplers;
    uint32_t max_per_stage_descriptor_update_after_bind_uniform_buffers;
    uint32_t max_per_stage_descriptor_update_after_bind_storage_buffers;
    uint32_t max_per_stage_descriptor_update_after_bind_sampled_images;
    uint32_t max_per_stage_descriptor_update_after_bind_storage_images;
    uint32_t max_per_stage_descriptor_update_after_bind_input_attachments;
    uint32_t max_per_stage_update_after_bind_resources;

    uint32_t max_descriptor_set_update_after_bind_samplers;
    uint32_t max_descriptor_set_update_after_bind_uniform_buffers;
    uint32_t max_descriptor_set_update_after_bind_uniform_buffers_dynamic;
    uint32_t max_descriptor_set_update_after_bind_storage_buffers;
    uint32_t max_descriptor_set_update_after_bind_storage_buffers_dynamic;
    uint32_t max_descriptor_set_update_after_bind_sampled_images;
    uint32_t max_descriptor_set_update_after_bind_storage_images;
    uint32_t max_descriptor_set_update_after_bind_input_attachments;
    uint32_t max_update_after_bind_descriptors_in_all_pools;

    uint32_t max_fragment_combined_output_resources;
    uint32_t max_color_attachments;
    uint32_t max_fragment_output_attachments;
    uint32_t max_fragment_dual_src_attachments;

    uint64_t max_memory_allocation_size;
    uint64_t max_buffer_size;
};

/*
 * The v1 structs must be initialized to zero and struct_size must equal
 * sizeof(the v1 struct). facts may be NULL to request only stable core limits.
 * Returns 0 on success, -EINVAL for malformed inputs or inconsistent facts.
 */
int radv_darwin_get_argument_limits_v1(const struct radv_darwin_host_facts_v1 *facts,
                                       struct radv_darwin_argument_limits_v1 *out);

#ifdef __cplusplus
}
#endif

#endif
