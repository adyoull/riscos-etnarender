/* r3d_present.h: RISC3D's GPU-agnostic present, as RISC3D proposed it
   for its 0.16 (handoff RISC3D/EtnaRender/handoffs/
   2026-12-13-risc3d-gpu-calls-present-reserve-import-proposal.md).
   A STAND-IN: to be replaced by RISC3D's own header when it ships.

   RISC3D_Present (&5AF8A) reaches a driver that registered with flags
   bit 8 as driver reason 9: r1 = file, r2 -> struct r3d_present. The
   result is in r0: 0 or a negated errno, V clear. Reasons 10 and 11
   (reserve, import) are proposed too; EtnaRender answers -ENOTTY.

   A driver reads only the fields `size` covers (the rest are 0).

   SPDX-License-Identifier: MIT
   Copyright (c) 2026 Andrew Youll */
#ifndef R3D_PRESENT_H
#define R3D_PRESENT_H
#include <stdint.h>

#define R3D_DRIVER_PRESENT 9
#define R3D_DRIVER_RESERVE 10
#define R3D_DRIVER_IMPORT 11
#define R3D_FLAG_PRESENT (1u << 8)	/* at RISC3D_Register: reason 9 is offered */

struct r3d_present
{
  uint32_t size;			/*  0: 64 */
  uint32_t handle;			/*  4: the file's BO; 0 with rect_count 0: a probe of the screen */
  uint32_t format;			/*  8: DRM fourcc: ABGR8888, XBGR8888, ARGB8888, XRGB8888, RGB565 */
  uint32_t layout;			/* 12: R3D_LAYOUT_* */
  uint32_t pitch;			/* 16: bytes a row (tiled: of the padded width, Mesa's level->stride) */
  uint32_t width, height;		/* 20, 24: pixels */
  uint32_t flags;			/* 28: R3D_PRESENT_* */
  uint32_t scaled_width, scaled_height;	/* 32, 36: with SCALE */
  uint32_t rect_count;			/* 40: 0 = a probe; at most 256 */
  uint32_t rects;			/* 44: -> rect_count of 6 words: dst_x dst_y w h src_x src_y */
  uint32_t in_sync, out_sync;		/* 48, 52: sync objects; 0 for etnaviv (it has none) */
  uint32_t pitch2;			/* 56: split layouts: byte offset of the second pipe's half */
  uint32_t fence;			/* 60: PROPOSED by EtnaRender to RISC3D (was reserved): the
					   driver writes the GPU fence to wait on (etnaviv:
					   DRM_ETNAVIV_WAIT_FENCE), 0 if there was no GPU work */
  /* (RISC3D's YUV design, 21 Dec 2026; EtnaRender 0.27) size 72 for a YUV source */
  uint32_t plane1;			/* 64: U (I420) or UV (NV12): its offset from the buffer's start */
  uint32_t plane2;			/* 68: V (I420); 0 for NV12. pitch is Y's stride, pitch2 the chroma's */
};

#define R3D_PRESENT_VSYNC 1u
#define R3D_PRESENT_SCALE 2u
#define R3D_PRESENT_BILINEAR 4u
/* RISC3D 0.17 (its unified spec, 20 Dec 2026; EtnaRender 0.23) */
#define R3D_PRESENT_CPU_WROTE 8u	/* the CPU may have written the source: made visible first */
#define R3D_PRESENT_FENCE 16u		/* a fence at offset 60 for RISC3D_Wait (EtnaRender: always) */
/* RISC3D 0.18 (2026-12-20-risc3d-in-fence-settled-cpuread-0.18; EtnaRender 0.25) */
#define R3D_PRESENT_IN_FENCE 32u	/* in_sync is a fence of this GPU (any file): the copy comes after it */
/* (the YUV design; EtnaRender 0.27, YUV sources only) */
#define R3D_PRESENT_BT709 64u		/* BT.709 (clear: BT.601) */
#define R3D_PRESENT_FULL_RANGE 128u	/* 0-255 (clear: 16-235); the GC320 hasn't it: -EINVAL */
#define R3D_FORMAT_YU12 0x32315559u	/* I420: Y, U, V planes */
#define R3D_FORMAT_NV12 0x3231564Eu	/* Y, then interleaved U/V */
#define R3D_CAPS_FMT_I420 (1u << 5)	/* formats: YUV presents */
#define R3D_CAPS_FMT_NV12 (1u << 6)
#define R3D_CAPS_CONVERT (1u << 9)	/* features: RISC3D_Convert (not yet) */
#define R3D_CAPS_2D_GONE (1u << 10)	/* features: another owner (Turbo Graphics) has the 2D core now */
#define R3D_ENODEV 19			/* the 2D core has gone to its other owner */

