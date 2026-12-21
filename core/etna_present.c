/* etna_present.c (0.06): copying a program's finished frame (a BO) to
   the screen, as the GC2000 can do it: EGL's swap for a window on the
   desktop. etna_present is described without any request's structure
   (RISC3D is to pass its own GPU-agnostic call to it); today
   DRM_IOCTL_RISCOS_PRESENT, V3DRender's request, reaches it through
   etna_present_ioctl at the end.

   The GC2000's resolve engine (RS) does the copying, in a stream the
   driver builds and queues as a job of the calling program's file, so
   it runs after the program's drawing (one queue). What the RS can do
   decides the design (Mesa's etnaviv_rs.c is the reference for every
   register written here):

   - It copies whole blocks: a width that is a multiple of 16 pixels (or
     it scribbles over memory or hangs: Mesa aborts rather than ask
     otherwise) and a height that is a multiple of 4, from and to
     addresses that Mesa only ever gives it on 16-pixel, 4-row
     boundaries. It can't shift by part of a block. So the GPU copies
     the part of each rectangle that is whole blocks on both sides: only
     when the source and the screen are in step (dst_x - src_x a
     multiple of 16 and dst_y - src_y a multiple of 4). The rest (the
     ragged edges; a rectangle out of step; a pixel format the RS can't
     write) the CPU copies, after the GPU has finished.
   - It untiles: a tiled, supertiled or split (multi-pipe) source is
     first resolved whole into a linear staging buffer of the driver's,
     in one pass with Mesa's programming, and copied on from there.
   - It writes the screen through the GPU's MMU: the screen's pages are
     mapped at ETNA_SCREEN_IOVA (as BOs are, a way the hardware is known
     to take), again when the screen moves.
   - It swaps R and B between 32-bit formats (Mesa's swap_rb). It
     doesn't convert between depths here, and it copies the top byte as
     the source has it, so a screen with alpha, or of another depth than
     the source, is copied by the CPU (alpha written as 1).

   SPDX-License-Identifier: GPL-2.0-only
   Copyright (c) 2026 Andrew Youll */
#include "etna.h"
#include "risc3d/r3d_present.h"
#include "../kit/src/mesa/rs_states.h"
/* Mesa's state_3d.xml.h (Linux's copy leaves the TS's states out) */
#define VIVS_TS_MEM_CONFIG 0x00001654

#define uptr(x) ((void *) (uintptr_t) (x))

#define F_TILED ETNA_LAYOUT_TILED_4X4
#define F_SUPER ETNA_LAYOUT_SUPERTILED_64X64
#define F_MULTI ETNA_LAYOUT_MULTI_PIPE
#define PRESENT_MAX_SIZE 8192		/* a source's width and height (the GC2000's largest surface) */

/* a rectangle after clipping */
struct prect
{
  int32_t dx, dy, w, h, sx, sy;
};

/* the source, once checked */
struct psrc
{
  int bo;				/* the program's BO (0: a check without one) */
  uint32_t bpp, log2bpp, rgb;		/* rgb: R, G, B from the low bits up */
  uint32_t width, height, stride;	/* stride: of the frame as copied (staging's if tiled) */
  uint32_t layout;			/* F_TILED, F_SUPER, F_MULTI */
  uint32_t padded_w, padded_h;		/* tiled: the source's padded size */
  uint32_t src_stride;			/* the program's BO's own stride */
  uint32_t cpu_tiled;			/* (0.12) the CPU reads the BO itself: 1 in 4 x 4 tiles, (0.13) 2 split */
};

/* (0.12) a source pixel's byte offset: linear, or in Mesa's 4 x 4 tiled
   layout (tiles of 4 x 4 pixels, row by row inside, along a row of the
   padded width; stride is a row of pixels, so a row of tiles is 4 of them) */
static inline size_t
src_off (const struct psrc *s, int32_t x, int32_t y)
{
  if (!s->cpu_tiled)
    return (size_t) y * s->stride + ((size_t) x << s->log2bpp);
  size_t in_tile = (size_t) ((y & 3) * 4 + (x & 3)) << s->log2bpp;
  if (s->cpu_tiled == 1)
    return (size_t) (y >> 2) * s->stride * 4 + ((size_t) (x >> 2) << (s->log2bpp + 4)) + in_tile;
  /* (0.13) split, as kit 13's probe found the GC2000 lays it out (13
     Dec 2026: every pixel of a 64 x 32 surface the RS wrote, and parts
     read back): 8 x 4 blocks shared between the two halves like a
     chessboard; in each half a band of 8 rows takes stride x 4 bytes,
     and in it each 16 pixels across take 4 tiles, the block from the
     band's first 4 rows and then the one from its last 4. So from x a
     multiple of 16 and y of 8, both halves start at the same offset. */
  size_t half = (size_t) (((x >> 3) ^ (y >> 2)) & 1) * s->stride * s->padded_h / 2;
  return half + (size_t) (y >> 3) * s->stride * 4
    + ((size_t) ((x >> 4) * 4 + ((y >> 2) & 1) * 2 + ((x >> 2) & 1)) << (s->log2bpp + 4)) + in_tile;
}

/* Clip one rectangle to the screen and to the source. 0: nothing left. */
static int
clip (const struct etna_present_rect *r, uint32_t sw, uint32_t sh,
      uint32_t width, uint32_t height, struct prect *o)
{
  int64_t dx = r->dst_x, dy = r->dst_y, w = r->width, h = r->height, sx = r->src_x, sy = r->src_y;
  if (dx < 0)
    {
      sx -= dx;
      w += dx;
      dx = 0;
    }
  if (sx < 0)
    {
      dx -= sx;
      w += sx;
      sx = 0;
    }
  if (dy < 0)
    {
      sy -= dy;
      h += dy;
      dy = 0;
    }
  if (sy < 0)
    {
      dy -= sy;
      h += sy;
      sy = 0;
    }
  if (dx >= sw || sx >= width || dy >= sh || sy >= height)
    return 0;
  if (w > (int64_t) sw - dx)
    w = (int64_t) sw - dx;
  if (w > (int64_t) width - sx)
    w = (int64_t) width - sx;
  if (h > (int64_t) sh - dy)
    h = (int64_t) sh - dy;
  if (h > (int64_t) height - sy)
    h = (int64_t) height - sy;
  if (w <= 0 || h <= 0)
    return 0;
  o->dx = (int32_t) dx;
  o->dy = (int32_t) dy;
  o->w = (int32_t) w;
  o->h = (int32_t) h;
  o->sx = (int32_t) sx;
  o->sy = (int32_t) sy;
  return 1;
}

/* ---- the stream ---- */

struct stream
{
  u32 *p, *start;
};

static void
st (struct stream *s, u32 reg, u32 value)
{
  *s->p++ = VIV_FE_LOAD_STATE_HEADER_OP_LOAD_STATE | VIV_FE_LOAD_STATE_HEADER_COUNT (1)
    | VIV_FE_LOAD_STATE_HEADER_OFFSET (reg >> VIV_FE_LOAD_STATE_HEADER_OFFSET__SHR);
  *s->p++ = value;
}

/* Mesa's etna_stall: a semaphore, then the front end's STALL command
   if the front end is what waits, else the STALL_TOKEN state. (0.06
   sent the front end's STALL for RA -> PE too: the FE then waits for a
   token that never comes to it, and on the GC2000 every present hung
   there, before its RS copy had started.) */
static void
stall (struct stream *s, u32 from, u32 to)
{
  st (s, VIVS_GL_SEMAPHORE_TOKEN, VIVS_GL_SEMAPHORE_TOKEN_FROM (from) | VIVS_GL_SEMAPHORE_TOKEN_TO (to));
  if (from == SYNC_RECIPIENT_FE)
    {
      *s->p++ = VIV_FE_STALL_HEADER_OP_STALL;
      *s->p++ = VIV_FE_STALL_TOKEN_FROM (from) | VIV_FE_STALL_TOKEN_TO (to);
    }
  else
    st (s, VIVS_GL_STALL_TOKEN, VIVS_GL_STALL_TOKEN_FROM (from) | VIVS_GL_STALL_TOKEN_TO (to));
}

