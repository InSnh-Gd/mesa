/*
 * Copyright 2026 Garnet Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#define GLhandleARB AppleGLhandleARB
#import <AppKit/AppKit.h>
#undef GLhandleARB
#import <CoreGraphics/CoreGraphics.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CATransaction.h>
#include <dispatch/dispatch.h>

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <vulkan/vulkan.h>

#include "dri_screen.h"
#include "dri_util.h"
#include "egl_dri2.h"
#include "eglglobals.h"
#include "kopper_interface.h"
#include "loader.h"
#include "main/glconfig.h"
#include "util/format/u_format.h"
#include "util/macros.h"

_Static_assert(sizeof(struct kopper_vk_surface_create_storage) >=
               sizeof(VkMetalSurfaceCreateInfoEXT),
               "kopper_vk_surface_create_storage too small");

/* Formats backed directly by CAMetalLayer / VK_EXT_metal_surface. */
static const enum pipe_format macos_window_visuals[] = {
   PIPE_FORMAT_BGRA8888_UNORM,
   PIPE_FORMAT_BGRX8888_UNORM,
   PIPE_FORMAT_BGRA8888_SRGB,
   PIPE_FORMAT_BGRX8888_SRGB,
   PIPE_FORMAT_B10G10R10A2_UNORM,
   PIPE_FORMAT_B10G10R10X2_UNORM,
   PIPE_FORMAT_R10G10B10A2_UNORM,
   PIPE_FORMAT_R10G10B10X2_UNORM,
   PIPE_FORMAT_R16G16B16A16_FLOAT,
   PIPE_FORMAT_R16G16B16X16_FLOAT,
};

static int
macos_window_visual_index(enum pipe_format format)
{
   for (unsigned i = 0; i < ARRAY_SIZE(macos_window_visuals); i++) {
      if (macos_window_visuals[i] == format)
         return (int)i;
   }
   return -1;
}

static inline void
macos_run_on_main_thread_sync(void (^block)(void))
{
   if ([NSThread isMainThread]) {
      block();
   } else {
      dispatch_sync(dispatch_get_main_queue(), block);
   }
}

static bool
macos_should_present_opaque(struct dri2_egl_surface *dri2_surf, CALayer *layer)
{
   if (dri2_surf->base.PresentOpaque)
      return true;

   const char *env = getenv("GARNET_GL_OPAQUE");
   if (env && strcmp(env, "0") == 0)
      return false;

   /* Match NSOpenGL default: opaque windows ignore framebuffer alpha (many
    * desktop OpenGL games leave alpha = 0 when alpha writes are masked).
    * Respect explicitly transparent NSWindows (e.g. GLFW_TRANSPARENT_FRAMEBUFFER).
    */
   if (layer && [NSThread isMainThread]) {
      id delegate = layer.delegate;
      if ([delegate isKindOfClass:[NSView class]]) {
         NSView *view = (NSView *)delegate;
         if (view.window && ![view.window isOpaque])
            return false;
      }
   }

   return true;
}

