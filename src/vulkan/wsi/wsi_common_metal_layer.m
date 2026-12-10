/*
 * Copyright 2024 Autodesk, Inc.
 *
 * SPDX-License-Identifier: MIT
 */

#include "wsi_common_metal_layer.h"
#include "wsi_common_metal_iosurface.h"
#include "wsi_common_metal_timing.h"

#include "vk_format.h"

#import <CoreGraphics/CGDirectDisplay.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/CABase.h>
#import <QuartzCore/CAMetalLayer.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdint.h>

void
wsi_metal_layer_size(const CAMetalLayer *metal_layer,
   uint32_t *width, uint32_t *height)
{
   @autoreleasepool {
      /* The reason why "drawableSize" is not being used here because it will
       * only return non-zero values if there has actually been any kind of
       * drawable allocated (acquired). Without this we also run into crashes
       * in KosmicKrisp. Initializing the CAMetalLayer with a NSView with
       * a frame does not create the drawable. Due to this, we fail/crash
       * tests in the following Vulkan CTS test family:
       * dEQP-VK.wsi.metal.surface.*
       *
       * There are 2 possible ways to fix this:
       * 1. The one implemented.
       * 2. Return the special value allowed by the spec to state that we will
       *    actually give it a value once the swapchain is created
       *    https://docs.vulkan.org/refpages/latest/refpages/source/VkSurfaceCapabilitiesKHR.html
       */
      CGSize size = metal_layer.bounds.size;
      CGFloat scaleFactor = metal_layer.contentsScale;
      if (!isfinite(scaleFactor) || scaleFactor <= 0.0)
         scaleFactor = 1.0;

      uint32_t w = 0;
      uint32_t h = 0;
      if (isfinite(size.width) && size.width > 0.0) {
         long rw = lround(size.width * scaleFactor);
         w = (rw > 0) ? (uint32_t)rw : 1u;
      }
      if (isfinite(size.height) && size.height > 0.0) {
         long rh = lround(size.height * scaleFactor);
         h = (rh > 0) ? (uint32_t)rh : 1u;
      }

      if (width)
         *width = w;
      if (height)
         *height = h;
   }
}

static VkResult
get_mtl_pixel_format(VkFormat format, MTLPixelFormat *metal_format)
{
   switch (format) {
      case VK_FORMAT_B8G8R8A8_SRGB:
         *metal_format = MTLPixelFormatBGRA8Unorm_sRGB;
         break;
      case VK_FORMAT_B8G8R8A8_UNORM:
         *metal_format = MTLPixelFormatBGRA8Unorm;
         break;
      case VK_FORMAT_R16G16B16A16_SFLOAT:
         *metal_format = MTLPixelFormatRGBA16Float;
         break;
      case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
         *metal_format = MTLPixelFormatRGB10A2Unorm;
         break;
      case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
         *metal_format = MTLPixelFormatBGR10A2Unorm;
         break;
      default:
         return VK_ERROR_FORMAT_NOT_SUPPORTED;
   }

   return VK_SUCCESS;
}