/* One RS copy, as Mesa's etna_compile_rs_state and etna_submit_rs_state
   (the GC2000 has two pixel pipes) would program it: no downsampling,
   no clear, no dithering, no in-place resolve, no TS. width a multiple
   of 16 (checked by the caller: the RS scribbles otherwise). */
struct rs
{
  u32 format, swap_rb;
  u32 src, src_layout, src_stride, src_padded_h;	/* src_stride: Mesa's (unshifted) */
  u32 dst, dst_stride;				/* linear */
  u32 width, height;
};

static void
rs_copy (struct etna_dev *gpu, struct stream *s, const struct rs *r)
{
  u32 tiled = r->src_layout & (F_TILED | F_SUPER);
  u32 src1 = r->src;
  if (r->src_layout & F_MULTI)
    src1 = r->src + r->src_stride * r->src_padded_h / 2;
  u32 window = VIVS_RS_WINDOW_SIZE_WIDTH (r->width) | VIVS_RS_WINDOW_SIZE_HEIGHT (r->height);
  u32 offset1 = 0;
  /* Mesa: dual-pipe mode when the height is a multiple of 8 */
  if (gpu->identity.pixel_pipes > 1 && !(r->height & 7)
      && !(gpu->present_debug & PRESENT_DBG_ONE_PIPE))
    {
      window = VIVS_RS_WINDOW_SIZE_WIDTH (r->width) | VIVS_RS_WINDOW_SIZE_HEIGHT (r->height / 2);
      offset1 = VIVS_RS_PIPE_OFFSET_X (0) | VIVS_RS_PIPE_OFFSET_Y (r->height / 2);
    }
  st (s, VIVS_RS_CONFIG, VIVS_RS_CONFIG_SOURCE_FORMAT (r->format)
      | (tiled ? VIVS_RS_CONFIG_SOURCE_TILED : 0)
      | VIVS_RS_CONFIG_DEST_FORMAT (r->format)
      | (r->swap_rb ? VIVS_RS_CONFIG_SWAP_RB : 0));
  st (s, VIVS_RS_SOURCE_STRIDE, (tiled ? r->src_stride << 2 : r->src_stride)
      | (r->src_layout & F_SUPER ? VIVS_RS_SOURCE_STRIDE_TILING : 0)
      | (r->src_layout & F_MULTI ? VIVS_RS_SOURCE_STRIDE_MULTI : 0));
  st (s, VIVS_RS_DEST_STRIDE, r->dst_stride);
  /* (Mesa loads the second pipe's addresses only for a split surface,
     having set them equal to the first's otherwise; they are loaded
     here always, with those values) */
  st (s, VIVS_RS_PIPE_SOURCE_ADDR (0), r->src);
  if (!(gpu->present_debug & PRESENT_DBG_NO_PIPE1) || (r->src_layout & F_MULTI))
    st (s, VIVS_RS_PIPE_SOURCE_ADDR (1), src1);
  st (s, VIVS_RS_PIPE_DEST_ADDR (0), r->dst);
  if (!(gpu->present_debug & PRESENT_DBG_NO_PIPE1))
    st (s, VIVS_RS_PIPE_DEST_ADDR (1), r->dst);
  st (s, VIVS_RS_PIPE_OFFSET (0), 0);
  st (s, VIVS_RS_PIPE_OFFSET (1), offset1);
  st (s, VIVS_RS_WINDOW_SIZE, window);
  st (s, VIVS_RS_DITHER (0), 0xffffffff);
  st (s, VIVS_RS_DITHER (1), 0xffffffff);
  st (s, VIVS_RS_CLEAR_CONTROL, VIVS_RS_CLEAR_CONTROL_MODE_DISABLED);
  st (s, VIVS_RS_FILL_VALUE (0), 0);
  st (s, VIVS_RS_FILL_VALUE (1), 0);
  st (s, VIVS_RS_FILL_VALUE (2), 0);
  st (s, VIVS_RS_FILL_VALUE (3), 0);
  st (s, VIVS_RS_EXTRA_CONFIG, 0);
  st (s, VIVS_RS_KICKER, 0xbeebbeeb);
}

/* the most words one rs_copy takes */
#define RS_WORDS (19 * 2)

/* ---- the screen ---- */

/* The screen's pages mapped for the GPU (again if it has moved). -> its
   GPU address, or 0 if the GPU can't reach it. */
static uint32_t
map_screen (struct etna_dev *gpu, const struct etna_screen *scr)
{
  if (!scr->pa)
    return 0;
  uint64_t end = (uint64_t) scr->pa + (uint64_t) scr->stride * scr->height;
  uint32_t first = scr->pa & ~(ETNA_PAGE - 1);
  if (end > 0x100000000ull)
    return 0;
  uint64_t n = (end - first + ETNA_PAGE - 1) / ETNA_PAGE;
  if (n > ETNA_SCREEN_MAX_PAGES
      || GPU_MEM_START + (uint64_t) gpu->area_pages * ETNA_PAGE > ETNA_SCREEN_IOVA)
    return 0;
  if (first != gpu->screen_mapped_pa || n != gpu->screen_mapped_pages)
    {
      /* (an earlier present still writing the old screen finishes
	 first, through the old mapping) */
      if (gpu->last_present_seq)
	{
	  uint32_t t = plat_time_cs () + ETNA_HARD_TIMEOUT_CS + 100;
	  struct drm_etnaviv_timespec ts = { t / 100, (int64_t) (t % 100) * 10000000 };
	  etna_wait_fence (gpu, gpu->last_present_seq, &ts);
	}
      for (uint32_t i = 0; i < gpu->screen_mapped_pages; i++)
	etnaviv_iommuv1_unmap (gpu, ETNA_SCREEN_IOVA + i * ETNA_PAGE);
      for (uint32_t i = 0; i < n; i++)
	etnaviv_iommuv1_map (gpu, ETNA_SCREEN_IOVA + i * ETNA_PAGE, first + i * ETNA_PAGE);
      plat_barrier ();
      gpu->mmu_flush_seq++;
      gpu->screen_mapped_pa = first;
      gpu->screen_mapped_pages = (uint32_t) n;
      gpu->stats.screen_maps++;
    }
  return ETNA_SCREEN_IOVA + (scr->pa & (ETNA_PAGE - 1));
}

void
etna_present_fini (struct etna_dev *gpu)
{
  for (uint32_t i = 0; i < gpu->screen_mapped_pages; i++)
    etnaviv_iommuv1_unmap (gpu, ETNA_SCREEN_IOVA + i * ETNA_PAGE);
  gpu->screen_mapped_pa = 0;
  gpu->screen_mapped_pages = 0;
  if (gpu->staging_bo)
    etna_bo_put (gpu, gpu->staging_bo);
  gpu->staging_bo = 0;
  if (gpu->debug_bo)
    etna_bo_put (gpu, gpu->debug_bo);
  gpu->debug_bo = 0;
  /* (0.13) the edges' slots: anything still to come dropped */
  etna_present_edges_drop (gpu);
  for (int k = 0; k < ETNA_EDGE_SLOTS; k++)
    {
      if (gpu->edges[k].bo)
	etna_bo_put (gpu, gpu->edges[k].bo);
      gpu->edges[k].bo = 0;
    }
}

/* ---- the CPU's part ---- */

/* a source pixel as 8-bit R, G, B */
static inline void
get_rgb (const uint8_t *p, const struct psrc *s, uint32_t *r, uint32_t *g, uint32_t *b)
{
  if (s->bpp == 4)
    {
      uint32_t v = (uint32_t) p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16;
      *g = (v >> 8) & 0xff;
      if (s->rgb)
	*r = v & 0xff, *b = (v >> 16) & 0xff;
      else
	*b = v & 0xff, *r = (v >> 16) & 0xff;
    }
  else
    {
      /* RGB565: R in the top 5 bits; widened by repeating the top bits */
      uint32_t v = (uint32_t) p[0] | (uint32_t) p[1] << 8;
      uint32_t r5 = v >> 11, g6 = (v >> 5) & 63, b5 = v & 31;
      *r = r5 << 3 | r5 >> 2;
      *g = g6 << 2 | g6 >> 4;
      *b = b5 << 3 | b5 >> 2;
    }
}

