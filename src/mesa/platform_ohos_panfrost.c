/*
 * Mesa 3-D graphics library
 *
 * OpenHarmony / HarmonyOS EGL platform for Mesa 26.
 *
 * dream2lte (Galaxy S8+, Mali-G71 on panfrost) variant of the hmos2sweet
 * hardware platform. Ported for the HarmonyOS bring-up on the Redmi Note 10 Pro (sweet) from
 * the OpenHarmony third_party_mesa3d platform_ohos.c (Copyright (c) 2021
 * Huawei Device Co., Ltd.), which in turn is based on platform_android:
 *
 * Copyright (C) 2010-2011 Chia-I Wu <olvaffe@gmail.com>
 * Copyright (C) 2010-2011 LunarG Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <xf86drm.h>
#include <drm-uapi/drm_fourcc.h>

#include "util/compiler.h"
#include "util/libsync.h"
#include "util/log.h"
#include "util/os_file.h"
#include "util/u_debug.h"

#include "main/glconfig.h"
/* before egl_dri2.h: it #defines ANativeWindow -> NativeWindow for the surface members */
#include "platform_ohos.h"
#include "egl_dri2.h"
#include "eglglobals.h"
#include "loader.h"
#include "loader_dri_helper.h"
#include "dri_util.h"

/* ------------------------------------------------------------------------ */
/* native buffer -> dma-buf description                                     */
/* ------------------------------------------------------------------------ */

static int
ohos_get_fourcc(int native)
{
   switch (native) {
   case PIXEL_FMT_RGB_565:
      return DRM_FORMAT_RGB565;
   case PIXEL_FMT_BGRA_8888:
      return DRM_FORMAT_ARGB8888;
   case PIXEL_FMT_BGRX_8888:
      return DRM_FORMAT_XRGB8888;
   case PIXEL_FMT_RGBA_8888:
      return DRM_FORMAT_ABGR8888;
   case PIXEL_FMT_RGBX_8888:
      return DRM_FORMAT_XBGR8888;
   case PIXEL_FMT_YCBCR_420_SP:
      return DRM_FORMAT_NV12;
   case PIXEL_FMT_YCRCB_420_SP:
      return DRM_FORMAT_NV21;
   case PIXEL_FMT_YCBCR_420_P:
      return DRM_FORMAT_YUV420;
   case PIXEL_FMT_YCRCB_420_P:
      return DRM_FORMAT_YVU420;
   case 34: /* PIXEL_FMT_RGBA_1010102 (HDR photos): R in the low bits */
      return DRM_FORMAT_ABGR2101010;
   default:
      _eglLog(_EGL_WARNING, "ohos: unsupported native buffer format 0x%x",
              native);
      return -1;
   }
}

static struct dri_image *
ohos_create_image_from_native_buffer(_EGLDisplay *disp,
                                     struct ANativeWindowBuffer *buf,
                                     void *priv)
{
   struct dri2_egl_display *dri2_dpy = dri2_egl_display(disp);
   BufferHandle *handle = GetBufferHandleFromNative(buf);
   unsigned error;

   if (!handle || handle->fd < 0) {
      _eglLog(_EGL_WARNING, "ohos: native buffer without dma-buf");
      return NULL;
   }

   int fourcc = ohos_get_fourcc(handle->format);
   if (fourcc < 0 || handle->stride <= 0)
      return NULL;

   int fds[4] = {handle->fd, -1, -1, -1};
   int strides[4] = {handle->stride, 0, 0, 0};
   int offsets[4] = {0, 0, 0, 0};
   int nplanes = 1;
   /* sweet gralloc: YUV planes packed one after the other in the same
    * dma-buf, luma pitch = stride, luma height = buffer height */
   int ysize = handle->stride * handle->height;
   switch (fourcc) {
   case DRM_FORMAT_NV12:
   case DRM_FORMAT_NV21:
      nplanes = 2;
      fds[1] = handle->fd;
      strides[1] = handle->stride;
      offsets[1] = ysize;
      break;
   case DRM_FORMAT_YUV420:
   case DRM_FORMAT_YVU420:
      nplanes = 3;
      fds[1] = fds[2] = handle->fd;
      strides[1] = strides[2] = handle->stride / 2;
      offsets[1] = ysize;
      offsets[2] = ysize + (handle->stride / 2) * ((handle->height + 1) / 2);
      break;
   default:
      break;
   }

   struct dri_image *img = dri2_from_dma_bufs(
      dri2_dpy->dri_screen_render_gpu, handle->width, handle->height, fourcc,
      DRM_FORMAT_MOD_LINEAR, fds, nplanes, strides, offsets,
      __DRI_YUV_COLOR_SPACE_ITU_REC601, __DRI_YUV_NARROW_RANGE,
      __DRI_YUV_CHROMA_SITING_0, __DRI_YUV_CHROMA_SITING_0, 0, &error, priv);
   if (!img) {
      img = dri2_from_dma_bufs(
         dri2_dpy->dri_screen_render_gpu, handle->width, handle->height,
         fourcc, DRM_FORMAT_MOD_INVALID, fds, nplanes, strides, offsets,
         __DRI_YUV_COLOR_SPACE_ITU_REC601, __DRI_YUV_NARROW_RANGE,
         __DRI_YUV_CHROMA_SITING_0, __DRI_YUV_CHROMA_SITING_0, 0, &error,
         priv);
   }
   if (!img)
      _eglLog(_EGL_WARNING,
              "ohos: dma-buf import failed (%dx%d fmt %d stride %d err %u)",
              handle->width, handle->height, handle->format, handle->stride,
              error);
   return img;
}

