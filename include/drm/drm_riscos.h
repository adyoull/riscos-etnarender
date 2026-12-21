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

/* (EtnaRender 0.26) The i.MX6's 2D core (the GC320), for video: work
   EtnaRender writes and checks itself (no program writes a 2D stream).
   EtnaRender's own request, 'R' 0x20: the first stage of RISC3D's YUV
   design (2026-12-21-risc3d-yuv-video-gpu-design-proposal and its
   amendments), and what kit 26 tests the hardware with. Off unless
   *EtnaRender 2d on; never while R-Comp's Turbo Graphics has the core.
   0.26's work is done before the request returns (fence 0). */
struct drm_riscos_etna_2d
{
  __u32 op;				/* DRM_RISCOS_2D_x */
  __u32 flags;				/* DRM_RISCOS_2D_F_x */
  __u32 src_handle;			/* YUV: the source BO */
  __u32 src_format;			/* DRM_FORMAT_YUV420 (I420), _YVU420 (YV12), _NV12 */
  __u32 src_width, src_height;		/* pixels (even) */
  __u32 y_offset, y_stride;		/* bytes */
  __u32 u_offset, v_offset;		/* I420/YV12: U and V planes; NV12: u_offset is UV */
  __u32 c_stride;			/* the chroma planes' stride */
  __u32 dst_handle;			/* the destination BO (0 with F_DST_SCREEN) */
  __u32 dst_offset, dst_stride;		/* bytes */
  __s32 dst_x, dst_y;			/* F_DST_SCREEN: the top left on the screen */
  __u32 dst_width, dst_height;		/* pixels: scales when not the source's */
  __u32 colour;				/* CLEAR: A8R8G8B8 */
  __u32 out[16];			/* back: see DRM_RISCOS_2D_OUT_x */
  /* (0.27) 148 bytes: the 140 above, then */
  __u32 in_fence;			/* with F_IN_FENCE: run after this fence (GPU-wide, any file) */
  __u32 fence;				/* back, with F_ASYNC: the work's fence (GPU-wide) */
};
#define DRM_RISCOS_2D_V1_SIZE 140u	/* 0.26's: the work done before the request returns */
#define DRM_RISCOS_2D_INFO 0u		/* bring the core up if it can be: out[] its description */
#define DRM_RISCOS_2D_CLEAR 1u		/* dst_width x dst_height of colour at the destination */
#define DRM_RISCOS_2D_YUV 2u		/* the source converted (and scaled) to A8R8G8B8 */
#define DRM_RISCOS_2D_F_BT709 1u	/* BT.709 (else BT.601) */
#define DRM_RISCOS_2D_F_FULL_RANGE 2u	/* 0-255 (else 16-235): refused (EINVAL) unless the core has it */
#define DRM_RISCOS_2D_F_DST_TILED 4u	/* the destination 4x4-tiled (DE_DEST_CONFIG TILED) */
#define DRM_RISCOS_2D_F_DST_SCREEN 8u	/* the destination is the screen, at dst_x, dst_y */
#define DRM_RISCOS_2D_F_YUVRGB 16u	/* (kit) DE_PE_CONTROL's YUVRGB enabled too */
#define DRM_RISCOS_2D_F_DST_MINOR_TILED 32u	/* (kit) DE_DEST_CONFIG MINOR_TILED too */
#define DRM_RISCOS_2D_F_NO_PE_CONTROL 64u	/* (kit) DE_PE_CONTROL not written */
#define DRM_RISCOS_2D_F_ASYNC 128u	/* (0.27, 148 bytes) back at once with a fence */
#define DRM_RISCOS_2D_F_IN_FENCE 256u	/* (0.27, 148 bytes) after in_fence */
#define DRM_RISCOS_2D_F_BILINEAR 512u	/* (0.27) scaled with a bilinear kernel (else nearest) */
/* out[] (every op): */
#define DRM_RISCOS_2D_OUT_STATE 0	/* 1 up; 0 off (*EtnaRender 2d off); 2 Turbo Graphics has it;
					   3 no clock or power; 4 not a GC320; 5 didn't reset */
#define DRM_RISCOS_2D_OUT_MODEL 1
#define DRM_RISCOS_2D_OUT_REVISION 2
#define DRM_RISCOS_2D_OUT_FEATURES 3
#define DRM_RISCOS_2D_OUT_MINOR0 4	/* .. 7: minor features 0-3 */
#define DRM_RISCOS_2D_OUT_US 8		/* the work's time, microseconds (0: no fine clock) */
#define DRM_RISCOS_2D_OUT_ACK 9		/* VIVS_HI_INTR_ACKNOWLEDGE read after it */
#define DRM_RISCOS_2D_OUT_IRQ 10	/* 0.26: line 42 pending before the ack 1, after 2;
					   0.27: the core's interrupts taken while it ran (~0: not claimed) */
#define DRM_RISCOS_2D_OUT_IDLE 11	/* VIVS_HI_IDLE_STATE after */
#define DRM_RISCOS_2D_OUT_DATE 12
#define DRM_RISCOS_2D_OUT_TIME 13
#define DRM_RISCOS_2D_OUT_PASSES 14	/* filter-blit passes run */
#define DRM_RISCOS_2D_OUT_CLOCK 15	/* the 2D clock: 1 found on, 2 turned on by EtnaRender */
#define DRM_IOCTL_RISCOS_ETNA_2D \
  _IOC (_IOC_READ | _IOC_WRITE, DRM_RISCOS_IOCTL_BASE, 0x20, sizeof (struct drm_riscos_etna_2d))

/* DRM formats (drm_fourcc.h's) */
#define DRM_FORMAT_XRGB8888 0x34325258u	/* bytes B, G, R, X */
#define DRM_FORMAT_ARGB8888 0x34325241u	/* bytes B, G, R, A */
#define DRM_FORMAT_XBGR8888 0x34324258u	/* bytes R, G, B, X */
#define DRM_FORMAT_ABGR8888 0x34324241u	/* bytes R, G, B, A */
#define DRM_FORMAT_RGB565 0x36314752u	/* R in the top 5 bits */
#define DRM_FORMAT_YUV420 0x32315559u	/* (0.26) 'YU12', I420: Y, then U, then V */
#define DRM_FORMAT_YVU420 0x32315659u	/* (0.26) 'YV12': Y, then V, then U */
#define DRM_FORMAT_NV12 0x3231564Eu	/* (0.26) Y, then interleaved U/V */

#endif
