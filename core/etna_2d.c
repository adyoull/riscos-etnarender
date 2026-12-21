/* etna_2d.c: the i.MX6's 2D core (Vivante GC320), for video.
   SPDX-License-Identifier: GPL-2.0-only
   Copyright (c) 2026 Andrew Youll

   (0.26) The first stage of RISC3D's YUV design (21 Dec 2026): the 2D
   core's filter blit converts a YUV 4:2:0 frame (I420, YV12 or NV12)
   to A8R8G8B8, scaling as it goes, into a buffer or onto the screen.
   Only EtnaRender writes 2D streams: the request says what to do, and
   the stream is made and checked here.

   The core is used only when the owner has said so (*EtnaRender 2d on)
   and nothing else has it: R-Comp's Turbo Graphics drives the GC320 on
   some machines, and comes first (the platform looks for it before
   every use). Its clock and the power domain are checked before the
   first touch (ERR004341: touching a power-gated GPU2D deadlocks the
   bus).

   This stage keeps it simple: no ring. Each piece of work is a stream
   in the command memory ending with an event and END; the front end is
   started at it, and the request watches the core until it is idle (a
   second at most, then the core is reset). The work is done when the
   request returns, so its fence is 0. The core shares the 3D core's
   MMU table (MMU version 1: one table, read by both), so every buffer
   has the same GPU address on both; the 2D core's TLB is flushed at
   the start of each piece of work.

   How the filter blit is programmed follows etna_viv's
   attic/test2d/filterblt2d_fromplanar.c (the GC320 on an i.MX6). Its
   kernel here is the identity (each output pixel is the nearest
   source pixel's), so a frame at its own size comes out exactly
   converted; a smoother kernel for scaling can come later. */

#include "etna.h"
#include "linux/state_2d.xml.h"

#define G2D_TIMEOUT_US 1000000u
#define G2D_CMD_BYTES 4096u
#define G2D_EVENT 1u			/* the event its work ends with */

/* the filter's coefficients: 17 phases of 9 taps, 1.14 fixed point,
   two to a word (etna_viv's FB_DWORD_COUNT) */
#define FB_ROWS 17
#define FB_TAPS 9
#define FB_DWORDS (((FB_ROWS * FB_TAPS) + 1) / 2)

/* ---- the stream ---- */

struct g2d_stream
{
  uint32_t *p;
  uint32_t n, max;			/* words */
  int overflow;
};

static void
out (struct g2d_stream *s, uint32_t v)
{
  if (s->n >= s->max)
    {
      s->overflow = 1;
      return;
    }
  s->p[s->n++] = v;
}

static void
align8 (struct g2d_stream *s)
{
  if (s->n & 1)
    out (s, 0);
}

static void
load (struct g2d_stream *s, uint32_t reg, uint32_t v)
{
  align8 (s);
  out (s, VIV_FE_LOAD_STATE_HEADER_OP_LOAD_STATE | VIV_FE_LOAD_STATE_HEADER_COUNT (1)
       | VIV_FE_LOAD_STATE_HEADER_OFFSET (reg >> VIV_FE_LOAD_STATE_HEADER_OFFSET__SHR));
  out (s, v);
}

static void
load_n (struct g2d_stream *s, uint32_t reg, const uint32_t *v, uint32_t n)
{
  align8 (s);
  out (s, VIV_FE_LOAD_STATE_HEADER_OP_LOAD_STATE | VIV_FE_LOAD_STATE_HEADER_COUNT (n)
       | VIV_FE_LOAD_STATE_HEADER_OFFSET (reg >> VIV_FE_LOAD_STATE_HEADER_OFFSET__SHR));
  for (uint32_t i = 0; i < n; i++)
    out (s, v[i]);
}

/* the start of every piece of work: the 2D pipe, the TLB flushed */
static void
begin (struct g2d_stream *s)
{
  load (s, VIVS_GL_PIPE_SELECT, VIVS_GL_PIPE_SELECT_PIPE (ETNA_PIPE_2D));
  load (s, VIVS_GL_FLUSH_MMU, VIVS_GL_FLUSH_MMU_FLUSH_FEMMU | VIVS_GL_FLUSH_MMU_FLUSH_UNK1
	| VIVS_GL_FLUSH_MMU_FLUSH_UNK2 | VIVS_GL_FLUSH_MMU_FLUSH_PEMMU | VIVS_GL_FLUSH_MMU_FLUSH_UNK4);
}

/* the end: the 2D pixel engine's cache flushed, the front end waits for
   it, then an event (from the PE) and END */