static void
macos_sync_layer_geometry(struct dri2_egl_surface *dri2_surf, int *out_w, int *out_h)
{
   @autoreleasepool {
      CAMetalLayer *metal_layer = (CAMetalLayer *)dri2_surf->macos_metal_layer;
      CALayer *parent_layer = (CALayer *)dri2_surf->macos_parent_layer;

      if (!metal_layer) {
         if (out_w)
            *out_w = dri2_surf->base.Width;
         if (out_h)
            *out_h = dri2_surf->base.Height;
         return;
      }

      CGSize size;
      CGFloat scale;

      if (parent_layer) {
         CGRect pbounds = parent_layer.bounds;
         CGFloat pscale = parent_layer.contentsScale;
         if (pscale <= 0.0)
            pscale = 1.0;

         if (!CGRectEqualToRect(metal_layer.frame, pbounds) ||
             fabs(metal_layer.contentsScale - pscale) > 0.001) {
            if ([NSThread isMainThread]) {
               [CATransaction begin];
               [CATransaction setDisableActions:YES];
               metal_layer.frame = pbounds;
               metal_layer.contentsScale = pscale;
               [CATransaction commit];
            } else {
               /* Mutate layer frame/scale asynchronously on the main thread to
                * avoid both AppKit/CA main-thread races and swap-time deadlocks
                * when the main thread is waiting on the render thread.
                */
               dispatch_async(dispatch_get_main_queue(), ^{
                  @autoreleasepool {
                     [CATransaction begin];
                     [CATransaction setDisableActions:YES];
                     metal_layer.frame = pbounds;
                     metal_layer.contentsScale = pscale;
                     [CATransaction commit];
                  }
               });
            }
         }

         size = pbounds.size;
         scale = pscale;
      } else {
         size = metal_layer.bounds.size;
         scale = metal_layer.contentsScale;
         if (scale <= 0.0)
            scale = 1.0;
      }

      int w = 0;
      int h = 0;
      if (!isfinite(scale) || scale <= 0.0)
         scale = 1.0;
      if (isfinite(size.width) && size.width > 0.0) {
         long rw = lround(size.width * scale);
         w = (rw > 0) ? (int)MIN2(rw, INT_MAX) : 1;
      }
      if (isfinite(size.height) && size.height > 0.0) {
         long rh = lround(size.height * scale);
         h = (rh > 0) ? (int)MIN2(rh, INT_MAX) : 1;
      }

      if (out_w)
         *out_w = w;
      if (out_h)
         *out_h = h;
   }
}

static bool
macos_attach_metal_layer(struct dri2_egl_surface *dri2_surf, void *native_window)
{
   if (!native_window)
      return false;

   __block bool ok = false;

   /* AppKit requires NSView / NSWindow / layer-backing queries and mutations
    * (wantsLayer, view.layer, view.window.backingScaleFactor, addSublayer) to
    * run on the main thread; background render threads (e.g. LWJGL/GLFW) must
    * dispatch synchronously to the main queue.
    */
   macos_run_on_main_thread_sync(^{
      @autoreleasepool {
         id obj = (id)native_window;
         CAMetalLayer *metal_layer = nil;
         CALayer *parent_layer = nil;
         CALayer *policy_layer = nil;
         bool owns_sublayer = false;

         if ([obj isKindOfClass:[CAMetalLayer class]]) {
            metal_layer = (CAMetalLayer *)obj;
            policy_layer = metal_layer;
         } else if ([obj isKindOfClass:[NSView class]]) {
            NSView *view = (NSView *)obj;
            if (!view.wantsLayer)
               view.wantsLayer = YES;
            if ([view.layer isKindOfClass:[CAMetalLayer class]]) {
               metal_layer = (CAMetalLayer *)view.layer;
               policy_layer = metal_layer;
            } else {
               parent_layer = view.layer;
               if (!parent_layer)
                  return;
               policy_layer = parent_layer;
               metal_layer = [CAMetalLayer layer];
               if (!metal_layer)
                  return;
               CGFloat scale = parent_layer.contentsScale;
               if (scale <= 0.0 && view.window)
                  scale = view.window.backingScaleFactor;
               if (scale <= 0.0)
                  scale = 1.0;
               [CATransaction begin];
               [CATransaction setDisableActions:YES];
               metal_layer.frame = parent_layer.bounds;
               metal_layer.contentsScale = scale;
               metal_layer.autoresizingMask =
                  kCALayerWidthSizable | kCALayerHeightSizable;
               [parent_layer addSublayer:metal_layer];
               [CATransaction commit];
               owns_sublayer = true;
            }
         } else if ([obj isKindOfClass:[CALayer class]]) {
            parent_layer = (CALayer *)obj;
            policy_layer = parent_layer;
            metal_layer = [CAMetalLayer layer];
            if (!metal_layer)
               return;
            CGFloat scale = parent_layer.contentsScale;
            if (scale <= 0.0)
               scale = 1.0;
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            metal_layer.frame = parent_layer.bounds;
            metal_layer.contentsScale = scale;
            metal_layer.autoresizingMask =
               kCALayerWidthSizable | kCALayerHeightSizable;
            [parent_layer addSublayer:metal_layer];
            [CATransaction commit];
            owns_sublayer = true;
         } else {
            return;
         }

         bool present_opaque = macos_should_present_opaque(dri2_surf, policy_layer);

         [CATransaction begin];
         [CATransaction setDisableActions:YES];
         metal_layer.opaque = present_opaque ? YES : NO;
         if (present_opaque && metal_layer.backgroundColor == NULL)
            metal_layer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
         [CATransaction commit];

         dri2_surf->macos_metal_layer = (void *)[metal_layer retain];
         dri2_surf->macos_parent_layer =
            parent_layer ? (void *)[parent_layer retain] : NULL;
         dri2_surf->macos_owns_sublayer = owns_sublayer;
         dri2_surf->macos_present_opaque = present_opaque;
         ok = true;
      }
   });

   return ok;
}

