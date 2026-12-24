/* simgpu.c: a simulated Vivante GC2000 for the host tests.

   It keeps the core's registers and, unlike a register file, it has a
   front end that reads the command stream as the hardware does: from
   the address written to VIVS_FE_COMMAND_ADDRESS, through the linear
   window (the memory base register) into the command memory, following
   LINKs, waiting at WAIT/LINK pairs, stopping at END. Load states are
   recorded; the ones the driver relies on are acted on:
   - VIVS_GL_EVENT sets the event's bit in the interrupt register;
   - VIVS_GL_FLUSH_MMU, VIVS_GL_FLUSH_CACHE and VIVS_GL_PIPE_SELECT are
     counted;
   - VIVS_GL_SEMAPHORE_TOKEN followed by a STALL passes; a STALL with
     no semaphore sent hangs the front end, as on hardware;
   - VIVS_RS_KICKER carries out a clear by the resolve engine (what the
     kit's EtnaCheck draws), through the MMU's page table, so a wrong
     table entry or address shows up as wrong pixels or as an error;
     (0.06) or a copy (the present's): see rs_copy.
   Any fetch outside the command memory, any command the hardware
   doesn't have, and any memory access through an unmapped page is
   counted in sim.errors.

   The soft reset in VIVS_HI_CLOCK_CONTROL stops everything, as on
   hardware. Interrupts are "delivered" by calling etna_irq whenever the
   core waits or turns interrupts back on with one pending.

   The identity registers hold a GC2000 revision 5108's values as the
   etnaviv project records them for the i.MX6 Quad; tests change them
   to stand for other cores.

   SPDX-License-Identifier: GPL-2.0-only
   Copyright (c) 2026 Andrew Youll */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "simgpu.h"
#include "../../kit/src/mesa/rs_states.h"

struct simgpu sim;
static struct etna_dev *sim_gpu_dev;

static void
bad (const char *what, uint32_t v)
{
  sim.errors++;
  fprintf (stderr, "simgpu: %s (&%08x)\n", what, v);
}

void
sim_reset_machine (void)
{
  uint8_t *area = sim.area, *screen = sim.screen_mem;
  memset (&sim, 0, sizeof sim);
  sim.area = area ? area : malloc ((size_t) SIM_AREA_PAGES * ETNA_PAGE);
  memset (sim.area, 0xA5, (size_t) SIM_AREA_PAGES * ETNA_PAGE);
  sim.screen_mem = screen ? screen : malloc (SIM_SCREEN_BYTES);
  memset (sim.screen_mem, 0x5A, SIM_SCREEN_BYTES);
  sim.screen_ret = -ETNA_ENOTTY;
  sim.now_cs = 1000;
  sim.irqs_on = 1;
  sim.model = 0x2000;
  sim.revision = 0x5108;
  sim.features = 0xe0296cad;
  sim.minor[0] = 0xc9799eff;
  sim.minor[1] = 0x2efbf2d9;
  sim.minor[2] = 0;
  sim.minor[3] = 0;
  /* specs: 8 streams, 64 registers (2^6), 1024 threads (2^10), vertex
     cache 16, 4 shader cores, 2 pixel pipes, vertex output buffer 2^9 */
  sim.specs[0] = 8 | 6 << 4 | 10 << 8 | 16 << 12 | 4 << 20 | 2 << 25 | 9u << 28;
  sim.regs[VIVS_HI_IDLE_STATE / 4] = 0x7fffffff;
}

void
sim_dev (struct etna_dev *gpu)
{
  sim_gpu_dev = gpu;
  gpu->pt = sim.pt;
  gpu->pt_pa = SIM_PT_PA;
  gpu->bad_page = sim.bad_page;
  gpu->bad_page_pa = SIM_BAD_PA;
  gpu->area = sim.area;
  gpu->area_pages = SIM_AREA_PAGES;
  gpu->cmd = sim.cmd;
  gpu->cmd_pa = SIM_CMD_PA;
  gpu->cmd_bytes = sim.cmd_bytes ? sim.cmd_bytes : SUBALLOC_MAX;	/* (0.17) */
  gpu->base_rate_core = 528000000;
}

/* scattered pages: each group of 16 pages is contiguous, the groups in
   reverse order, from 256 MB */
uint32_t
sim_page_pa (uint32_t page)
{
  uint32_t group = (SIM_AREA_PAGES / 16 - 1) - page / 16;
  return 0x10000000u + (group * 16 + page % 16) * ETNA_PAGE;
}

static uint8_t *
phys (uint32_t pa)
{
  if (pa >= 0x10000000u && pa < 0x10000000u + SIM_AREA_PAGES * ETNA_PAGE)
    {
      uint32_t p = (pa - 0x10000000u) / ETNA_PAGE;
      uint32_t group = (SIM_AREA_PAGES / 16 - 1) - p / 16;
      uint32_t page = group * 16 + p % 16;
      if (!sim.claimed[page])
	return 0;
      return sim.area + (size_t) page * ETNA_PAGE + pa % ETNA_PAGE;
    }
  if (pa >= SIM_CMD_PA && pa < SIM_CMD_PA + SUBALLOC_MAX)
    return (uint8_t *) sim.cmd + (pa - SIM_CMD_PA);
  if (pa >= SIM_SCREEN_PA && pa < SIM_SCREEN_PA + SIM_SCREEN_BYTES && sim.screen_mem)
    return sim.screen_mem + (pa - SIM_SCREEN_PA);
  /* (0.15) the program's memory, by its pages' physical addresses
     (a moved page's new one is past the run: SIM_USER_PA + 1 MB on) */
  if (pa >= SIM_USER_PA && pa < SIM_USER_PA + 2 * SIM_USER_BYTES && sim.user_mem)
    {
      uint32_t off = pa - SIM_USER_PA;
      if (off >= SIM_USER_BYTES)		/* a moved page: where user_pa says */
	for (uint32_t p = 0; p < SIM_USER_BYTES / ETNA_PAGE; p++)
	  if (sim.user_pa[p] && (sim.user_pa[p] & ~(ETNA_PAGE - 1)) == (pa & ~(ETNA_PAGE - 1)))
	    return sim.user_mem + p * ETNA_PAGE + pa % ETNA_PAGE;
      if (off < SIM_USER_BYTES && !sim.user_pa[off / ETNA_PAGE])
	return sim.user_mem + off;
      return 0;				/* (an old page: no longer the program's) */
    }
  return 0;
}

/* a GPU address as one of the engines sees it: below &80000000 the
   linear window (all the engines' memory base registers hold the same
   value), from &80000000 the page table whose address the driver gave */
void *
sim_gpu_ptr (uint32_t addr, int write)
{
  (void) write;
  if (addr < GPU_MEM_START)
    return phys (addr + sim.regs[VIVS_MC_MEMORY_BASE_ADDR_PE / 4]);
  if (sim.regs[VIVS_MC_MMU_PE_PAGE_TABLE / 4] != SIM_PT_PA)
    return 0;
  uint32_t pte = sim.pt[(addr - GPU_MEM_START) / ETNA_PAGE];
  if (pte == SIM_BAD_PA)
    return 0;
  return phys (pte + addr % ETNA_PAGE);
}

static uint32_t *
fe_ptr (uint32_t addr)
{
  if (addr >= GPU_MEM_START)
    return 0;				/* MMU v1's FE: linear window only */
  uint32_t pa = addr + sim.regs[VIVS_MC_MEMORY_BASE_ADDR_FE / 4];
  if (pa < SIM_CMD_PA || pa >= SIM_CMD_PA + SUBALLOC_MAX || (pa & 3))
    return 0;
  return sim.cmd + (pa - SIM_CMD_PA) / 4;
}

/* (0.06) Surface layouts. 4x4 tiles: Mesa's etnaviv_tiling.c formula
   (stride: bytes a row of pixels). Supertiles: NOT the hardware's
   (Mesa has no CPU formula for them): the model's own, 64x64 pixel
   supertiles in rows, each 16x16 4x4 tiles in rows. Split (multi):
   also the model's own, made to fit how Mesa programs the RS for it:
   the top half of the padded frame from the surface's address, the
   bottom half from stride x padded height / 2 on (Mesa's second pipe
   address), each laid out as the frame would be. So a test of the
   supertile and split cases checks the driver's arithmetic and register
   programming against Mesa's, not the hardware's memory layout. */