static void
finish (struct g2d_stream *s)
{
  load (s, VIVS_GL_FLUSH_CACHE, VIVS_GL_FLUSH_CACHE_PE2D);
  load (s, VIVS_GL_SEMAPHORE_TOKEN, VIVS_GL_SEMAPHORE_TOKEN_FROM (SYNC_RECIPIENT_FE)
	| VIVS_GL_SEMAPHORE_TOKEN_TO (SYNC_RECIPIENT_PE));
  align8 (s);
  out (s, VIV_FE_STALL_HEADER_OP_STALL);
  out (s, VIV_FE_STALL_TOKEN_FROM (SYNC_RECIPIENT_FE) | VIV_FE_STALL_TOKEN_TO (SYNC_RECIPIENT_PE));
  load (s, VIVS_GL_EVENT, VIVS_GL_EVENT_EVENT_ID (G2D_EVENT) | VIVS_GL_EVENT_FROM_PE);
  align8 (s);
  out (s, VIV_FE_END_HEADER_OP_END);
  out (s, 0);
}

/* the DE's settings that every operation has (etna_viv's tests) */
static void
de_common (struct g2d_stream *s)
{
  load (s, VIVS_DE_SRC_ROTATION_CONFIG, 0);
  load (s, VIVS_DE_CONFIG, 0);
  load (s, VIVS_DE_SRC_ORIGIN_FRACTION, 0);
  load (s, VIVS_DE_ALPHA_CONTROL, 0);
  load (s, VIVS_DE_ALPHA_MODES, 0);
  load (s, VIVS_DE_DEST_ROTATION_HEIGHT, 0);
  load (s, VIVS_DE_SRC_ROTATION_HEIGHT, 0);
  load (s, VIVS_DE_ROT_ANGLE, 0);
  load (s, VIVS_DE_DEST_COLOR_KEY, 0);
  load (s, VIVS_DE_GLOBAL_SRC_COLOR, 0);
  load (s, VIVS_DE_GLOBAL_DEST_COLOR, 0);
  load (s, VIVS_DE_COLOR_MULTIPLY_MODES, 0);
  load (s, VIVS_DE_PE_TRANSPARENCY, 0);
  load (s, VIVS_DE_PE_DITHER_LOW, 0xffffffffu);
  load (s, VIVS_DE_PE_DITHER_HIGH, 0xffffffffu);
  load (s, VIVS_DE_ROP, VIVS_DE_ROP_ROP_FG (0xcc) | VIVS_DE_ROP_ROP_BG (0xcc) | VIVS_DE_ROP_TYPE_ROP4);
}

/* ---- the core ---- */

static uint32_t
us_since (uint32_t t0)
{
  uint32_t per_ms = plat_ticks_per_ms ();
  if (!per_ms)
    return 0;
  uint32_t d = plat_ticks () - t0;
  return per_ms == 1000 ? d : (uint32_t) (((uint64_t) d * 1000u) / per_ms);
}

static int
reset (struct etna_dev *gpu)
{
  (void) gpu;
  for (int tries = 0; tries < 100; tries++)
    {
      uint32_t control = VIVS_HI_CLOCK_CONTROL_FSCALE_VAL (64);
      etna2d_wr (VIVS_HI_CLOCK_CONTROL, control | VIVS_HI_CLOCK_CONTROL_FSCALE_CMD_LOAD);
      etna2d_wr (VIVS_HI_CLOCK_CONTROL, control);
      control |= VIVS_HI_CLOCK_CONTROL_ISOLATE_GPU;
      etna2d_wr (VIVS_HI_CLOCK_CONTROL, control);
      control |= VIVS_HI_CLOCK_CONTROL_SOFT_RESET;
      etna2d_wr (VIVS_HI_CLOCK_CONTROL, control);
      plat_udelay (10);
      control &= ~VIVS_HI_CLOCK_CONTROL_SOFT_RESET;
      etna2d_wr (VIVS_HI_CLOCK_CONTROL, control);
      control &= ~VIVS_HI_CLOCK_CONTROL_ISOLATE_GPU;
      etna2d_wr (VIVS_HI_CLOCK_CONTROL, control);
      /* the front end, the drawing engine and the pixel engine idle */
      if ((etna2d_rd (VIVS_HI_IDLE_STATE) & 7) != 7)
	continue;
      if (!(etna2d_rd (VIVS_HI_CLOCK_CONTROL) & VIVS_HI_CLOCK_CONTROL_IDLE_2D))
	continue;
      return 0;
    }
  return -ETNA_EIO;
}