static void
macos_detach_metal_layer(struct dri2_egl_surface *dri2_surf)
{
   CAMetalLayer *metal_layer = (CAMetalLayer *)dri2_surf->macos_metal_layer;
   CALayer *parent_layer = (CALayer *)dri2_surf->macos_parent_layer;
   bool owns_sublayer = dri2_surf->macos_owns_sublayer;

   dri2_surf->macos_metal_layer = NULL;
   dri2_surf->macos_parent_layer = NULL;
   dri2_surf->macos_owns_sublayer = false;

   if (!metal_layer && !parent_layer)
      return;

   if ([NSThread isMainThread]) {
      @autoreleasepool {
         if (metal_layer) {
            if (owns_sublayer) {
               [CATransaction begin];
               [CATransaction setDisableActions:YES];
               [metal_layer removeFromSuperlayer];
               [CATransaction commit];
            }
            [metal_layer release];
         }
         if (parent_layer)
            [parent_layer release];
      }
   } else {
      /* Dispatch asynchronously to the main queue so layer-tree detachment and
       * final release happen on the main thread without deadlocking if the main
       * thread is joining this render thread during shutdown.
       */
      dispatch_async(dispatch_get_main_queue(), ^{
         @autoreleasepool {
            if (metal_layer) {
               if (owns_sublayer) {
                  [CATransaction begin];
                  [CATransaction setDisableActions:YES];
                  [metal_layer removeFromSuperlayer];
                  [CATransaction commit];
               }
               [metal_layer release];
            }
            if (parent_layer)
               [parent_layer release];
         }
      });
   }
}

static void
macos_kopper_set_surface_create_info(void *_draw, struct kopper_loader_info *ci)
{
   struct dri2_egl_surface *dri2_surf = _draw;

   if (dri2_surf->base.Type != EGL_WINDOW_BIT || !dri2_surf->macos_metal_layer)
      return;

   VkMetalSurfaceCreateInfoEXT *metal = (VkMetalSurfaceCreateInfoEXT *)&ci->bos;
   metal->sType = VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT;
   metal->pNext = NULL;
   metal->flags = 0;
   metal->pLayer = (CAMetalLayer *)dri2_surf->macos_metal_layer;
   ci->has_alpha = dri2_surf->base.Config && dri2_surf->base.Config->AlphaSize > 0;
   ci->present_opaque = dri2_surf->macos_present_opaque;
}