static VkResult
get_color_space_info(VkColorSpaceKHR color_space, CGColorSpaceRef *cg_color_space,
                     bool *wants_edr)
{
   CFStringRef color_space_name;
   switch (color_space) {
      case VK_COLOR_SPACE_SRGB_NONLINEAR_KHR:
         color_space_name = kCGColorSpaceSRGB;
         *wants_edr = false;
         break;
      case VK_COLOR_SPACE_DISPLAY_P3_NONLINEAR_EXT:
         color_space_name = kCGColorSpaceDisplayP3;
         *wants_edr = false;
         break;
      case VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT:
         color_space_name = kCGColorSpaceExtendedLinearSRGB;
         *wants_edr = true;
         break;
      case VK_COLOR_SPACE_DISPLAY_P3_LINEAR_EXT:
         color_space_name = kCGColorSpaceLinearDisplayP3;
         *wants_edr = true;
         break;
      case VK_COLOR_SPACE_DCI_P3_NONLINEAR_EXT:
         color_space_name = kCGColorSpaceDCIP3;
         *wants_edr = false;
         break;
      case VK_COLOR_SPACE_BT709_NONLINEAR_EXT:
         color_space_name = kCGColorSpaceITUR_709;
         *wants_edr = false;
         break;
      case VK_COLOR_SPACE_BT2020_LINEAR_EXT:
         color_space_name = kCGColorSpaceLinearITUR_2020;
         *wants_edr = false;
         break;
      case VK_COLOR_SPACE_HDR10_ST2084_EXT:
         color_space_name = kCGColorSpaceITUR_2100_PQ;
         *wants_edr = true;
         break;
      case VK_COLOR_SPACE_HDR10_HLG_EXT:
         color_space_name = kCGColorSpaceITUR_2100_HLG;
         *wants_edr = true;
         break;
      case VK_COLOR_SPACE_ADOBERGB_NONLINEAR_EXT:
         color_space_name = kCGColorSpaceAdobeRGB1998;
         *wants_edr = false;
         break;
      case VK_COLOR_SPACE_PASS_THROUGH_EXT:
         color_space_name = nil;
         *wants_edr = false;
         break;
      case VK_COLOR_SPACE_EXTENDED_SRGB_NONLINEAR_EXT:
         color_space_name = kCGColorSpaceExtendedSRGB;
         *wants_edr = true;
         break;
      default:
         return VK_ERROR_FORMAT_NOT_SUPPORTED;
   }

   if (color_space_name) {
      *cg_color_space = CGColorSpaceCreateWithName(color_space_name);
   } else {
      *cg_color_space = nil;
   }

   return VK_SUCCESS;
}

void
wsi_metal_layer_set_immediate(const CAMetalLayer *metal_layer,
                              bool enable_immediate)
{
   metal_layer.displaySyncEnabled = !enable_immediate;
}

VkResult
wsi_metal_layer_configure(const CAMetalLayer *metal_layer,
   uint32_t width, uint32_t height, uint32_t image_count,
   VkFormat format, VkColorSpaceKHR color_space,
   bool enable_opaque, bool enable_immediate, bool framebuffer_only)
{
   @autoreleasepool {
      MTLPixelFormat metal_format;
      VkResult result = get_mtl_pixel_format(format, &metal_format);
      if (result != VK_SUCCESS)
         return result;

      CGColorSpaceRef cg_color_space;
      bool wants_edr;
      result = get_color_space_info(color_space, &cg_color_space, &wants_edr);
      if (result != VK_SUCCESS)
         return result;

      if (metal_layer.device == nil) {
         id<MTLDevice> dev = metal_layer.preferredDevice;
         if (dev != nil) {
            metal_layer.device = dev;
         } else {
            id<MTLDevice> sys = MTLCreateSystemDefaultDevice();
            metal_layer.device = sys;
            [sys release];
         }
      }

      /* So acquire timeout works */
      metal_layer.allowsNextDrawableTimeout = YES;
      metal_layer.framebufferOnly = framebuffer_only;

      /* CAMetalLayer only permits 2 or 3 drawables; clamp larger swapchains
       * so lazy drawable acquisition can expose more swapchain images without
       * raising NSInvalidArgumentException. */
      uint32_t drawable_count = image_count < 2 ? 2 : (image_count > 3 ? 3 : image_count);
      metal_layer.maximumDrawableCount = drawable_count;
      metal_layer.drawableSize = (CGSize){.width = width, .height = height};
      metal_layer.opaque = enable_opaque;
      metal_layer.displaySyncEnabled = !enable_immediate;
      metal_layer.pixelFormat = metal_format;

      metal_layer.colorspace = cg_color_space;
      metal_layer.wantsExtendedDynamicRangeContent = wants_edr && vk_format_is_float(format);
      /* Needs release: https://github.com/KhronosGroup/MoltenVK/issues/940 */
      CGColorSpaceRelease(cg_color_space);
   }

   return VK_SUCCESS;
}

/* Note: HDR data is in big endian */
struct cie1931xy {
   uint16_t x;
   uint16_t y;
} __attribute__((packed));
static_assert(sizeof(struct cie1931xy) == 4, "cie1931xy must be 4 bytes");