static inline void
put_rgb (uint8_t *p, const struct etna_screen *scr, uint32_t r, uint32_t g, uint32_t b)
{
  uint32_t lo = scr->rgb ? r : b, hi = scr->rgb ? b : r;
  if (scr->bpp == 4)
    {
      p[0] = (uint8_t) lo;
      p[1] = (uint8_t) g;
      p[2] = (uint8_t) hi;
      p[3] = 0xff;
      return;
    }
  uint32_t v;
  if (scr->is565)
    v = lo >> 3 | (g >> 2) << 5 | (hi >> 3) << 11;
  else
    v = lo >> 3 | (g >> 3) << 5 | (hi >> 3) << 10 | 0x8000;
  p[0] = (uint8_t) v;
  p[1] = (uint8_t) (v >> 8);
}

static uint32_t
cpu_copy (const struct etna_screen *scr, const struct psrc *s, const uint8_t *src,
	  int32_t dx, int32_t dy, int32_t sx, int32_t sy, int32_t w, int32_t h)
{
  if (w <= 0 || h <= 0)
    return 0;
  /* the same pixels but for R and B, or the same exactly */
  int same = s->bpp == scr->bpp && (s->bpp == 4 || (scr->is565 && s->rgb == scr->rgb));
  for (int32_t y = 0; y < h; y++)
    {
      uint8_t *dp = scr->cpu + (size_t) (dy + y) * scr->stride + (size_t) dx * scr->bpp;
      if (s->cpu_tiled)
	{
	  /* (0.12) from the tiles, a pixel at a time (the ragged edges) */
	  for (int32_t x = 0; x < w; x++, dp += scr->bpp)
	    {
	      uint32_t r, g, b;
	      get_rgb (src + src_off (s, sx + x, sy + y), s, &r, &g, &b);
	      put_rgb (dp, scr, r, g, b);
	    }
	  continue;
	}
      const uint8_t *sp = src + src_off (s, sx, sy + y);
      if (same && s->bpp == 4)
	{
	  int swap = s->rgb != scr->rgb;
	  for (int32_t x = 0; x < w; x++, sp += 4, dp += 4)
	    {
	      dp[0] = swap ? sp[2] : sp[0];
	      dp[1] = sp[1];
	      dp[2] = swap ? sp[0] : sp[2];
	      dp[3] = 0xff;
	    }
	}
      else if (same)
	memcpy (dp, sp, (size_t) w * 2);
      else
	for (int32_t x = 0; x < w; x++, sp += s->bpp, dp += scr->bpp)
	  {
	    uint32_t r, g, b;
	    get_rgb (sp, s, &r, &g, &b);
	    put_rgb (dp, scr, r, g, b);
	  }
    }
  return (uint32_t) w * (uint32_t) h;
}

/* ---- the request ---- */

/* the source's format: bytes a pixel and its order, or 0 */
static uint32_t
format_bpp (uint32_t format, uint32_t *rgb)
{
  switch (format)
    {
    case DRM_FORMAT_ABGR8888:
    case DRM_FORMAT_XBGR8888:
      *rgb = 1;				/* bytes R, G, B, A */
      return 4;
    case DRM_FORMAT_ARGB8888:
    case DRM_FORMAT_XRGB8888:
      *rgb = 0;				/* bytes B, G, R, A */
      return 4;
    case DRM_FORMAT_RGB565:
      *rgb = 0;				/* R in the top bits: B, G, R from the bottom */
      return 2;
    }
  return 0;
}

static int
check_source (struct etna_dev *gpu, int f, const struct etna_present_src *p, struct psrc *s)
{
  s->bpp = format_bpp (p->format, &s->rgb);
  if (!s->bpp)
    return -ETNA_EINVAL;
  s->log2bpp = s->bpp == 4 ? 2 : 1;
  if (p->layout & ~(F_TILED | F_SUPER | F_MULTI))
    return -ETNA_EINVAL;
  s->layout = p->layout;
  if ((s->layout & F_MULTI) && !(s->layout & (F_TILED | F_SUPER)))
    return -ETNA_EINVAL;		/* split, but not tiled */
  if ((s->layout & F_MULTI) && gpu->identity.pixel_pipes < 2)
    return -ETNA_EINVAL;
  if (!p->handle)
    {
      s->bo = 0;
      return 0;
    }
  s->bo = etna_lookup_bo (gpu, f, p->handle);
  if (!s->bo)
    return -ETNA_ENOENT;
  uint64_t size = (uint64_t) gpu->bos[s->bo].npages * ETNA_PAGE;
  s->width = p->width;
  s->height = p->height;
  s->src_stride = p->stride;
  if (!s->width || !s->height || s->width > PRESENT_MAX_SIZE || s->height > PRESENT_MAX_SIZE)
    return -ETNA_EINVAL;
  if (!s->layout)
    {
      /* linear: pad 0, stride at least a row, the frame inside the BO */
      if (p->padded_height || s->src_stride < s->width << s->log2bpp || s->src_stride > 0x3ffff)
	return -ETNA_EINVAL;
      if ((uint64_t) s->src_stride * (s->height - 1) + (s->width << s->log2bpp) > size)
	return -ETNA_EINVAL;
      s->stride = s->src_stride;
      return 0;
    }
  /* tiled: the stride is Mesa's (bytes a row of pixels: padded width x
     bytes a pixel) and pad is Mesa's padded height. The padding must be
     Mesa's for that layout on a GC2000 (16 x 4 for tiled with the RS's
     alignment, 64 x 64 for supertiled; split: twice the height), or
     this isn't a layout known here. */
  uint32_t aw = s->layout & F_SUPER ? 64 : 16;
  uint32_t ah = (s->layout & F_SUPER ? 64 : 4) << (s->layout & F_MULTI ? 1 : 0);
  s->padded_h = p->padded_height;
  if (s->src_stride & (s->bpp - 1))
    return -ETNA_EINVAL;
  s->padded_w = s->src_stride >> s->log2bpp;
  if (s->padded_w < s->width || (s->padded_w & (aw - 1)) || s->padded_w > PRESENT_MAX_SIZE
      || s->padded_h < s->height || (s->padded_h & (ah - 1)) || s->padded_h > PRESENT_MAX_SIZE
      || s->src_stride > 0xffff)
    return -ETNA_EINVAL;
  if ((uint64_t) s->src_stride * s->padded_h > size)
    return -ETNA_EINVAL;
  s->stride = s->src_stride;		/* the staging buffer's: the same */
  return 0;
}

static int
check_screen (struct etna_dev *gpu, struct etna_screen *scr)
{
  memset (scr, 0, sizeof *scr);
  int ret = plat_present_screen (gpu, scr);
  if (ret)
    return ret;
  if ((scr->bpp != 2 && scr->bpp != 4) || !scr->cpu || !scr->width || !scr->height
      || scr->stride < scr->width * scr->bpp)
    return -ETNA_EINVAL;
  return 0;
}

/* (0.26) The screen as the 2D core's destination: its description and
   its GPU address (the pages mapped at ETNA_SCREEN_IOVA, as for a
   present; the 2D core shares the MMU table). 0 or -errno. */
int
etna_screen_target (struct etna_dev *gpu, struct etna_screen *scr, uint32_t *iova)
{
  int ret = check_screen (gpu, scr);
  if (ret)
    return ret;
  *iova = map_screen (gpu, scr);
  return *iova ? 0 : -ETNA_ENODEV;
}

/* ---- (0.13) the ragged edges, staged by the GPU ---- */

/* A slot free for a present's edges. With all of them waiting (a
   program presenting faster than the GPU copies), the oldest one's job
   is waited for: the edges stay staged, and the program is held back
   no more than a queue of ETNA_EDGE_SLOTS presents. 0 if that wait
   fails (the job hung): the caller then waits and copies itself. */
static struct etna_edges *
edge_slot (struct etna_dev *gpu)
{
  for (int pass = 0; pass < 2; pass++)
    {
      for (int k = 0; k < ETNA_EDGE_SLOTS; k++)
	if (!gpu->edges[k].pending)
	  return &gpu->edges[k];
      etna_present_edges (gpu);	/* (some may have ended) */
    }
  struct etna_edges *old = &gpu->edges[0];
  for (int k = 1; k < ETNA_EDGE_SLOTS; k++)
    if ((int32_t) (gpu->edges[k].seq - old->seq) < 0)
      old = &gpu->edges[k];
  uint32_t t = plat_time_cs () + ETNA_HARD_TIMEOUT_CS + 100;
  struct drm_etnaviv_timespec ts = { t / 100, (int64_t) (t % 100) * 10000000 };
  gpu->stats.present_waits++;
  if (etna_wait_fence (gpu, old->seq, &ts))
    return 0;
  etna_present_edges (gpu);
  return old->pending ? 0 : old;
}