/* the memory controller as the 3D core's: the same linear window and
   page table (Linux's etnaviv_iommuv1_restore), and Linux's GC320
   fix-up ("cacheable, no allocate") */
static void
memory_setup (struct etna_dev *gpu)
{
  struct etna2d *g = &gpu->g2d;
  if (g->revision == 0x5007 && g->time != 0x2062400)
    etna2d_wr (VIVS_MC_DEBUG_MEMORY, (etna2d_rd (VIVS_MC_DEBUG_MEMORY) & ~0xffu) | 0x0c);
  etna2d_wr (VIVS_MC_MEMORY_BASE_ADDR_RA, gpu->memory_base);
  etna2d_wr (VIVS_MC_MEMORY_BASE_ADDR_FE, gpu->memory_base);
  etna2d_wr (VIVS_MC_MEMORY_BASE_ADDR_TX, gpu->memory_base);
  etna2d_wr (VIVS_MC_MEMORY_BASE_ADDR_PEZ, gpu->memory_base);
  etna2d_wr (VIVS_MC_MEMORY_BASE_ADDR_PE, gpu->memory_base);
  etna2d_wr (VIVS_MC_MMU_FE_PAGE_TABLE, gpu->pt_pa);
  etna2d_wr (VIVS_MC_MMU_TX_PAGE_TABLE, gpu->pt_pa);
  etna2d_wr (VIVS_MC_MMU_PE_PAGE_TABLE, gpu->pt_pa);
  etna2d_wr (VIVS_MC_MMU_PEZ_PAGE_TABLE, gpu->pt_pa);
  etna2d_wr (VIVS_MC_MMU_RA_PAGE_TABLE, gpu->pt_pa);
  etna2d_wr (VIVS_HI_INTR_ENBL, ~0u);
}

/* The core made ready, if it can be: g->state says what stands in the
   way (DRM_RISCOS_2D_OUT_STATE). The platform's checks (Turbo Graphics,
   the clock, the power) are made every time. */
static int
up (struct etna_dev *gpu)
{
  struct etna2d *g = &gpu->g2d;
  if (!g->enabled)
    {
      g->state = 0;
      return -ETNA_ENODEV;
    }
  int why = plat_2d_up (&g->clock);
  if (why)
    {
      g->state = why;
      return -ETNA_ENODEV;
    }
  if (g->state == 1)
    return 0;
  g->model = etna2d_rd (VIVS_HI_CHIP_MODEL);
  g->revision = etna2d_rd (VIVS_HI_CHIP_REV);
  g->date = etna2d_rd (VIVS_HI_CHIP_DATE);
  g->time = etna2d_rd (VIVS_HI_CHIP_TIME);
  g->features = etna2d_rd (VIVS_HI_CHIP_FEATURE);
  g->minor[0] = etna2d_rd (VIVS_HI_CHIP_MINOR_FEATURE_0);
  g->minor[1] = etna2d_rd (VIVS_HI_CHIP_MINOR_FEATURE_1);
  g->minor[2] = etna2d_rd (VIVS_HI_CHIP_MINOR_FEATURE_2);
  g->minor[3] = etna2d_rd (VIVS_HI_CHIP_MINOR_FEATURE_3);
  if (g->model != 0x320 || !(g->features & chipFeatures_PIPE_2D))
    {
      g->state = 4;
      return -ETNA_ENODEV;
    }
  if (reset (gpu))
    {
      g->state = 5;
      return -ETNA_ENODEV;
    }
  if (!g->cmd.allocated && etnaviv_cmdbuf_init (gpu, &g->cmd, G2D_CMD_BYTES))
    return -ETNA_ENOMEM;
  memory_setup (gpu);
  g->state = 1;
  return 0;
}

/* One piece of work, run to the end. 0, or -ETIMEDOUT (the core then
   reset and set up again). */