/* ------------------------------------------------------------------------ */
/* window surfaces                                                          */
/* ------------------------------------------------------------------------ */

static void
handle_in_fence_fd(struct dri2_egl_surface *dri2_surf, struct dri_image *img)
{
   _EGLDisplay *disp = dri2_surf->base.Resource.Display;
   struct dri2_egl_display *dri2_dpy = dri2_egl_display(disp);

   if (dri2_surf->in_fence_fd < 0)
      return;

   validate_fence_fd(dri2_surf->in_fence_fd);

   if (dri2_dpy->has_native_fence_fd) {
      dri2_set_in_fence_fd(img, dri2_surf->in_fence_fd);
   } else {
      sync_wait(dri2_surf->in_fence_fd, -1);
   }
}

static void
close_in_fence_fd(struct dri2_egl_surface *dri2_surf)
{
   validate_fence_fd(dri2_surf->in_fence_fd);
   if (dri2_surf->in_fence_fd >= 0)
      close(dri2_surf->in_fence_fd);
   dri2_surf->in_fence_fd = -1;
}

static EGLBoolean
ohos_window_dequeue_buffer(struct dri2_egl_surface *dri2_surf)
{
   int fence_fd = -1;

   if (ANativeWindow_dequeueBuffer(dri2_surf->window, &dri2_surf->buffer,
                                   &fence_fd))
      return EGL_FALSE;

   /* Hold the buffer until it is queued or cancelled: a client that resizes its window in between (ArkWeb) makes
    * the window drop its cached buffers, and queueing the freed one crashed in ProducerSurface::FlushBuffer. */
   NativeObjectReference(dri2_surf->buffer);

   close_in_fence_fd(dri2_surf);
   validate_fence_fd(fence_fd);
   dri2_surf->in_fence_fd = fence_fd;

   EGLBoolean updated = EGL_FALSE;
   for (int i = 0; i < dri2_surf->color_buffers_count; i++) {
      if (!dri2_surf->color_buffers[i].buffer)
         dri2_surf->color_buffers[i].buffer = dri2_surf->buffer;
      if (dri2_surf->color_buffers[i].buffer == dri2_surf->buffer) {
         dri2_surf->back = &dri2_surf->color_buffers[i];
         updated = EGL_TRUE;
         break;
      }
   }

   if (!updated) {
      for (int i = 0; i < dri2_surf->color_buffers_count; i++) {
         dri2_surf->color_buffers[i].buffer = NULL;
         dri2_surf->color_buffers[i].age = 0;
      }
      dri2_surf->color_buffers[0].buffer = dri2_surf->buffer;
      dri2_surf->back = &dri2_surf->color_buffers[0];
   }

   return EGL_TRUE;
}

static EGLBoolean
ohos_window_enqueue_buffer(_EGLDisplay *disp,
                           struct dri2_egl_surface *dri2_surf)
{
   /* The consumer (render_service / composer) owns the fence afterwards. */
   int fence_fd = dri2_surf->out_fence_fd;
   dri2_surf->out_fence_fd = -1;