static uint32_t
split_in_half (uint32_t stride, uint32_t bpp, uint32_t x, uint32_t y)
{
  return (y >> 3) * stride * 4 + ((x >> 4) * 4 + ((y >> 2) & 1) * 2 + ((x >> 2) & 1)) * 16 * bpp
    + ((y & 3) * 4 + (x & 3)) * bpp;
}

uint32_t
sim_layout_offset (uint32_t layout, uint32_t stride, uint32_t padded_h,
		   uint32_t bpp, uint32_t x, uint32_t y)
{
  uint32_t base = 0;
  if ((layout & DRM_RISCOS_PRESENT_SRC_MULTI_PIPE) && !(layout & DRM_RISCOS_PRESENT_SRC_SUPERTILED_64X64))
    {
      /* (0.13) split 4 x 4, as kit 13's probe found the GC2000 lays it
	 out: 8 x 4 blocks shared like a chessboard between the halves; in
	 each, a band of 8 rows takes stride x 4 bytes, each 16 pixels
	 across 4 tiles (the band's top block, then its bottom one) */
      base = (((x >> 3) ^ (y >> 2)) & 1) * stride * padded_h / 2;
      return base + split_in_half (stride, bpp, x, y);
    }
  if (layout & DRM_RISCOS_PRESENT_SRC_MULTI_PIPE)
    {
      if (y >= padded_h / 2)
	{
	  base = stride * padded_h / 2;
	  y -= padded_h / 2;
	}
    }
  if (layout & DRM_RISCOS_PRESENT_SRC_SUPERTILED_64X64)
    return base + (y / 64) * stride * 64 + (x / 64) * 64 * 64 * bpp
      + (((y % 64) / 4) * 16 + (x % 64) / 4) * 16 * bpp + ((y % 4) * 4 + x % 4) * bpp;
  if (layout & DRM_RISCOS_PRESENT_SRC_TILED_4X4)
    return base + (y / 4) * stride * 4 + (x / 4) * 16 * bpp + ((y % 4) * 4 + x % 4) * bpp;
  return base + y * stride + x * bpp;
}

/* (0.06) The resolve engine's copy, as Mesa programs it: a source in
   any of the layouts above (tiled when RS_CONFIG says so; supertiled
   with RS_SOURCE_STRIDE_TILING; split with _MULTI, its second half from
   pipe 1's source address), to a linear destination of the same
   format, R and B swapped for 32 bits on RS_CONFIG_SWAP_RB. Two pipes:
   pipe 1 does the rows from its RS_PIPE_OFFSET's Y (dual mode), or
   nothing (single mode: offset 0). What Mesa never asks of the RS is
   counted as an error: a width not a multiple of 16, a height not of
   4, an address off a 16-pixel boundary (a 4x4 tile's for a tiled
   source), formats that differ, a tiled destination. */
/* (kit 22) the YUV tiler, as EtnaCheck's yuv test supposes it works
   (Mesa's etna_try_yuv_blit): planar 4:2:0 (source format 0: Y, U, V;
   1: Y, UV) to YUY2 in 4x4 tiles of 16-bit pixels, a pixel pair's
   chroma from the 4:2:0 sample above it. The hardware is the judge:
   this only lets the kit's sums and the driver's relocations be checked
   on the model. */
static void
yuv_tile (void)
{
  uint32_t cfg = sim.state[0x1678 / 4], win = sim.state[0x167C / 4];
  uint32_t w = win & 0xffff, h = win >> 16, fmt = (cfg >> 4) & 3;
  uint32_t yb = sim.state[0x1680 / 4], ys = sim.state[0x1684 / 4];
  uint32_t ub = sim.state[0x1688 / 4], us = sim.state[0x168C / 4];
  uint32_t vb = sim.state[0x1690 / 4], vs = sim.state[0x1694 / 4];
  uint32_t db = sim.state[0x1698 / 4];
  sim.yuv_tiles++;
  for (uint32_t y = 0; y < h; y++)
    for (uint32_t x = 0; x < w; x++)
      {
	uint8_t *yp = sim_gpu_ptr (yb + y * ys + x, 0);
	uint32_t cx = x / 2, cy = y / 2;
	uint8_t *cp = (x & 1) == 0
	  ? sim_gpu_ptr (fmt == 1 ? ub + cy * us + cx * 2 : ub + cy * us + cx, 0)
	  : sim_gpu_ptr (fmt == 1 ? vb + cy * vs + cx * 2 + 1 : vb + cy * vs + cx, 0);
	uint32_t i = ((y / 4) * (w / 4) + x / 4) * 16 + (y % 4) * 4 + x % 4;
	uint8_t *dp = sim_gpu_ptr (db + i * 2, 1);
	if (!yp || !cp || !dp)
	  return bad ("YUV tiler: through an unmapped page", yb);
	dp[0] = *yp;
	dp[1] = *cp;
      }
}