static int
run (struct etna_dev *gpu, struct g2d_stream *s)
{
  struct etna2d *g = &gpu->g2d;
  uint32_t iova = etnaviv_cmdbuf_get_va (gpu, &g->cmd);
  uint32_t end = iova + (s->n - 2) * 4;	/* the END */
  (void) etna2d_rd (VIVS_HI_INTR_ACKNOWLEDGE);	/* nothing left over */
  plat_barrier ();
  gpu->stats.g2d_jobs++;
  uint32_t t0 = plat_ticks (), cs0 = plat_time_cs ();
  etna2d_wr (VIVS_FE_COMMAND_ADDRESS, iova);
  etna2d_wr (VIVS_FE_COMMAND_CONTROL, VIVS_FE_COMMAND_CONTROL_ENABLE
	     | VIVS_FE_COMMAND_CONTROL_PREFETCH ((s->n + 1) / 2));	/* (64-bit words) */
  for (;;)
    {
      uint32_t idle = etna2d_rd (VIVS_HI_IDLE_STATE);
      uint32_t dma = etna2d_rd (VIVS_FE_DMA_ADDRESS);
      if ((idle & 7) == 7 && dma >= end && dma <= end + 16)
	break;
      uint32_t us = us_since (t0);
      if ((us ? us : (plat_time_cs () - cs0) * 10000u) > G2D_TIMEOUT_US)
	{
	  g->last_idle = idle;
	  gpu->stats.g2d_timeouts++;
	  plat_log (gpu, "2D core: work didn't finish, idle", idle);
	  g->state = -1;
	  if (!reset (gpu))
	    {
	      memory_setup (gpu);
	      g->state = 1;
	    }
	  return -ETNA_ETIMEDOUT;
	}
    }
  g->last_us = us_since (t0);
  g->last_idle = etna2d_rd (VIVS_HI_IDLE_STATE);
  int before = plat_2d_irq_asserted ();
  g->last_ack = etna2d_rd (VIVS_HI_INTR_ACKNOWLEDGE);
  int after = plat_2d_irq_asserted ();
  g->last_irq = before < 0 || after < 0 ? ~0u : (uint32_t) (before | (after << 1));
  if (before > 0)
    gpu->stats.g2d_irq_seen++;
  return 0;
}

/* ---- checks ---- */

/* the BO behind a handle, with bytes [off, off + n) inside it */
static int
bo_span (struct etna_dev *gpu, int f, uint32_t handle, uint64_t off, uint64_t n)
{
  int bo = etna_lookup_bo (gpu, f, handle);
  if (bo <= 0)
    return -ETNA_ENOENT;
  if (off + n > (uint64_t) gpu->bos[bo].npages * ETNA_PAGE)
    return -ETNA_EINVAL;
  return bo;
}

/* the 3D core done with it (a second at most), and the CPU's lines of a
   cached BO written back and dropped */
static int
bo_ready (struct etna_dev *gpu, int bo)
{
  struct etna_bo *b = &gpu->bos[bo];
  if (b->last_seq && !etna_fence_done (gpu, b->last_seq))
    {
      uint32_t t = plat_time_cs () + 100;
      struct drm_etnaviv_timespec ts = { t / 100, (int64_t) (t % 100) * 10000000 };
      int r = etna_wait_fence (gpu, b->last_seq, &ts);
      if (r)
	return r;
    }
  if (b->cached || (b->imported && !b->no_cpu_reads))
    plat_cache_clean_inval (gpu, etna_bo_cpu (gpu, bo), b->npages * ETNA_PAGE);
  return 0;
}

/* ---- the operations ---- */

static void
describe (struct etna_dev *gpu, struct drm_riscos_etna_2d *a)
{
  struct etna2d *g = &gpu->g2d;
  a->out[DRM_RISCOS_2D_OUT_STATE] = (uint32_t) g->state;
  a->out[DRM_RISCOS_2D_OUT_MODEL] = g->model;
  a->out[DRM_RISCOS_2D_OUT_REVISION] = g->revision;
  a->out[DRM_RISCOS_2D_OUT_FEATURES] = g->features;
  for (int i = 0; i < 4; i++)
    a->out[DRM_RISCOS_2D_OUT_MINOR0 + i] = g->minor[i];
  a->out[DRM_RISCOS_2D_OUT_DATE] = g->date;
  a->out[DRM_RISCOS_2D_OUT_TIME] = g->time;
  a->out[DRM_RISCOS_2D_OUT_CLOCK] = g->clock;
}

static void
describe_run (struct etna_dev *gpu, struct drm_riscos_etna_2d *a, uint32_t passes)
{
  struct etna2d *g = &gpu->g2d;
  a->out[DRM_RISCOS_2D_OUT_US] = g->last_us;
  a->out[DRM_RISCOS_2D_OUT_ACK] = g->last_ack;
  a->out[DRM_RISCOS_2D_OUT_IRQ] = g->last_irq;
  a->out[DRM_RISCOS_2D_OUT_IDLE] = g->last_idle;
  a->out[DRM_RISCOS_2D_OUT_PASSES] = passes;
}

/* the destination: a BO (A8R8G8B8, linear or tiled) or the screen
   (32 bpp, its own order) -> its GPU address and DE_DEST_CONFIG's
   format bits */