   /* eglSwapBuffers already dropped the display lock (egl_relax) */
   ANativeWindow_queueBuffer(dri2_surf->window, dri2_surf->buffer, fence_fd);
   NativeObjectUnreference(dri2_surf->buffer);

   dri2_surf->buffer = NULL;
   dri2_surf->back = NULL;

   if (dri2_surf->dri_image_back) {
      dri2_destroy_image(dri2_surf->dri_image_back);
      dri2_surf->dri_image_back = NULL;
   }

   return EGL_TRUE;
}

static void
ohos_window_cancel_buffer(struct dri2_egl_surface *dri2_surf)
{
   int fence_fd = dri2_surf->out_fence_fd;

   dri2_surf->out_fence_fd = -1;
   int ret = ANativeWindow_cancelBuffer(dri2_surf->window, dri2_surf->buffer,
                                        fence_fd);
   NativeObjectUnreference(dri2_surf->buffer);
   dri2_surf->buffer = NULL;
   if (ret < 0) {
      _eglLog(_EGL_WARNING, "ohos: NativeWindowCancelBuffer failed");
      dri2_surf->base.Lost = EGL_TRUE;
   }

   close_in_fence_fd(dri2_surf);
}

static _EGLSurface *
ohos_create_surface(_EGLDisplay *disp, EGLint type, _EGLConfig *conf,
                    void *native_window, const EGLint *attrib_list)
{
   struct dri2_egl_display *dri2_dpy = dri2_egl_display(disp);
   struct dri2_egl_config *dri2_conf = dri2_egl_config(conf);
   struct dri2_egl_surface *dri2_surf;
   struct ANativeWindow *window = native_window;
   const struct dri_config *config;

   dri2_surf = calloc(1, sizeof *dri2_surf);
   if (!dri2_surf) {
      _eglError(EGL_BAD_ALLOC, "ohos_create_surface");
      return NULL;
   }

   dri2_surf->in_fence_fd = -1;

   if (!dri2_init_surface(&dri2_surf->base, disp, type, conf, attrib_list, true,
                          native_window))
      goto cleanup_surface;

   if (type == EGL_WINDOW_BIT) {
      int format = ANativeWindow_getFormat(window);
      if (format < 0) {
         _eglError(EGL_BAD_NATIVE_WINDOW, "ohos_create_surface");
         goto cleanup_surface;
      }

      /* OpenHarmony surfaces use up to 3 buffers by default; keep a few spare
       * slots so buffer age tracking survives queue size changes.
       */
      int buffer_count = 5;
      dri2_surf->color_buffers =
         calloc(buffer_count, sizeof(*dri2_surf->color_buffers));
      if (!dri2_surf->color_buffers) {
         _eglError(EGL_BAD_ALLOC, "ohos_create_surface");
         goto cleanup_surface;
      }
      dri2_surf->color_buffers_count = buffer_count;

      if (format != dri2_conf->base.NativeVisualID) {
         _eglLog(_EGL_DEBUG, "ohos: native format mismatch: 0x%x != 0x%x",
                 format, dri2_conf->base.NativeVisualID);
      }

      int32_t height = 0, width = 0;
      NativeWindowHandleOpt(window, GET_BUFFER_GEOMETRY, &height, &width);
      dri2_surf->base.Width = width;
      dri2_surf->base.Height = height;
   }

   config = dri2_get_dri_config(dri2_conf, type, dri2_surf->base.GLColorspace);
   if (!config) {
      _eglError(EGL_BAD_MATCH,
                "Unsupported surfacetype/colorspace configuration");
      goto cleanup_surface;
   }

   if (!dri2_create_drawable(dri2_dpy, config, dri2_surf, dri2_surf))
      goto cleanup_surface;

   if (window) {
      ANativeWindow_acquire(window);
      dri2_surf->window = window;
   }

   return &dri2_surf->base;

cleanup_surface:
   if (dri2_surf->color_buffers_count)
      free(dri2_surf->color_buffers);
   free(dri2_surf);

   return NULL;
}

static _EGLSurface *
ohos_create_window_surface(_EGLDisplay *disp, _EGLConfig *conf,
                           void *native_window, const EGLint *attrib_list)
{
   return ohos_create_surface(disp, EGL_WINDOW_BIT, conf, native_window,
                              attrib_list);
}

static _EGLSurface *
ohos_create_pbuffer_surface(_EGLDisplay *disp, _EGLConfig *conf,
                            const EGLint *attrib_list)
{
   return ohos_create_surface(disp, EGL_PBUFFER_BIT, conf, NULL, attrib_list);
}

