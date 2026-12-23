/*
 * SPDX-License-Identifier: MIT
 * What bergamota_hw.c asks of its libdrm stand-in beside libdrm's own functions, asked of Darwin's kernel service DarwinGPU
 * (src/darwin-drm; the kernel's side is drivers/iokit/BoardGPU.cpp).
 */
#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <IOSurface/IOSurfaceRef.h>

#include "drm-uapi/drm.h"
#include <xf86drm.h>

struct surface_plane { uint32_t offset, stride, width, height; };
struct bergamota_gpu_surface_bo {               /* as in bergamota_hw.c */
   uint32_t surface_id, handle;
   uint64_t size, iova;
   uint32_t offset, bytes_per_row, width, height, pixel_format, planes;
   uint32_t flags, tiling, ubwc, reserved;
   struct surface_plane plane[3];
   uint64_t alias_addr, alias_size;
};
struct bergamota_gpu_info_abi {
   uint32_t abi_version, flags, gpu_id, chip_id;
   uint64_t va_start, va_size;
   uint32_t last_fence, abi_minor;
};
#define SBO_WRAPPED     0x4
#define SBO_ALIAS_ASKED 0x2
#define DESCRIBE        0xffffffffu
#define HANDLES         8193                    /* the kernel's GPU_BUFFERS, and none */

static uint32_t surface_of[HANDLES];

int bergamota_drm_surface_bo(int fd, struct bergamota_gpu_surface_bo *io);
int bergamota_drm_gem_close(int fd, uint32_t handle);
int bergamota_drm_bo_sync(int fd, uint32_t handle, uint64_t offset, uint64_t size);
int bergamota_drm_info(int fd, struct bergamota_gpu_info_abi *out);

int
bergamota_drm_surface_bo(int fd, struct bergamota_gpu_surface_bo *io)
{
   struct darwin_drm_surface s = { .surface = io->surface_id };
   const uint32_t asked = io->handle, id = io->surface_id, wanted = io->flags;
   uint32_t handle = 0;

   if (wanted & SBO_ALIAS_ASKED)
      return -ENOSYS;
   if (darwin_drm_surface(fd, &s) != 0)
      return -errno;
   if (asked != DESCRIBE) {
      if (drmPrimeFDToHandle(fd, (int)id, &handle) != 0)
         return -errno;
      if (handle < HANDLES)
         __atomic_store_n(&surface_of[handle], id, __ATOMIC_RELAXED);
   }
   memset(io, 0, sizeof(*io));
   io->surface_id = id;
   io->handle = handle;
   io->size = s.size;
   io->offset = s.offset;
   io->bytes_per_row = s.row_bytes;
   io->width = s.width;
   io->height = s.height;
   io->pixel_format = s.pixel_format;
   io->planes = s.planes;
   /* a surface around its maker's own memory: the GPU gets a copy of that, and what it draws there nobody sees */
   io->flags = s.handle != 0 ? SBO_WRAPPED : 0;
   return 0;
}

int
bergamota_drm_gem_close(int fd, uint32_t handle)
{
   struct drm_gem_close close = { .handle = handle };

   return drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &close) == 0 ? 0 : -errno;
}

/*
 * The kernel pushes a surface out of the processor's cache before each submission that names it. Left to do here is to say
 * that the surface has changed: its seed, which a lock for writing moves, is what others look at.
 */
int
bergamota_drm_bo_sync(int fd, uint32_t handle, uint64_t offset, uint64_t size)
{
   uint32_t id = handle < HANDLES ? __atomic_load_n(&surface_of[handle], __ATOMIC_RELAXED) : 0;
   IOSurfaceRef surface = id != 0 ? IOSurfaceLookup(id) : NULL;

   (void)fd;
   (void)offset;
   (void)size;
   if (surface == NULL)
      return -ENOENT;
   if (IOSurfaceLock(surface, 0, NULL) == 0)
      IOSurfaceUnlock(surface, 0, NULL);
   CFRelease(surface);
   return 0;
}

int
bergamota_drm_info(int fd, struct bergamota_gpu_info_abi *out)
{
   (void)fd;
   memset(out, 0, sizeof(*out));
   out->abi_version = 1;
   out->abi_minor = 1;          /* surfaces of every kind can be described; no writable alias (minor 2) */
   return 0;
}
