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
};

#define R3D_PRESENT_VSYNC 1u
#define R3D_PRESENT_SCALE 2u
#define R3D_PRESENT_BILINEAR 4u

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