static EGLBoolean
ohos_destroy_surface(_EGLDisplay *disp, _EGLSurface *surf)
{
   struct dri2_egl_surface *dri2_surf = dri2_egl_surface(surf);

   if (dri2_surf->base.Type == EGL_WINDOW_BIT) {
      if (dri2_surf->buffer)
         ohos_window_cancel_buffer(dri2_surf);

      if (dri2_surf->window)
         ANativeWindow_release(dri2_surf->window);
   }

   if (dri2_surf->dri_image_back) {
      dri2_destroy_image(dri2_surf->dri_image_back);
      dri2_surf->dri_image_back = NULL;
   }

   if (dri2_surf->dri_image_front) {
      dri2_destroy_image(dri2_surf->dri_image_front);
      dri2_surf->dri_image_front = NULL;
   }

   driDestroyDrawable(dri2_surf->dri_drawable);

   close_in_fence_fd(dri2_surf);
   dri2_fini_surface(surf);
   free(dri2_surf->color_buffers);
   free(dri2_surf);

   return EGL_TRUE;
}

static EGLBoolean
ohos_swap_interval(_EGLDisplay *disp, _EGLSurface *surf, EGLint interval)
{
   /* render_service paces itself with its own vsync */
   surf->SwapInterval = interval;
   return EGL_TRUE;
}

static int
update_buffers(struct dri2_egl_surface *dri2_surf)
{
   if (dri2_surf->base.Lost)
      return -1;

   if (dri2_surf->base.Type != EGL_WINDOW_BIT)
      return 0;

   if (!dri2_surf->buffer && !ohos_window_dequeue_buffer(dri2_surf)) {
      _eglLog(_EGL_WARNING, "ohos: could not dequeue buffer from window");
      dri2_surf->base.Lost = EGL_TRUE;
      return -1;
   }

   BufferHandle *handle = GetBufferHandleFromNative(dri2_surf->buffer);
   if (handle && (dri2_surf->base.Width != handle->width ||
                  dri2_surf->base.Height != handle->height)) {
      dri2_surf->base.Width = handle->width;
      dri2_surf->base.Height = handle->height;
   }

   return 0;
}

static int
get_front_bo(struct dri2_egl_surface *dri2_surf, unsigned int format)
{
   struct dri2_egl_display *dri2_dpy =
      dri2_egl_display(dri2_surf->base.Resource.Display);

   if (dri2_surf->dri_image_front)
      return 0;

   if (dri2_surf->base.Type == EGL_PBUFFER_BIT) {
      dri2_surf->dri_image_front = dri_create_image(
         dri2_dpy->dri_screen_render_gpu, dri2_surf->base.Width,
         dri2_surf->base.Height, format, NULL, 0, 0, NULL);
      if (!dri2_surf->dri_image_front) {
         _eglLog(_EGL_WARNING, "ohos: dri2_image_front allocation failed");
         return -1;
      }
   }

   return 0;
}

static int
get_back_bo(struct dri2_egl_surface *dri2_surf)
{
   _EGLDisplay *disp = dri2_surf->base.Resource.Display;

   if (dri2_surf->dri_image_back)
      return 0;

   if (dri2_surf->base.Type == EGL_WINDOW_BIT) {
      if (!dri2_surf->buffer) {
         _eglLog(_EGL_WARNING, "ohos: could not get native buffer");
         return -1;
      }

      dri2_surf->dri_image_back =
         ohos_create_image_from_native_buffer(disp, dri2_surf->buffer, NULL);
      if (!dri2_surf->dri_image_back) {
         _eglLog(_EGL_WARNING, "ohos: failed to create DRI image from FD");
         return -1;
      }

      handle_in_fence_fd(dri2_surf, dri2_surf->dri_image_back);
   }

   return 0;
}