static int
destination (struct etna_dev *gpu, int f, const struct drm_riscos_etna_2d *a,
	     uint32_t *addr, uint32_t *stride, uint32_t *config, int *bo_out)
{
  *bo_out = 0;
  if (!a->dst_width || !a->dst_height || a->dst_width > 8192 || a->dst_height > 8192)
    return -ETNA_EINVAL;
  if (a->flags & DRM_RISCOS_2D_F_DST_SCREEN)
    {
      struct etna_screen scr;
      uint32_t iova;
      if (a->flags & (DRM_RISCOS_2D_F_DST_TILED | DRM_RISCOS_2D_F_DST_MINOR_TILED))
	return -ETNA_EINVAL;
      int r = etna_screen_target (gpu, &scr, &iova);
      if (r)
	return r;
      if (scr.bpp != 4 || a->dst_x < 0 || a->dst_y < 0
	  || (uint64_t) a->dst_x + a->dst_width > scr.width
	  || (uint64_t) a->dst_y + a->dst_height > scr.height)
	return -ETNA_EINVAL;
      /* (presents still copying finish first) */
      if (gpu->last_present_seq && !etna_fence_done (gpu, gpu->last_present_seq))
	{
	  uint32_t t = plat_time_cs () + 100;
	  struct drm_etnaviv_timespec ts = { t / 100, (int64_t) (t % 100) * 10000000 };
	  etna_wait_fence (gpu, gpu->last_present_seq, &ts);
	}
      *addr = iova + (uint32_t) a->dst_y * scr.stride + (uint32_t) a->dst_x * 4u;
      *stride = scr.stride;
      *config = VIVS_DE_DEST_CONFIG_FORMAT (DE_FORMAT_X8R8G8B8)
	| VIVS_DE_DEST_CONFIG_SWIZZLE (scr.rgb ? DE_SWIZZLE_ABGR : DE_SWIZZLE_ARGB);
      return 0;
    }
  int tiled = !!(a->flags & (DRM_RISCOS_2D_F_DST_TILED | DRM_RISCOS_2D_F_DST_MINOR_TILED));
  if ((a->dst_offset & 63) || !a->dst_stride || (a->dst_stride & 15) || a->dst_stride < a->dst_width * 4u
      || (tiled && ((a->dst_width & 3) || (a->dst_height & 3))))
    return -ETNA_EINVAL;
  /* (a tiled destination's stride might be taken a pixel row's or a tile
     row's: this bound holds either way) */
  int bo = bo_span (gpu, f, a->dst_handle, a->dst_offset,
		    (uint64_t) a->dst_stride * ((a->dst_height + 3) & ~3u));
  if (bo < 0)
    return bo;
  int r = bo_ready (gpu, bo);
  if (r)
    return r;
  *bo_out = bo;
  *addr = etna_bo_iova (gpu, bo) + a->dst_offset;
  *stride = a->dst_stride;
  *config = VIVS_DE_DEST_CONFIG_FORMAT (DE_FORMAT_A8R8G8B8) | VIVS_DE_DEST_CONFIG_SWIZZLE (DE_SWIZZLE_ARGB)
    | (a->flags & DRM_RISCOS_2D_F_DST_TILED ? VIVS_DE_DEST_CONFIG_TILED_ENABLE : 0)
    | (a->flags & DRM_RISCOS_2D_F_DST_MINOR_TILED ? VIVS_DE_DEST_CONFIG_MINOR_TILED_ENABLE : 0);
  return 0;
}

static void
dest_done (struct etna_dev *gpu, int bo)
{
  if (bo > 0)
    bo_ready (gpu, bo);			/* (the CPU's lines dropped again) */
}