/* One piece: the source's pixels (px, py) pw x ph, to the screen at (dx,
   dy), from the blocks (rx, ry) rw x rh round them (16 x bh aligned),
   which the RS copies into the slot's BO. 0: no room, or those blocks
   aren't all in the source. */
static int
edge_add (struct etna_edges *eg, const struct psrc *s, const struct etna_screen *scr,
	  int32_t rx, int32_t ry, int32_t rw, int32_t rh, int32_t px, int32_t py,
	  int32_t pw, int32_t ph, int32_t dx, int32_t dy, uint64_t src_bytes, uint32_t *total)
{
  if (pw <= 0 || ph <= 0)
    return 1;
  if (eg->n >= ETNA_EDGE_PIECES || rw <= 0 || rh <= 0 || rw > 8192 || rh > 8192
      || *total + (uint32_t) (rw * rh) > ETNA_EDGE_MAX_PIXELS)
    return 0;
  if (s->layout)
    {
      /* tiled (or the staging buffer): within the padding */
      if ((u32) (rx + rw) > s->padded_w || (u32) (ry + rh) > s->padded_h)
	return 0;
    }
  else if ((uint64_t) (ry + rh - 1) * s->stride + ((uint64_t) (rx + rw) << s->log2bpp) > src_bytes)
    return 0;				/* (a linear frame's last row, unpadded) */
  struct etna_edge_piece *q = &eg->p[eg->n++];
  u32 rstride = (u32) rw << s->log2bpp;
  q->rx = (uint16_t) rx;
  q->ry = (uint16_t) ry;
  q->rw = (uint16_t) rw;
  q->rh = (uint16_t) rh;
  q->roff = eg->used;
  q->src_stride = rstride;
  q->src = eg->used + (u32) (py - ry) * rstride + ((u32) (px - rx) << s->log2bpp);
  q->dst = (u32) dy * scr->stride + ((u32) dx << s->log2bpp);
  q->bytes = (uint16_t) ((u32) pw << s->log2bpp);
  q->rows = (uint16_t) ph;
  eg->used += rstride * (u32) rh;
  *total += (uint32_t) (rw * rh);
  return 1;
}

/* A rectangle's pieces: the strips round what the GPU copied (inner),
   or all of it (out of step, or too small to have whole blocks) */
static int
edge_plan (struct etna_edges *eg, const struct psrc *s, const struct etna_screen *scr,
	   const struct prect *c, int inner, int32_t x0, int32_t x1, int32_t y0, int32_t y1,
	   int32_t bh, uint64_t src_bytes, uint32_t *total)
{
  int32_t ax0 = (int32_t) ALIGN_DOWN ((u32) c->sx, 16), ax1 = (int32_t) ALIGN ((u32) (c->sx + c->w), 16);
  int32_t ay0 = (int32_t) ALIGN_DOWN ((u32) c->sy, bh), ay1 = (int32_t) ALIGN ((u32) (c->sy + c->h), bh);
  if (!inner)
    return edge_add (eg, s, scr, ax0, ay0, ax1 - ax0, ay1 - ay0, c->sx, c->sy, c->w, c->h,
		     c->dx, c->dy, src_bytes, total);
  int ok = 1;
  int32_t ox = c->dx - c->sx, oy = c->dy - c->sy;
  if (y0 > c->sy)			/* the top */
    ok = ok && edge_add (eg, s, scr, ax0, ay0, ax1 - ax0, y0 - ay0, c->sx, c->sy, c->w, y0 - c->sy,
			 c->dx, c->dy, src_bytes, total);
  if (y1 < c->sy + c->h)		/* the bottom */
    ok = ok && edge_add (eg, s, scr, ax0, y1, ax1 - ax0, ay1 - y1, c->sx, y1, c->w, c->sy + c->h - y1,
			 c->dx, y1 + oy, src_bytes, total);
  if (x0 > c->sx)			/* the left */
    ok = ok && edge_add (eg, s, scr, ax0, y0, x0 - ax0, y1 - y0, c->sx, y0, x0 - c->sx, y1 - y0,
			 c->dx, y0 + oy, src_bytes, total);
  if (x1 < c->sx + c->w)		/* the right */
    ok = ok && edge_add (eg, s, scr, x1, y0, ax1 - x1, y1 - y0, x1, y0, c->sx + c->w - x1, y1 - y0,
			 x1 + ox, y0 + oy, src_bytes, total);
  return ok;
}

/* the slot's BO, big enough (cached where the platform offers it: the
   CPU only reads it, after cleaning and invalidating it) */
static int
edge_bo (struct etna_dev *gpu, struct etna_edges *eg)
{
  uint32_t need = ALIGN (eg->used, ETNA_PAGE);
  if (eg->bo && gpu->bos[eg->bo].npages * ETNA_PAGE >= need)
    return 0;
  if (eg->bo)
    etna_bo_put (gpu, eg->bo);		/* (jobs that use it hold it) */
  eg->bo = 0;
  if (need < 64 * 1024)
    need = 64 * 1024;
  int ret = etna_bo_create (gpu, need, ETNA_BO_CACHED, &eg->bo);
  if (ret)
    eg->bo = 0;
  return ret;
}

void
etna_present_edges (struct etna_dev *gpu)
{
  unsigned is = plat_irq_off ();
  for (;;)
    {
      /* the oldest whose job has ended */
      struct etna_edges *e = 0;
      for (int k = 0; k < ETNA_EDGE_SLOTS; k++)
	{
	  struct etna_edges *g = &gpu->edges[k];
	  if (g->pending && etna_fence_done (gpu, g->seq) && (!e || (int32_t) (g->seq - e->seq) < 0))
	    e = g;
	}
      if (!e)
	break;
      if (e->bo && gpu->bos[e->bo].used)
	{
	  const uint8_t *b = etna_bo_cpu (gpu, e->bo);
	  if (gpu->bos[e->bo].cached)
	    plat_cache_clean_inval_irq (gpu, b, ALIGN (e->used, ETNA_PAGE));
	  uint32_t px = 0;
	  for (u32 k = 0; k < e->n; k++)
	    {
	      const struct etna_edge_piece *q = &e->p[k];
	      uint8_t *d = e->screen + q->dst;
	      const uint8_t *sp = b + q->src;
	      for (u32 y = 0; y < q->rows; y++, d += e->screen_stride, sp += q->src_stride)
		memcpy (d, sp, q->bytes);
	      px += ((u32) q->bytes >> e->log2bpp) * q->rows;
	    }
	  gpu->stats.present_cpu_pixels += px;
	  plat_barrier ();
	}
      e->pending = 0;
    }
  plat_irq_restore (is);
}

void
etna_present_edges_drop (struct etna_dev *gpu)
{
  unsigned is = plat_irq_off ();
  for (int k = 0; k < ETNA_EDGE_SLOTS; k++)
    if (gpu->edges[k].pending)
      {
	gpu->edges[k].pending = 0;
	gpu->stats.present_deferred_dropped++;
      }
  plat_irq_restore (is);
}

static int present_clean (struct etna_dev *gpu, int f, uint32_t handle, int raster, uint32_t width,
			  uint32_t height, uint32_t stride, const struct drm_riscos_present_rect *r, uint32_t n);