static int
ohos_image_get_buffers(struct dri_drawable *driDrawable, unsigned int format,
                       uint32_t *stamp, void *loaderPrivate,
                       uint32_t buffer_mask, struct __DRIimageList *images)
{
   struct dri2_egl_surface *dri2_surf = loaderPrivate;

   images->image_mask = 0;
   images->front = NULL;
   images->back = NULL;

   if (update_buffers(dri2_surf) < 0)
      return 0;

   if (buffer_mask & __DRI_IMAGE_BUFFER_FRONT) {
      if (get_front_bo(dri2_surf, format) < 0)
         return 0;

      if (dri2_surf->dri_image_front) {
         images->front = dri2_surf->dri_image_front;
         images->image_mask |= __DRI_IMAGE_BUFFER_FRONT;
      }
   }

   if (buffer_mask & __DRI_IMAGE_BUFFER_BACK) {
      if (get_back_bo(dri2_surf) < 0)
         return 0;

      if (dri2_surf->dri_image_back) {
         images->back = dri2_surf->dri_image_back;
         images->image_mask |= __DRI_IMAGE_BUFFER_BACK;
      }
   }

   return 1;
}

static EGLint
ohos_query_buffer_age(_EGLDisplay *disp, _EGLSurface *surface)
{
   struct dri2_egl_surface *dri2_surf = dri2_egl_surface(surface);

   if (update_buffers(dri2_surf) < 0) {
      _eglError(EGL_BAD_ALLOC, "ohos_query_buffer_age");
      return -1;
   }

   return dri2_surf->back ? dri2_surf->back->age : 0;
}

static EGLBoolean
ohos_swap_buffers(_EGLDisplay *disp, _EGLSurface *draw)
{
   struct dri2_egl_surface *dri2_surf = dri2_egl_surface(draw);

   for (int i = 0; i < dri2_surf->color_buffers_count; i++) {
      if (dri2_surf->color_buffers[i].age > 0)
         dri2_surf->color_buffers[i].age++;
   }

   if (dri2_surf->back)
      dri2_surf->back->age = 1;

   dri2_flush_drawable_for_swapbuffers_flags(disp, draw,
                                             __DRI2_NOTHROTTLE_SWAPBUFFER);

   if (dri2_surf->buffer)
      ohos_window_enqueue_buffer(disp, dri2_surf);

   dri_invalidate_drawable(dri2_surf->dri_drawable);

   return EGL_TRUE;
}

static EGLBoolean
ohos_query_surface(_EGLDisplay *disp, _EGLSurface *surf, EGLint attribute,
                   EGLint *value)
{
   struct dri2_egl_surface *dri2_surf = dri2_egl_surface(surf);
   int32_t width = 0, height = 0;

   switch (attribute) {
   case EGL_WIDTH:
      if (dri2_surf->base.Type == EGL_WINDOW_BIT && dri2_surf->window) {
         NativeWindowHandleOpt(dri2_surf->window, GET_BUFFER_GEOMETRY, &height,
                               &width);
         *value = width;
         return EGL_TRUE;
      }
      break;
   case EGL_HEIGHT:
      if (dri2_surf->base.Type == EGL_WINDOW_BIT && dri2_surf->window) {
         NativeWindowHandleOpt(dri2_surf->window, GET_BUFFER_GEOMETRY, &height,
                               &width);
         *value = height;
         return EGL_TRUE;
      }
      break;
   default:
      break;
   }
   return _eglQuerySurface(disp, surf, attribute, value);
}

static _EGLImage *
dri2_create_image_ohos_native_buffer(_EGLDisplay *disp, _EGLContext *ctx,
                                     struct ANativeWindowBuffer *buf)
{
   if (ctx != NULL) {
      _eglError(EGL_BAD_CONTEXT, "eglCreateEGLImageKHR: for "
                                 "EGL_NATIVE_BUFFER_OHOS, the context must be "
                                 "EGL_NO_CONTEXT");
      return NULL;
   }

   if (!buf) {
      _eglError(EGL_BAD_PARAMETER, "eglCreateEGLImageKHR");
      return NULL;
   }

   struct dri_image *dri_image =
      ohos_create_image_from_native_buffer(disp, buf, buf);
   if (dri_image) {
      /* keep the native buffer alive as long as the EGLImage */
      NativeObjectReference(buf);
      return dri2_create_image_from_dri(disp, dri_image);
   }

   return NULL;
}

static _EGLImage *
ohos_create_image_khr(_EGLDisplay *disp, _EGLContext *ctx, EGLenum target,
                      EGLClientBuffer buffer, const EGLint *attr_list)
{
   switch (target) {
   case EGL_NATIVE_BUFFER_OHOS:
      return dri2_create_image_ohos_native_buffer(
         disp, ctx, (struct ANativeWindowBuffer *)buffer);
   default:
      return dri2_create_image_khr(disp, ctx, target, buffer, attr_list);
   }
}