static void
rs_copy (void)
{
  uint32_t config = sim.state[VIVS_RS_CONFIG / 4];
  uint32_t sstride = sim.state[VIVS_RS_SOURCE_STRIDE / 4];
  uint32_t dstride = sim.state[VIVS_RS_DEST_STRIDE / 4];
  uint32_t window = sim.state[VIVS_RS_WINDOW_SIZE / 4];
  uint32_t width = window & 0xffff, height = window >> 16;
  uint32_t sfmt = config & 0x1f, dfmt = (config >> 8) & 0x1f;
  int two = (sim.specs[0] >> 25 & 7) > 1;
  sim.rs_copies++;
  if (sfmt != dfmt)
    return bad ("RS copy: formats differ (not modelled)", config);
  uint32_t bpp = sfmt == RS_FORMAT_R5G6B5 ? 2 : sfmt == RS_FORMAT_A8R8G8B8 || sfmt == RS_FORMAT_X8R8G8B8 ? 4 : 0;
  if (!bpp)
    return bad ("RS copy: format not modelled", config);
  if ((config & VIVS_RS_CONFIG_SWAP_RB) && bpp != 4)
    return bad ("RS copy: swap on 16 bits (not modelled)", config);
  /* (kit 13) a split 4 x 4 destination, as Mesa writes one (the kit
     makes its split sources so): the layout as found on the GC2000 */
  int dsplit = (config & VIVS_RS_CONFIG_DEST_TILED) && (dstride & VIVS_RS_DEST_STRIDE_MULTI)
    && !(dstride & VIVS_RS_DEST_STRIDE_TILING) && !(config & VIVS_RS_CONFIG_SOURCE_TILED);
  if (!dsplit && ((config & VIVS_RS_CONFIG_DEST_TILED) || (dstride & (VIVS_RS_DEST_STRIDE_TILING | VIVS_RS_DEST_STRIDE_MULTI))))
    return bad ("RS copy: tiled destination (not modelled)", dstride);
  if (config & (VIVS_RS_CONFIG_DOWNSAMPLE_X | VIVS_RS_CONFIG_DOWNSAMPLE_Y | VIVS_RS_CONFIG_FLIP))
    return bad ("RS copy: downsample or flip (not modelled)", config);
  if (width & 15)
    return bad ("RS: width not a multiple of 16 (hardware hangs)", width);
  int tiled = (config & VIVS_RS_CONFIG_SOURCE_TILED) != 0;
  uint32_t layout = 0;
  if (tiled)
    layout = (sstride & VIVS_RS_SOURCE_STRIDE_TILING) ? DRM_RISCOS_PRESENT_SRC_SUPERTILED_64X64 : DRM_RISCOS_PRESENT_SRC_TILED_4X4;
  else if (sstride & (VIVS_RS_SOURCE_STRIDE_TILING | VIVS_RS_SOURCE_STRIDE_MULTI))
    return bad ("RS copy: supertiled or split but not tiled", sstride);
  int multi = (sstride & VIVS_RS_SOURCE_STRIDE_MULTI) != 0;
  /* (Mesa gives a tiled stride four times over: a row of 4x4 tiles) */
  uint32_t ss = sstride & VIVS_RS_SOURCE_STRIDE_STRIDE__MASK, ds = dstride & VIVS_RS_DEST_STRIDE_STRIDE__MASK;
  if (tiled)
    {
      if (ss & 3)
	return bad ("RS copy: tiled stride not 4 rows", ss);
      ss >>= 2;
    }
  if (dsplit)
    {
      if (ds & 3)
	return bad ("RS copy: split stride not 4 rows", ds);
      ds >>= 2;
    }
  uint32_t off1 = two ? sim.state[VIVS_RS_PIPE_OFFSET (1) / 4] : 0;
  uint32_t y1 = off1 >> 16;
  int pipes = two && y1 ? 2 : 1;
  if (two && sim.state[VIVS_RS_PIPE_OFFSET (0) / 4])
    return bad ("RS copy: pipe 0 offset not 0", sim.state[VIVS_RS_PIPE_OFFSET (0) / 4]);
  if (pipes == 2 && (height & 3))
    return bad ("RS copy: dual pipe mode on a height not a multiple of 8 (Mesa never asks it)", height * 2);
  if (pipes == 2 && y1 != height)
    return bad ("RS copy: pipe 1 doesn't start where pipe 0 ends", off1);
  /* (0.13) a split 4 x 4 source: each pixel from its half's address,
     placed by its window position (kit 13: single pipe mode reads it
     too); split supertiled stays the model's own, dual pipe only */
  int split4 = multi && layout == DRM_RISCOS_PRESENT_SRC_TILED_4X4;
  if (multi && !split4 && pipes != 2)
    return bad ("RS copy: split source in single pipe mode", sstride);
  if ((height * pipes) & 3)
    return bad ("RS copy: height not a multiple of 4", height);
  uint32_t src0 = two ? sim.state[VIVS_RS_PIPE_SOURCE_ADDR (0) / 4] : sim.state[VIVS_RS_SOURCE_ADDR / 4];
  uint32_t dst0 = two ? sim.state[VIVS_RS_PIPE_DEST_ADDR (0) / 4] : sim.state[VIVS_RS_DEST_ADDR / 4];
  uint32_t align = 16 * bpp;	/* (a 4x4 tile is 16 pixels too) */
  if ((src0 % align) || (dst0 % (16 * bpp)) || (!tiled && (ss % (16 * bpp))) || (ds % (16 * bpp)))
    return bad ("RS copy: an address or stride off a 16-pixel boundary", src0 ^ dst0);
  if (tiled)
    sim.rs_tiled_reads++;
  for (int pipe = 0; pipe < pipes; pipe++)
    {
      uint32_t ybase = pipe ? y1 : 0;
      /* split: pipe 1 reads its half from its own address, from its
	 top; otherwise both from pipe 0's, pipe 1 from its offset down */
      uint32_t src = multi ? sim.state[VIVS_RS_PIPE_SOURCE_ADDR (pipe) / 4] : src0;
      uint32_t sy0 = multi ? 0 : ybase;
      if (src % align)
	return bad ("RS copy: pipe 1's source off a boundary", src);
      for (uint32_t y = 0; y < height; y++)
	for (uint32_t x = 0; x < width; x++)
	  {
	    uint32_t so = sim_layout_offset (layout, ss, 0, bpp, x, sy0 + y);
	    uint32_t sa = src;
	    if (split4)
	      {
		uint32_t wy = ybase + y;
		sa = sim.state[VIVS_RS_PIPE_SOURCE_ADDR (((x >> 3) ^ (wy >> 2)) & 1) / 4];
		so = split_in_half (ss, bpp, x, wy);
	      }
	    uint8_t *sp = sim_gpu_ptr (sa + so, 0);
	    uint32_t da = dst0 + (ybase + y) * ds + x * bpp;
	    if (dsplit)
	      da = sim.state[VIVS_RS_PIPE_DEST_ADDR (((x >> 3) ^ ((ybase + y) >> 2)) & 1) / 4]
		   + split_in_half (ds, bpp, x, ybase + y);
	    uint8_t *dp = sim_gpu_ptr (da, 1);
	    if (!sp)
	      return bad ("RS copy: read through an unmapped page", sa + so);
	    if (!dp)
	      return bad ("RS copy: write through an unmapped page", da);
	    if (bpp == 2)
	      dp[0] = sp[0], dp[1] = sp[1];
	    else if (config & VIVS_RS_CONFIG_SWAP_RB)
	      dp[0] = sp[2], dp[1] = sp[1], dp[2] = sp[0], dp[3] = sp[3];
	    else
	      dp[0] = sp[0], dp[1] = sp[1], dp[2] = sp[2], dp[3] = sp[3];
	    sim.rs_pixels++;
	  }
    }
}

/* the resolve engine's clear (Mesa's etna_rs_gen_clear_cmd): linear
   32-bit destination only, one or two pixel pipes */
static void
rs_kick (void)
{
  sim.rs_kicks++;
  if ((sim.state[VIVS_RS_CLEAR_CONTROL / 4] & 0x30000) == VIVS_RS_CLEAR_CONTROL_MODE_DISABLED)
    return rs_copy ();
  uint32_t config = sim.state[VIVS_RS_CONFIG / 4];
  uint32_t stride = sim.state[VIVS_RS_DEST_STRIDE / 4];
  uint32_t window = sim.state[VIVS_RS_WINDOW_SIZE / 4];
  uint32_t clear = sim.state[VIVS_RS_CLEAR_CONTROL / 4];
  uint32_t fill = sim.state[VIVS_RS_FILL_VALUE (0) / 4];
  uint32_t width = window & 0xffff, height = window >> 16;
  int two = (sim.specs[0] >> 25 & 7) > 1;
  if ((clear & 0x30000) != VIVS_RS_CLEAR_CONTROL_MODE_ENABLED1 || (clear & 0xffff) != 0xffff)
    return bad ("RS: not a full clear", clear);
  if (((config >> 8) & 0x1f) != RS_FORMAT_A8R8G8B8 || (config & VIVS_RS_CONFIG_DEST_TILED))
    return bad ("RS: destination not linear A8R8G8B8", config);
  if (width & 15)
    return bad ("RS: width not a multiple of 16 (hardware hangs)", width);
  for (int pipe = 0; pipe < (two ? 2 : 1); pipe++)
    {
      /* (a destination that isn't "multi" has the one address, pipe
	 0's: Mesa sends pipe 1's only with VIVS_RS_DEST_STRIDE_MULTI) */
      int which = (stride & VIVS_RS_DEST_STRIDE_MULTI) ? pipe : 0;
      uint32_t dest = two ? sim.state[VIVS_RS_PIPE_DEST_ADDR (which) / 4]
			  : sim.state[VIVS_RS_DEST_ADDR / 4];
      uint32_t off = two ? sim.state[VIVS_RS_PIPE_OFFSET (pipe) / 4] : 0;
      uint32_t y0 = off >> 16;
      if (pipe == 1 && y0 == 0)
	break;				/* single pipe mode: pipe 1 at (0,0) is unused */
      for (uint32_t y = 0; y < height; y++)
	for (uint32_t x = 0; x < width; x++)
	  {
	    uint32_t *p = sim_gpu_ptr (dest + (y0 + y) * (stride & 0xfffff) + x * 4, 1);
	    if (!p)
	      return bad ("RS: write through an unmapped page", dest);
	    if (sim.stale_clear && sim.rs_kicks == sim.stale_clear && x == 5 && y == 3)
	      continue;			/* (kit 18) as a stale line would look */
	    *p = fill;
	  }
    }
}

/* ---- (0.07) the performance counters ---- */

/* which configuration register and field drives each domain's read
   register (state_hi.xml.h), and whether it is kept per pixel pipe */
static int
pctr_domain (uint32_t read, uint32_t *config, uint32_t *shift)
{
  switch (read)
    {
    case VIVS_MC_PROFILE_FE_READ: *config = VIVS_MC_PROFILE_CONFIG0; *shift = 0; return 1;
    case VIVS_MC_PROFILE_PE_READ: *config = VIVS_MC_PROFILE_CONFIG0; *shift = 16; return 1;
    case VIVS_MC_PROFILE_SH_READ: *config = VIVS_MC_PROFILE_CONFIG0; *shift = 24; return 1;
    case VIVS_MC_PROFILE_PA_READ: *config = VIVS_MC_PROFILE_CONFIG1; *shift = 0; return 1;
    case VIVS_MC_PROFILE_SE_READ: *config = VIVS_MC_PROFILE_CONFIG1; *shift = 8; return 1;
    case VIVS_MC_PROFILE_RA_READ: *config = VIVS_MC_PROFILE_CONFIG1; *shift = 16; return 1;
    case VIVS_MC_PROFILE_TX_READ: *config = VIVS_MC_PROFILE_CONFIG1; *shift = 24; return 1;
    case VIVS_MC_PROFILE_MC_READ: *config = VIVS_MC_PROFILE_CONFIG2; *shift = 0; return 1;
    case VIVS_MC_PROFILE_HI_READ: *config = VIVS_MC_PROFILE_CONFIG2; *shift = 8; return 1;
    }
  return 0;
}

