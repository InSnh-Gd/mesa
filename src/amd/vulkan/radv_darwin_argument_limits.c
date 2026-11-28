/*
 * SPDX-License-Identifier: MIT
 *
 * Pure, versioned read-only export of the limits used by RADV on Darwin.
 */

#include <stdio.h>
#include <vulkan/vulkan_core.h>

#include "git_sha1.h"
#include "radv_darwin_argument_limits_core.h"

#define API __attribute__((visibility("default")))

/* Provided by src/vulkan/util/vk_util.c, also used by physical properties. */
uint32_t vk_get_driver_version(void);

API int
radv_darwin_get_argument_limits_v1(const struct radv_darwin_host_facts_v1 *facts,
                                   struct radv_darwin_argument_limits_v1 *out)
{
   char build_identity[sizeof(out->build_identity)];
   const int length = snprintf(build_identity, sizeof(build_identity), "rdal-v1 " PACKAGE_VERSION MESA_GIT_SHA1);
   if (length < 0 || (size_t)length >= sizeof(build_identity))
      return -EINVAL;
   return radv_darwin_fill_argument_limits_v1(facts, out, build_identity, VK_MAKE_VERSION(1, 4, VK_HEADER_VERSION),
                                              vk_get_driver_version(), VK_DRIVER_ID_MESA_RADV);
}