int
etna_present (struct etna_dev *gpu, int f, const struct etna_present_src *p,
	      const struct etna_present_rect *rects, uint32_t n, uint32_t *fence)
{
  int ret = 0;
  struct etna_screen scr;
  struct psrc s;
  memset (&s, 0, sizeof s);
  uint32_t seq = 0;

  gpu->stats.presents++;
  *fence = 0;
  if (n > ETNA_PRESENT_MAX_RECTS)
    {
      ret = -ETNA_EINVAL;
      goto out;
    }
  if (n && !rects)
    {
      ret = -ETNA_EFAULT;
      goto out;
    }
  /* (0.25, RISC3D 0.18's IN_FENCE) the copy comes after that fence's
     job, from any file. The GPU's part needs nothing: one queue, in
     order, each job's end waiting for the PE, and this job's start
     flushing and waiting again. A fence not yet issued: EINVAL; one
     whose job a reset lost: EIO, nothing presented (the program plots
     that frame another way) */
  if (p->in_fence)
    {
      if ((int32_t) (p->in_fence - gpu->next_fence) > 0)
	{
	  ret = -ETNA_EINVAL;
	  goto out;
	}
      if (etna_fence_lost (gpu, p->in_fence))
	{
	  ret = -ETNA_EIO;
	  goto out;
	}
      gpu->stats.present_in_fences++;
      /* (0.27) the 2D core's work isn't in the 3D core's queue, so its
	 order doesn't hold: waited for here (one piece of 2D work, a
	 few ms at most) */
      if (etna_2d_fence_state (gpu, p->in_fence) == 0)
	{
	  uint32_t t = plat_time_cs () + 200;
	  struct drm_etnaviv_timespec ts = { t / 100, (int64_t) (t % 100) * 10000000 };
	  gpu->stats.present_in_fence_waits++;
	  ret = etna_wait_fence (gpu, p->in_fence, &ts);
	  if (!ret && etna_fence_lost (gpu, p->in_fence))
	    ret = -ETNA_EIO;
	  if (ret)
	    goto out;
	}
    }

  ret = check_screen (gpu, &scr);
  /* (0.23, RISC3D 0.17) handle 0 and no rectangles: a probe of the
     screen alone; the source's fields are ignored */
  if (!ret && !n && !p->handle)
    {
      gpu->stats.present_checks++;
      goto out;
    }
  if (!ret)
    ret = check_source (gpu, f, p, &s);
  if (ret)
    goto out;
  if (!n || !s.bo)
    {
      /* a check: would a present be taken? (rects with no BO: there is
	 nothing to copy) */
      if (n)
	ret = -ETNA_EINVAL;
      else
	gpu->stats.present_checks++;
      goto out;
    }

  for (u32 i = 0; i < n; i++)
    if (rects[i].width < 0 || rects[i].height < 0)
      {
	ret = -ETNA_EINVAL;
	goto out;
      }
  /* Can the GPU write this screen from this source at all? Same depth;
     32 bpp without alpha (R and B swapped if need be); 16 bpp 5:6:5 in
     the source's order; the screen's rows and the source's on 16-pixel
     boundaries, as Mesa only ever gives the RS. */
  uint32_t block = 16u << s.log2bpp;	/* bytes in 16 pixels */
  int gpu_ok = scr.bpp == s.bpp
    && (s.bpp == 4 ? !scr.alpha : (scr.is565 && scr.rgb == s.rgb))
    && !(scr.stride & (block - 1)) && !(scr.pa & (block - 1)) && !(s.stride & (block - 1));
  uint32_t dbg = gpu->present_debug;
  uint32_t screen_iova = 0;
  int linear_ok = 0;
  if (gpu_ok && (dbg & PRESENT_DBG_TO_BO))
    {
      /* (0.07, a test) a BO the screen's size stands in for it */
      uint32_t need = scr.stride * scr.height;
      if (gpu->debug_bo && gpu->bos[gpu->debug_bo].npages * ETNA_PAGE < need)
	{
	  etna_bo_put (gpu, gpu->debug_bo);
	  gpu->debug_bo = 0;
	}
      if (!gpu->debug_bo && etna_bo_create (gpu, need, 0, &gpu->debug_bo))
	gpu->debug_bo = 0;
      if (gpu->debug_bo)
	screen_iova = etna_bo_iova (gpu, gpu->debug_bo);
    }
  else if (gpu_ok && (dbg & PRESENT_DBG_LINEAR))
    {
      /* (0.07, a test) through the linear window, as command buffers are */
      if (scr.pa >= gpu->memory_base && scr.pa - gpu->memory_base < 0x80000000u
	  && (uint64_t) (scr.pa - gpu->memory_base) + (uint64_t) scr.stride * scr.height <= 0x80000000u)
	{
	  screen_iova = scr.pa - gpu->memory_base;
	  linear_ok = 1;		/* (it may be 0: the window's start) */
	}
    }
  else if (gpu_ok)
    screen_iova = map_screen (gpu, &scr);
  if (!screen_iova && !linear_ok)
    gpu_ok = 0;
  u32 format = s.bpp == 4 ? RS_FORMAT_A8R8G8B8 : RS_FORMAT_R5G6B5;
  u32 swap = s.bpp == 4 && scr.rgb != s.rgb;

  /* (0.12) a 4 x 4 tiled source (not supertiled, not split) goes
     straight to the screen: the RS takes a tiled source at any 16 x 4
     place, so each in-step rectangle is one resolve, and the CPU reads
     the ragged edges from the tiles. A pass over the frame fewer than
     resolving into the staging buffer and copying from there
     (riscos-mesa's ask). PRESENT_DBG_STAGING keeps the old way. */
  /* (0.13) A split source (two pixel pipes' halves, as Mesa renders
     on the GC2000) goes straight to the screen too, from 16 x 8 places:
     both halves from the same offset (src_off). 32 bpp only, the depth
     its layout was found at; 16 bpp is resolved into the staging
     buffer as before. */
  int split = s.layout == (F_TILED | F_MULTI) && s.bpp == 4;
  int direct = (s.layout == F_TILED || split) && gpu_ok && !(dbg & PRESENT_DBG_STAGING);
  if (!direct)
    split = 0;
  if (direct)
    s.cpu_tiled = split ? 2 : 1;
  const int32_t bh = split ? 8 : 4;	/* a block's rows in the source */
  /* a tiled source: resolved into the staging buffer first */
  int staging = 0;
  if (s.layout && !direct)
    {
      uint32_t need = s.src_stride * s.padded_h;
      if (!gpu->staging_bo || gpu->bos[gpu->staging_bo].npages * ETNA_PAGE < need)
	{
	  if (gpu->staging_bo)
	    etna_bo_put (gpu, gpu->staging_bo);	/* (jobs that use it hold it) */
	  gpu->staging_bo = 0;
	  ret = etna_bo_create (gpu, need, 0, &gpu->staging_bo);
	  if (ret)
	    {
	      gpu->staging_bo = 0;
	      goto out;
	    }
	}
      staging = gpu->staging_bo;
    }

  /* the stream: the program's drawing flushed and finished, then the
     resolve (if tiled), then a copy a rectangle */
  struct stream st_ = { gpu->scratch, gpu->scratch };
  struct stream *sm = &st_;
  if (!(dbg & PRESENT_DBG_NO_LEAD))
    {
      st (sm, VIVS_GL_FLUSH_CACHE, VIVS_GL_FLUSH_CACHE_COLOR | VIVS_GL_FLUSH_CACHE_DEPTH);
      stall (sm, SYNC_RECIPIENT_RA, SYNC_RECIPIENT_PE);
      st (sm, VIVS_TS_MEM_CONFIG, 0);
    }
  int njobs = 0;
  if (staging)
    {
      struct rs r = {
	.format = format, .swap_rb = 0,
	.src = etna_bo_iova (gpu, s.bo), .src_layout = s.layout,
	.src_stride = s.src_stride, .src_padded_h = s.padded_h,
	.dst = etna_bo_iova (gpu, staging), .dst_stride = s.stride,
	.width = s.padded_w, .height = s.padded_h,
      };
      rs_copy (gpu, sm, &r);
      /* (the copies below read what this wrote) */
      stall (sm, SYNC_RECIPIENT_FE, SYNC_RECIPIENT_PE);
      gpu->stats.present_resolves++;
      njobs++;
    }
  uint32_t src_iova = staging ? etna_bo_iova (gpu, staging) : etna_bo_iova (gpu, s.bo);
  u32 src_layout = direct ? s.layout : 0;

  /* (0.13) The ragged edges: the job's RS copies the blocks round them
     into a slot's BO, and the CPU copies them on from there when the
     job has ended, so the request doesn't wait (riscos-mesa's ask). As
     before (the CPU waiting for the job, then reading the source) when
     there is no free slot, too much to stage, or PRESENT_DBG_SYNC. */
  struct etna_edges *eg = 0;
  if (gpu_ok && !(dbg & (PRESENT_DBG_SYNC | PRESENT_DBG_TO_BO)))
    eg = edge_slot (gpu);
  uint32_t eg_px = 0;
  if (eg)
    {
      eg->n = 0;
      eg->used = 0;
      eg->log2bpp = s.log2bpp;
    }
  uint64_t src_bytes = (uint64_t) gpu->bos[staging ? staging : s.bo].npages * ETNA_PAGE;
  int cpu_part = 0;
  for (u32 i = 0; i < n; i++)
    {
      struct prect c;
      if (!clip (&rects[i], scr.width, scr.height, s.width, s.height, &c))
	continue;
      gpu->stats.present_rects++;
      int32_t x0 = (int32_t) ALIGN ((u32) c.sx, 16), x1 = (int32_t) ALIGN_DOWN ((u32) (c.sx + c.w), 16);
      int32_t y0 = (int32_t) ALIGN ((u32) c.sy, bh), y1 = (int32_t) ALIGN_DOWN ((u32) (c.sy + c.h), bh);
      int inner = gpu_ok && !((u32) (c.dx - c.sx) & 15) && !((u32) (c.dy - c.sy) & 3) && x1 > x0 && y1 > y0;
      if (inner)
	{
	  struct rs r = {
	    .format = format, .swap_rb = swap,
	    .src = src_iova + (u32) src_off (&s, x0, y0), .src_layout = src_layout,
	    .src_stride = s.stride, .src_padded_h = s.padded_h,
	    .dst = screen_iova + (u32) (c.dy + y0 - c.sy) * scr.stride + ((u32) (c.dx + x0 - c.sx) << s.log2bpp),
	    .dst_stride = scr.stride,
	    .width = (u32) (x1 - x0), .height = (u32) (y1 - y0),
	  };
	  rs_copy (gpu, sm, &r);
	  gpu->stats.present_gpu_rects++;
	  if (split)
	    gpu->stats.present_split_direct++;
	  else if (direct)
	    gpu->stats.present_direct++;
	  njobs++;
	  if (x0 == c.sx && x1 == c.sx + c.w && y0 == c.sy && y1 == c.sy + c.h)
	    continue;
	}
      cpu_part = 1;
      if (eg && !edge_plan (eg, &s, &scr, &c, inner, x0, x1, y0, y1, bh, src_bytes, &eg_px))
	eg = 0;
    }

  /* (0.13) the edges' blocks into the slot's BO, in the same job */
  int deferred = 0;
  if (cpu_part && eg && eg->n && !edge_bo (gpu, eg))
    {
      uint32_t eiova = etna_bo_iova (gpu, eg->bo);
      for (u32 k = 0; k < eg->n; k++)
	{
	  const struct etna_edge_piece *q = &eg->p[k];
	  struct rs r = {
	    .format = format, .swap_rb = swap,
	    .src = src_iova + (u32) src_off (&s, q->rx, q->ry), .src_layout = src_layout,
	    .src_stride = s.stride, .src_padded_h = s.padded_h,
	    .dst = eiova + q->roff, .dst_stride = q->src_stride,
	    .width = q->rw, .height = q->rh,
	  };
	  rs_copy (gpu, sm, &r);
	  njobs++;
	}
      deferred = 1;
    }
  if (njobs)
    {
      /* (the job's end waits for the copies to be done) */
      if (!(dbg & PRESENT_DBG_NO_TAIL))
	stall (sm, SYNC_RECIPIENT_FE, SYNC_RECIPIENT_PE);
      int bos[4] = { s.bo, 0, 0, 0 };
      u32 nb = 1, wr = 0;
      if (staging)
	{
	  bos[nb] = staging;
	  wr |= 1u << nb;
	  nb++;
	}
      if (deferred)
	{
	  bos[nb] = eg->bo;
	  wr |= 1u << nb;
	  nb++;
	}
      if (dbg & PRESENT_DBG_TO_BO)
	{
	  bos[nb] = gpu->debug_bo;
	  wr |= 1u << nb;
	  nb++;
	  cpu_part = 1;
	}
      ret = etna_submit_kernel (gpu, f, sm->start, (u32) (sm->p - sm->start), bos,
				nb, wr, &seq);
      if (ret)
	goto out;
      gpu->last_present_seq = seq;
      gpu->stats.present_frames_gpu++;	/* (0.07) */
    }

  if (deferred)
    {
      /* (0.13) copied when the job has ended: perhaps already */
      eg->seq = seq;
      eg->screen = scr.cpu;
      eg->screen_stride = scr.stride;
      unsigned is = plat_irq_off ();
      eg->pending = 1;
      plat_irq_restore (is);
      gpu->stats.present_deferred++;
      etna_present_edges (gpu);
      cpu_part = 0;
    }

  if (cpu_part)
    {
      /* after the GPU: this job, or the program's last that wrote the
	 source; and (0.13) any earlier present's edges still to come,
	 which must land first */
      uint32_t wait = seq ? seq : gpu->bos[s.bo].last_write_seq;
      /* (0.25) and the in-fence: another file's job may have written
	 the source through its own BO, which this one doesn't hear of */
      if (p->in_fence && (int32_t) (p->in_fence - wait) > 0)
	wait = p->in_fence;
      for (int k = 0; k < ETNA_EDGE_SLOTS; k++)
	if (gpu->edges[k].pending && (int32_t) (gpu->edges[k].seq - wait) > 0)
	  wait = gpu->edges[k].seq;
      uint32_t t = plat_time_cs () + ETNA_HARD_TIMEOUT_CS + 100;
      struct drm_etnaviv_timespec ts = { t / 100, (int64_t) (t % 100) * 10000000 };
      if (etna_wait_fence (gpu, wait, 0))
	{
	  gpu->stats.present_waits++;
	  gpu->stats.present_in_fence_waits += p->in_fence && wait == p->in_fence;
	  ret = etna_wait_fence (gpu, wait, &ts);
	  if (ret)
	    goto out;
	}
      etna_present_edges (gpu);
      if (p->in_fence && !staging)
	{
	  /* (0.25) the GPU wrote the source, perhaps through another
	     file's BO, so its CPU lines may be old: cleaned and
	     invalidated first (by the cost plan), then read. A reset that
	     lost the job meanwhile: EIO, if the CPU was to copy it all */
	  if (!seq && etna_fence_lost (gpu, p->in_fence))
	    {
	      ret = -ETNA_EIO;
	      goto out;
	    }
	  present_clean (gpu, f, p->handle, s.layout ? 0 : s.bpp, s.width, s.height, s.src_stride,
			 (const struct drm_riscos_present_rect *) rects, n);
	}
      const uint8_t *src = etna_bo_cpu (gpu, staging ? staging : s.bo);
      for (u32 i = 0; i < n; i++)
	{
	  struct prect c;
	  if (!clip (&rects[i], scr.width, scr.height, s.width, s.height, &c))
	    continue;
	  int32_t x0 = (int32_t) ALIGN ((u32) c.sx, 16), x1 = (int32_t) ALIGN_DOWN ((u32) (c.sx + c.w), 16);
	  int32_t y0 = (int32_t) ALIGN ((u32) c.sy, bh), y1 = (int32_t) ALIGN_DOWN ((u32) (c.sy + c.h), bh);
	  int32_t ox = c.dx - c.sx, oy = c.dy - c.sy;
	  uint32_t n = 0;
	  if (gpu_ok && !((u32) ox & 15) && !((u32) oy & 3) && x1 > x0 && y1 > y0)
	    {
	      if (dbg & PRESENT_DBG_TO_BO)
		{
		  /* (0.07, a test) what the GPU wrote into the stand-in */
		  const uint8_t *b = etna_bo_cpu (gpu, gpu->debug_bo);
		  for (int32_t y = y0 + oy; y < y1 + oy; y++)
		    memcpy (scr.cpu + (u32) y * scr.stride + ((u32) (x0 + ox) << s.log2bpp),
			    b + (u32) y * scr.stride + ((u32) (x0 + ox) << s.log2bpp),
			    (u32) (x1 - x0) << s.log2bpp);
		}
	      /* the edges round what the GPU copied */
	      n += cpu_copy (&scr, &s, src, c.dx, c.dy, c.sx, c.sy, c.w, y0 - c.sy);
	      n += cpu_copy (&scr, &s, src, c.dx, y1 + oy, c.sx, y1, c.w, c.sy + c.h - y1);
	      n += cpu_copy (&scr, &s, src, c.dx, y0 + oy, c.sx, y0, x0 - c.sx, y1 - y0);
	      n += cpu_copy (&scr, &s, src, x1 + ox, y0 + oy, x1, y0, c.sx + c.w - x1, y1 - y0);
	    }
	  else
	    n += cpu_copy (&scr, &s, src, c.dx, c.dy, c.sx, c.sy, c.w, c.h);
	  gpu->stats.present_cpu_pixels += n;
	}
      plat_barrier ();
    }
  *fence = seq;

out:
  if (ret)
    gpu->stats.present_refused++;
  return ret;
}