uint32_t
sim_pctr_step (uint32_t read_reg, uint32_t field, uint32_t pipe)
{
  return 1000u + read_reg * 3u + field * 37u + pipe * 501u;
}

uint32_t
sim_pctr_cycles (void)
{
  return sim.pctr_cycles_base + sim.now_cs * 10000u * (sim.pctr_mhz ? sim.pctr_mhz : 528u);
}

static unsigned
pctr_pipe (void)
{
  return (sim.regs[VIVS_HI_CLOCK_CONTROL / 4] & VIVS_HI_CLOCK_CONTROL_DEBUG_PIXEL_PIPE__MASK)
    >> VIVS_HI_CLOCK_CONTROL_DEBUG_PIXEL_PIPE__SHIFT;
}

/* a job on the GPU: the front end isn't parked in its wait loop */
static int
fe_busy (void)
{
  if (!sim.running)
    return 0;
  uint32_t *p = fe_ptr (sim.pc), *l = fe_ptr (sim.pc + 8);
  return !(p && (p[0] >> 27) == FE_OPCODE_WAIT && l && (l[0] >> 27) == FE_OPCODE_LINK && l[1] == sim.pc);
}

static void
pctr_job (void)
{
  uint32_t k = sim.pctr_scale ? sim.pctr_scale : 1;
  for (uint32_t r = 0; r < 0x80; r++)
    for (uint32_t f = 0; f < 32; f++)
      for (uint32_t pp = 0; pp < 2; pp++)
	sim.pctr[r][f][pp] += k * sim_pctr_step (0x400 + r * 4, f, pp);
  for (uint32_t b = 0; b < 2; b++)
    for (uint32_t pp = 0; pp < 2; pp++)
      sim.pctr_bytes[b][pp] += k * sim_pctr_step (b ? VIVS_HI_PROFILE_WRITE_BYTES8 : VIVS_HI_PROFILE_READ_BYTES8, 0, pp);
}

/* a read of a counter register, or -1 if reg isn't one */
static int64_t
pctr_read (uint32_t reg)
{
  uint32_t config, shift;
  unsigned pipe = pctr_pipe () & 1;
  if (reg == VIVS_MC_PROFILE_CYCLE_COUNTER || reg == VIVS_HI_PROFILE_TOTAL_CYCLES)
    return sim_pctr_cycles ();
  int gated = (sim.regs[VIVS_PM_POWER_CONTROLS / 4] & VIVS_PM_POWER_CONTROLS_ENABLE_MODULE_CLOCK_GATING) != 0;
  if (reg == VIVS_HI_PROFILE_READ_BYTES8 || reg == VIVS_HI_PROFILE_WRITE_BYTES8)
    {
      if (gated)
	{
	  sim.pctr_gated_reads++;
	  return 0;
	}
      return sim.pctr_bytes[reg == VIVS_HI_PROFILE_WRITE_BYTES8][pipe];
    }
  if (!pctr_domain (reg, &config, &shift))
    return -1;
  if (reg == VIVS_MC_PROFILE_FE_READ)
    return 0;				/* (the hang check's current primitive: not modelled) */
  if (gated)
    {
      sim.pctr_gated_reads++;
      return 0;
    }
  uint32_t field = (sim.regs[config / 4] >> shift) & 0xff;
  if (field >= 32)
    return 0;
  return sim.pctr[(reg - 0x400) / 4][field][pipe];
}

static void
load_state (uint32_t st, uint32_t value)
{
  sim.state[st] = value;
  switch (st * 4)
    {
    case VIVS_GL_EVENT:
      sim.events++;
      sim.last_event = value & 0x1f;
      if (!(value & VIVS_GL_EVENT_FROM_PE))
	bad ("event not from the PE", value);
      sim.regs[VIVS_HI_INTR_ACKNOWLEDGE / 4] |= 1u << (value & 0x1f);
      pctr_job ();			/* (0.07) */
      if (sim.mmu_exception_at && sim.events == sim.mmu_exception_at)
	sim.regs[VIVS_HI_INTR_ACKNOWLEDGE / 4] |= VIVS_HI_INTR_ACKNOWLEDGE_MMU_EXCEPTION;
      break;
    case VIVS_GL_FLUSH_MMU: sim.flushes_mmu++; break;
    case VIVS_GL_FLUSH_CACHE: sim.flushes_cache++; break;
    case VIVS_GL_PIPE_SELECT: sim.pipe_selects++; break;
    case VIVS_GL_SEMAPHORE_TOKEN: sim.semaphore = 1; break;
    case VIVS_RS_KICKER:
      if (sim.state[0x1678 / 4] & 1)
	yuv_tile ();			/* (kit 22) any value, as Mesa's 0xbadabeeb */
      else if (value == 0xbeebbeeb)
	rs_kick ();
      break;
    }
}

/* The front end runs up to budget commands, or until it is waiting
   (a WAIT whose LINK comes straight back to it) or has ended. */
void
sim_step (struct etna_dev *gpu, int budget)
{
  (void) gpu;
  while (sim.running && !sim.freeze && budget-- > 0)
    {
      uint32_t *p = fe_ptr (sim.pc);
      if (!p)
	{
	  bad ("FE fetch outside the command memory", sim.pc);
	  sim.freeze = 1;
	  break;
	}
      uint32_t cmd = p[0], op = cmd >> 27;
      sim.steps++;
      switch (op)
	{
	case FE_OPCODE_LOAD_STATE:
	  {
	    uint32_t n = (cmd >> 16) & 0x3ff, off = cmd & 0xffff;
	    if (n == 0)
	      n = 1024;
	    for (uint32_t i = 0; i < n; i++)
	      {
		uint32_t *q = fe_ptr (sim.pc + 4 + 4 * i);
		if (!q)
		  {
		    bad ("load state runs outside the command memory", sim.pc);
		    break;
		  }
		load_state ((off + i) & 0xffff, *q);
	      }
	    sim.pc += 4 * ((1 + n + 1) & ~1u);
	    break;
	  }
	case FE_OPCODE_END:
	  sim.running = 0;
	  sim.ends++;
	  break;
	case FE_OPCODE_NOP:
	  sim.pc += 8;
	  break;
	case FE_OPCODE_WAIT:
	  {
	    /* waiting: the LINK after it comes back here */
	    uint32_t *l = fe_ptr (sim.pc + 8);
	    sim.waits_seen++;
	    if (l && (l[0] >> 27) == FE_OPCODE_LINK && l[1] == sim.pc)
	      return;
	    sim.pc += 8;
	    break;
	  }
	case FE_OPCODE_LINK:
	  sim.links++;
	  if ((cmd & 0xffff) == 0)
	    bad ("LINK with no prefetch", sim.pc);
	  sim.pc = p[1];
	  break;
	case FE_OPCODE_STALL:
	  /* (0.07) the front end's STALL waits for a token sent to it,
	     from it: one from another unit (0.06's RA -> PE, which Mesa
	     sends as the STALL_TOKEN state) never comes, and the GC2000
	     hangs there for good */
	  if ((p[1] & VIV_FE_STALL_TOKEN_FROM__MASK) != VIV_FE_STALL_TOKEN_FROM (SYNC_RECIPIENT_FE))
	    {
	      bad ("the front end's STALL not from the FE (the GC2000 hangs)", p[1]);
	      sim.freeze = 1;
	      return;
	    }
	  if (!sim.semaphore && sim.freeze_at_stall)
	    {
	      sim.freeze = 1;		/* nothing will ever release it */
	      return;
	    }
	  sim.semaphore = 0;
	  sim.pc += 8;
	  break;
	case FE_OPCODE_DRAW_PRIMITIVES:
	case FE_OPCODE_DRAW_INSTANCED:
	  sim.pc += 16;
	  break;
	case FE_OPCODE_DRAW_INDEXED_PRIMITIVES:
	  sim.pc += 24;
	  break;
	default:
	  bad ("FE met a command it doesn't have", cmd);
	  sim.freeze = 1;
	  break;
	}
    }
}

static int sim_in_wait;			/* (0.29) */