static void
ohos_flush_front_buffer(struct dri_drawable *driDrawable, void *loaderPrivate)
{
}

static unsigned
ohos_get_capability(void *loaderPrivate, enum dri_loader_cap cap)
{
   switch (cap) {
   case DRI_LOADER_CAP_RGBA_ORDERING:
      return 1;
   default:
      return 0;
   }
}

static void
ohos_destroy_loader_image_state(void *loaderPrivate)
{
   if (loaderPrivate)
      NativeObjectUnreference(loaderPrivate);
}

static void
ohos_add_configs_for_visuals(_EGLDisplay *disp)
{
   struct dri2_egl_display *dri2_dpy = dri2_egl_display(disp);
   static const struct {
      int format;
      enum pipe_format pipe_format;
   } visuals[] = {
      {PIXEL_FMT_RGBA_8888, PIPE_FORMAT_RGBA8888_UNORM},
      {PIXEL_FMT_RGBX_8888, PIPE_FORMAT_RGBX8888_UNORM},
      {PIXEL_FMT_RGB_565, PIPE_FORMAT_B5G6R5_UNORM},
      {PIXEL_FMT_BGRA_8888, PIPE_FORMAT_BGRA8888_UNORM},
   };

   unsigned int format_count[ARRAY_SIZE(visuals)] = {0};
   bool has_rgba = false;

   for (int i = 0; i < ARRAY_SIZE(visuals); i++) {
      if (visuals[i].format == PIXEL_FMT_BGRA_8888 && has_rgba)
         continue;
      for (int j = 0; dri2_dpy->driver_configs[j]; j++) {
         const struct gl_config *gl_config =
            (struct gl_config *)dri2_dpy->driver_configs[j];
         enum pipe_format linear_format =
            util_format_linear(gl_config->color_format);
         if (linear_format != visuals[i].pipe_format)
            continue;

         const EGLint surface_type = EGL_WINDOW_BIT | EGL_PBUFFER_BIT;
         const EGLint config_attrs[] = {
            EGL_NATIVE_VISUAL_ID,   visuals[i].format,
            EGL_NATIVE_VISUAL_TYPE, visuals[i].format,
            EGL_NONE,
         };

         struct dri2_egl_config *dri2_conf = dri2_add_config(
            disp, dri2_dpy->driver_configs[j], surface_type, config_attrs);
         if (dri2_conf)
            format_count[i]++;
      }

      if (visuals[i].format == PIXEL_FMT_RGBA_8888 && format_count[i])
         has_rgba = true;
   }

   for (int i = 0; i < ARRAY_SIZE(format_count); i++) {
      if (!format_count[i])
         _eglLog(_EGL_DEBUG, "ohos: no DRI config supports native format 0x%x",
                 visuals[i].format);
   }
}

static const struct dri2_egl_display_vtbl ohos_display_vtbl = {
   .authenticate = NULL,
   .create_window_surface = ohos_create_window_surface,
   .create_pbuffer_surface = ohos_create_pbuffer_surface,
   .destroy_surface = ohos_destroy_surface,
   .create_image = ohos_create_image_khr,
   .swap_buffers = ohos_swap_buffers,
   .swap_interval = ohos_swap_interval,
   .query_buffer_age = ohos_query_buffer_age,
   .query_surface = ohos_query_surface,
   .get_dri_drawable = dri2_surface_get_dri_drawable,
};

static const __DRIimageLoaderExtension ohos_image_loader_extension = {
   .base = {__DRI_IMAGE_LOADER, 4},

   .getBuffers = ohos_image_get_buffers,
   .flushFrontBuffer = ohos_flush_front_buffer,
   .getCapability = ohos_get_capability,
   .flushSwapBuffers = NULL,
   .destroyLoaderImageState = ohos_destroy_loader_image_state,
};

static const __DRIextension *ohos_image_loader_extensions[] = {
   &ohos_image_loader_extension.base,
   &image_lookup_extension.base,
   NULL,
};

/* ------------------------------------------------------------------------ */
/* device selection                                                         */
/* ------------------------------------------------------------------------ */

static bool
ohos_want_software(void)
{
   /* persist.sys.graphic.mesa.software / environment override for bring-up */
   if (debug_get_bool_option("OHOS_MESA_SOFTWARE", false))
      return true;
   return access("/data/local/tmp/mesa_software", F_OK) == 0;
}

