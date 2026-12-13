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
#define DRM_IOCTL_RISCOS_PRESENT	_IOC (_IOC_WRITE, DRM_RISCOS_IOCTL_BASE, 0x04, sizeof (struct drm_riscos_present))
/* the same with out_sync written back (EtnaRender) */
#define DRM_IOCTL_RISCOS_PRESENT_FENCE	_IOC (_IOC_READ | _IOC_WRITE, DRM_RISCOS_IOCTL_BASE, 0x04, sizeof (struct drm_riscos_present))

/* DRM formats (drm_fourcc.h's) */
#define DRM_FORMAT_XRGB8888 0x34325258u	/* bytes B, G, R, X */
#define DRM_FORMAT_ARGB8888 0x34325241u	/* bytes B, G, R, A */
#define DRM_FORMAT_XBGR8888 0x34324258u	/* bytes R, G, B, X */
#define DRM_FORMAT_ABGR8888 0x34324241u	/* bytes R, G, B, A */
#define DRM_FORMAT_RGB565 0x36314752u	/* R in the top 5 bits */

#endif