struct mastering_display_color_volume {
   struct cie1931xy display_primaries[3];
   struct cie1931xy white_point;
   uint32_t max_display_mastering_luminance;
   uint32_t min_display_mastering_luminance;
} __attribute__((packed));
static_assert(sizeof(struct mastering_display_color_volume) == 24,
              "mastering_display_color_volume must be 24 bytes");

struct content_light_level_info {
   uint16_t max_content_light_level;
   uint16_t max_pic_average_light_level;
} __attribute__((packed));
static_assert(sizeof(struct content_light_level_info) == 4,
              "content_light_level_info must be 4 bytes");

static inline uint16_t
chromaticity_to_cie1931(float value)
{
   /* 1 unit = 0.00002 */
   return __builtin_bswap16((uint16_t)(value * 50000.0f));
}

static inline struct cie1931xy
vk_xy_color_ext_to_cie1931xy(VkXYColorEXT xy)
{
   return (struct cie1931xy){
      .x = chromaticity_to_cie1931(xy.x),
      .y = chromaticity_to_cie1931(xy.y),
   };
}

static inline uint32_t
nits_to_mastering_luminance(float nits)
{
   /* 1 unit = 0.0001 nits */
   return __builtin_bswap32((uint32_t)(nits * 10000.0f));
}

static inline uint16_t
nits_to_light_level(float nits)
{
   return __builtin_bswap16((uint16_t)nits);
}

void
wsi_metal_layer_set_hdr_metadata(const CAMetalLayer *metal_layer,
                                 const VkHdrMetadataEXT *metadata)
{
   /* Convert to HDR10 metadata. Apple does not provide structures for this,
    * so we roll our own based on the spec. */
   struct mastering_display_color_volume color_volume = {
       .display_primaries[0] = vk_xy_color_ext_to_cie1931xy(metadata->displayPrimaryGreen),
       .display_primaries[1] = vk_xy_color_ext_to_cie1931xy(metadata->displayPrimaryBlue),
       .display_primaries[2] = vk_xy_color_ext_to_cie1931xy(metadata->displayPrimaryRed),
       .white_point = vk_xy_color_ext_to_cie1931xy(metadata->whitePoint),
       .max_display_mastering_luminance = nits_to_mastering_luminance(metadata->maxLuminance),
       .min_display_mastering_luminance = nits_to_mastering_luminance(metadata->minLuminance),
   };
   struct content_light_level_info light_level = {
       .max_content_light_level = nits_to_light_level(metadata->maxContentLightLevel),
       .max_pic_average_light_level = nits_to_light_level(metadata->maxFrameAverageLightLevel),
   };

   @autoreleasepool {
      NSData* display_info = [NSData dataWithBytesNoCopy:&color_volume
                                                  length:sizeof(color_volume)
                                            freeWhenDone:false];
      NSData* content_info = [NSData dataWithBytesNoCopy:&light_level
                                                  length:sizeof(light_level)
                                            freeWhenDone:false];
      CAEDRMetadata* edr_metadata = [CAEDRMetadata HDR10MetadataWithDisplayInfo:display_info
                                                                    contentInfo:content_info
                                                             opticalOutputScale:1];
      metal_layer.EDRMetadata = edr_metadata;
   }
}

CAMetalDrawable *
wsi_metal_layer_acquire_drawable(const CAMetalLayer *metal_layer)
{
   @autoreleasepool {
      id<CAMetalDrawable> drawable = [metal_layer nextDrawable];
      return (CAMetalDrawable *)[drawable retain];
   }
}

void
wsi_metal_release_drawable(CAMetalDrawable *drawable_ptr)
{
   [(id<CAMetalDrawable>)drawable_ptr release];
}

void
wsi_metal_layer_retain(const CAMetalLayer *metal_layer)
{
   [(id)metal_layer retain];
}

void
wsi_metal_layer_release(const CAMetalLayer *metal_layer)
{
   [(id)metal_layer release];
}

