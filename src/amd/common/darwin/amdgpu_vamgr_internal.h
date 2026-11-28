/*
 * Subset of libdrm's amdgpu/amdgpu_internal.h (MIT) that the vendored VA
 * manager needs.
 */
#ifndef AMDGPU_VAMGR_INTERNAL_H
#define AMDGPU_VAMGR_INTERNAL_H

#include <assert.h>
#include <pthread.h>
#include <stdint.h>

#include "amdgpu.h"
#include "libdrm_util_double_list.h"
#include "util/macros.h"
#include "util/u_math.h"

#define drm_private __attribute__((visibility("hidden")))
#define drm_public  __attribute__((visibility("default")))

#define __round_mask(x, y) ((__typeof__(x))((y)-1))
#define ROUND_UP(x, y) ((((x)-1) | __round_mask(x, y))+1)
#define ROUND_DOWN(x, y) ((x) & ~__round_mask(x, y))

#define __align_mask(value, mask)  (((value) + (mask)) & ~(mask))
#define ALIGN(value, alignment)    __align_mask(value, (__typeof__(value))((alignment) - 1))

#define AMDGPU_INVALID_VA_ADDRESS	0xffffffffffffffff

struct amdgpu_bo_va_hole {
	struct list_head list;
	uint64_t offset;
	uint64_t size;
};

struct amdgpu_bo_va_mgr {
	uint64_t va_max;
	struct list_head va_holes;
	pthread_mutex_t bo_va_mutex;
	uint32_t va_alignment;
};

struct amdgpu_va {
	uint64_t address;
	uint64_t size;
	enum amdgpu_gpu_va_range range;
	struct amdgpu_bo_va_mgr *vamgr;
};

struct amdgpu_va_manager {
	struct amdgpu_bo_va_mgr vamgr_low;
	struct amdgpu_bo_va_mgr vamgr_32;
	struct amdgpu_bo_va_mgr vamgr_high;
	struct amdgpu_bo_va_mgr vamgr_high_32;
	unsigned address_prt_wa_control_bit;
};

drm_private void amdgpu_vamgr_init(struct amdgpu_bo_va_mgr *mgr, uint64_t start,
		       uint64_t max, uint64_t alignment);
drm_private void amdgpu_vamgr_deinit(struct amdgpu_bo_va_mgr *mgr);

#endif
