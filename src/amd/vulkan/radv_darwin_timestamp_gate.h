/*
 * SPDX-License-Identifier: MIT
 *
 * Shared pure gate for RADV extensions that depend on calibrated GPU timestamps
 * (KHR/EXT_calibrated_timestamps, EXT_present_timing, and AMD_anti_lag).
 */

#ifndef RADV_DARWIN_TIMESTAMP_GATE_H
#define RADV_DARWIN_TIMESTAMP_GATE_H

#include <stdbool.h>
#include <stdint.h>

/* On Darwin, require native kext ABI >= 1.16 (RDNA4N_CAP_TIMESTAMP) and a
 * non-zero GPU counter clock so vk_frame_pacer and calibrated timestamp callers
 * never calibrate against zero timestamps. */
static inline bool
radv_timestamp_extensions_supported(bool is_darwin,
                                    bool darwin_has_timestamp,
                                    uint32_t clock_crystal_freq,
                                    bool platform_supported,
                                    bool is_raven_family)
{
   if (is_darwin && (!darwin_has_timestamp || clock_crystal_freq == 0))
      return false;

   return platform_supported && !is_raven_family;
}

#endif /* RADV_DARWIN_TIMESTAMP_GATE_H */