void
wsi_metal_layer_add_presented_handler(CAMetalDrawable *drawable_ptr,
                                      wsi_metal_presented_handler_t presented_handler,
                                      void *present_info_ptr,
                                      uint64_t present_id,
                                      uint64_t timing_serial,
                                      uint32_t image_index)
{
   @autoreleasepool {
      id<CAMetalDrawable> drawable = (id<CAMetalDrawable>)drawable_ptr;
      [drawable addPresentedHandler: ^(id<MTLDrawable> mtlDrwbl) {
         presented_handler(present_info_ptr, present_id, timing_serial,
                           image_index, mtlDrwbl.presentedTime);
      }];
   }
}

double
wsi_metal_layer_current_media_time(void)
{
   return CACurrentMediaTime();
}

/* Informal protocols avoid linking AppKit into libvulkan_wsi while keeping
 * Objective-C ABI-correct dispatch (including struct returns on x86_64). */
@protocol wsi_metal_screen_protocol
- (NSDictionary *)deviceDescription;
- (NSInteger)maximumFramesPerSecond;
@end

@protocol wsi_metal_window_protocol
- (id)screen;
- (CGRect)frame;
@end

@protocol wsi_metal_view_protocol
- (id)window;
@end

static CGDirectDisplayID
wsi_metal_layer_resolve_display_id(const CAMetalLayer *metal_layer,
                                   double *out_screen_max_fps)
{
   CGDirectDisplayID main_id = CGMainDisplayID();
   if (out_screen_max_fps)
      *out_screen_max_fps = 0.0;

   if (!metal_layer)
      return main_id;

   uint32_t screen_display_id = 0;
   id window = nil;

   /* Walk up the layer tree (bounded to guard against malformed hierarchies)
    * to find an AppKit view delegate owning the hosting NSWindow. */
   CALayer *layer = (CALayer *)metal_layer;
   for (unsigned depth = 0; layer != nil && depth < 64u; depth++) {
      id delegate = layer.delegate;
      if (delegate != nil && [delegate respondsToSelector:@selector(window)]) {
         window = [(id<wsi_metal_view_protocol>)delegate window];
         if (window != nil)
            break;
      }
      layer = layer.superlayer;
   }

   if (window != nil && [window respondsToSelector:@selector(screen)]) {
      id screen = [(id<wsi_metal_window_protocol>)window screen];
      if (screen != nil) {
         if ([screen respondsToSelector:@selector(deviceDescription)]) {
            id desc = [(id<wsi_metal_screen_protocol>)screen deviceDescription];
            if ([desc isKindOfClass:[NSDictionary class]]) {
               id screen_num = [(NSDictionary *)desc objectForKey:@"NSScreenNumber"];
               if ([screen_num isKindOfClass:[NSNumber class]])
                  screen_display_id = [(NSNumber *)screen_num unsignedIntValue];
            }
         }
         if (out_screen_max_fps && [screen respondsToSelector:@selector(maximumFramesPerSecond)]) {
            NSInteger max_fps = [(id<wsi_metal_screen_protocol>)screen maximumFramesPerSecond];
            if (max_fps > 0)
               *out_screen_max_fps = (double)max_fps;
         }
      }
   }

   if (screen_display_id != 0)
      return (CGDirectDisplayID)screen_display_id;

   if (window != nil && [window respondsToSelector:@selector(frame)]) {
      CGRect cocoa_frame = [(id<wsi_metal_window_protocol>)window frame];
      CGRect main_bounds = CGDisplayBounds(main_id);
      struct wsi_metal_display_rect cg_rect = wsi_metal_cocoa_rect_to_cg_rect(
         (struct wsi_metal_display_rect){
            .x = cocoa_frame.origin.x,
            .y = cocoa_frame.origin.y,
            .width = cocoa_frame.size.width,
            .height = cocoa_frame.size.height,
         },
         main_bounds.size.height);

      if (cg_rect.width > 0.0 && cg_rect.height > 0.0) {
         CGDirectDisplayID cg_ids[16];
         uint32_t count = 0;
         CGRect query_rect = CGRectMake(cg_rect.x, cg_rect.y, cg_rect.width, cg_rect.height);
         if (CGGetDisplaysWithRect(query_rect, 16, cg_ids, &count) == kCGErrorSuccess && count > 0) {
            struct wsi_metal_display_candidate candidates[16];
            if (count > 16)
               count = 16;
            for (uint32_t i = 0; i < count; i++) {
               CGRect b = CGDisplayBounds(cg_ids[i]);
               candidates[i] = (struct wsi_metal_display_candidate){
                  .display_id = (uint32_t)cg_ids[i],
                  .bounds = {b.origin.x, b.origin.y, b.size.width, b.size.height},
               };
            }
            return (CGDirectDisplayID)wsi_metal_select_display_id(
               0u, &cg_rect, candidates, count, (uint32_t)main_id);
         }
      }
   }

   return main_id;
}