#define R3D_DRIVER_WAIT 12		/* r1 = file, r2 = fence, r3 = timeout (cs; 0 polls, -1 for ever) */
#define R3D_DRIVER_CAPS 13		/* r1 = file (or 0), r2 -> buffer, r3 = size -> r2 = bytes filled */
#define R3D_DRIVER_RELEASE 14		/* r1 = file, r2 = a handle from RISC3D_Import */
#define R3D_FLAG_WAIT_CAPS (1u << 9)	/* at RISC3D_Register: reasons 12, 13 and 14 answered */
#define R3D_DRIVER_CPU_READ 15		/* (RISC3D 0.18) r1 = file, r2 = address, r3 = length: the CPU
					   is about to read what the GPU wrote there */
#define R3D_FLAG_CPU_READ (1u << 10)	/* at RISC3D_Register: reason 15 answered */
#define R3D_CAPS_YUV_VSYNC (1u << 11)	/* features: YUV presents take VSYNC (EtnaRender 0.38) */
#define R3D_CAPS_IN_FENCE (1u << 7)	/* features: IN_FENCE taken; fences good from any file */
#define R3D_CAPS_CPU_READ (1u << 8)	/* features: RISC3D_CPURead answered */

struct r3d_gpu_caps			/* 40 bytes; only ever added to at the end */
{
  uint32_t size;			/*  0: bytes filled */
  uint32_t layouts;			/*  4: bit n: present takes R3D_LAYOUT n */
  uint32_t formats;			/*  8: bit 0 ABGR8888, 1 XBGR8888, 2 ARGB8888, 3 XRGB8888, 4 RGB565 */
  uint32_t present_flags;		/* 12: the R3D_PRESENT_* bits taken */
  uint16_t align_x, align_y;		/* 16: the copy the GPU does in full, screen pixels */
  uint32_t src_rows;			/* 20: a linear source's height a multiple of this (1: no rule) */
  uint32_t src_pitch_align;		/* 24: bytes a linear source row a multiple of */
  uint32_t page;			/* 28: RISC3D_Import's page size */
  uint32_t features;			/* 32: bit 0 VSYNC queued; 1 sync objects; 2 FENCE + Wait;
					   3 Import and Release; 4 -ESTALE; 5 may give -EBUSY;
					   6 SCALE from a linear source */
  uint32_t max_rects;			/* 36: most rectangles a present takes (0: no limit) */
  uint32_t convert_layouts;		/* 40: (client 0.17) bit n: RISC3D_Convert writes R3D_LAYOUT n */
};

/* (client 0.17, RISC3D 0.19's RISC3D_Convert) driver reason 16: r1 =
   file, r2 -> struct r3d_convert -> r0 = 0 or a negated errno, r1 = the
   fence (also in the block's fence with R3D_CONVERT_FENCE) */
#define R3D_DRIVER_CONVERT 16
#define R3D_FLAG_CONVERT (1u << 11)	/* at RISC3D_Register: reason 16 answered */
struct r3d_convert			/* 92 bytes */
{
  uint32_t size;			/*  0 */
  uint32_t src_handle;			/*  4: an import (or any BO of the file's) */
  uint32_t src_format;			/*  8: R3D_FORMAT_YU12 or _NV12 */
  uint32_t src_offset;			/* 12: bytes to Y */
  uint32_t src_pitch;			/* 16: Y's bytes a row */
  uint32_t plane1, plane2;		/* 20, 24: U (I420) or UV (NV12); V (I420) */
  uint32_t pitch2;			/* 28: the chroma's bytes a row */
  uint32_t src_x, src_y, src_width, src_height;	/* 32-44: even */
  uint32_t dst_handle;			/* 48 */
  uint32_t dst_offset;			/* 52 */
  uint32_t dst_pitch;			/* 56: bytes a row */
  uint32_t dst_format;			/* 60: XRGB8888 or ARGB8888 (DRM fourccs) */
  uint32_t dst_layout;			/* 64: one of convert_layouts */
  uint32_t dst_width, dst_height;	/* 68, 72: scaled to this */
  uint32_t flags;			/* 76: R3D_CONVERT_* */
  uint32_t fence;			/* 80: out, with R3D_CONVERT_FENCE */
  uint32_t in_fence;			/* 84: a GPU-wide fence to wait for first; 0: none */
  uint32_t dst_padded_height;		/* 88: V3D's UIF only; 0 here */
};
#define R3D_CONVERT_BILINEAR 4u
#define R3D_CONVERT_FENCE 16u
#define R3D_CONVERT_BT709 64u
#define R3D_CONVERT_FULL_RANGE 128u

#define R3D_LAYOUT_LINEAR 0
#define R3D_LAYOUT_V3D_1 1		/* 1-2: V3D's UIF forms (names here EtnaRender's) */
#define R3D_LAYOUT_V3D_2 2
#define R3D_LAYOUT_VC4_3 3		/* 3-4: VC4's (names here EtnaRender's) */
#define R3D_LAYOUT_VC4_4 4
#define R3D_LAYOUT_VIV_TILED 5		/* 4x4 tiles */
#define R3D_LAYOUT_VIV_SUPERTILED 6	/* 64x64 supertiles */
#define R3D_LAYOUT_VIV_SPLIT_TILED 7	/* split between two pixel pipes */
#define R3D_LAYOUT_VIV_SPLIT_SUPERTILED 8

#endif