/* The request: V3DRender's DRM_IOCTL_RISCOS_PRESENT ('R' 4, drm_riscos.h),
   its flags turned into the neutral description. V3D's layouts (UIF),
   SCALE and LINEAR, and anything unknown: -EINVAL; VSYNC: -EOPNOTSUPP;
   no sync objects here, so in_sync must be 0, and out_sync is the
   etnaviv fence (written back only for an _IOC_READ request). */
_Static_assert (sizeof (struct etna_present_rect) == sizeof (struct drm_riscos_present_rect)
		&& offsetof (struct etna_present_rect, src_y) == offsetof (struct drm_riscos_present_rect, src_y),
		"the request's rectangles are the driver's");

/* (0.23) CLEAN_SRC: the bytes of a raster source the rectangles read,
   cleaned (and invalidated) out of the CPU's caches by address, in the
   caller's context (an import's addresses are the program's own): a row
   at a time, or a rectangle's whole span when its rows cover most of
   the stride; the whole cache once, instead, when they come to the
   threshold or more. Nothing for a buffer the CPU doesn't cache. Tiled
   sources: the whole buffer (by address, or the whole cache). */
/* (0.24) A rectangle's source bytes, clipped to the source and the BO:
   the first byte, a row's bytes, the rows (each within the BO), and the
   span from the first byte to the last. 0 if it reads nothing. */