uint64_t
wsi_metal_layer_refresh_duration_ns(const CAMetalLayer *metal_layer)
{
   @autoreleasepool {
      double screen_max_fps = 0.0;
      CGDirectDisplayID main_id = CGMainDisplayID();
      CGDirectDisplayID display_id = wsi_metal_layer_resolve_display_id(metal_layer, &screen_max_fps);
      CGDisplayModeRef mode = CGDisplayCopyDisplayMode(display_id);
      if (!mode && display_id != main_id) {
         screen_max_fps = 0.0;
         mode = CGDisplayCopyDisplayMode(main_id);
      }

      double mode_hz = 0.0;
      if (mode) {
         mode_hz = CGDisplayModeGetRefreshRate(mode);
         CGDisplayModeRelease(mode);
      }

      return wsi_metal_select_refresh_duration_ns(mode_hz, screen_max_fps);
   }
}

struct wsi_metal_layer_blit_context {
   id<MTLDevice> device;
   id<MTLCommandQueue> commandQueue;
};

static bool
wsi_iokit_read_u32_prop(io_registry_entry_t entry, CFStringRef key, uint32_t *out)
{
   CFTypeRef prop = IORegistryEntrySearchCFProperty(
      entry, kIOServicePlane, key, kCFAllocatorDefault,
      kIORegistryIterateRecursively | kIORegistryIterateParents);
   if (!prop)
      return false;
   bool ok = false;
   if (CFGetTypeID(prop) == CFDataGetTypeID()) {
      CFDataRef data = (CFDataRef)prop;
      if (CFDataGetLength(data) >= 4) {
         const uint8_t *b = CFDataGetBytePtr(data);
         *out = (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
                ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
         ok = true;
      }
   } else if (CFGetTypeID(prop) == CFNumberGetTypeID()) {
      uint32_t v = 0;
      if (CFNumberGetValue((CFNumberRef)prop, kCFNumberSInt32Type, &v)) {
         *out = v;
         ok = true;
      }
   }
   CFRelease(prop);
   return ok;
}

static uint64_t
wsi_iokit_find_gpu_registry_id(uint32_t vendor_id, uint32_t device_id)
{
   static const char *const kClasses[] = { "GarnetAccelerator", "GarnetDriver" };
   for (unsigned i = 0; i < 2u; i++) {
      CFMutableDictionaryRef match = IOServiceMatching(kClasses[i]);
      if (!match)
         continue;
      io_iterator_t iter = IO_OBJECT_NULL;
      if (IOServiceGetMatchingServices(0, match, &iter) != KERN_SUCCESS)
         continue;
      uint64_t best_id = 0;
      io_service_t svc;
      while ((svc = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
         uint32_t v = 0, d = 0;
         bool ok_v = wsi_iokit_read_u32_prop(svc, CFSTR("vendor-id"), &v);
         bool ok_d = wsi_iokit_read_u32_prop(svc, CFSTR("device-id"), &d);
         uint64_t reg_id = 0;
         if (IORegistryEntryGetRegistryEntryID(svc, &reg_id) == KERN_SUCCESS && reg_id != 0) {
            if ((vendor_id == 0 || (ok_v && v == vendor_id)) &&
                (device_id == 0 || (ok_d && d == device_id))) {
               best_id = reg_id;
               IOObjectRelease(svc);
               break;
            }
            if (best_id == 0)
               best_id = reg_id;
         }
         IOObjectRelease(svc);
      }
      IOObjectRelease(iter);
      if (best_id != 0)
         return best_id;
   }
   return 0;
}

static id<MTLDevice>
wsi_metal_select_device(const CAMetalLayer *metal_layer,
                        uint32_t vendor_id, uint32_t device_id)
{
   /* 1. Honor an explicitly attached layer device. */
   if (metal_layer && metal_layer.device)
      return [metal_layer.device retain];

   /* 2. Match MTLCopyAllDevices() by registryID, then (vendor_id, device_id),
    *    then vendor_id (preferring discrete over low-power iGPU). */
   NSArray<id<MTLDevice>> *devices = MTLCopyAllDevices();
   if (devices) {
      if ([devices count] > 0) {
         uint64_t target_reg_id = wsi_iokit_find_gpu_registry_id(vendor_id, device_id);
         id<MTLDevice> reg_match = nil;
         id<MTLDevice> pci_match = nil;
         id<MTLDevice> vendor_match = nil;

         for (id<MTLDevice> dev in devices) {
            uint64_t dev_reg_id = dev.registryID;
            if (target_reg_id != 0 && dev_reg_id == target_reg_id) {
               reg_match = dev;
               break;
            }
            if (dev_reg_id != 0 && (vendor_id != 0 || device_id != 0)) {
               CFMutableDictionaryRef id_match = IORegistryEntryIDMatching(dev_reg_id);
               if (id_match) {
                  io_service_t svc = IOServiceGetMatchingService(0, id_match);
                  if (svc != IO_OBJECT_NULL) {
                     uint32_t v = 0, d = 0;
                     bool ok_v = wsi_iokit_read_u32_prop(svc, CFSTR("vendor-id"), &v);
                     bool ok_d = wsi_iokit_read_u32_prop(svc, CFSTR("device-id"), &d);
                     IOObjectRelease(svc);
                     if (ok_v && ok_d &&
                         (vendor_id == 0 || v == vendor_id) &&
                         (device_id == 0 || d == device_id)) {
                        if (!pci_match)
                           pci_match = dev;
                     } else if (ok_v && vendor_id != 0 && v == vendor_id) {
                        if (!vendor_match || (vendor_match.isLowPower && !dev.isLowPower))
                           vendor_match = dev;
                     }
                  }
               }
            }
         }

         id<MTLDevice> picked = reg_match ?: (pci_match ?: vendor_match);
         if (picked) {
            [picked retain];
            [devices release];
            return picked;
         }
      }
      [devices release];
   }

   /* 3. Fall back to layer preferredDevice, then system default device. */
   if (metal_layer && metal_layer.preferredDevice)
      return [metal_layer.preferredDevice retain];

   return MTLCreateSystemDefaultDevice();
}

struct wsi_metal_layer_blit_context *
wsi_create_metal_layer_blit_context_for_gpu(const CAMetalLayer *metal_layer,
                                            uint32_t vendor_id,
                                            uint32_t device_id,
                                            VkResult *result)
{
   @autoreleasepool {
      struct wsi_metal_layer_blit_context *context = malloc(sizeof(struct wsi_metal_layer_blit_context));
      if (!context) {
         *result = VK_ERROR_OUT_OF_HOST_MEMORY;
         return NULL;
      }
      memset((void*)context, 0, sizeof(*context));

      context->device = wsi_metal_select_device(metal_layer, vendor_id, device_id);
      if (!context->device) {
         free(context);
         *result = VK_ERROR_INITIALIZATION_FAILED;
         return NULL;
      }
      if (metal_layer && metal_layer.device == nil)
         ((CAMetalLayer *)metal_layer).device = context->device;
      context->commandQueue = [context->device newCommandQueue];
      if (!context->commandQueue) {
         [context->device release];
         free(context);
         *result = VK_ERROR_INITIALIZATION_FAILED;
         return NULL;
      }

      *result = VK_SUCCESS;
      return context;
   }
}

struct wsi_metal_layer_blit_context *
wsi_create_metal_layer_blit_context(const CAMetalLayer *metal_layer, VkResult *result)
{
   return wsi_create_metal_layer_blit_context_for_gpu(metal_layer, 0, 0, result);
}

void
wsi_destroy_metal_layer_blit_context(struct wsi_metal_layer_blit_context *context)
{
   [context->commandQueue release];
   [context->device release];
   context->device = nil;
   context->commandQueue = nil;
   free(context);
}

void
wsi_metal_layer_wait_blit(struct wsi_metal_pending_blit *pending)
{
   if (!pending)
      return;

   @autoreleasepool {
      id<MTLCommandBuffer> commandBuffer = (id<MTLCommandBuffer>)pending->command_buffer;
      id<MTLBuffer> stagingBuffer = (id<MTLBuffer>)pending->staging_buffer;
      pending->command_buffer = NULL;
      pending->staging_buffer = NULL;

      if (commandBuffer != nil) {
         [commandBuffer waitUntilCompleted];
         [commandBuffer release];
      }
      if (stagingBuffer != nil)
         [stagingBuffer release];
   }
}

void
wsi_metal_layer_blit_and_present(struct wsi_metal_layer_blit_context *context,
   CAMetalDrawable **drawable_ptr, struct wsi_metal_pending_blit *pending,
   void *buffer, uint32_t width, uint32_t height, uint32_t row_pitch,
   double target_ca_sec)
{
   @autoreleasepool {
      if (pending && (pending->command_buffer || pending->staging_buffer))
         wsi_metal_layer_wait_blit(pending);

      if (!drawable_ptr || !*drawable_ptr)
         return;

      id<CAMetalDrawable> drawable = [(id<CAMetalDrawable>)*drawable_ptr autorelease];
      *drawable_ptr = nil;

      if (!drawable || !drawable.texture || !buffer)
         return;

      uint32_t tex_w = (uint32_t)drawable.texture.width;
      uint32_t tex_h = (uint32_t)drawable.texture.height;
      uint32_t copy_w = width < tex_w ? width : tex_w;
      uint32_t copy_h = height < tex_h ? height : tex_h;
      if (!copy_w || !copy_h)
         return;

      NSUInteger image_size = (NSUInteger)copy_h * (NSUInteger)row_pitch;
      id<MTLBuffer> image_buffer = [[context->device newBufferWithBytesNoCopy:buffer
         length:image_size
         options:MTLResourceStorageModeShared
         deallocator:nil] autorelease];

      if (image_buffer != nil) {
         id<MTLCommandBuffer> commandBuffer = [context->commandQueue commandBuffer];
         id<MTLBlitCommandEncoder> commandEncoder = commandBuffer ? [commandBuffer blitCommandEncoder] : nil;
         if (commandEncoder != nil) {
            [commandEncoder copyFromBuffer:image_buffer
               sourceOffset:0
               sourceBytesPerRow:row_pitch
               sourceBytesPerImage:image_size
               sourceSize:MTLSizeMake(copy_w, copy_h, 1)
               toTexture:drawable.texture
               destinationSlice:0
               destinationLevel:0
               destinationOrigin:MTLOriginMake(0, 0, 0)];
            [commandEncoder endEncoding];
            if (target_ca_sec > 0.0)
               [commandBuffer presentDrawable:drawable atTime:target_ca_sec];
            else
               [commandBuffer presentDrawable:drawable];
            [commandBuffer commit];
            if (pending) {
               /* Keep commandBuffer and its no-copy staging wrapper alive until this
                * swapchain image is re-acquired or destroyed so present never stalls. */
               pending->command_buffer = (void *)[commandBuffer retain];
               pending->staging_buffer = (void *)[image_buffer retain];
            } else {
               [commandBuffer waitUntilCompleted];
            }
            return;
         }
      }

      /* Fallback for non-importable IOKit mappings or >64 MiB surfaces (framebufferOnly == NO). */
      [drawable.texture replaceRegion:MTLRegionMake2D(0, 0, copy_w, copy_h)
                          mipmapLevel:0
                            withBytes:buffer
                          bytesPerRow:row_pitch];
      if (target_ca_sec > 0.0)
         [drawable presentAtTime:target_ca_sec];
      else
         [drawable present];
   }
}

void
wsi_metal_layer_present(CAMetalDrawable **drawable_ptr, double target_ca_sec)
{
   @autoreleasepool {
      id<CAMetalDrawable> drawable = [(id<CAMetalDrawable>)*drawable_ptr autorelease];
      if (target_ca_sec > 0.0)
         [drawable presentAtTime:target_ca_sec];
      else
         [drawable present];

      *drawable_ptr = nil;
   }
}

bool
wsi_metal_drawable_get_iosurface_info(CAMetalDrawable *drawable_ptr,
                                      struct wsi_metal_iosurface_info *out)
{
   if (!out)
      return false;
   memset(out, 0, sizeof(*out));
   if (!drawable_ptr)
      return false;

   @autoreleasepool {
      id<CAMetalDrawable> drawable = (id<CAMetalDrawable>)drawable_ptr;
      id<MTLTexture> tex = drawable.texture;
      if (!tex)
         return false;

      IOSurfaceRef surf = [tex iosurface];
      if (!surf)
         return false;

      uint32_t sid = IOSurfaceGetID(surf);
      void *base = IOSurfaceGetBaseAddressOfPlane(surf, 0);
      if (!base)
         base = IOSurfaceGetBaseAddress(surf);
      size_t pitch = IOSurfaceGetBytesPerRowOfPlane(surf, 0);
      if (!pitch)
         pitch = IOSurfaceGetBytesPerRow(surf);
      size_t alloc_size = IOSurfaceGetAllocSize(surf);
      size_t width = IOSurfaceGetWidth(surf);
      size_t height = IOSurfaceGetHeight(surf);

      if (sid == 0 || !base || !pitch || !alloc_size || !width || !height)
         return false;

      /* Guardrail #2 (16091f9): CFRetain ONLY — NEVER IOSurfaceIncrementUseCount. */
      CFRetain(surf);
      out->iosurface_ref = (void *)surf;
      out->iosurface_id = sid;
      out->base_va = base;
      out->alloc_size = alloc_size;
      out->bytes_per_row = (uint32_t)pitch;
      out->width = (uint32_t)width;
      out->height = (uint32_t)height;
      out->mtl_format = (uint32_t)tex.pixelFormat;
      return true;
   }
}

void
wsi_metal_iosurface_release(void *iosurface_ref)
{
   if (iosurface_ref)
      CFRelease((IOSurfaceRef)iosurface_ref);
}

void
wsi_metal_iosurface_bump_seed(void *iosurface_ref)
{
   if (!iosurface_ref)
      return;
   IOSurfaceRef surf = (IOSurfaceRef)iosurface_ref;
   IOSurfaceLock(surf, kIOSurfaceLockAvoidSync, NULL);
   IOSurfaceUnlock(surf, kIOSurfaceLockAvoidSync, NULL);
}

void
wsi_metal_layer_make_queue_resident(const CAMetalLayer *metal_layer,
   void *mtl4_command_queue)
{
/* Metal4 was introduced in macOS26 */
#if defined(MAC_OS_VERSION_26_0) && __MAC_OS_X_VERSION_MIN_REQUIRED >= MAC_OS_VERSION_26_0
   @autoreleasepool {
      id<MTL4CommandQueue> queue = (id<MTL4CommandQueue>)mtl4_command_queue;
      [queue addResidencySet:metal_layer.residencySet];
      [metal_layer.residencySet requestResidency];
   }
#endif
}

void
wsi_metal_layer_remove_queue_resident(const CAMetalLayer *metal_layer,
   void *mtl4_command_queue)
{
/* Metal4 was introduced in macOS26 */
#if defined(MAC_OS_VERSION_26_0) && __MAC_OS_X_VERSION_MIN_REQUIRED >= MAC_OS_VERSION_26_0
   @autoreleasepool {
      id<MTL4CommandQueue> queue = (id<MTL4CommandQueue>)mtl4_command_queue;
      [queue removeResidencySet:metal_layer.residencySet];
   }
#endif
}
