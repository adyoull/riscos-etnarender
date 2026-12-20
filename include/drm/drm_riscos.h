/* drm_riscos.h: the RISC OS 'R' requests (DRM_RISCOS_IOCTL_BASE) that
   EtnaRender takes. These are meant to be GPU-agnostic: RISC3D is to own
   one shared header for them (as it does r3d_stats.h). This file stands
   in for it and is to be swapped for RISC3D's when that exists.

   DRM_IOCTL_RISCOS_PRESENT is V3DRender's (its 'R' 4): the same number,
   structure and flag bits, exactly. The source-layout flags from 0x100
   are EtnaRender's, named for the layout, not for a GPU: PROPOSED FOR
   RISC3D'S SHARED drm_riscos.h, NOT YET AGREED. A driver refuses a
   layout it can't read (-EINVAL), so a V3D layout (SRC_UIF) is refused
   here and these would be refused by V3DRender.

   SPDX-License-Identifier: MIT
   Copyright (c) 2026 Andrew Youll */
#ifndef DRM_RISCOS_H
#define DRM_RISCOS_H
#include "drm.h"

#define DRM_RISCOS_IOCTL_BASE 'R'

/* ---- 'R' 4: present a frame (a BO) on the screen (see docs/INTERFACE.md) ---- */
struct drm_riscos_present_rect { __s32 dst_x, dst_y, width, height, src_x, src_y; };
struct drm_riscos_present
{
  __u32 handle, format, flags;
  __u32 width, height;			/* the source's, pixels */
  __u32 uif_height_or_stride;		/* UIF: padded height; otherwise bytes a row */
  __u32 rect_count, pad;		/* pad: 0, or (TILED_4X4 / SUPERTILED_64X64) the padded height */
  __u64 rects;				/* rect_count rectangles, at most 256 */
  __u32 in_sync, out_sync;		/* EtnaRender: in_sync 0; out_sync, with _IOC_READ: the fence */
  __u32 scaled_width, scaled_height;	/* with SCALE */
};
/* V3DRender's bits, unchanged */
#define DRM_RISCOS_PRESENT_SRC_UIF	1u
#define DRM_RISCOS_PRESENT_VSYNC	2u
#define DRM_RISCOS_PRESENT_SRC_UIF_XOR	4u
#define DRM_RISCOS_PRESENT_SCALE	8u
#define DRM_RISCOS_PRESENT_LINEAR	16u
/* Source layouts: PROPOSED FOR RISC3D'S SHARED drm_riscos.h, NOT YET
   AGREED. None of them: rows of pixels (raster). */
#define DRM_RISCOS_PRESENT_SRC_TILED_4X4	0x100u	/* 4x4-pixel tiles in rows */
#define DRM_RISCOS_PRESENT_SRC_SUPERTILED_64X64	0x200u	/* 64x64-pixel supertiles of 4x4 tiles */
#define DRM_RISCOS_PRESENT_SRC_MULTI_PIPE	0x400u	/* (with one of the two above) split
							   between two pixel pipes, top and bottom halves */
/* (EtnaRender 0.23, asked by Strada) clean the source's bytes that the
   rectangles read out of the processor's caches first (a cached import,
   written by the CPU), by address, instead of a GEM_CPU_FINI of the
   whole buffer. 0.22 and earlier refuse it (EINVAL): try, and fall back */
#define DRM_RISCOS_PRESENT_CLEAN_SRC	0x800u
/* (EtnaRender 0.25, as RISC3D 0.18's R3D_PRESENT_IN_FENCE) in_sync is an
   etnaviv fence, from any file: the copy comes after that job (by queue
   order; a copy the CPU does waits for it and invalidates the bytes it
   reads first). A fence not yet issued: EINVAL; one whose job a reset
   lost: EIO, nothing presented. 0.24 and earlier refuse it (EINVAL) */