void
sim_poll (struct etna_dev *gpu)
{
  sim_step (gpu, 4096);
  /* (0.29) the 2D core's work ends on a wait only, with
     sim.g2d.on_wait_only: so a 3D job made at once after it finds it
     still running */
  if (!sim.g2d.on_wait_only || sim_in_wait)
    sim_2d_complete ();			/* (0.27) */
  /* (0.33) a display blank at each wait, when the event is claimed */
  if (sim.g2d.vsync_claimed && sim_in_wait && sim_gpu_dev && sim.irqs_on)
    {
      sim.irqs_on = 0;
      etna_2d_vsync (sim_gpu_dev);
      sim.irqs_on = 1;
    }
  if (sim.irqs_on && !sim.irq_dead
      && (sim.regs[VIVS_HI_INTR_ACKNOWLEDGE / 4] & sim.regs[VIVS_HI_INTR_ENBL / 4]))
    {
      sim.irqs_on = 0;
      etna_irq (gpu);
      sim.irqs_on = 1;
    }
}

/* ---- etna_plat.h ---- */

uint32_t
etna_rd (struct etna_dev *gpu, uint32_t reg)
{
  (void) gpu;
  uint32_t v;
  switch (reg)
    {
    case VIVS_HI_CHIP_IDENTITY: return 0;		/* not family 1 */
    case VIVS_HI_CHIP_MODEL: return sim.model;
    case VIVS_HI_CHIP_REV: return sim.revision;
    case VIVS_HI_CHIP_DATE: return 0x20120617;
    case VIVS_HI_CHIP_TIME: return 0x11092800;
    case VIVS_HI_CHIP_CUSTOMER_ID: return 0;
    case VIVS_HI_CHIP_PRODUCT_ID: return 0;
    case VIVS_HI_CHIP_ECO_ID: return 0;
    case VIVS_HI_CHIP_FEATURE: return sim.features;
    case VIVS_HI_CHIP_MINOR_FEATURE_0: return sim.minor[0];
    case VIVS_HI_CHIP_MINOR_FEATURE_1: return sim.minor[1];
    case VIVS_HI_CHIP_MINOR_FEATURE_2: return sim.minor[2];
    case VIVS_HI_CHIP_MINOR_FEATURE_3: return sim.minor[3];
    case VIVS_HI_CHIP_MINOR_FEATURE_4: return sim.minor[4];
    case VIVS_HI_CHIP_MINOR_FEATURE_5: return sim.minor[5];
    case VIVS_HI_CHIP_SPECS: return sim.specs[0];
    case VIVS_HI_CHIP_SPECS_2: return sim.specs[1];
    case VIVS_HI_CHIP_SPECS_3: return sim.specs[2];
    case VIVS_HI_CHIP_SPECS_4: return sim.specs[3];
    case VIVS_HI_INTR_ACKNOWLEDGE:
      v = sim.regs[reg / 4];
      sim.regs[reg / 4] = 0;			/* reading clears it */
      return v;
    case VIVS_HI_IDLE_STATE:
      return sim.running ? 0x7fffffff & ~VIVS_HI_IDLE_STATE_FE : 0x7fffffff;
    case VIVS_HI_CLOCK_CONTROL:
      return sim.regs[reg / 4] | VIVS_HI_CLOCK_CONTROL_IDLE_3D | VIVS_HI_CLOCK_CONTROL_IDLE_2D;
    case VIVS_FE_DMA_ADDRESS:
      return sim.pc;
    }
  int64_t c = pctr_read (reg);		/* (0.07) */
  if (c >= 0)
    return (uint32_t) c;
  return sim.regs[reg / 4];
}

void
etna_wr (struct etna_dev *gpu, uint32_t reg, uint32_t val)
{
  (void) gpu;
  if (reg >= 0x4000)
    {
      bad ("register write outside the core", reg);
      return;
    }
  if (reg == VIVS_HI_CLOCK_CONTROL && (val & VIVS_HI_CLOCK_CONTROL_SOFT_RESET))
    {
      /* the soft reset: the front end stops, the core's state is lost */
      if (!(val & VIVS_HI_CLOCK_CONTROL_ISOLATE_GPU))
	bad ("soft reset without isolating the GPU", val);
      sim.resets++;
      sim.running = 0;
      sim.freeze = 0;
      sim.semaphore = 0;
      memset (sim.state, 0, sizeof sim.state);
      memset (sim.pctr, 0, sizeof sim.pctr);	/* (0.07) */
      memset (sim.pctr_bytes, 0, sizeof sim.pctr_bytes);
      sim.pctr_cycles_base = 0u - sim.now_cs * 10000u * (sim.pctr_mhz ? sim.pctr_mhz : 528u);
      uint32_t keep = val;
      memset (sim.regs, 0, sizeof sim.regs);
      sim.regs[reg / 4] = keep;
      return;
    }
  if (reg == VIVS_HI_CLOCK_CONTROL
      && (val & VIVS_HI_CLOCK_CONTROL_DEBUG_PIXEL_PIPE__MASK) && fe_busy ())
    {
      sim.pctr_busy_pipe_selects++;	/* (0.07) Linux: "to prevent GPU hang" */
      bad ("pixel pipe chosen while a job was on the GPU", val);
    }
  if (reg == VIVS_FE_COMMAND_CONTROL && (val & VIVS_FE_COMMAND_CONTROL_ENABLE))
    {
      if (sim.running)
	bad ("front end started while running", val);
      if (sim.regs[VIVS_MC_MMU_FE_PAGE_TABLE / 4] != SIM_PT_PA)
	bad ("front end started before the MMU was set up", val);
      sim.running = 1;
      sim.starts++;
      sim.pc = sim.regs[VIVS_FE_COMMAND_ADDRESS / 4];
    }
  sim.regs[reg / 4] = val;
}

void plat_cache_clean_inval (struct etna_dev *gpu, const void *p, uint32_t bytes);

/* (0.15) OS_UpCall 6: sim.sleep_claim says whether it is claimed; a
   claim may run the GPU (sim.sleep_runs: as if other threads ran while
   the job finished) */
int
plat_sleep (volatile uint32_t *word, int ends)
{
  (void) ends;
  sim.sleeps++;
  if (!sim.sleep_claim)
    return 0;
  if (sim.sleep_runs && sim_gpu_dev)
    {
      sim.now_cs++;
      sim_poll (sim_gpu_dev);
    }
  (void) word;
  return 1;
}

void
plat_wake (void)
{
  sim.wakes++;
}

/* (0.15) a program's memory, for imports: sim.user_mem (SIM_USER_BYTES)
   at physical SIM_USER_PA, each page at its own physical page unless
   sim.user_pa[] says another (a page RISC OS moved) */
uint32_t
plat_virt_pa (uintptr_t va)
{
  if (!sim.user_mem || va < (uintptr_t) sim.user_mem || va >= (uintptr_t) sim.user_mem + SIM_USER_BYTES)
    return 0;
  uint32_t page = (uint32_t) ((va - (uintptr_t) sim.user_mem) / ETNA_PAGE);
  return sim.user_pa[page] ? sim.user_pa[page] : SIM_USER_PA + page * ETNA_PAGE;
}

/* (0.15) the published fences' area: plain memory, up to the most */
void *
plat_pub_area (uint32_t bytes)
{
  static uint8_t *area;
  if (sim.no_pub || bytes > ETNA_PUB_HEADER + ETNA_MAX_FILES * ETNA_PUB_FILE)
    return 0;
  if (!area)
    area = calloc (1, ETNA_PUB_HEADER + ETNA_MAX_FILES * ETNA_PUB_FILE);
  sim.pub_bytes = bytes > sim.pub_bytes ? bytes : sim.pub_bytes;
  return area;
}

/* (0.13) as in the interrupt: the same checks */
void
plat_cache_clean_inval_irq (struct etna_dev *gpu, const void *p, uint32_t bytes)
{
  plat_cache_clean_inval (gpu, p, bytes);
}

int
plat_cache_ok (void)
{
  return !sim.no_cache;
}

uint32_t
plat_cache_threshold (void)
{
  return 1u << 20;
}

/* (0.38) */
void
plat_cache_for_cpu (struct etna_dev *gpu, const void *p, uint32_t bytes)
{
  plat_cache_clean_inval (gpu, p, bytes);
}