static int
clean_rect (const struct drm_riscos_present_rect *r, uint32_t width, uint32_t height, uint32_t stride,
	    uint32_t bpp, uint32_t size, uint32_t *first, uint32_t *rowb, uint32_t *rows, uint32_t *span)
{
  int32_t x0 = r->src_x, y0 = r->src_y;
  int64_t x1 = (int64_t) x0 + r->width, y1 = (int64_t) y0 + r->height;
  x0 = x0 < 0 ? 0 : x0, y0 = y0 < 0 ? 0 : y0;
  x1 = x1 > (int64_t) width ? (int64_t) width : x1;
  y1 = y1 > (int64_t) height ? (int64_t) height : y1;
  if (x1 <= x0 || y1 <= y0)
    return 0;
  uint64_t f = (uint64_t) y0 * stride + (uint64_t) (uint32_t) x0 * bpp, row = (uint64_t) (x1 - x0) * bpp;
  if (f + row > size)
    return 0;
  uint64_t n = (uint64_t) (y1 - y0);
  if (f + (n - 1) * stride + row > size)
    n = (size - f - row) / stride + 1;	/* the rows within the BO */
  *first = (uint32_t) f, *rowb = (uint32_t) row, *rows = (uint32_t) n;
  *span = (uint32_t) ((n - 1) * stride + row);
  return 1;
}

/* raster: a raster source's bytes a pixel (4 or 2); 0: a tiled one (the whole BO) */
static int
present_clean (struct etna_dev *gpu, int f, uint32_t handle, int raster, uint32_t width, uint32_t height,
	       uint32_t stride, const struct drm_riscos_present_rect *r, uint32_t n)
{
  int bo = etna_lookup_bo (gpu, f, handle);
  if (bo < 0)
    return -ETNA_ENOENT;
  struct etna_bo *b = &gpu->bos[bo];
  if (!b->cached)
    return 0;
  const char *cpu = etna_bo_cpu (gpu, bo);
  uint32_t size = b->npages * ETNA_PAGE;
  if (!cpu)
    return 0;
  gpu->stats.present_cleans++;
  if (n > 256)
    n = 256;
  if (!r)
    return -ETNA_EFAULT;
  /* (0.24) planned by cost (Strada measured 0.23 on the ARMX6: one big
     rectangle cleaned row by row, 174 ranges a frame each after its own
     DSB, took 6.3 ms where the whole cache took 2.7). For each
     rectangle, clipped to the source, its rows or one span from its
     first byte to its last, whichever costs less; then the plan, or the
     whole cache if that costs less (or the plan is more than 256
     ranges) */
  const struct plat_clean_cost *k = plat_clean_cost ();
  uint64_t plan_ns = 0;
  uint32_t plan_ranges = 0;
  if (raster && stride)
    for (uint32_t i = 0; i < n; i++)
      {
	uint32_t first, rowb, rows, span;
	if (!clean_rect (&r[i], width, height, stride, raster, size, &first, &rowb, &rows, &span))
	  continue;
	uint64_t by_rows = (uint64_t) rows * k->range_ns + (((uint64_t) rowb * rows * k->kb_ns) >> 10);
	uint64_t by_span = k->range_ns + (((uint64_t) span * k->kb_ns) >> 10);
	if (rows > 1 && by_rows < by_span)
	  plan_ns += by_rows, plan_ranges += rows;
	else
	  plan_ns += by_span, plan_ranges++;
      }
  else
    plan_ns = k->range_ns + (((uint64_t) size * k->kb_ns) >> 10), plan_ranges = 1;
  if (!plan_ranges)
    return 0;
  if (plan_ns >= k->whole_ns || plan_ranges > 256 * 16)
    {
      plat_cache_clean_inval_whole (gpu);
      gpu->stats.present_clean_wholes++;
      return 0;
    }
  plat_cache_range_dsb ();		/* one for the lot (764369) */
  if (!raster || !stride)
    {
      plat_cache_clean_inval_range (gpu, cpu, size);
      gpu->stats.present_clean_ranges++;
      gpu->stats.present_clean_kb += size >> 10;
      return 0;
    }
  for (uint32_t i = 0; i < n; i++)
    {
      uint32_t first, rowb, rows, span;
      if (!clean_rect (&r[i], width, height, stride, raster, size, &first, &rowb, &rows, &span))
	continue;
      uint64_t by_rows = (uint64_t) rows * k->range_ns + (((uint64_t) rowb * rows * k->kb_ns) >> 10);
      uint64_t by_span = k->range_ns + (((uint64_t) span * k->kb_ns) >> 10);
      if (rows > 1 && by_rows < by_span)
	{
	  for (uint32_t y = 0; y < rows; y++)
	    plat_cache_clean_inval_range (gpu, cpu + first + y * stride, rowb);
	  gpu->stats.present_clean_ranges += rows;
	  gpu->stats.present_clean_kb += (uint32_t) (((uint64_t) rowb * rows) >> 10);
	}
      else
	{
	  plat_cache_clean_inval_range (gpu, cpu + first, span);
	  gpu->stats.present_clean_ranges++;
	  gpu->stats.present_clean_spans += rows > 1;
	  gpu->stats.present_clean_kb += span >> 10;
	}
    }
  return 0;
}

static int
present_clean_src (struct etna_dev *gpu, int f, const struct drm_riscos_present *p)
{
  int raster = !(p->flags & (DRM_RISCOS_PRESENT_SRC_TILED_4X4 | DRM_RISCOS_PRESENT_SRC_SUPERTILED_64X64
			     | DRM_RISCOS_PRESENT_SRC_UIF));
  return present_clean (gpu, f, p->handle, raster ? (p->format == DRM_FORMAT_RGB565 ? 2 : 4) : 0,
			p->width, p->height, p->uif_height_or_stride,
			uptr (p->rects), p->rect_count);
}