#define DRM_RISCOS_PRESENT_IN_FENCE	0x1000u
#define DRM_IOCTL_RISCOS_PRESENT	_IOC (_IOC_WRITE, DRM_RISCOS_IOCTL_BASE, 0x04, sizeof (struct drm_riscos_present))
/* the same with out_sync written back (EtnaRender) */
#define DRM_IOCTL_RISCOS_PRESENT_FENCE	_IOC (_IOC_READ | _IOC_WRITE, DRM_RISCOS_IOCTL_BASE, 0x04, sizeof (struct drm_riscos_present))

/* (EtnaRender 0.15) V3DRender's DRM_IOCTL_RISCOS_RESERVE (its 0.49), the
   same number and structure: the program says how much buffer memory it
   expects to make (bytes, in all), so the pages can be claimed from RISC
   OS before it asks for them. Replaces the file's last statement; 0
   withdraws it; it ends when the file is closed. NOW claims them before
   returning; KEEP_ONLY keeps freed pages for the program up to bytes,
   claiming nothing ahead. ready_kb (out): the KB claimed ahead now. */
struct drm_riscos_reserve
{
  __u64 bytes;
  __u32 flags;
  __u32 ready_kb;
};
#define DRM_RISCOS_RESERVE_NOW 1u
#define DRM_RISCOS_RESERVE_KEEP_ONLY 2u
#define DRM_IOCTL_RISCOS_RESERVE \
  _IOC (_IOC_READ | _IOC_WRITE, DRM_RISCOS_IOCTL_BASE, 0x05, sizeof (struct drm_riscos_reserve))

/* (EtnaRender 0.15) V3DRender's DRM_IOCTL_RISCOS_FENCES (its 0.59), the
   same number and structure: the file's fences published in memory
   every task can read (a dynamic area, read-only to user mode), so a
   program, or a thread on another core, can see a job is done without
   a SWI. The area's address doesn't change while EtnaRender is loaded.
   EtnaRender's (etnaviv has one queue and no sync objects):
   - done (u32 at base + done_offset): the last job finished (an etnaviv
     fence). A fence is done if (int32_t) (done - fence) >= 0.
   - no syncobj entries (syncobj_count 0).
   - BO entries (base + bo_offset, bo_count of them, bo_stride 8 bytes,
     by handle - 1, so handle 1 is the first): u32 last_seq, the last job
     to use the BO, and u32 last_write_seq, the last to write it (0:
     none). Idle (GEM_WAIT) when last_seq is 0 or done; ready to read
     when last_write_seq is. Zeroed when the handle is closed. Written as
     each job is submitted, before SUBMIT returns.
   Read the entry, then (after a DMB) done. A cached BO (ETNA_BO_CACHED)
   still needs its GEM_CPU_PREP before the CPU reads it: that is where
   its caches are made right. */
struct drm_riscos_fences
{
  __u64 base;
  __u32 done_offset;
  __u32 syncobj_offset;
  __u32 syncobj_count;
  __u32 bo_offset;
  __u32 bo_count;
  __u32 bo_stride;
  __u32 version;			/* 1 */
  __u32 pad;
};
#define DRM_IOCTL_RISCOS_FENCES \
  _IOC (_IOC_READ | _IOC_WRITE, DRM_RISCOS_IOCTL_BASE, 0x06, sizeof (struct drm_riscos_fences))

/* DRM formats (drm_fourcc.h's) */
#define DRM_FORMAT_XRGB8888 0x34325258u	/* bytes B, G, R, X */
#define DRM_FORMAT_ARGB8888 0x34325241u	/* bytes B, G, R, A */
#define DRM_FORMAT_XBGR8888 0x34324258u	/* bytes R, G, B, X */
#define DRM_FORMAT_ABGR8888 0x34324241u	/* bytes R, G, B, A */
#define DRM_FORMAT_RGB565 0x36314752u	/* R in the top 5 bits */

#endif
