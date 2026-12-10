/*
 * SPDX-License-Identifier: MIT
 *
 * IOKit transport of the native kext ABI: IOServiceOpen of class GarnetDriver
 * (G6: or GarnetAccelerator, acd_kext_set_service_class) with user-client type
 * 'GRNT' (NATIVE-S1C-ABI.md section 1).
 */

#include "ac_darwin_kext.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <IOKit/IOKitLib.h>
#include <mach/mach.h>

struct iokit_ctx {
   io_connect_t conn;
};

static int
iokit_call(void *ctx, uint32_t sel, const uint64_t *sin, uint32_t nsin, const void *stin, size_t stinsz,
           uint64_t *sout, uint32_t *nsout, void *stout, size_t *stoutsz)
{
   struct iokit_ctx *c = ctx;
   uint32_t cnt = nsout ? *nsout : 0;
   size_t osz = stoutsz ? *stoutsz : 0;
   kern_return_t kr = IOConnectCallMethod(c->conn, sel, sin, nsin, stin, stinsz, sout, nsout ? &cnt : NULL,
                                          stout, stoutsz ? &osz : NULL);
   if (nsout)
      *nsout = cnt;
   if (stoutsz)
      *stoutsz = osz;
   return (int)kr;
}

static int
iokit_map(void *ctx, uint32_t handle, bool write_combine, void **addr, size_t *size)
{
   if (handle == RDNA4N_MEM_BAR2_DOORBELL_DENY)
      return (int)ACD_KR_NOT_PERMITTED;
   struct iokit_ctx *c = ctx;
   mach_vm_address_t a = 0;
   mach_vm_size_t s = 0;
   /* XNU's IOUserClient::mapClientMemory64 overwrites kernel cache bits with caller mapFlags;
    * pass kIOMapReadOnly for the per-session WB seqno page, kIOMapInhibitCache for exclusive
    * BAR2 UMQ doorbell pages, kIOMapWriteCombineCache for BAR0 VRAM so PCIe mappings do not
    * degrade to UC, and default WB cache for GTT. */
   const IOOptionBits cache_opt = handle == RDNA4N_MEM_SEQNO_RO_PAGE ? kIOMapReadOnly
                                : handle == RDNA4N_MEM_UMQ_DOORBELL_PAGE ? kIOMapInhibitCache
                                : write_combine ? kIOMapWriteCombineCache
                                : 0;
   const IOOptionBits opts = kIOMapAnywhere | cache_opt;
   kern_return_t kr = IOConnectMapMemory64(c->conn, handle, mach_task_self(), &a, &s, opts);
   if (kr == kIOReturnSuccess) {
      *addr = (void *)(uintptr_t)a;
      *size = (size_t)s;
   }
   return (int)kr;
}

static int
iokit_unmap(void *ctx, uint32_t handle, void *addr)
{
   struct iokit_ctx *c = ctx;
   return (int)IOConnectUnmapMemory64(c->conn, handle, mach_task_self(), (mach_vm_address_t)(uintptr_t)addr);
}

static void
iokit_close(void *ctx)
{
   struct iokit_ctx *c = ctx;
   IOServiceClose(c->conn);
   c->conn = 0;
   free(c);
}

static uint32_t
iokit_get_conn(void *ctx)
{
   struct iokit_ctx *c = ctx;
   return c ? (uint32_t)c->conn : 0u;
}

static kern_return_t
iokit_open_service(const char *svc_class, io_connect_t *out_conn, bool *out_found)
{
   *out_conn = 0;
   io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(svc_class));
   *out_found = (svc != 0);
   if (!svc)
      return kIOReturnNotFound;

   io_connect_t conn = 0;
   kern_return_t kr = KERN_FAILURE;
   /* A previous client (e.g. RADV's throw-away device used for the physical-device query) may
    * still be closing: retry ExclusiveAccess for up to 2 s. */
   for (int tries = 0; tries < 200; tries++) {
      kr = IOServiceOpen(svc, mach_task_self(), RDNA4N_UC_TYPE, &conn);
      if (kr != (kern_return_t)ACD_KR_EXCLUSIVE_ACCESS)
         break;
      usleep(10000);
   }
   IOObjectRelease(svc);
   if (kr == KERN_SUCCESS)
      *out_conn = conn;
   return kr;
}

int
acd_kext_open_iokit(struct acd_kext **out)
{
   const char *svc_class = acd_kext_service_class(); /* G6: GarnetDriver unless the bundle chose the accelerator */
   io_connect_t conn = 0;
   bool found = false;
   kern_return_t kr = iokit_open_service(svc_class, &conn, &found);

   /* Standalone sandboxed Vulkan apps do not call the private accelerator setter; if Seatbelt blocks
    * GarnetDriver (NotFound / NotPermitted), retry once on GarnetAccelerator (IOAccelerator subclass). */
   if (kr != KERN_SUCCESS && !strcmp(svc_class, ACD_SERVICE_BRINGUP) &&
       (!found || (unsigned)kr == ACD_KR_NOT_PERMITTED || (unsigned)kr == ACD_KR_NOT_PRIVILEGED)) {
      io_connect_t accel_conn = 0;
      bool accel_found = false;
      kern_return_t accel_kr = iokit_open_service(ACD_SERVICE_ACCELERATOR, &accel_conn, &accel_found);
      if (accel_kr == KERN_SUCCESS) {
         svc_class = ACD_SERVICE_ACCELERATOR;
         conn = accel_conn;
         found = true;
         kr = KERN_SUCCESS;
      }
   }

   if (!found) {
      fprintf(stderr, "radv-darwin: IOServiceGetMatchingService(%s) found nothing: the RDNA4 kext is "
                      "not loaded (native backend unavailable)\n", svc_class);
      return -ENODEV;
   }
   if (kr != KERN_SUCCESS) {
      fprintf(stderr, "radv-darwin: IOServiceOpen(%s, type 'GRNT') failed: IOReturn 0x%08x%s\n",
              svc_class, (unsigned)kr,
              (unsigned)kr == ACD_KR_EXCLUSIVE_ACCESS ? " (another native client is open)"
              : (unsigned)kr == ACD_KR_NOT_PRIVILEGED ? " (needs root)"
              : (unsigned)kr == ACD_KR_NOT_READY      ? " (native mode not available this boot)"
                                                      : "");
      return acd_kr_to_errno(ACD_SEL_HELLO, (int)kr);
   }

   struct iokit_ctx *c = calloc(1, sizeof(*c));
   if (!c) {
      IOServiceClose(conn);
      return -ENOMEM;
   }
   c->conn = conn;
   const struct acd_kext_ops ops = {
      .call = iokit_call,
      .map = iokit_map,
      .unmap = iokit_unmap,
      .close = iokit_close,
      .get_conn = iokit_get_conn,
   };
   *out = acd_kext_create(&ops, c);
   if (*out && !strcmp(svc_class, ACD_SERVICE_ACCELERATOR))
      acd_kext_set_accel_route(*out, true);
   return *out ? 0 : -ENOMEM;
}