int
etna_present_ioctl (struct etna_dev *gpu, int f, struct drm_riscos_present *p)
{
  const u32 layouts = DRM_RISCOS_PRESENT_SRC_TILED_4X4 | DRM_RISCOS_PRESENT_SRC_SUPERTILED_64X64
    | DRM_RISCOS_PRESENT_SRC_MULTI_PIPE;
  int ret = 0;
  p->out_sync = 0;
  if (p->flags & DRM_RISCOS_PRESENT_VSYNC)
    ret = -ETNA_EOPNOTSUPP;
  else if ((p->flags & ~(layouts | DRM_RISCOS_PRESENT_CLEAN_SRC | DRM_RISCOS_PRESENT_IN_FENCE))
	   || (p->in_sync && !(p->flags & DRM_RISCOS_PRESENT_IN_FENCE)))
    ret = -ETNA_EINVAL;
  if (!ret && (p->flags & DRM_RISCOS_PRESENT_CLEAN_SRC) && p->rect_count)
    ret = present_clean_src (gpu, f, p);	/* (0.23) */
  if (ret)
    {
      gpu->stats.presents++;
      gpu->stats.present_refused++;
      return ret;
    }
  struct etna_present_src src = {
    .handle = p->handle, .format = p->format,
    .width = p->width, .height = p->height, .stride = p->uif_height_or_stride,
    .layout = (p->flags & DRM_RISCOS_PRESENT_SRC_TILED_4X4 ? ETNA_LAYOUT_TILED_4X4 : 0)
      | (p->flags & DRM_RISCOS_PRESENT_SRC_SUPERTILED_64X64 ? ETNA_LAYOUT_SUPERTILED_64X64 : 0)
      | (p->flags & DRM_RISCOS_PRESENT_SRC_MULTI_PIPE ? ETNA_LAYOUT_MULTI_PIPE : 0),
    .padded_height = p->pad,
    .in_fence = p->flags & DRM_RISCOS_PRESENT_IN_FENCE ? p->in_sync : 0,	/* (0.25) */
  };
  return etna_present (gpu, f, &src, uptr (p->rects), p->rect_count, &p->out_sync);
}

/* RISC3D's proposed GPU-agnostic present (driver reason 9; include/
   risc3d/r3d_present.h, proposed for RISC3D 0.16). Only the fields the
   block's size covers are read. Mesa's padded height isn't in the block:
   for the split layouts it is pitch2 x 2 / pitch (pitch2 is the second
   half's offset, Mesa's stride x padded height / 2); otherwise Mesa's
   padding of the height for that layout (4 tiled, 64 supertiled), as
   Mesa makes a level 0. The fence goes back at offset 60 (EtnaRender's
   proposal for the reserved word) when the block has it. */
int
etna_present_r3d (struct etna_dev *gpu, int f, struct r3d_present *p, uint32_t *fence)
{
  struct r3d_present b;
  uint32_t size = p->size;
  int ret = 0;
  *fence = 0;
  memset (&b, 0, sizeof b);
  if (size < 4)
    ret = -ETNA_EINVAL;
  else
    memcpy (&b, p, size < sizeof b ? size : sizeof b);
  /* (0.27) a YUV source: the 2D core's (RISC3D's YUV design) */
  if (!ret && (b.format == R3D_FORMAT_YU12 || b.format == R3D_FORMAT_NV12) && b.handle)
    {
      ret = etna_2d_present_r3d (gpu, f, &b, size, fence);
      if (!ret && size >= 64)
	p->fence = *fence;
      return ret;
    }
  struct etna_present_src src = {
    .handle = b.handle, .format = b.format, .width = b.width, .height = b.height, .stride = b.pitch,
  };
  if (!ret && (b.flags & R3D_PRESENT_VSYNC))
    ret = -ETNA_EOPNOTSUPP;
  else if (!ret && ((b.flags & ~(R3D_PRESENT_CPU_WROTE | R3D_PRESENT_FENCE | R3D_PRESENT_IN_FENCE))
		     || (b.in_sync && !(b.flags & R3D_PRESENT_IN_FENCE)) || b.out_sync))
    ret = -ETNA_EINVAL;		/* SCALE, BILINEAR, unknown; no sync objects here */
  /* (0.25, RISC3D 0.18) IN_FENCE: in_sync is a fence of this GPU's */
  if (!ret && (b.flags & R3D_PRESENT_IN_FENCE))
    src.in_fence = b.in_sync;
  /* (0.23, RISC3D 0.17) a probe (handle 0, no rectangles) looks at the
     screen alone: the layout, format and sizes aren't checked */
  int probe = !ret && !b.handle && !b.rect_count;
  if (probe)
    src.format = 0, src.width = src.height = src.stride = 0;
  if (!ret && !probe)
    switch (b.layout)
      {
      case R3D_LAYOUT_LINEAR:
	break;
      case R3D_LAYOUT_VIV_TILED:
	src.layout = ETNA_LAYOUT_TILED_4X4;
	src.padded_height = ALIGN (b.height, 4);
	break;
      case R3D_LAYOUT_VIV_SUPERTILED:
	src.layout = ETNA_LAYOUT_SUPERTILED_64X64;
	src.padded_height = ALIGN (b.height, 64);
	break;
      case R3D_LAYOUT_VIV_SPLIT_TILED:
      case R3D_LAYOUT_VIV_SPLIT_SUPERTILED:
	src.layout = ETNA_LAYOUT_MULTI_PIPE
	  | (b.layout == R3D_LAYOUT_VIV_SPLIT_TILED ? ETNA_LAYOUT_TILED_4X4 : ETNA_LAYOUT_SUPERTILED_64X64);
	{
	  /* padded height = pitch2 x 2 / pitch, without dividing: the
	     padded height is at most PRESENT_MAX_SIZE, so count up */
	  uint32_t ph = 0;
	  uint64_t half = 0;
	  while (b.pitch && half < b.pitch2 && ph < PRESENT_MAX_SIZE * 2)
	    half += b.pitch, ph++;
	  if (!b.pitch2 || half != b.pitch2)
	    ret = -ETNA_EINVAL;	/* 0, or not a whole number of rows */
	  src.padded_height = ph * 2;
	}
	break;
      default:
	ret = -ETNA_EINVAL;		/* V3D's UIF, VC4's, anything else */
      }
  if (ret)
    {
      gpu->stats.presents++;
      gpu->stats.present_refused++;
      return ret;
    }
  /* (0.23, RISC3D 0.17) CPU_WROTE: the bytes the rectangles read
     cleaned out of the CPU's caches first, by address (the program's
     own, so in its context; the ARMops reach every core's cache, after
     the 764369 DSB), as 'R' 4's CLEAN_SRC. FENCE: the fence goes back
     at offset 60, as it always has here */
  if ((b.flags & R3D_PRESENT_CPU_WROTE) && b.rect_count && b.handle)
    ret = present_clean (gpu, f, b.handle, b.layout == R3D_LAYOUT_LINEAR ? (b.format == DRM_FORMAT_RGB565 ? 2 : 4) : 0,
			 b.width, b.height, b.pitch,
			 uptr (b.rects), b.rect_count);
  if (ret)
    {
      gpu->stats.presents++;
      gpu->stats.present_refused++;
      return ret;
    }
  ret = etna_present (gpu, f, &src, uptr (b.rects), b.rect_count, fence);
  if (!ret && size >= 64)
    p->fence = *fence;
  return ret;
}

/* (0.25, RISC3D 0.18's RISC3D_CPURead) The CPU is about to read bytes
   the GPU wrote (after a wait has seen the fence pass): any lines the
   caches hold of them, from before the GPU wrote, are dropped. Cleaned
   and invalidated (a pure invalidate would lose the CPU's own writes to
   the other bytes of a line at either end), by address in the caller's
   context, or the whole cache once if that costs less (the 0.24 plan). */
int
etna_cpu_read (struct etna_dev *gpu, const void *p, uint32_t bytes)
{
  gpu->stats.cpu_reads++;
  if (!bytes)
    return 0;
  if (!p || (uintptr_t) p + bytes < (uintptr_t) p)
    return -ETNA_EFAULT;
  const struct plat_clean_cost *k = plat_clean_cost ();
  uint64_t ns = k->range_ns + (((uint64_t) bytes * k->kb_ns) >> 10);
  if (ns >= k->whole_ns)
    {
      plat_cache_clean_inval_whole (gpu);
      gpu->stats.cpu_read_wholes++;
      return 0;
    }
  plat_cache_range_dsb ();
  plat_cache_clean_inval_range (gpu, p, bytes);
  gpu->stats.cpu_read_kb += (bytes + 1023) >> 10;
  return 0;
}