static void
macos_kopper_get_drawable_info(struct dri_drawable *draw, int *w, int *h,
                               void *loaderPrivate)
{
   struct dri2_egl_surface *dri2_surf = loaderPrivate;
   (void)draw;

   if (dri2_surf->base.Type == EGL_WINDOW_BIT && dri2_surf->macos_metal_layer) {
      macos_sync_layer_geometry(dri2_surf, w, h);
      dri2_surf->base.Width = *w;
      dri2_surf->base.Height = *h;
      if (*w <= 0)
         *w = 1;
      if (*h <= 0)
         *h = 1;
   } else {
      *w = dri2_surf->base.Width > 0 ? dri2_surf->base.Width : 1;
      *h = dri2_surf->base.Height > 0 ? dri2_surf->base.Height : 1;
   }
}

static unsigned
macos_kopper_get_capability(void *loaderPrivate, enum dri_loader_cap cap)
{
   (void)loaderPrivate;

   switch (cap) {
   case DRI_LOADER_CAP_FP16:
      return 1;
   case DRI_LOADER_CAP_RGBA_ORDERING:
      return 1;
   default:
      return 0;
   }
}

static const __DRIkopperLoaderExtension macos_kopper_loader_extension = {
   .SetSurfaceCreateInfo = macos_kopper_set_surface_create_info,
   .GetDrawableInfo = macos_kopper_get_drawable_info,
   .getCapability = macos_kopper_get_capability,
};

static const struct dri_loader_funcs macos_kopper_loader_funcs = {
   .image_lookup = &image_lookup_extension,
   .kopper = &macos_kopper_loader_extension,
};

static EGLBoolean
dri2_macos_swap_interval(struct _egl_display *disp, struct _egl_surface *surf,
                         EGLint interval)
{
   struct dri2_egl_surface *dri2_surf = dri2_egl_surface(surf);
   (void)disp;

   if (surf->Type == EGL_WINDOW_BIT && dri2_surf->dri_drawable)
      kopperSetSwapInterval(dri2_surf->dri_drawable, interval);

   return EGL_TRUE;
}

static struct _egl_surface *
dri2_macos_create_surface(struct _egl_display *disp, EGLint type,
                          struct _egl_config *conf, void *native_surface,
                          const EGLint *attrib_list)
{
   struct dri2_egl_display *dri2_dpy = dri2_egl_display(disp);
   struct dri2_egl_config *dri2_conf = dri2_egl_config(conf);
   struct dri2_egl_surface *dri2_surf;
   const struct dri_config *config;

   dri2_surf = calloc(1, sizeof *dri2_surf);
   if (!dri2_surf) {
      _eglError(EGL_BAD_ALLOC, "dri2_macos_create_surface");
      return NULL;
   }

   if (!dri2_init_surface(&dri2_surf->base, disp, type, conf, attrib_list,
                          false, native_surface))
      goto cleanup_alloc;

   config = dri2_get_dri_config(dri2_conf, type, dri2_surf->base.GLColorspace);
   if (!config) {
      _eglError(EGL_BAD_MATCH,
                "Unsupported surfacetype/colorspace configuration");
      goto cleanup_surf;
   }

   if (type == EGL_WINDOW_BIT) {
      if (!macos_attach_metal_layer(dri2_surf, native_surface)) {
         _eglError(EGL_BAD_NATIVE_WINDOW, "eglCreateWindowSurface");
         goto cleanup_surf;
      }

      int w = 0, h = 0;
      macos_sync_layer_geometry(dri2_surf, &w, &h);
      dri2_surf->base.Width = w > 0 ? w : 1;
      dri2_surf->base.Height = h > 0 ? h : 1;
   } else {
      dri2_surf->visual = dri2_image_format_for_pbuffer_config(dri2_dpy, config);
      if (dri2_surf->visual == PIPE_FORMAT_NONE) {
         _eglError(EGL_BAD_MATCH, "Unsupported pbuffer format");
         goto cleanup_surf;
      }
   }

   if (!dri2_create_drawable(dri2_dpy, config, dri2_surf, dri2_surf))
      goto cleanup_layer;

   if (type == EGL_WINDOW_BIT) {
      dri2_surf->base.SwapInterval = dri2_dpy->default_swap_interval;
      dri2_macos_swap_interval(disp, &dri2_surf->base,
                               dri2_dpy->default_swap_interval);
   }

   return &dri2_surf->base;

cleanup_layer:
   macos_detach_metal_layer(dri2_surf);
cleanup_surf:
   dri2_fini_surface(&dri2_surf->base);
cleanup_alloc:
   free(dri2_surf);
   return NULL;
}