static int
op_clear (struct etna_dev *gpu, int f, struct drm_riscos_etna_2d *a)
{
  uint32_t addr, stride, config;
  int bo, r = destination (gpu, f, a, &addr, &stride, &config, &bo);
  if (r)
    return r;
  struct etna2d *g = &gpu->g2d;
  struct g2d_stream s = { g->cmd.vaddr, 0, G2D_CMD_BYTES / 4, 0 };
  begin (&s);
  load (&s, VIVS_DE_SRC_ADDRESS, 0);
  load (&s, VIVS_DE_SRC_STRIDE, 0);
  load (&s, VIVS_DE_SRC_CONFIG, 0);
  load (&s, VIVS_DE_SRC_ORIGIN, 0);
  load (&s, VIVS_DE_SRC_SIZE, 0);
  load (&s, VIVS_DE_SRC_COLOR_BG, 0);
  load (&s, VIVS_DE_SRC_COLOR_FG, 0);
  load (&s, VIVS_DE_STRETCH_FACTOR_LOW, 0);
  load (&s, VIVS_DE_STRETCH_FACTOR_HIGH, 0);
  load (&s, VIVS_DE_DEST_ADDRESS, addr);
  load (&s, VIVS_DE_DEST_STRIDE, stride);
  load (&s, VIVS_DE_DEST_ROTATION_CONFIG, 0);
  load (&s, VIVS_DE_DEST_CONFIG, config | VIVS_DE_DEST_CONFIG_COMMAND_CLEAR);
  load (&s, VIVS_DE_CLIP_TOP_LEFT, 0);
  load (&s, VIVS_DE_CLIP_BOTTOM_RIGHT, VIVS_DE_CLIP_BOTTOM_RIGHT_X (a->dst_width)
	| VIVS_DE_CLIP_BOTTOM_RIGHT_Y (a->dst_height));
  de_common (&s);
  load (&s, VIVS_DE_PE_CONTROL, 0);
  load (&s, VIVS_DE_CLEAR_PIXEL_VALUE32, a->colour);	/* PE 2.0 */
  load (&s, VIVS_DE_CLEAR_BYTE_MASK, 0xff);		/* PE 1.0 */
  load (&s, VIVS_DE_CLEAR_PIXEL_VALUE_LOW, a->colour);
  load (&s, VIVS_DE_CLEAR_PIXEL_VALUE_HIGH, a->colour);
  align8 (&s);
  out (&s, VIV_FE_DRAW_2D_HEADER_OP_DRAW_2D | VIV_FE_DRAW_2D_HEADER_COUNT (1));
  out (&s, 0);
  out (&s, VIV_FE_DRAW_2D_TOP_LEFT_X (0) | VIV_FE_DRAW_2D_TOP_LEFT_Y (0));
  out (&s, VIV_FE_DRAW_2D_BOTTOM_RIGHT_X (a->dst_width) | VIV_FE_DRAW_2D_BOTTOM_RIGHT_Y (a->dst_height));
  /* (etna_viv's tests follow a DRAW_2D with three loads of state 1) */
  for (int i = 0; i < 3; i++)
    load (&s, 4, 0);
  finish (&s);
  if (s.overflow)
    return -ETNA_ENOSPC;
  r = run (gpu, &s);
  dest_done (gpu, bo);
  describe_run (gpu, a, 0);
  return r;
}

/* the identity filter: each phase takes the middle tap whole */
static void
identity_kernel (uint32_t *k)
{
  for (int i = 0; i < FB_DWORDS; i++)
    k[i] = 0;
  for (int row = 0; row < FB_ROWS; row++)
    {
      int ptr = row * FB_TAPS + FB_TAPS / 2;
      k[ptr / 2] |= (uint32_t) 0x4000 << ((ptr & 1) * 16);
    }
}

/* one filter-blit pass: source (format, planes) -> destination, through
   the video rasterizer */
static void
vr_pass (struct g2d_stream *s, int vertical, uint32_t src_format, uint32_t y_addr, uint32_t y_stride,
	 uint32_t u_addr, uint32_t u_stride, uint32_t v_addr, uint32_t v_stride, uint32_t src_w, uint32_t src_h,
	 uint32_t dst_addr, uint32_t dst_stride, uint32_t dst_config, uint32_t dst_w, uint32_t dst_h)
{
  load (s, VIVS_DE_SRC_ADDRESS, y_addr);
  load (s, VIVS_DE_SRC_STRIDE, y_stride);
  load (s, VIVS_DE_UPLANE_ADDRESS, u_addr);
  load (s, VIVS_DE_UPLANE_STRIDE, u_stride);
  load (s, VIVS_DE_VPLANE_ADDRESS, v_addr);
  load (s, VIVS_DE_VPLANE_STRIDE, v_stride);
  load (s, VIVS_DE_SRC_CONFIG, VIVS_DE_SRC_CONFIG_SOURCE_FORMAT (src_format) | VIVS_DE_SRC_CONFIG_LOCATION_MEMORY
	| VIVS_DE_SRC_CONFIG_PE10_SOURCE_FORMAT (src_format));
  load (s, VIVS_DE_DEST_ADDRESS, dst_addr);
  load (s, VIVS_DE_DEST_STRIDE, dst_stride);
  load (s, VIVS_DE_DEST_ROTATION_CONFIG, 0);
  load (s, VIVS_DE_DEST_CONFIG, dst_config);
  load (s, VIVS_DE_VR_SOURCE_IMAGE_LOW, VIVS_DE_VR_SOURCE_IMAGE_LOW_LEFT (0) | VIVS_DE_VR_SOURCE_IMAGE_LOW_TOP (0));
  load (s, VIVS_DE_VR_SOURCE_IMAGE_HIGH, VIVS_DE_VR_SOURCE_IMAGE_HIGH_RIGHT (src_w)
	| VIVS_DE_VR_SOURCE_IMAGE_HIGH_BOTTOM (src_h));
  load (s, VIVS_DE_VR_SOURCE_ORIGIN_LOW, VIVS_DE_VR_SOURCE_ORIGIN_LOW_X (0));
  load (s, VIVS_DE_VR_SOURCE_ORIGIN_HIGH, VIVS_DE_VR_SOURCE_ORIGIN_HIGH_Y (0));
  load (s, VIVS_DE_VR_TARGET_WINDOW_LOW, VIVS_DE_VR_TARGET_WINDOW_LOW_LEFT (0) | VIVS_DE_VR_TARGET_WINDOW_LOW_TOP (0));
  load (s, VIVS_DE_VR_TARGET_WINDOW_HIGH, VIVS_DE_VR_TARGET_WINDOW_HIGH_RIGHT (dst_w)
	| VIVS_DE_VR_TARGET_WINDOW_HIGH_BOTTOM (dst_h));
  load (s, VIVS_DE_VR_CONFIG, vertical ? VIVS_DE_VR_CONFIG_START_VERTICAL_BLIT
	: VIVS_DE_VR_CONFIG_START_HORIZONTAL_BLIT);
}

