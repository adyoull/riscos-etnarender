/* drm.h: the small part of Linux's DRM interface that EtnaRender takes.

   EtnaRender_Ioctl takes the same request numbers and structures as
   Linux's etnaviv driver (etnaviv_drm.h, unchanged from Linux) and DRM's
   generic version and GEM close calls, so that Mesa's etnaviv driver and
   libdrm need no more than a thin layer (drmIoctl -> SWI) on RISC OS. Request numbers carry the
   structure's size, as on Linux: a shorter (older) structure is accepted
   and the rest is taken as zero, and a longer one has the extra ignored.

   The numbers and layouts here are Linux's (include/uapi/drm/drm.h, MIT
   licence); the definitions are written for RISC OS.

   SPDX-License-Identifier: MIT
   Copyright (c) 2026 Andrew Youll. */
#ifndef ETNAR_DRM_H
#define ETNAR_DRM_H
#include <stdint.h>

typedef uint8_t __u8;
typedef uint16_t __u16;
typedef uint32_t __u32;
typedef int32_t __s32;
typedef uint64_t __u64;
typedef int64_t __s64;

#define _IOC_NRBITS 8
#define _IOC_TYPEBITS 8
#define _IOC_SIZEBITS 14
#define _IOC_NRSHIFT 0
#define _IOC_TYPESHIFT (_IOC_NRSHIFT + _IOC_NRBITS)
#define _IOC_SIZESHIFT (_IOC_TYPESHIFT + _IOC_TYPEBITS)
#define _IOC_DIRSHIFT (_IOC_SIZESHIFT + _IOC_SIZEBITS)
#define _IOC_NONE 0u
#define _IOC_WRITE 1u
#define _IOC_READ 2u
#define _IOC(dir, type, nr, size) \
  (((dir) << _IOC_DIRSHIFT) | ((type) << _IOC_TYPESHIFT) \
   | ((nr) << _IOC_NRSHIFT) | ((size) << _IOC_SIZESHIFT))
#define _IOC_NR(r) (((r) >> _IOC_NRSHIFT) & 0xff)
#define _IOC_TYPE(r) (((r) >> _IOC_TYPESHIFT) & 0xff)
#define _IOC_SIZE(r) (((r) >> _IOC_SIZESHIFT) & 0x3fff)
#define _IOC_DIR(r) (((r) >> _IOC_DIRSHIFT) & 3)

#define DRM_IOCTL_BASE 'd'
#define DRM_IO(nr) _IOC (_IOC_NONE, DRM_IOCTL_BASE, nr, 0)
#define DRM_IOR(nr, t) _IOC (_IOC_READ, DRM_IOCTL_BASE, nr, sizeof (t))
#define DRM_IOW(nr, t) _IOC (_IOC_WRITE, DRM_IOCTL_BASE, nr, sizeof (t))
#define DRM_IOWR(nr, t) _IOC (_IOC_READ | _IOC_WRITE, DRM_IOCTL_BASE, nr, sizeof (t))
#define DRM_COMMAND_BASE 0x40
#define DRM_COMMAND_END 0xA0

/* DRM_IOCTL_VERSION: Mesa's etnaviv driver reads the driver's version
   (1.4 or later tells it to look the GPU up in its own hardware table).
   The three strings are copied into the caller's buffers (up to the
   lengths given, which come back as the full lengths), as on Linux.
   Pointers are native: 32 bits here. */
struct drm_version
{
  int version_major, version_minor, version_patchlevel;
  __u32 name_len; char *name;
  __u32 date_len; char *date;
  __u32 desc_len; char *desc;
};
struct drm_gem_close { __u32 handle, pad; };
struct drm_get_cap { __u64 capability, value; };

#define DRM_IOCTL_VERSION		DRM_IOWR (0x00, struct drm_version)
#define DRM_IOCTL_GEM_CLOSE		DRM_IOW (0x09, struct drm_gem_close)
#define DRM_IOCTL_GET_CAP		DRM_IOWR (0x0c, struct drm_get_cap)

/* EtnaRender's clock for absolute timeouts (struct drm_etnaviv_timespec
   in WAIT_FENCE, GEM_CPU_PREP and GEM_WAIT): time since the machine
   started, counted as OS_ReadMonotonicTime centiseconds: tv_sec =
   cs / 100, tv_nsec = (cs % 100) * 10,000,000. libdrm's layer supplies
   clock_gettime (CLOCK_MONOTONIC) on that base. */

#endif