/*
 * dream2lte (Exynos 8895, mainline Linux): the Mali-G71 is driven by panfrost,
 * which has its own render node. The display controller (exynos-drm, card0)
 * has no render node and no IOMMU, so Mesa must NOT go through kmsro
 * ("exynos"): that would import every window buffer into the DECON, which
 * only accepts physically contiguous memory. Rendering on the panfrost node
 * alone lets window buffers come from the dma-buf system heap; only the
 * composer's client target (contiguous, from card0) is ever scanned out.
 */
static int
ohos_find_render_node(const char *want)
{
   for (int i = 128; i < 136; i++) {
      char path[32];
      snprintf(path, sizeof(path), "/dev/dri/renderD%d", i);
      int fd = loader_open_device(path);
      if (fd < 0)
         continue;
      drmVersionPtr v = drmGetVersion(fd);
      bool match = v && v->name && strcmp(v->name, want) == 0;
      if (v)
         drmFreeVersion(v);
      if (match)
         return fd;
      close(fd);
   }
   return -1;
}

static EGLBoolean
ohos_open_panfrost(_EGLDisplay *disp)
{
   struct dri2_egl_display *dri2_dpy = dri2_egl_display(disp);

   int fd = ohos_find_render_node("panfrost");
   if (fd < 0) {
      mesa_logw("ohos: no panfrost render node (/dev/dri/renderD12x)");
      return EGL_FALSE;
   }

   dri2_dpy->fd_render_gpu = fd;
   dri2_dpy->driver_name = strdup("panfrost");
   dri2_dpy->loader_extensions = ohos_image_loader_extensions;
   dri2_detect_swrast_kopper(disp);

   if (!dri2_create_screen(disp)) {
      mesa_logw("ohos: panfrost screen creation failed");
      free(dri2_dpy->driver_name);
      dri2_dpy->driver_name = NULL;
      close(fd);
      dri2_dpy->fd_render_gpu = -1;
      return EGL_FALSE;
   }

   mesa_logw("ohos: using Mali-G71 GPU (panfrost)");
   return EGL_TRUE;
}

static EGLBoolean
ohos_open_kms_swrast(_EGLDisplay *disp)
{
   struct dri2_egl_display *dri2_dpy = dri2_egl_display(disp);

   int fd = loader_open_device("/dev/dri/card0");
   if (fd < 0)
      return EGL_FALSE;

   /* never keep the display master: composer_host needs it */
   drmDropMaster(fd);

   dri2_dpy->fd_render_gpu = fd;
   dri2_dpy->driver_name = strdup("kms_swrast");
   dri2_dpy->loader_extensions = ohos_image_loader_extensions;
   dri2_detect_swrast_kopper(disp);

   if (!dri2_create_screen(disp)) {
      free(dri2_dpy->driver_name);
      dri2_dpy->driver_name = NULL;
      close(fd);
      dri2_dpy->fd_render_gpu = -1;
      return EGL_FALSE;
   }

   mesa_logw("ohos: using software rendering (kms_swrast)");
   return EGL_TRUE;
}

EGLBoolean
dri2_initialize_ohos(_EGLDisplay *disp)
{
   struct dri2_egl_display *dri2_dpy = dri2_egl_display(disp);
   const char *err;
   bool opened = false;

   if (!ohos_want_software())
      opened = ohos_open_panfrost(disp);
   if (!opened)
      opened = ohos_open_kms_swrast(disp);
   if (!opened) {
      err = "DRI2: failed to open a device";
      goto cleanup;
   }

   dri2_dpy->fd_display_gpu = dri2_dpy->fd_render_gpu;

   if (!dri2_setup_device(disp, false)) {
      err = "DRI2: failed to setup EGLDevice";
      goto cleanup;
   }

   dri2_setup_screen(disp);
   dri2_setup_swap_interval(disp, 1);

   disp->Extensions.KHR_image = EGL_TRUE;
   if (disp->Extensions.ANDROID_native_fence_sync)
      disp->Extensions.EXT_buffer_age = EGL_TRUE;
   else
      disp->Extensions.KHR_partial_update = EGL_FALSE;

   ohos_add_configs_for_visuals(disp);

   dri2_dpy->vtbl = &ohos_display_vtbl;

   return EGL_TRUE;

cleanup:
   return _eglError(EGL_NOT_INITIALIZED, err);
}