static int
op_yuv (struct etna_dev *gpu, int f, struct drm_riscos_etna_2d *a)
{
  struct etna2d *g = &gpu->g2d;
  uint32_t w = a->src_width, h = a->src_height, format;
  int nv12 = a->src_format == DRM_FORMAT_NV12;
  if (a->src_format == DRM_FORMAT_YUV420 || a->src_format == DRM_FORMAT_YVU420)
    format = DE_FORMAT_YV12;
  else if (nv12)
    format = DE_FORMAT_NV12;
  else
    return -ETNA_EINVAL;
  /* (NV12 needs the pixel engine 2.0; full range isn't offered by this
     core's conversion) */
  if ((nv12 && !(g->minor[0] & chipMinorFeatures0_2DPE20)) || (a->flags & DRM_RISCOS_2D_F_FULL_RANGE)
      || !(g->features & chipFeatures_YUV420_SCALER))
    return -ETNA_EINVAL;
  if (!w || !h || (w | h) & 1 || w > 4096 || h > 4096 || !a->y_stride || !a->c_stride
      || a->y_stride < w || a->c_stride < (nv12 ? w : w / 2)
      || ((a->y_offset | a->u_offset | a->v_offset | a->y_stride | a->c_stride) & 7))
    return -ETNA_EINVAL;
  /* every plane inside the source */
  uint64_t y_end = a->y_offset + (uint64_t) a->y_stride * (h - 1) + w;
  uint64_t c_rows = h / 2, c_bytes = nv12 ? w : w / 2;
  uint64_t u_end = a->u_offset + (uint64_t) a->c_stride * (c_rows - 1) + c_bytes;
  uint64_t v_end = nv12 ? 0 : a->v_offset + (uint64_t) a->c_stride * (c_rows - 1) + c_bytes;
  uint64_t need = y_end > u_end ? y_end : u_end;
  need = need > v_end ? need : v_end;
  int sbo = bo_span (gpu, f, a->src_handle, 0, need);
  if (sbo < 0)
    return sbo;
  int r = bo_ready (gpu, sbo);
  if (r)
    return r;
  uint32_t base = etna_bo_iova (gpu, sbo);
  uint32_t y_addr = base + a->y_offset, u_addr = base + a->u_offset, v_addr = nv12 ? 0 : base + a->v_offset;
  /* (YV12 is V then U in memory: u_offset and v_offset say where each is) */

  uint32_t dst, dstride, dconfig;
  int dbo;
  r = destination (gpu, f, a, &dst, &dstride, &dconfig, &dbo);
  if (r)
    return r;
  uint32_t dw = a->dst_width, dh = a->dst_height;

  /* two passes when the height changes: across into a middle buffer
     (dw x h), then down into the destination */
  int two = dh != h;
  uint32_t mid = 0, mstride = ((dw + 7) & ~7u) * 4;
  if (two)
    {
      uint32_t bytes = mstride * h;
      if (g->temp_bo && g->temp_bytes < bytes)
	{
	  etna_bo_put (gpu, g->temp_bo);
	  g->temp_bo = 0;
	}
      if (!g->temp_bo)
	{
	  int tbo;
	  bytes = (bytes + ETNA_PAGE - 1) & ~(ETNA_PAGE - 1);
	  r = etna_bo_create (gpu, bytes, ETNA_BO_WC, &tbo);
	  if (r)
	    return r;
	  g->temp_bo = tbo;
	  g->temp_bytes = bytes;
	}
      mid = etna_bo_iova (gpu, g->temp_bo);
    }

  uint32_t kernel[FB_DWORDS];
  identity_kernel (kernel);
  struct g2d_stream s = { g->cmd.vaddr, 0, G2D_CMD_BYTES / 4, 0 };
  begin (&s);
  de_common (&s);
  load (&s, VIVS_DE_CLIP_TOP_LEFT, 0);
  load (&s, VIVS_DE_CLIP_BOTTOM_RIGHT, 0);
  load (&s, VIVS_DE_SRC_SIZE, 0);
  load (&s, VIVS_DE_SRC_ORIGIN, 0);
  if (!(a->flags & DRM_RISCOS_2D_F_NO_PE_CONTROL))
    load (&s, VIVS_DE_PE_CONTROL, (a->flags & DRM_RISCOS_2D_F_BT709 ? VIVS_DE_PE_CONTROL_YUV_709 : 0)
	  | (a->flags & DRM_RISCOS_2D_F_YUVRGB ? VIVS_DE_PE_CONTROL_YUVRGB_ENABLE : 0));
  load (&s, VIVS_DE_VR_CONFIG_EX, 0);
  /* the stretch factors: 16.16, (in - 1) / (out - 1) */
  load (&s, VIVS_DE_STRETCH_FACTOR_LOW,
	VIVS_DE_STRETCH_FACTOR_LOW_X (dw > 1 ? ((w - 1) << 16) / (dw - 1) : 1u << 16));
  load (&s, VIVS_DE_STRETCH_FACTOR_HIGH,
	VIVS_DE_STRETCH_FACTOR_HIGH_Y (dh > 1 ? ((h - 1) << 16) / (dh - 1) : 1u << 16));
  load_n (&s, VIVS_DE_FILTER_KERNEL (0), kernel, FB_DWORDS);
  if (two)
    {
      vr_pass (&s, 0, format, y_addr, a->y_stride, u_addr, a->c_stride, v_addr, a->c_stride, w, h,
	       mid, mstride, VIVS_DE_DEST_CONFIG_FORMAT (DE_FORMAT_A8R8G8B8)
	       | VIVS_DE_DEST_CONFIG_SWIZZLE (DE_SWIZZLE_ARGB), dw, h);
      vr_pass (&s, 1, DE_FORMAT_A8R8G8B8, mid, mstride, 0, 0, 0, 0, dw, h, dst, dstride, dconfig, dw, dh);
    }
  else
    vr_pass (&s, 0, format, y_addr, a->y_stride, u_addr, a->c_stride, v_addr, a->c_stride, w, h,
	     dst, dstride, dconfig, dw, dh);
  finish (&s);
  if (s.overflow)
    return -ETNA_ENOSPC;
  r = run (gpu, &s);
  dest_done (gpu, dbo);
  describe_run (gpu, a, two ? 2 : 1);
  return r;
}