static struct _egl_surface *
dri2_macos_create_window_surface(struct _egl_display *disp,
                                 struct _egl_config *conf,
                                 void *native_window,
                                 const EGLint *attrib_list)
{
   return dri2_macos_create_surface(disp, EGL_WINDOW_BIT, conf, native_window,
                                    attrib_list);
}

static struct _egl_surface *
dri2_macos_create_pbuffer_surface(struct _egl_display *disp,
                                  struct _egl_config *conf,
                                  const EGLint *attrib_list)
{
   return dri2_macos_create_surface(disp, EGL_PBUFFER_BIT, conf, NULL,
                                    attrib_list);
}

static EGLBoolean
dri2_macos_destroy_surface(struct _egl_display *disp, struct _egl_surface *surf)
{
   struct dri2_egl_surface *dri2_surf = dri2_egl_surface(surf);
   (void)disp;

   if (dri2_surf->dri_drawable)
      driDestroyDrawable(dri2_surf->dri_drawable);

   macos_detach_metal_layer(dri2_surf);
   dri2_fini_surface(surf);
   free(dri2_surf);
   return EGL_TRUE;
}

static EGLBoolean
dri2_macos_swap_buffers(struct _egl_display *disp, struct _egl_surface *draw,
                        const EGLint *rects, EGLint n_rects)
{
   struct dri2_egl_surface *dri2_surf = dri2_egl_surface(draw);
   (void)disp;

   if (draw->Type != EGL_WINDOW_BIT)
      return EGL_TRUE;

   macos_sync_layer_geometry(dri2_surf, NULL, NULL);

   int64_t ret = kopperSwapBuffers(
      dri2_surf->dri_drawable,
      __DRI2_FLUSH_CONTEXT | __DRI2_FLUSH_INVALIDATE_ANCILLARY,
      n_rects, rects);
   if (ret < 0)
      return _eglError(EGL_BAD_SURFACE, "eglSwapBuffers");

   kopperQuerySurfaceSize(dri2_surf->dri_drawable,
                          &dri2_surf->base.Width,
                          &dri2_surf->base.Height);
   return EGL_TRUE;
}

static EGLint
dri2_macos_query_buffer_age(struct _egl_display *disp, struct _egl_surface *surf)
{
   struct dri2_egl_surface *dri2_surf = dri2_egl_surface(surf);
   (void)disp;

   if (surf->Type != EGL_WINDOW_BIT || !dri2_surf->dri_drawable)
      return 0;

   return kopperQueryBufferAge(dri2_surf->dri_drawable);
}

static EGLBoolean
dri2_macos_query_surface(struct _egl_display *disp, struct _egl_surface *surf,
                         EGLint attribute, EGLint *value)
{
   struct dri2_egl_surface *dri2_surf = dri2_egl_surface(surf);

   if (surf->Type == EGL_WINDOW_BIT &&
       (attribute == EGL_WIDTH || attribute == EGL_HEIGHT)) {
      int w = surf->Width;
      int h = surf->Height;
      macos_sync_layer_geometry(dri2_surf, &w, &h);
      surf->Width = w;
      surf->Height = h;
   }

   return _eglQuerySurface(disp, surf, attribute, value);
}