uint32_t
plat_clean_whole_ns (uint32_t bytes)
{
  const struct plat_clean_cost *k = plat_clean_cost ();
  return k->whole_ns + (uint32_t) (((uint64_t) bytes * k->l1_kb_ns) >> 10);
}

/* (0.24) */
const struct plat_clean_cost *
plat_clean_cost (void)
{
  static const struct plat_clean_cost defaults = { 20000, 6500, 2700000, 0, 0 };
  return sim.clean_cost.whole_ns ? &sim.clean_cost : &defaults;
}

void
plat_cache_range_dsb (void)
{
  sim.clean_dsbs++;
}

void
plat_cache_clean_inval_range (struct etna_dev *gpu, const void *p, uint32_t bytes)
{
  plat_cache_clean_inval (gpu, p, bytes);
}

void
plat_cache_clean_inval_whole (struct etna_dev *gpu, const void *p, uint32_t bytes, int for_cpu)
{
  (void) gpu, (void) p, (void) bytes, (void) for_cpu;
  sim.cache_ops++;
  sim.clean_wholes++;
}

/* (0.09) the range must be within the area, on cached pages, whole pages */
void
plat_cache_clean_inval (struct etna_dev *gpu, const void *p, uint32_t bytes)
{
  (void) gpu;
  sim.cache_ops++;
  /* (0.15) an import: the program's memory, whole pages */
  if (sim.user_mem && (const uint8_t *) p >= sim.user_mem && (const uint8_t *) p < sim.user_mem + SIM_USER_BYTES)
    {
      uintptr_t u = (uintptr_t) ((const uint8_t *) p - sim.user_mem);
      /* (0.23) any range of it (a present's CLEAN_SRC cleans what its
	 rectangles read) */
      if (u + bytes > SIM_USER_BYTES || !bytes)
	bad ("a cache clean outside the program's memory", (uint32_t) u);
      if (sim.clean_n < 64)
	sim.clean_off[sim.clean_n] = (uint32_t) u, sim.clean_len[sim.clean_n] = bytes, sim.clean_n++;
      return;
    }
  uintptr_t off = (uintptr_t) ((const uint8_t *) p - sim.area);
  if (off % 4096 || bytes % 4096 || off / 4096 + bytes / 4096 > SIM_AREA_PAGES)
    bad ("a cache clean not over whole pages of the area", (uint32_t) off);
  else
    for (uint32_t i = 0; i < bytes / 4096; i++)
      if (!sim.cached[off / 4096 + i])
	bad ("a cache clean over a page not mapped cached", (uint32_t) off);
}

int
plat_pages_claim (struct etna_dev *gpu, uint32_t first, uint32_t n, int cached)
{
  (void) gpu;
  for (uint32_t p = first; p < first + n && p < SIM_AREA_PAGES; p++)
    sim.cached[p] = (uint8_t) cached;
  if (sim.fail_claims)
    {
      sim.fail_claims--;
      return -1;
    }
  for (uint32_t p = first; p < first + n; p++)
    {
      if (sim.claimed[p])
	bad ("page claimed twice", p);
      sim.claimed[p] = 1;
    }
  memset (sim.area + (size_t) first * ETNA_PAGE, 0x5A, (size_t) n * ETNA_PAGE);
  return 0;
}

void
plat_pages_release (struct etna_dev *gpu, uint32_t first, uint32_t n)
{
  (void) gpu;
  for (uint32_t p = first; p < first + n; p++)
    {
      if (!sim.claimed[p])
	bad ("page released twice", p);
      sim.claimed[p] = 0;
    }
}

uint32_t
plat_page_pa (struct etna_dev *gpu, uint32_t page)
{
  (void) gpu;
  return sim.claimed[page] ? sim_page_pa (page) : 0;
}

void
plat_udelay (uint32_t us)
{
  sim.delays += (int) us;
  if (sim.udelay_runs && sim_gpu_dev)	/* (0.15) the GPU carries on meanwhile */
    sim_poll (sim_gpu_dev);
}

uint32_t
plat_time_cs (void)
{
  return sim.now_cs;
}

/* (0.16) the model's fine clock: sim.ticks, moved on by each look, so
   every step takes a tick */
uint32_t
plat_ticks (void)
{
  return sim.ticks++;
}

uint32_t
plat_ticks_per_ms (void)
{
  return sim.no_ticks ? 0 : 1000;
}

void
plat_barrier (void)
{
}

unsigned
plat_irq_off (void)
{
  unsigned was = (unsigned) sim.irqs_on;
  sim.irqs_on = 0;
  return was;
}

/* interrupts back on: one that was pending is taken now, as on the
   real machine (and the GPU has had time to run) */
void
plat_irq_restore (unsigned state)
{
  sim.irqs_on = (int) state;
  if (state && sim_gpu_dev && !sim.run_on_wait_only)
    sim_poll (sim_gpu_dev);
}

void
plat_wait (void)
{
  int was = sim.irqs_on;		/* (0.34) called with interrupts off too: on for the wait */
  sim.now_cs++;
  sim_in_wait = 1;
  sim.irqs_on = 1;
  if (sim_gpu_dev)
    sim_poll (sim_gpu_dev);
  sim.irqs_on = was;
  sim_in_wait = 0;
}

void *
plat_alloc (size_t bytes)
{
  if (!sim.irqs_on)
    bad ("memory claimed with interrupts off", (uint32_t) bytes);
  return calloc (1, bytes ? bytes : 1);
}

void
plat_free (void *p)
{
  if (!sim.irqs_on && p)
    bad ("memory freed with interrupts off", 0);
  free (p);
}

void
plat_log (struct etna_dev *gpu, const char *msg, uint32_t value)
{
  (void) gpu;
  sim.logs++;
  snprintf (sim.last_log, sizeof sim.last_log, "%s", msg);
  sim.last_log_value = value;
}

/* (0.06) the screen, as the test has set it */
int
plat_present_screen (struct etna_dev *gpu, struct etna_screen *scr)
{
  (void) gpu;
  if (sim.screen_ret)
    return sim.screen_ret;
  *scr = sim.screen;
  scr->cpu = sim.screen_mem + sim.screen_offset;
  scr->pa = sim.screen_no_pa ? 0 : SIM_SCREEN_PA + sim.screen_offset;
  return 0;
}

/* ---- (0.26) the 2D core: a GC320 ---- */

#include "linux/state_2d.xml.h"

static uint32_t
g2d (uint32_t reg)
{
  return sim.g2d.regs[reg / 4];
}

/* as the 2D core sees memory: its own memory controller's registers */
static void *
g2d_ptr (uint32_t addr)
{
  if (addr < GPU_MEM_START)
    return phys (addr + g2d (VIVS_MC_MEMORY_BASE_ADDR_PE));
  if (g2d (VIVS_MC_MMU_PE_PAGE_TABLE) != SIM_PT_PA)
    return 0;
  uint32_t pte = sim.pt[(addr - GPU_MEM_START) / ETNA_PAGE];
  if (pte == SIM_BAD_PA)
    return 0;
  return phys (pte + addr % ETNA_PAGE);
}

static uint8_t
clip8 (int v)
{
  return v < 0 ? 0 : v > 255 ? 255 : (uint8_t) v;
}

/* the model's conversion: BT.601 or BT.709, video range (integer, as
   the kit's reference) */
static uint32_t
yuv_rgb (int y, int u, int v, int bt709)
{
  int c = y - 16, d = u - 128, e = v - 128, r, g, b;
  if (bt709)
    r = (298 * c + 459 * e + 128) >> 8, g = (298 * c - 55 * d - 136 * e + 128) >> 8,
      b = (298 * c + 541 * d + 128) >> 8;
  else
    r = (298 * c + 409 * e + 128) >> 8, g = (298 * c - 100 * d - 208 * e + 128) >> 8,
      b = (298 * c + 516 * d + 128) >> 8;
  return 0xff000000u | (uint32_t) clip8 (r) << 16 | (uint32_t) clip8 (g) << 8 | clip8 (b);
}

/* a destination pixel's address: linear, or 4x4 tiles (sim.g2d.tiled_mode) */
static uint32_t
g2d_dest_addr (uint32_t base, uint32_t stride, uint32_t config, uint32_t x, uint32_t y)
{
  if (!(config & VIVS_DE_DEST_CONFIG_TILED_ENABLE) || sim.g2d.tiled_mode == 2)
    return base + y * stride + x * 4;
  uint32_t row = sim.g2d.tiled_mode == 0 ? stride * 4 : stride;
  return base + (y / 4) * row + (x / 4) * 64 + ((y % 4) * 4 + x % 4) * 4;
}