/* ---- the request ---- */

int
etna_2d_ioctl (struct etna_dev *gpu, int f, struct drm_riscos_etna_2d *a)
{
  int r = up (gpu);
  describe (gpu, a);
  if (a->op == DRM_RISCOS_2D_INFO)
    return 0;
  if (r)
    {
      gpu->stats.g2d_refused++;
      return r;
    }
  switch (a->op)
    {
    case DRM_RISCOS_2D_CLEAR: r = op_clear (gpu, f, a); break;
    case DRM_RISCOS_2D_YUV: r = op_yuv (gpu, f, a); break;
    default: return -ETNA_EINVAL;
    }
  describe (gpu, a);
  return r;
}

void
etna_2d_fini (struct etna_dev *gpu)
{
  struct etna2d *g = &gpu->g2d;
  if (g->temp_bo)
    {
      etna_bo_put (gpu, g->temp_bo);
      g->temp_bo = 0;
    }
  if (g->cmd.allocated)
    etnaviv_cmdbuf_free (gpu, &g->cmd);
  if (g->state == 1)
    {
      etna2d_wr (VIVS_HI_INTR_ENBL, 0);
      (void) etna2d_rd (VIVS_HI_INTR_ACKNOWLEDGE);
      plat_2d_down ();
    }
  g->state = -1;
}