static const struct dri2_egl_display_vtbl dri2_macos_display_vtbl = {
   .create_window_surface = dri2_macos_create_window_surface,
   .create_pbuffer_surface = dri2_macos_create_pbuffer_surface,
   .destroy_surface = dri2_macos_destroy_surface,
   .create_image = dri2_create_image_khr,
   .swap_interval = dri2_macos_swap_interval,
   .swap_buffers = dri2_macos_swap_buffers,
   .query_buffer_age = dri2_macos_query_buffer_age,
   .query_surface = dri2_macos_query_surface,
};

static void
macos_add_configs_for_visuals(struct _egl_display *disp)
{
   struct dri2_egl_display *dri2_dpy = dri2_egl_display(disp);
   unsigned int format_count[ARRAY_SIZE(macos_window_visuals)] = {0};

   for (unsigned i = 0; dri2_dpy->driver_configs[i] != NULL; i++) {
      struct gl_config *gl_config =
         (struct gl_config *)dri2_dpy->driver_configs[i];
      int idx = macos_window_visual_index(gl_config->color_format);
      if (idx == -1)
         continue;

      /* Keep 8-bpc BGRA/BGRX configs in select group 0 so standard EGL callers
       * receive standard 8-bit swapchains before 10-bit or FP16 formats.
       */
      EGLint config_group = (idx <= 3) ? 0 : 1;
      const EGLint attr_list[] = {
         EGL_CONFIG_SELECT_GROUP_EXT, config_group,
         EGL_NONE,
      };

      struct dri2_egl_config *dri2_conf = dri2_add_config(
         disp, dri2_dpy->driver_configs[i],
         EGL_WINDOW_BIT | EGL_PBUFFER_BIT, attr_list);
      if (dri2_conf)
         format_count[idx]++;
   }

   for (unsigned i = 0; i < ARRAY_SIZE(format_count); i++) {
      if (!format_count[i]) {
         _eglLog(_EGL_DEBUG, "macOS EGL: no DRI config for %s",
                 util_format_name(macos_window_visuals[i]));
      }
   }

   /* Also expose standard offscreen pbuffer configs. */
   dri2_add_pbuffer_configs_for_visuals(disp);
}

EGLBoolean
dri2_initialize_macos(struct _egl_display *disp)
{
   struct dri2_egl_display *dri2_dpy = dri2_egl_display(disp);
   const char *err = "DRI2: failed to initialize macOS EGL display";

   dri2_dpy->fd_render_gpu = -1;
   dri2_dpy->fd_display_gpu = -1;
   dri2_dpy->driver_name = strdup("zink");
   if (!dri2_dpy->driver_name) {
      err = "DRI2: out of memory allocating driver name";
      goto cleanup;
   }

   dri2_detect_swrast_kopper(disp);
   if (!dri2_dpy->kopper) {
      err = "DRI2: macOS EGL requires Zink kopper (ensure LIBGL_KOPPER_DISABLE is unset)";
      goto cleanup;
   }

   dri2_dpy->loader_funcs = &macos_kopper_loader_funcs;

   if (!dri2_create_screen(disp)) {
      err = "DRI2: failed to create Zink kopper screen on macOS";
      goto cleanup;
   }

   if (!dri2_setup_device(disp, EGL_TRUE)) {
      err = "DRI2: failed to setup EGLDevice";
      goto cleanup;
   }

   dri2_setup_screen(disp);
   dri2_setup_swap_interval(disp, 1);

   disp->Extensions.EXT_buffer_age = EGL_TRUE;
   disp->Extensions.EXT_present_opaque = EGL_TRUE;
   disp->Extensions.EXT_swap_buffers_with_damage = EGL_TRUE;

   macos_add_configs_for_visuals(disp);

   dri2_dpy->vtbl = &dri2_macos_display_vtbl;
   return EGL_TRUE;

cleanup:
   return _eglError(EGL_NOT_INITIALIZED, err);
}

void
dri2_teardown_macos(struct dri2_egl_display *dri2_dpy)
{
   (void)dri2_dpy;
}