static void
g2d_put (uint32_t addr, uint32_t config, uint32_t argb)
{
  uint32_t *p = g2d_ptr (addr);
  if (!p)
    {
      bad ("2D: a write outside the MMU's mappings", addr);
      return;
    }
  if (((config & VIVS_DE_DEST_CONFIG_SWIZZLE__MASK) >> VIVS_DE_DEST_CONFIG_SWIZZLE__SHIFT) == DE_SWIZZLE_ABGR)
    argb = (argb & 0xff00ff00u) | (argb >> 16 & 0xff) | (argb & 0xff) << 16;
  *p = argb;
}

static uint8_t
g2d_byte (uint32_t addr)
{
  uint8_t *p = g2d_ptr (addr);
  if (!p)
    {
      bad ("2D: a read outside the MMU's mappings", addr);
      return 0;
    }
  return *p;
}

static void
g2d_check_memory (void)
{
  if (g2d (VIVS_MC_MMU_PE_PAGE_TABLE) != SIM_PT_PA || g2d (VIVS_MC_MMU_FE_PAGE_TABLE) != SIM_PT_PA
      || !sim_gpu_dev || g2d (VIVS_MC_MEMORY_BASE_ADDR_PE) != sim_gpu_dev->memory_base)
    bad ("2D: the memory controller isn't the 3D core's", g2d (VIVS_MC_MMU_PE_PAGE_TABLE));
  if (!sim.g2d.mmu_flushes)
    bad ("2D: work without the MMU flushed first", 0);
}

/* the video rasterizer: a horizontal or vertical filter blit, nearest
   (the driver's identity kernel) */
static void
g2d_vr (uint32_t start)
{
  g2d_check_memory ();
  sim.g2d.vr_passes++;
  uint32_t sconf = g2d (VIVS_DE_SRC_CONFIG), dconf = g2d (VIVS_DE_DEST_CONFIG);
  uint32_t fmt = (sconf & VIVS_DE_SRC_CONFIG_SOURCE_FORMAT__MASK) >> VIVS_DE_SRC_CONFIG_SOURCE_FORMAT__SHIFT;
  /* (0.30) the source rectangle low..high, and the origin (16.16) the
     first target pixel samples from (the model's reading; kit 31 tests
     it on the GC320) */
  uint32_t lx = g2d (VIVS_DE_VR_SOURCE_IMAGE_LOW) & 0xffff, ly = g2d (VIVS_DE_VR_SOURCE_IMAGE_LOW) >> 16;
  uint32_t hx = g2d (VIVS_DE_VR_SOURCE_IMAGE_HIGH) & 0xffff, hy = g2d (VIVS_DE_VR_SOURCE_IMAGE_HIGH) >> 16;
  uint32_t ox = g2d (VIVS_DE_VR_SOURCE_ORIGIN_LOW), oy = g2d (VIVS_DE_VR_SOURCE_ORIGIN_HIGH);
  uint32_t sw = hx - lx, sh = hy - ly;
  uint32_t wx = g2d (VIVS_DE_VR_TARGET_WINDOW_LOW) & 0xffff, wy = g2d (VIVS_DE_VR_TARGET_WINDOW_LOW) >> 16;
  uint32_t dw = (g2d (VIVS_DE_VR_TARGET_WINDOW_HIGH) & 0xffff) - wx, dh = (g2d (VIVS_DE_VR_TARGET_WINDOW_HIGH) >> 16) - wy;
  uint32_t fx = g2d (VIVS_DE_STRETCH_FACTOR_LOW) & 0x7fffffff, fy = g2d (VIVS_DE_STRETCH_FACTOR_HIGH) & 0x7fffffff;
  int vertical = (start & 3) == VIVS_DE_VR_CONFIG_START_VERTICAL_BLIT;
  int bt709 = (g2d (VIVS_DE_PE_CONTROL) & VIVS_DE_PE_CONTROL_YUV__MASK) == VIVS_DE_PE_CONTROL_YUV_709;
  uint32_t ya = g2d (VIVS_DE_SRC_ADDRESS), ys = g2d (VIVS_DE_SRC_STRIDE);
  uint32_t ua = g2d (VIVS_DE_UPLANE_ADDRESS), us = g2d (VIVS_DE_UPLANE_STRIDE);
  uint32_t va = g2d (VIVS_DE_VPLANE_ADDRESS), vs = g2d (VIVS_DE_VPLANE_STRIDE);
  uint32_t da = g2d (VIVS_DE_DEST_ADDRESS) & ~15u	/* (kit 37: the core drops the rest) */, ds = g2d (VIVS_DE_DEST_STRIDE);
  if (fmt != DE_FORMAT_YV12 && fmt != DE_FORMAT_NV12 && fmt != DE_FORMAT_A8R8G8B8)
    bad ("2D: a filter blit source format the model hasn't", fmt);
  if (fmt != DE_FORMAT_A8R8G8B8)
    {
      /* (kit 38) as the GC320: the luma's address loses its low 6 bits,
	 and the chroma's rows go by the luma's */
      ya &= ~63u;
      us = vs = fmt == DE_FORMAT_NV12 ? ys : ys / 2;
      if (hx > ys)
	bad ("2D: a YUV source past the end of its rows", hx);
    }
  if (vertical ? dw != sw : dh != sh)
    bad ("2D: a pass that changes the other direction", vertical ? dw : dh);
  /* (0.27) the kernel: the identity (nearest), or anything else taken
     as bilinear (the model's approximation: linear between the two
     source pixels about the point) */
  int bilinear = (g2d (VIVS_DE_FILTER_KERNEL (1)) >> 16) != 0;
  if (bilinear)
    sim.g2d.bilinear_passes++;
  for (uint32_t y = 0; y < dh; y++)
    for (uint32_t x = 0; x < dw; x++)
      {
	uint32_t pos = (vertical ? oy + y * fy : ox + x * fx), frac = bilinear ? (pos & 0xffff) >> 8 : 0;
	uint32_t i0 = bilinear ? pos >> 16 : (pos + 0x8000) >> 16, argb = 0;
	for (int t = 0; t < (bilinear ? 2 : 1); t++)
	  {
	    uint32_t i = i0 + (uint32_t) t, lo = vertical ? ly : lx, hi = vertical ? hy : hx;
	    if (i >= hi)
	      i = hi - 1;
	    if (i < lo)
	      i = lo;
	    uint32_t sx = vertical ? x + lx : i, sy = vertical ? i : y + ly, c;
	    if (fmt == DE_FORMAT_A8R8G8B8)
	      {
		uint32_t *p = g2d_ptr (ya + sy * ys + sx * 4);
		c = p ? *p : 0;
	      }
	    else
	      {
		int Y = g2d_byte (ya + sy * ys + sx), U, V;
		if (fmt == DE_FORMAT_NV12)
		  U = g2d_byte (ua + sy / 2 * us + sx / 2 * 2), V = g2d_byte (ua + sy / 2 * us + sx / 2 * 2 + 1);
		else
		  U = g2d_byte (ua + sy / 2 * us + sx / 2), V = g2d_byte (va + sy / 2 * vs + sx / 2);
		c = yuv_rgb (Y, U, V, bt709);
	      }
	    if (!bilinear)
	      argb = c;
	    else if (!t)
	      argb = c;
	    else
	      {
		uint32_t m = 0xff000000u;
		for (int sh8 = 0; sh8 < 24; sh8 += 8)
		  {
		    uint32_t a0 = argb >> sh8 & 0xff, a1 = c >> sh8 & 0xff;
		    m |= ((a0 * (256 - frac) + a1 * frac + 128) >> 8) << sh8;
		  }
		argb = m;
	      }
	  }
	g2d_put (g2d_dest_addr (da, ds, dconf, wx + x, wy + y), dconf, argb);
      }
}

static void
g2d_clear (uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
  g2d_check_memory ();
  uint32_t dconf = g2d (VIVS_DE_DEST_CONFIG);
  uint32_t cmd = dconf & VIVS_DE_DEST_CONFIG_COMMAND__MASK;
  int blit = cmd == VIVS_DE_DEST_CONFIG_COMMAND_BIT_BLT;
  if (cmd != VIVS_DE_DEST_CONFIG_COMMAND_CLEAR && !blit)
    bad ("2D: a DRAW_2D the model hasn't", dconf);
  if (blit)
    {
      sim.g2d.blits++;
      uint32_t sconf = g2d (VIVS_DE_SRC_CONFIG);
      if (((sconf & VIVS_DE_SRC_CONFIG_SOURCE_FORMAT__MASK) >> VIVS_DE_SRC_CONFIG_SOURCE_FORMAT__SHIFT)
	  != DE_FORMAT_A8R8G8B8)
	bad ("2D: a bit blit source format the model hasn't", sconf);
      if (g2d (VIVS_DE_STRETCH_FACTOR_LOW) || g2d (VIVS_DE_STRETCH_FACTOR_HIGH))
	bad ("2D: a bit blit with a stretch", 0);
    }
  else
    sim.g2d.clears++;
  uint32_t ox = g2d (VIVS_DE_SRC_ORIGIN) & 0xffff, oy = g2d (VIVS_DE_SRC_ORIGIN) >> 16;
  uint32_t cx1 = g2d (VIVS_DE_CLIP_BOTTOM_RIGHT) & 0x7fff, cy1 = g2d (VIVS_DE_CLIP_BOTTOM_RIGHT) >> 16 & 0x7fff;
  for (uint32_t y = y0; y < y1 && y < cy1; y++)
    for (uint32_t x = x0; x < x1 && x < cx1; x++)
      {
	uint32_t v = g2d (VIVS_DE_CLEAR_PIXEL_VALUE32);
	if (blit)
	  {
	    uint32_t *p = g2d_ptr (g2d (VIVS_DE_SRC_ADDRESS) + (oy + y - y0) * g2d (VIVS_DE_SRC_STRIDE)
				   + (ox + x - x0) * 4);
	    if (!p)
	      {
		bad ("2D: a bit blit read outside the MMU's mappings", ox);
		return;
	      }
	    v = *p;
	  }
	g2d_put (g2d_dest_addr (g2d (VIVS_DE_DEST_ADDRESS), g2d (VIVS_DE_DEST_STRIDE), dconf, x, y), dconf, v);
      }
}

/* the front end, from the address it was given to the END */
static void
g2d_run (void)
{
  sim.g2d.runs++;
  uint32_t pc = g2d (VIVS_FE_COMMAND_ADDRESS);
  if (sim.g2d.defer && !sim.g2d.pending)
    {
      sim.g2d.pending = 1;
      sim.g2d.pc = pc;
      sim.g2d.runs--;
      return;
    }
  sim.g2d.pending = 0;
  if (sim.g2d.hang)
    {
      sim.g2d.pc = pc;
      return;
    }
  for (int steps = 0; steps < 100000; steps++)
    {
      uint32_t *w = g2d_ptr (pc);
      if (!w)
	{
	  bad ("2D: the front end ran off its stream", pc);
	  return;
	}
      uint32_t op = w[0] >> 27;
      if (op == 1)			/* LOAD_STATE */
	{
	  uint32_t n = (w[0] >> 16) & 0x3ff, idx = w[0] & 0xffff;
	  n = n ? n : 1024;
	  for (uint32_t i = 0; i < n; i++)
	    {
	      uint32_t reg = (idx + i) * 4, v = w[1 + i];
	      if (reg < 0x4000)
		sim.g2d.regs[reg / 4] = v;
	      if (reg == VIVS_GL_PIPE_SELECT)
		sim.g2d.pipe_2d = v == ETNA_PIPE_2D;
	      else if (reg == VIVS_GL_FLUSH_MMU)
		sim.g2d.mmu_flushes++;
	      else if (reg == VIVS_GL_EVENT)
		{
		  sim.g2d.regs[VIVS_HI_INTR_ACKNOWLEDGE / 4] |= 1u << (v & 31);
		  if (g2d (VIVS_HI_INTR_ENBL))
		    sim.g2d.irq = 1;
		}
	      else if (reg == VIVS_DE_VR_CONFIG)
		{
		  if (!sim.g2d.pipe_2d)
		    bad ("2D: a filter blit without the 2D pipe chosen", 0);
		  g2d_vr (v);
		}
	    }
	  pc += ((1 + n + 1) & ~1u) * 4;
	}
      else if (op == 4)			/* DRAW_2D */
	{
	  uint32_t n = (w[0] >> 8) & 0xff;
	  n = n ? n : 256;
	  for (uint32_t i = 0; i < n; i++)
	    g2d_clear (w[2 + i * 2] & 0xffff, w[2 + i * 2] >> 16, w[3 + i * 2] & 0xffff, w[3 + i * 2] >> 16);
	  pc += (2 + n * 2) * 4;
	}
      else if (op == 9)			/* STALL */
	pc += 8;
      else if (op == 2)			/* END */
	{
	  sim.g2d.ends++;
	  sim.g2d.pc = pc;
	  return;
	}
      else
	{
	  bad ("2D: a command the model hasn't", w[0]);
	  return;
	}
    }
  bad ("2D: a stream that never ends", pc);
}

uint32_t
etna2d_rd (uint32_t reg)
{
  switch (reg)
    {
    case VIVS_HI_CHIP_MODEL: return 0x320;
    case VIVS_HI_CHIP_REV: return 0x5007;
    case VIVS_HI_CHIP_DATE: return 0x20101014;
    case VIVS_HI_CHIP_TIME: return 0x12345678;
    case VIVS_HI_CHIP_FEATURE: return 0xE02C7ECAu;
    case VIVS_HI_CHIP_MINOR_FEATURE_0: return 0xC1399EFFu;
    case VIVS_HI_CHIP_MINOR_FEATURE_1: return 0;
    case VIVS_HI_CHIP_MINOR_FEATURE_2: return 0;
    case VIVS_HI_CHIP_MINOR_FEATURE_3: return 0;
    case VIVS_HI_IDLE_STATE: return sim.g2d.hang || sim.g2d.pending ? 0x7ffffffe : 0x7fffffff;
    case VIVS_HI_CLOCK_CONTROL:
      return sim.g2d.regs[reg / 4] | VIVS_HI_CLOCK_CONTROL_IDLE_3D | VIVS_HI_CLOCK_CONTROL_IDLE_2D;
    case VIVS_HI_INTR_ACKNOWLEDGE:
      {
	uint32_t v = sim.g2d.regs[reg / 4];
	sim.g2d.regs[reg / 4] = 0;
	sim.g2d.irq = 0;
	return v;
      }
    case VIVS_FE_DMA_ADDRESS: return sim.g2d.pc;
    }
  return reg < 0x4000 ? sim.g2d.regs[reg / 4] : 0;
}

void
etna2d_wr (uint32_t reg, uint32_t val)
{
  if (reg >= 0x4000)
    {
      bad ("2D: a register write outside the core", reg);
      return;
    }
  sim.g2d.regs[reg / 4] = val;
  if (reg == VIVS_HI_CLOCK_CONTROL && (val & VIVS_HI_CLOCK_CONTROL_SOFT_RESET))
    {
      sim.g2d.resets++;
      sim.g2d.pc = 0;
      sim.g2d.hang = 0;
      sim.g2d.pending = 0;
    }
  if (reg == VIVS_FE_COMMAND_CONTROL && (val & VIVS_FE_COMMAND_CONTROL_ENABLE))
    g2d_run ();
}

int
plat_2d_up (uint32_t *clock)
{
  if (sim.g2d.turbo)
    return 2;
  if (sim.g2d.no_clock)
    return 3;
  *clock = 1;
  return 0;
}

void
plat_2d_down (void)
{
}

int
plat_vsync_claim (int on)
{
  sim.g2d.vsync_claimed = on;
  return on;
}

int
plat_2d_irq_claim (int on)
{
  if (on && !sim.g2d.no_claim)
    sim.g2d.claimed = 1;
  else if (!on)
    sim.g2d.claimed = 0;
  return sim.g2d.claimed;
}

void
sim_2d_complete (void)
{
  if (!sim.g2d.pending)
    return;
  g2d_run ();
  if (sim.g2d.claimed && sim.g2d.irq && sim_gpu_dev && sim.irqs_on)
    {
      sim.irqs_on = 0;
      etna_2d_irq (sim_gpu_dev);
      sim.irqs_on = 1;
    }
}

int
plat_2d_irq_asserted (void)
{
  return sim.g2d.no_irq_status ? -1 : sim.g2d.irq;
}
