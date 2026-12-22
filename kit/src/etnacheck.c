/* etnacheck.c: EtnaCheck, the first tests of EtnaRender on a real i.MX6.

   Each test builds on the one before, so the first failure says how far
   the hardware got:
     1 the module is there and has identified the GPU
     2 the GPU's description, as Mesa will read it
     3 buffers: made, written and read by this program, freed
     4 the first job: two NOPs. Proves the front end runs the driver's
       command ring from the address the driver gave it (the "linear
       window"), and that the GPU's interrupt reaches the driver
     5 200 jobs: the ring going round, events reused
     6 a clear by the resolve engine into a 128x128 buffer, exactly the
       states Mesa's etnaviv driver sends for a clear (Mesa 26.1.6,
       etnaviv_rs.c). Proves the GPU's MMU and the page table: every
       pixel must hold the colour, and the 4 KB either side must not
     7 a 1920x1088 clear, timed
     8 a stream the driver must refuse
     9 nothing went wrong on the way (no timeouts, resets or faults)
   With "hang": a stream that stops the front end for ever; the driver
   must notice, reset the GPU and carry on (about a second).
   With "present" (kit 6, EtnaRender 0.06): the GPU present ('R' 4) to
   the real screen, read back from screen memory: in step (the resolve
   engine), out of step (the CPU's edges), from a tiled source, and 200
   presents timed. The Wimp is asked to redraw the area at the end.

   Usage: EtnaCheck [hang | present | speed | split | extras | extras-sleep | platform] [-o file]
   (appended to)
   With "extras" (kit 14, EtnaRender 0.15): a wait that makes OS_UpCall 6,
   memory kept between buffers, RESERVE, published fences, and an import
   of the program's own memory. "extras-sleep" the same with *EtnaRender
   sleep on (a claimed UpCall then ends the wait with EINTR, asked again).
   With "split" (kit 13): how the GC2000 lays out a split (two-pipe) tiled
   surface: one the RS wrote, read back by the CPU, and parts of it read
   by the RS, as EtnaRender 0.13 does to present one.
   "platform" only prints what RISC OS calls the machine, and needs no
   module.

   SPDX-License-Identifier: GPL-2.0-only
   Copyright (c) 2026 Andrew Youll */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "drm/drm.h"
#include "drm/etnaviv_drm.h"
#include "drm/drm_riscos.h"
#include "risc3d/r3d_present.h"
#include "etnacheck.h"
#include "mesa/rs_states.h"

/* the commands used (Linux's cmdstream.xml.h) */
#define OP_LOAD_STATE (1u << 27)
#define OP_NOP (3u << 27)
#define OP_LINK (8u << 27)
#define OP_STALL (9u << 27)
#define LOAD(reg, n) (OP_LOAD_STATE | ((uint32_t) (n) << 16) | ((reg) >> 2))

/* the statistics' words (struct etna_stats in core/etna.h) */
enum { ST_JOBS, ST_IRQS, ST_IRQS_EMPTY, ST_EVENTS, ST_TIMEOUTS, ST_RESETS, ST_REQUEUED,
       ST_RESET_FAILURES, ST_MMU_FAULTS, ST_BUS_ERRORS, ST_REFUSED,
       ST_POLLED = 56 /* EtnaRender 0.02 on */,
       ST_PRESENTS = 60 /* 0.06 on */, ST_PRESENT_CHECKS, ST_PRESENT_REFUSED, ST_PRESENT_RECTS,
       ST_PRESENT_GPU_RECTS, ST_PRESENT_CPU_PIXELS, ST_PRESENT_RESOLVES, ST_PRESENT_WAITS,
       ST_SCREEN_MAPS,
       ST_PRESENT_DIRECT = 73 /* 0.12 */,
       ST_PRESENT_DEFERRED = 74 /* 0.13 on */, ST_PRESENT_DROPPED, ST_PRESENT_SPLIT,
       ST_SLEEPS_ASKED = 77 /* 0.15 on */, ST_SLEEPS_CLAIMED, ST_NESTED_EINTR, ST_BO_FROM_POOL,
       ST_PAGES_CLAIMED, ST_PAGES_RELEASED, ST_PAGES_AHEAD, ST_AHEAD_FAILS, ST_RESERVES,
       ST_IMPORTS, ST_PAGE_MOVES, ST_PAGES_MOVED, ST_IMPORT_WAITS,
       ST_SUB_TIMED = 90 /* 0.16 on */, ST_SUB_SERVICE, ST_SUB_ROOM, ST_SUB_LOOKUP, ST_SUB_COPY_IN,
       ST_SUB_CHECK, ST_SUB_RELOCS, ST_SUB_COPY_OUT, ST_SUB_QUEUE, ST_SUB_BYTES_LO, ST_SUB_BYTES_HI,
       ST_CLEANS = 103 /* 0.23 on */, ST_CLEAN_RANGES, ST_CLEAN_KB, ST_CLEAN_WHOLES,
       ST_WAITS_LOST = 107 /* 0.24 on */, ST_CLEAN_SPANS,
       ST_IN_FENCES = 109 /* 0.25 on */, ST_IN_FENCE_WAITS, ST_CPU_READS,
       ST_SUB_BOS, ST_SUB_RELOCS_N,
       ST_G2D_JOBS = 114 /* 0.26 on */, ST_G2D_TIMEOUTS, ST_G2D_REFUSED, ST_G2D_IRQ_SEEN,
       ST_G2D_PRESENTS = 118 /* 0.27 on */, ST_G2D_PRESENTS_WHOLE, ST_G2D_PRESENTS_PIECES,
       ST_G2D_CONVERTS = 121 /* 0.29 on */, ST_JOBS_HELD_2D,
       ST_G2D_TIMED = 123 /* 0.32 on */, ST_G2D_WAIT_US, ST_G2D_WAIT_MAX, ST_G2D_RUN_US, ST_G2D_RUN_MAX,
       ST_G2D_BEHIND, ST_G2D_HELD_3D, ST_G2D_VSYNC_PRESENTS /* 0.33 on */, ST_G2D_VSYNC_STARTED,
       ST_G2D_VSYNC_NONE, ST_G2D_PRESENTS_DIRECT /* 0.34 */ };

static FILE *out;
static int file, passed, failed;
static const uint32_t *stats;
static unsigned pixel_pipes, driver_version;
static unsigned eintr;			/* (kit 14) requests asked again after EINTR */

static void
say (const char *fmt, ...)
{
  va_list ap;
  va_start (ap, fmt);
  vprintf (fmt, ap);
  va_end (ap);
  if (out)
    {
      va_start (ap, fmt);
      vfprintf (out, fmt, ap);
      va_end (ap);
      fflush (out);
    }
  fflush (stdout);
}

static int
result (int ok, const char *what)
{
  say ("  %s: %s\n", ok ? "passed" : "FAILED", what);
  ok ? passed++ : failed++;
  return ok;
}

#define IOC(dir, nr, t) _IOC (dir, 'd', DRM_COMMAND_BASE + (nr), sizeof (t))
#define RW (_IOC_READ | _IOC_WRITE)

static int
io (uint32_t request, void *arg)
{
  const char *err = 0;
  int r;
  /* (kit 14) asked again after EINTR, as libdrm does (EtnaRender 0.15:
     a wait whose OS_UpCall 6 was claimed, with sleep on) */
  while ((r = sys_ioctl (file, request, arg, &err)) == -4 && !err)
    eintr++;
  if (err)
    {
      say ("  the SWI failed: %s\n", err);
      return -9999;
    }
  return r;
}

static struct drm_etnaviv_timespec
in_cs (unsigned cs)
{
  unsigned t = now_cs () + cs;
  struct drm_etnaviv_timespec ts = { t / 100, (int64_t) (t % 100) * 10000000 };
  return ts;
}

static uint64_t
param (uint32_t p)
{
  struct drm_etnaviv_param a = { 0, p, 0 };
  return io (IOC (RW, DRM_ETNAVIV_GET_PARAM, a), &a) ? 0 : a.value;
}

static uint32_t
new_bo_flags (uint32_t bytes, uint32_t flags, uint32_t **cpu)
{
  struct drm_etnaviv_gem_new n = { bytes, flags, 0 };
  if (io (IOC (RW, DRM_ETNAVIV_GEM_NEW, n), &n))
    return 0;
  struct drm_etnaviv_gem_info i = { n.handle, 0, 0 };
  if (io (IOC (RW, DRM_ETNAVIV_GEM_INFO, i), &i))
    return 0;
  *cpu = (uint32_t *) (uintptr_t) i.offset;
  return n.handle;
}

static uint32_t
new_bo (uint32_t bytes, uint32_t **cpu)
{
  return new_bo_flags (bytes, ETNA_BO_WC, cpu);
}

static void
close_bo (uint32_t handle)
{
  struct drm_gem_close c = { handle, 0 };
  io (DRM_IOCTL_GEM_CLOSE, &c);
}

static int
submit (uint32_t *stream, uint32_t words, struct drm_etnaviv_gem_submit_bo *bos, uint32_t nbos,
	struct drm_etnaviv_gem_submit_reloc *relocs, uint32_t nrelocs, uint32_t *fence)
{
  struct drm_etnaviv_gem_submit s;
  memset (&s, 0, sizeof s);
  s.exec_state = ETNA_PIPE_3D;
  s.nr_bos = nbos;
  s.nr_relocs = nrelocs;
  s.stream_size = words * 4;
  s.bos = (uintptr_t) bos;
  s.relocs = (uintptr_t) relocs;
  s.stream = (uintptr_t) stream;
  int r = io (IOC (RW, DRM_ETNAVIV_GEM_SUBMIT, s), &s);
  if (fence)
    *fence = s.fence;
  return r;
}

static int
wait_fence (uint32_t fence, unsigned cs)
{
  struct drm_etnaviv_wait_fence w = { 0, fence, 0, 0, in_cs (cs) };
  return io (IOC (_IOC_WRITE, DRM_ETNAVIV_WAIT_FENCE, w), &w);
}

/* A clear of w x h pixels (w a multiple of 16, h of 8) at offset in
   the buffer, linear A8R8G8B8, as Mesa's etna_rs_gen_clear_cmd and
   etna_submit_rs_state send it: the two-pipe form on a core with more
   than one pixel pipe (the GC2000), else the plain form (the GC880). */
static int
clear (uint32_t handle, uint32_t offset, uint32_t w, uint32_t h, uint32_t colour, uint32_t *fence)
{
  uint32_t s[64], n = 0;
  struct drm_etnaviv_gem_submit_reloc rel;
  struct drm_etnaviv_gem_submit_bo bo = { ETNA_SUBMIT_BO_WRITE, handle, 0 };
  uint32_t config = VIVS_RS_CONFIG_SOURCE_FORMAT (RS_FORMAT_A8R8G8B8)
    | VIVS_RS_CONFIG_DEST_FORMAT (RS_FORMAT_A8R8G8B8);
  uint32_t control = VIVS_RS_CLEAR_CONTROL_MODE_ENABLED1 | VIVS_RS_CLEAR_CONTROL_BITS (0xffff);
  memset (&rel, 0, sizeof rel);
  rel.reloc_offset = offset;
  if (pixel_pipes > 1)
    {
      /* (Mesa joins neighbouring states into one load; each is sent on
	 its own here, which the hardware takes the same way) */
      s[n++] = LOAD (VIVS_RS_CONFIG, 1); s[n++] = config;
      s[n++] = LOAD (VIVS_RS_SOURCE_STRIDE, 1); s[n++] = 0;
      s[n++] = LOAD (VIVS_RS_DEST_STRIDE, 1); s[n++] = w * 4;
      s[n++] = LOAD (VIVS_RS_PIPE_DEST_ADDR (0), 1);
      rel.submit_offset = n * 4; s[n++] = 0;
      /* both pipes: each does half the height */
      s[n++] = LOAD (VIVS_RS_PIPE_OFFSET (0), 2);
      s[n++] = 0; s[n++] = VIVS_RS_PIPE_OFFSET_Y (h / 2); s[n++] = 0xdeadbeef;
      s[n++] = LOAD (VIVS_RS_WINDOW_SIZE, 1);
      s[n++] = VIVS_RS_WINDOW_SIZE_WIDTH (w) | VIVS_RS_WINDOW_SIZE_HEIGHT (h / 2);
    }
  else
    {
      s[n++] = LOAD (VIVS_RS_CONFIG, 1); s[n++] = config;
      s[n++] = LOAD (VIVS_RS_SOURCE_STRIDE, 1); s[n++] = 0;
      s[n++] = LOAD (VIVS_RS_DEST_ADDR, 1);
      rel.submit_offset = n * 4; s[n++] = 0;
      s[n++] = LOAD (VIVS_RS_DEST_STRIDE, 1); s[n++] = w * 4;
      s[n++] = LOAD (VIVS_RS_WINDOW_SIZE, 1);
      s[n++] = VIVS_RS_WINDOW_SIZE_WIDTH (w) | VIVS_RS_WINDOW_SIZE_HEIGHT (h);
    }
  s[n++] = LOAD (VIVS_RS_DITHER (0), 2); s[n++] = 0xffffffff; s[n++] = 0xffffffff; s[n++] = 0xdeadbeef;
  s[n++] = LOAD (VIVS_RS_CLEAR_CONTROL, 1); s[n++] = control;
  s[n++] = LOAD (VIVS_RS_FILL_VALUE (0), 4);
  s[n++] = colour; s[n++] = colour; s[n++] = colour; s[n++] = colour; s[n++] = 0xdeadbeef;
  s[n++] = LOAD (VIVS_RS_EXTRA_CONFIG, 1); s[n++] = 0;
  s[n++] = LOAD (VIVS_RS_KICKER, 1); s[n++] = 0xbeebbeeb;
  return submit (s, n, &bo, 1, &rel, 1, fence);
}

static void
counters (const char *when)
{
  say ("  %s: jobs %u, interrupts %u (%u empty), events %u, timeouts %u, resets %u,"
       " MMU faults %u, bus errors %u\n", when, (unsigned) stats[ST_JOBS],
       (unsigned) stats[ST_IRQS], (unsigned) stats[ST_IRQS_EMPTY], (unsigned) stats[ST_EVENTS],
       (unsigned) stats[ST_TIMEOUTS], (unsigned) stats[ST_RESETS],
       (unsigned) stats[ST_MMU_FAULTS], (unsigned) stats[ST_BUS_ERRORS]);
  if (driver_version >= 2)
    say ("  finished work found by looking, not by the interrupt: %u times\n",
	 (unsigned) stats[ST_POLLED]);
}

static int
check_pixels (const uint32_t *p, uint32_t n, uint32_t want, const char *what)
{
  uint32_t wrong = 0, first = 0;
  for (uint32_t i = 0; i < n; i++)
    if (p[i] != want && !wrong++)
      first = i;
  if (wrong)
    say ("  %s: %u of %u words wrong; the first at %u is &%08X (wanted &%08X)\n", what,
	 (unsigned) wrong, (unsigned) n, (unsigned) first, (unsigned) p[first], (unsigned) want);
  return !wrong;
}

static int
hang_test (void)
{
  uint32_t stall[2] = { OP_STALL, 1 | 7 << 8 }, fence = 0, f2 = 0;
  uint32_t nop[2] = { OP_NOP, 0 };
  unsigned timeouts = stats[ST_TIMEOUTS], resets = stats[ST_RESETS];
  /* (0.05) Kit 4 sent a lone STALL, thinking nothing would release it;
     on the ARMX6 the GC2000 went straight past it. Now the driver is
     asked (EtnaRender_Debug 3, not something a program can ask for) to
     make the first job loop for ever. With an older EtnaRender, the
     STALL as before. */
  const char *e = sys_hang_next (file);
  say ("Hang test: a job that never ends, then a good one\n");
  if (e)
    say ("  this EtnaRender can't make a job loop (%s):\n"
	 "  a lone STALL instead, which a GC2000 isn't known to hang on\n", e);
  else
    say ("  the driver makes the first job loop for ever (EtnaRender_Debug 3)\n");
  int r = submit (e ? stall : nop, 2, 0, 0, 0, 0, &fence);
  int r2 = submit (nop, 2, 0, 0, 0, 0, &f2);
  if (!result (r == 0 && r2 == 0, "both streams taken"))
    return 0;
  unsigned t0 = now_cs ();
  r = wait_fence (f2, 1000);
  say ("  the wait ended after %u cs with %d\n", now_cs () - t0, r);
  counters ("after");
  result (r == 0, "the good job finished (after the reset)");
  if (!e || stats[ST_TIMEOUTS] != timeouts)
    result (stats[ST_TIMEOUTS] == timeouts + 1 && stats[ST_RESETS] == resets + 1,
	    "one timeout, one reset");
  else
    say ("  the STALL didn't hang the GPU (as on the ARMX6): no reset to test\n");
  r = wait_fence (fence, 10);
  result (r == 0, "the job that never ended has its fence let go");
  uint32_t *cpu, h = new_bo (128 * 128 * 4, &cpu);
  r = h ? clear (h, 0, 128, 128, 0x00ff00ff, &fence) : -1;
  r = r ? r : wait_fence (fence, 300);
  result (r == 0 && check_pixels (cpu, 128 * 128, 0x00ff00ff, "after the reset"),
	  "the GPU draws again");
  return 1;
}

/* ---- (kit 6) the present test ---- */

static struct
{
  uint8_t *base;
  uint32_t stride, width, height, bpp;
  int rgb, is565;
} scr;

static void
present_counters (void)
{
  if (driver_version < 6)
    return;
  say ("  presents %u (%u checks, %u refused), rectangles %u: %u by the GPU, %u pixels by the CPU,\n"
       "  tiled sources resolved %u, waits for the GPU %u, the screen mapped %u times\n",
       (unsigned) stats[ST_PRESENTS], (unsigned) stats[ST_PRESENT_CHECKS],
       (unsigned) stats[ST_PRESENT_REFUSED], (unsigned) stats[ST_PRESENT_RECTS],
       (unsigned) stats[ST_PRESENT_GPU_RECTS], (unsigned) stats[ST_PRESENT_CPU_PIXELS],
       (unsigned) stats[ST_PRESENT_RESOLVES], (unsigned) stats[ST_PRESENT_WAITS],
       (unsigned) stats[ST_SCREEN_MAPS]);
  if (driver_version >= 13)
    say ("  (0.13) straight to the screen: %u rectangles tiled, %u split; edges copied when the\n"
	 "  job ended: %u presents (%u dropped for a new screen mode)\n",
	 (unsigned) stats[ST_PRESENT_DIRECT], (unsigned) stats[ST_PRESENT_SPLIT],
	 (unsigned) stats[ST_PRESENT_DEFERRED], (unsigned) stats[ST_PRESENT_DROPPED]);
}

/* the screen's pixel, without the alpha byte (bit) */
static uint32_t
scr_px (uint32_t x, uint32_t y)
{
  const uint8_t *row = scr.base + y * scr.stride;
  if (scr.bpp == 4)
    return ((const uint32_t *) row)[x] & 0xffffff;
  return ((const uint16_t *) row)[x] & (scr.is565 ? 0xffff : 0x7fff);
}

/* (kit 7) a pixel set by the CPU (the alpha byte (bit) 0) */
static void
scr_set (uint32_t x, uint32_t y, uint32_t v)
{
  uint8_t *row = scr.base + y * scr.stride;
  if (scr.bpp == 4)
    ((uint32_t *) row)[x] = v;
  else
    ((uint16_t *) row)[x] = (uint16_t) v;
}

/* what a source colour (&RRGGBB, each 0 or &FF) is on this screen */
static uint32_t
scr_colour (uint32_t c)
{
  uint32_t r = c >> 16 & 255, g = c >> 8 & 255, b = c & 255;
  uint32_t lo = scr.rgb ? r : b, hi = scr.rgb ? b : r;
  if (scr.bpp == 4)
    return hi << 16 | g << 8 | lo;
  if (scr.is565)
    return (hi >> 3) << 11 | (g >> 2) << 5 | lo >> 3;
  return (hi >> 3) << 10 | (g >> 3) << 5 | lo >> 3;
}

/* the source's format and a clear's word for a colour: the screen's
   depth (16 bpp: 5:6:5, R in the top bits, two pixels a word) */
static uint32_t
src_format (void)
{
  return scr.bpp == 4 ? DRM_FORMAT_ARGB8888 : DRM_FORMAT_RGB565;
}

static uint32_t
src_word (uint32_t c)
{
  if (scr.bpp == 4)
    return 0xff000000 | c;
  uint32_t px = (c >> 19 & 31) << 11 | (c >> 10 & 63) << 5 | (c >> 3 & 31);
  return px | px << 16;
}

/* a w x h source of one colour, cleared by the GPU and waited for:
   its handle, or 0. The clear's rows are 32-bit words: w x bpp / 4 */
static uint32_t
make_source (uint32_t w, uint32_t h, uint32_t colour)
{
  uint32_t *cpu = 0, handle = new_bo (w * h * scr.bpp, &cpu), fence = 0;
  if (!handle)
    return 0;
  int r = clear (handle, 0, w * scr.bpp / 4, h, src_word (colour), &fence);
  r = r ? r : wait_fence (fence, 300);
  if (r)
    {
      say ("  the clear failed: %d\n", r);
      close_bo (handle);
      return 0;
    }
  return handle;
}

/* (kit 11) a source whose every pixel says where it is: colour number
   (x + 3y) mod 7, so a copy from the wrong place (a pixel, a 4 x 4
   tile, a row of tiles) shows. Written by the CPU, linear or in Mesa's
   4 x 4 tiled layout (tiles of 4 x 4 pixels, row by row in a tile,
   tiles along a row of the padded width). */
#define PATTERN 0x1000000u
static uint32_t
pat (uint32_t x, uint32_t y)
{
  static const uint32_t c[7] = { 0xff0000, 0x00ff00, 0x0000ff, 0xffff00, 0x00ffff, 0xff00ff, 0xffffff };
  return c[(x + 3 * y) % 7];
}

static uint32_t
make_pattern (uint32_t w, uint32_t h, int tiled)
{
  uint32_t *cpu = 0, handle = new_bo (w * h * scr.bpp, &cpu);
  if (!handle)
    return 0;
  struct drm_etnaviv_gem_cpu_prep cp = { handle, ETNA_PREP_WRITE, in_cs (100) };
  io (IOC (_IOC_WRITE, DRM_ETNAVIV_GEM_CPU_PREP, cp), &cp);
  uint8_t *b = (uint8_t *) cpu;
  for (uint32_t y = 0; y < h; y++)
    for (uint32_t x = 0; x < w; x++)
      {
	uint32_t off = tiled ? (y / 4) * (w * scr.bpp * 4) + (x / 4) * 16 * scr.bpp
				 + ((y % 4) * 4 + x % 4) * scr.bpp
			     : (y * w + x) * scr.bpp;
	uint32_t v = src_word (pat (x, y));
	if (scr.bpp == 4)
	  *(uint32_t *) (b + off) = v;
	else
	  *(uint16_t *) (b + off) = (uint16_t) v;
      }
  struct drm_etnaviv_gem_cpu_fini cf = { handle, 0 };
  io (IOC (_IOC_WRITE, DRM_ETNAVIV_GEM_CPU_FINI, cf), &cf);
  return handle;
}

static int
present (uint32_t handle, uint32_t flags, uint32_t w, uint32_t h, uint32_t pad,
	 struct drm_riscos_present_rect *rects, uint32_t n, uint32_t *fence)
{
  struct drm_riscos_present p;
  memset (&p, 0, sizeof p);
  p.handle = handle;
  p.format = src_format ();
  p.flags = flags;
  p.width = w;
  p.height = h;
  p.uif_height_or_stride = w * scr.bpp;
  p.rect_count = n;
  p.pad = pad;
  p.rects = (uintptr_t) rects;
  int r = io (DRM_IOCTL_RISCOS_PRESENT_FENCE, &p);
  if (fence)
    *fence = p.out_sync;
  return r;
}

/* one resolve: the states Mesa's etna_compile_rs_state gives, each
   address with its own relocation (bo index, offset) */
struct rsjob
{
  uint32_t config, sstride, dstride, window, offset1;
  uint32_t src[2][2], dst[2][2];	/* [pipe] = { bo index, offset } */
};

static int
rs_job (const struct rsjob *j, struct drm_etnaviv_gem_submit_bo *bos, uint32_t nbos, uint32_t *fence)
{
  uint32_t s[96], n = 0, nr = 0;
  struct drm_etnaviv_gem_submit_reloc rel[4];
  memset (rel, 0, sizeof rel);
  s[n++] = LOAD (VIVS_RS_CONFIG, 1); s[n++] = j->config;
  s[n++] = LOAD (VIVS_RS_SOURCE_STRIDE, 1); s[n++] = j->sstride;
  s[n++] = LOAD (VIVS_RS_DEST_STRIDE, 1); s[n++] = j->dstride;
  for (int p = 0; p < 2; p++)
    {
      s[n++] = LOAD (VIVS_RS_PIPE_SOURCE_ADDR (p), 1);
      rel[nr].submit_offset = n * 4; rel[nr].reloc_idx = j->src[p][0];
      rel[nr++].reloc_offset = j->src[p][1]; s[n++] = 0;
      s[n++] = LOAD (VIVS_RS_PIPE_DEST_ADDR (p), 1);
      rel[nr].submit_offset = n * 4; rel[nr].reloc_idx = j->dst[p][0];
      rel[nr++].reloc_offset = j->dst[p][1]; s[n++] = 0;
    }
  s[n++] = LOAD (VIVS_RS_PIPE_OFFSET (0), 2);
  s[n++] = 0; s[n++] = j->offset1; s[n++] = 0xdeadbeef;
  s[n++] = LOAD (VIVS_RS_WINDOW_SIZE, 1); s[n++] = j->window;
  s[n++] = LOAD (VIVS_RS_DITHER (0), 2); s[n++] = 0xffffffff; s[n++] = 0xffffffff; s[n++] = 0xdeadbeef;
  s[n++] = LOAD (VIVS_RS_CLEAR_CONTROL, 1); s[n++] = VIVS_RS_CLEAR_CONTROL_MODE_DISABLED;
  s[n++] = LOAD (VIVS_RS_EXTRA_CONFIG, 1); s[n++] = 0;
  s[n++] = LOAD (VIVS_RS_KICKER, 1); s[n++] = 0xbeebbeeb;
  return submit (s, n, bos, nbos, rel, nr, fence);
}

/* (kit 13) a patterned source in the split layout (32 bpp): written
   linear by the CPU, then copied into the split layout by the RS as
   Mesa would (dest multi, two pipes) */
static uint32_t
make_split_pattern (uint32_t w, uint32_t h)
{
  uint32_t hl = make_pattern (w, h, 0), *cpu = 0, hs = new_bo (w * h * 4, &cpu);
  if (!hl || !hs || scr.bpp != 4 || (h & 7) || (w & 15))
    return 0;
  struct drm_etnaviv_gem_submit_bo bos[2] = { { ETNA_SUBMIT_BO_READ, hl, 0 }, { ETNA_SUBMIT_BO_WRITE, hs, 0 } };
  struct rsjob j = {
    .config = VIVS_RS_CONFIG_SOURCE_FORMAT (RS_FORMAT_A8R8G8B8) | VIVS_RS_CONFIG_DEST_FORMAT (RS_FORMAT_A8R8G8B8)
	      | VIVS_RS_CONFIG_DEST_TILED,
    .sstride = w * 4, .dstride = ((w * 4) << 2) | VIVS_RS_DEST_STRIDE_MULTI,
    .window = VIVS_RS_WINDOW_SIZE_WIDTH (w) | VIVS_RS_WINDOW_SIZE_HEIGHT (h / 2),
    .offset1 = VIVS_RS_PIPE_OFFSET_Y (h / 2),
    .src = { { 0, 0 }, { 0, 0 } },
    .dst = { { 1, 0 }, { 1, w * 4 * h / 2 } },
  };
  uint32_t fence = 0;
  int r = rs_job (&j, bos, 2, &fence);
  r = r ? r : wait_fence (fence, 300);
  close_bo (hl);
  if (r)
    {
      close_bo (hs);
      return 0;
    }
  return hs;
}

/* the touched area, for the Wimp at the end */
static uint32_t dirty_x0 = ~0u, dirty_y0 = ~0u, dirty_x1, dirty_y1;

static void
dirty (uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
  dirty_x0 = x < dirty_x0 ? x : dirty_x0;
  dirty_y0 = y < dirty_y0 ? y : dirty_y0;
  dirty_x1 = x + w > dirty_x1 ? x + w : dirty_x1;
  dirty_y1 = y + h > dirty_y1 ? y + h : dirty_y1;
}

/* A 256 x 128 source of one colour, its rw x rh from (sx, sy) presented
   at (x, y), and the screen read back: every pixel of the rectangle the
   colour, the pixel just outside each edge as it was. */
#define SRCW 256
#define SRCH 128
static int
present_one (const char *what, uint32_t x, uint32_t y, uint32_t flags, uint32_t colour,
	     uint32_t sx, uint32_t sy, uint32_t rw, uint32_t rh)
{
  say ("  %s: %u x %u of the 256 x 128 source from (%u, %u), at (%u, %u)%s, colour &%06X\n",
       what, (unsigned) rw, (unsigned) rh, (unsigned) sx, (unsigned) sy, (unsigned) x,
       (unsigned) y, flags & DRM_RISCOS_PRESENT_SRC_MULTI_PIPE ? ", split 4 x 4" : flags ? ", tiled 4 x 4" : "",
       (unsigned) (colour & 0xffffff));
  if (x + rw >= scr.width || y + rh >= scr.height || !x || !y)
    {
      say ("  the screen is too small for it\n");
      return result (0, "the rectangle fits the screen");
    }
  int split = (flags & DRM_RISCOS_PRESENT_SRC_MULTI_PIPE) != 0;
  uint32_t handle = split ? make_split_pattern (SRCW, SRCH)
		    : colour == PATTERN ? make_pattern (SRCW, SRCH, flags != 0)
		    : make_source (SRCW, SRCH, colour);
  if (!result (handle != 0, split ? "the patterned source, split by the RS"
		: colour == PATTERN ? "the patterned source written by the CPU"
		: "the source made and cleared by the GPU"))
    return 0;
  /* the ring of pixels around the rectangle, before */
  static uint32_t ring[2 * (SRCW + 2) + 2 * SRCH];
  uint32_t n = 0;
  for (uint32_t i = 0; i < rw + 2; i++)
    {
      ring[n++] = scr_px (x - 1 + i, y - 1);
      ring[n++] = scr_px (x - 1 + i, y + rh);
    }
  for (uint32_t j = 0; j < rh; j++)
    {
      ring[n++] = scr_px (x - 1, y + j);
      ring[n++] = scr_px (x + rw, y + j);
    }
  unsigned gpu0 = driver_version >= 6 ? stats[ST_PRESENT_GPU_RECTS] : 0;
  unsigned cpu0 = driver_version >= 6 ? stats[ST_PRESENT_CPU_PIXELS] : 0;
  unsigned def0 = driver_version >= 13 ? stats[ST_PRESENT_DEFERRED] : 0;
  unsigned wait0 = driver_version >= 6 ? stats[ST_PRESENT_WAITS] : 0;
  struct drm_riscos_present_rect rect = { (int32_t) x, (int32_t) y, (int32_t) rw, (int32_t) rh, (int32_t) sx, (int32_t) sy };
  uint32_t fence = 0;
  dirty (x - 1, y - 1, rw + 2, rh + 2);
  int r = present (handle, flags, SRCW, SRCH, flags ? SRCH : 0, &rect, 1, &fence);
  say ("  the present answered %d, fence %u\n", r, (unsigned) fence);
  if (!result (r == 0, "the present taken"))
    {
      close_bo (handle);
      return 0;
    }
  r = fence ? wait_fence (fence, 300) : 0;
  result (r == 0, fence ? "its fence let go" : "no GPU part: nothing to wait for");
  if (driver_version >= 6)
    say ("  by the GPU: %u rectangles; by the CPU: %u pixels\n",
	 (unsigned) (stats[ST_PRESENT_GPU_RECTS] - gpu0),
	 (unsigned) (stats[ST_PRESENT_CPU_PIXELS] - cpu0));
  if (driver_version >= 13)
    say ("  (0.13) the CPU's part %s\n", stats[ST_PRESENT_DEFERRED] != def0
	 ? "staged by the GPU, copied when the job ended (the request didn't wait)"
	 : stats[ST_PRESENT_WAITS] != wait0 ? "copied after waiting for the GPU" : "none, or copied at once");
  uint32_t want = scr_colour (colour), wrong = 0, fx = 0, fy = 0, got = 0;
  for (uint32_t j = 0; j < rh; j++)
    for (uint32_t i = 0; i < rw; i++)
      {
	if (colour == PATTERN)
	  want = scr_colour (pat (sx + i, sy + j));
	uint32_t v = scr_px (x + i, y + j);
	if (v != want && !wrong++)
	  fx = i, fy = j, got = v;
      }
  if (wrong)
    say ("  %u of %u pixels wrong; the first at (%u, %u) of the rectangle is &%X (wanted &%X)\n",
	 (unsigned) wrong, (unsigned) (rw * rh), (unsigned) fx, (unsigned) fy, (unsigned) got, (unsigned) want);
  int ok = result (!wrong, "every pixel of the rectangle has the colour");
  n = 0;
  uint32_t changed = 0;
  for (uint32_t i = 0; i < rw + 2; i++)
    {
      changed += ring[n++] != scr_px (x - 1 + i, y - 1);
      changed += ring[n++] != scr_px (x - 1 + i, y + rh);
    }
  for (uint32_t j = 0; j < rh; j++)
    {
      changed += ring[n++] != scr_px (x - 1, y + j);
      changed += ring[n++] != scr_px (x + rw, y + j);
    }
  if (changed)
    say ("  %u of the %u pixels around it changed\n", (unsigned) changed, (unsigned) n);
  ok &= result (!changed, "the pixels just outside each edge unchanged");
  close_bo (handle);
  return ok;
}

static void
present_test (void)
{
  say ("Present test: EtnaRender's present ('R' 4) to the screen\n");
  const char *e = sys_screen (&scr.base, &scr.stride, &scr.width, &scr.height, &scr.bpp,
			      &scr.rgb, &scr.is565);
  if (!result (!e, e ? e : "the screen's mode read"))
    return;
  say ("  %u x %u, %u bytes a row, %u bytes a pixel%s, %s, at &%08X\n", (unsigned) scr.width,
       (unsigned) scr.height, (unsigned) scr.stride, (unsigned) scr.bpp,
       scr.bpp == 2 ? (scr.is565 ? " (5:6:5)" : " (1:5:5:5)") : "",
       scr.rgb ? "red in the low bits (TBGR)" : "red in the high bits (TRGB)",
       (unsigned) (uintptr_t) scr.base);
  if (!result (scr.bpp == 4 || scr.bpp == 2, "a mode the test can read (16 or 32 bpp)"))
    return;

  say ("P1 The probe (no buffer, no rectangles: would a present be taken?)\n");
  struct drm_riscos_present p;
  memset (&p, 0, sizeof p);
  p.format = src_format ();		/* (a format the driver knows, or -EINVAL) */
  int r = io (DRM_IOCTL_RISCOS_PRESENT_FENCE, &p);
  say ("  the probe answered %d%s\n", r,
       r == 0 ? " (presents offered for this screen)" : r == -16 ? " (-EBUSY: the screen is cached)"
       : r == -22 ? " (-EINVAL: a mode it can't present to)" : r == -25 ? " (-ENOTTY: not offered)" : "");
  present_counters ();
  say ("  (*EtnaRender, after this, says where the screen was mapped)\n");
  if (!result (r == 0, "presents offered"))
    return;

  say ("P2 A present in step (the GPU)\n");
  int ok = present_one ("in step", 64, 64, 0, 0xffff00, 0, 0, SRCW, SRCH);
  say ("P3 Presents out of step (the CPU)\n");
  ok &= present_one ("out of step", 33, 202, 0, 0x00ffff, 0, 0, SRCW, SRCH);
  /* in step (64, 64 from the source's place) but no edge on the GPU's
     16 x 4 grid: the GPU the middle, the CPU the ragged edges */
  ok &= present_one ("in step, ragged edges", 69, 395, 0, 0xff00ff, 5, 11, 243, 109);
  say ("P4 A tiled source\n");
  /* (kit 11) patterned: the GPU must take each pixel from the right
     place; EtnaRender 0.12 copies a 4 x 4 tiled source straight to the
     screen, with the ragged edges read from the tiles by the CPU */
  ok &= present_one ("tiled, patterned, in step", 352, 240, DRM_RISCOS_PRESENT_SRC_TILED_4X4, PATTERN,
		     16, 8, 224, 96);
  ok &= present_one ("tiled, patterned, ragged edges", 69 + 304, 395, DRM_RISCOS_PRESENT_SRC_TILED_4X4,
		     PATTERN, 5, 11, 243, 109);
  ok &= present_one ("linear, patterned, ragged edges", 69, 571, 0, PATTERN, 5, 11, 243, 109);
  ok &= present_one ("tiled", 352, 96, DRM_RISCOS_PRESENT_SRC_TILED_4X4, 0xff0000, 0, 0,
		     SRCW, SRCH);
  /* (kit 13) split 4 x 4, as Mesa renders on the GC2000: EtnaRender 0.13
     copies it straight to the screen from 16 x 8 places */
  if (driver_version >= 13 && scr.bpp == 4 && pixel_pipes == 2)
    {
      uint32_t sp = DRM_RISCOS_PRESENT_SRC_TILED_4X4 | DRM_RISCOS_PRESENT_SRC_MULTI_PIPE;
      /* (placed clear of the kit's own output window, which on the
	 ARMX6's 1920 x 1200 desktop covers x 640-1280, y 318-858 and
	 redraws over whatever is under it: kit 13's first run) */
      ok &= present_one ("split, patterned, in step", 672, 192, sp, PATTERN, 16, 8, 224, 96);
      ok &= present_one ("split, patterned, ragged edges", 373, 523, sp, PATTERN, 5, 11, 243, 109);
      ok &= present_one ("split, patterned, out of step", 656, 40, sp, PATTERN, 5, 11, 243, 109);
    }
  present_counters ();

  say ("P5 200 presents, 640 x 480\n");
  if (scr.width < 64 + 640 || scr.height < 64 + 480)
    say ("  the screen is too small: not timed\n");
  else
    {
      uint32_t handle = make_source (640, 480, 0x0000ff), fence = 0;
      if (result (handle != 0, "the source made and cleared by the GPU"))
	{
	  struct drm_riscos_present_rect rect = { 64, 64, 640, 480, 0, 0 };
	  dirty (64, 64, 640, 480);
	  /* (kit 7) the area green first, by the CPU: a pixel still green
	     afterwards is one the GPU didn't write; any other wrong colour
	     was drawn by something else since (the presents go straight to
	     the screen, and a window there redrawing itself paints over
	     them: kit 6 on the ARMX6, under RISC3D's window) */
	  uint32_t mark = scr_colour (0x00ff00);
	  for (uint32_t j = 0; j < 480; j++)
	    for (uint32_t i = 0; i < 640; i++)
	      scr_set (64 + i, 64 + j, mark);
	  unsigned t0 = now_cs ();
	  int bad = 0;
	  for (int i = 0; i < 200 && !bad; i++)
	    bad = present (handle, 0, 640, 480, 0, &rect, 1, &fence);
	  unsigned t1 = now_cs ();
	  r = bad ? bad : fence ? wait_fence (fence, 1000) : 0;
	  unsigned t2 = now_cs ();
	  say ("  the requests took %u cs (the CPU's time), all done after %u cs", t1 - t0, t2 - t0);
	  if (t2 > t0)
	    say (": %u presents a second, %u MB/s", 20000 / (t2 - t0),
		 200 * 640 * 480 / 10000 * scr.bpp / (t2 - t0));
	  say ("\n");
	  result (r == 0, "all finished");
	  uint32_t want = scr_colour (0x0000ff), missed = 0, other = 0, fx = 0, fy = 0;
	  for (uint32_t j = 0; j < 480; j++)
	    for (uint32_t i = 0; i < 640; i++)
	      {
		uint32_t px = scr_px (64 + i, 64 + j);
		if (px == mark && !missed++)
		  fx = i, fy = j;
		other += px != mark && px != want;
	      }
	  if (missed)
	    say ("  %u of %u pixels not written; the first at (%u, %u)\n", (unsigned) missed,
		 640u * 480u, (unsigned) fx, (unsigned) fy);
	  if (other)
	    say ("  %u pixels drawn over since by something else (a window there redrawing itself):\n"
		 "  not counted\n", (unsigned) other);
	  result (!missed, "the last one is on the screen");
	  close_bo (handle);
	}
    }
  /* (kit 11) a 640 x 480 4 x 4 tiled source, timed: EtnaRender 0.12
     copies it straight to the screen; with Debug 4's flag 64, through
     the staging buffer as 0.06-0.11 did (riscos-mesa asked where a
     present's GPU time goes) */
  if (driver_version >= 12 && scr.width >= 64 + 640 && scr.height >= 64 + 480)
    {
      say ("P5b 100 presents of a 640 x 480 tiled source, each way\n");
      uint32_t handle = make_source (640, 480, 0x0000ff), fence = 0;
      if (result (handle != 0, "the source made and cleared by the GPU"))
	{
	  struct drm_riscos_present_rect rect = { 64, 64, 640, 480, 0, 0 };
	  dirty (64, 64, 640, 480);
	  for (int way = 0; way < 2; way++)
	    {
	      const char *e = sys_present_debug (way ? 64 : 0);
	      if (e)
		{
		  say ("  %s\n", e);
		  break;
		}
	      unsigned t0 = now_cs ();
	      int bad = 0;
	      for (int i = 0; i < 100 && !bad; i++)
		bad = present (handle, DRM_RISCOS_PRESENT_SRC_TILED_4X4, 640, 480, 480, &rect, 1, &fence);
	      r = bad ? bad : fence ? wait_fence (fence, 1000) : 0;
	      unsigned t = now_cs () - t0;
	      say ("  %s: 100 in %u cs", way ? "through the staging buffer (as before 0.12)"
		   : "straight to the screen", t);
	      if (t)
		say (", %u.%02u ms a present", t / 10, (t % 10) * 10);
	      say ("\n");
	      result (r == 0, "all finished");
	    }
	  sys_present_debug (0);
	  /* (what's on the screen is checked by P5; a window there may have
	     redrawn over it since) */
	  close_bo (handle);
	}
    }
  /* (kit 13) ragged edges, timed: EtnaRender 0.13 has the GPU stage them
     and copies them when the job has ended, so the request doesn't wait;
     with Debug 4's flag 128 the request waits and the CPU copies them
     from the tiles, as 0.06-0.12 did (riscos-mesa's ask) */
  if (driver_version >= 13 && scr.width >= 64 + 640 && scr.height >= 64 + 480)
    {
      say ("P5c 100 presents of a 640 x 480 tiled source with ragged edges, each way\n");
      uint32_t handle = make_source (640, 480, 0x00ff00), fence = 0;
      if (result (handle != 0, "the source made and cleared by the GPU"))
	{
	  struct drm_riscos_present_rect rect = { 65, 67, 630, 470, 1, 3 };
	  dirty (64, 64, 640, 480);
	  for (int way = 0; way < 2; way++)
	    {
	      const char *e = sys_present_debug (way ? 128 : 0);
	      if (e)
		{
		  say ("  %s\n", e);
		  break;
		}
	      unsigned w0 = stats[ST_PRESENT_WAITS], d0 = stats[ST_PRESENT_DEFERRED];
	      unsigned g0 = stats[ST_PRESENT_GPU_RECTS];
	      unsigned t0 = now_cs ();
	      int bad = 0;
	      for (int i = 0; i < 100 && !bad; i++)
		bad = present (handle, DRM_RISCOS_PRESENT_SRC_TILED_4X4, 640, 480, 480, &rect, 1, &fence);
	      unsigned t1 = now_cs ();
	      r = bad ? bad : fence ? wait_fence (fence, 1000) : 0;
	      unsigned t = now_cs () - t0;
	      say ("  %s: the requests %u cs, all done after %u cs; %u waits, %u staged\n",
		   way ? "the CPU waiting (as before 0.13)" : "edges staged", t1 - t0, t,
		   (unsigned) (stats[ST_PRESENT_WAITS] - w0), (unsigned) (stats[ST_PRESENT_DEFERRED] - d0));
	      result (r == 0, "all finished");
	      if (!way && stats[ST_PRESENT_GPU_RECTS] == g0)
		say ("  (the GPU can't write this screen from this source: the CPU did it all)\n");
	      else if (!way)
		result (stats[ST_PRESENT_DEFERRED] - d0 == 100,
			"every request's edges staged (a wait only for a free slot, 4 in flight)");
	    }
	  sys_present_debug (0);
	  uint32_t want = scr_colour (0x00ff00), wrong = 0;
	  for (uint32_t j = 0; j < 470; j++)
	    for (uint32_t i = 0; i < 630; i++)
	      wrong += scr_px (65 + i, 67 + j) != want;
	  say ("  %u pixels not green afterwards (a window there redrawing itself would be some)\n",
	       (unsigned) wrong);
	  close_bo (handle);
	}
    }
  present_counters ();

  say ("P6 The desktop put back\n");
  e = dirty_x1 ? sys_redraw (dirty_x0, dirty_y0, dirty_x1 - dirty_x0, dirty_y1 - dirty_y0) : 0;
  if (e)
    say ("  the Wimp wasn't asked to redraw it: %s\n", e);
  else
    say ("  the Wimp asked to redraw (%u, %u) to (%u, %u)\n", (unsigned) dirty_x0,
	 (unsigned) dirty_y0, (unsigned) dirty_x1, (unsigned) dirty_y1);
  (void) ok;
}


/* (kit 9) How fast the processor reads and writes the GPU's buffers,
   against its own memory, and what a job costs: where a frame's time
   goes when a program reads its picture back. Each figure is the best
   of runs of at least 20 cs. */
#define SPEED_BYTES (4u << 20)

/* ---- (kit 13) "split": how the GC2000 lays out a split (two-pipe)
   tiled surface, and how its resolve engine reads part of one ---- */

static uint32_t
split_val (uint32_t x, uint32_t y)
{
  return 0xff000000u | (y << 8) | x;
}

static uint32_t spw = 64, sph = 32;	/* the split surface, 32 bpp: 64 x 32, then 256 x 128 */
#define SPW spw
#define SPH sph
#define SPS (spw * 4)

/* a part of the split surface read back by the RS, as Mesa reads a
   whole one but from offsets: o0, o1 added to the two halves' starts */
static void
split_read (const char *what, uint32_t hs, uint32_t hd, uint32_t *d, uint32_t x0, uint32_t y0,
	    uint32_t w, uint32_t h, int dual, int multi, uint32_t o0, uint32_t o1)
{
  for (uint32_t i = 0; i < SPW * SPH; i++)
    d[i] = 0x77777777;
  struct drm_etnaviv_gem_submit_bo bos[2] = { { ETNA_SUBMIT_BO_READ, hs, 0 }, { ETNA_SUBMIT_BO_WRITE, hd, 0 } };
  struct rsjob j = {
    .config = VIVS_RS_CONFIG_SOURCE_FORMAT (RS_FORMAT_A8R8G8B8) | VIVS_RS_CONFIG_SOURCE_TILED
	      | VIVS_RS_CONFIG_DEST_FORMAT (RS_FORMAT_A8R8G8B8),
    .sstride = (SPS << 2) | (multi ? VIVS_RS_SOURCE_STRIDE_MULTI : 0),
    .dstride = w * 4,
    .window = VIVS_RS_WINDOW_SIZE_WIDTH (w) | VIVS_RS_WINDOW_SIZE_HEIGHT (dual ? h / 2 : h),
    .offset1 = dual ? VIVS_RS_PIPE_OFFSET_Y (h / 2) : 0,
    .src = { { 0, o0 }, { 0, o1 } },
    .dst = { { 1, 0 }, { 1, 0 } },
  };
  uint32_t fence = 0;
  int r = rs_job (&j, bos, 2, &fence);
  r = r ? r : wait_fence (fence, 300);
  uint32_t good = 0, shown = 0;
  for (uint32_t y = 0; y < h; y++)
    for (uint32_t x = 0; x < w; x++)
      {
	uint32_t v = d[y * w + x];
	if (v == split_val (x0 + x, y0 + y))
	  good++;
	else if (shown < 6)
	  {
	    shown++;
	    say ("    (%u,%u) has %s%u,%u\n", x0 + x, y0 + y, (v >> 24) == 0xff ? "" : "not a pixel: ",
		 v & 0xff, (v >> 8) & 0xff);
	  }
      }
  say ("  %s: %u of %u pixels right\n", what, good, w * h);
  result (r == 0 && good == w * h, what);
}

static void
split_surface (void)
{
  say ("S A split tiled surface, %u x %u (%u pixel pipes)\n", spw, sph, pixel_pipes);
  uint32_t *l = 0, *sp = 0, *d = 0;
  uint32_t hl = new_bo (SPS * SPH, &l), hs = new_bo (SPS * SPH, &sp), hd = new_bo (SPS * SPH, &d);
  if (!result (hl && hs && hd && pixel_pipes == 2, "three buffers, two pixel pipes"))
    return;
  for (uint32_t y = 0; y < SPH; y++)
    for (uint32_t x = 0; x < SPW; x++)
      l[y * SPW + x] = split_val (x, y);
  for (uint32_t i = 0; i < SPW * SPH; i++)
    sp[i] = 0x77777777;
  /* linear -> split, as Mesa writes one with the RS (dest multi) */
  struct drm_etnaviv_gem_submit_bo bos[2] = { { ETNA_SUBMIT_BO_READ, hl, 0 }, { ETNA_SUBMIT_BO_WRITE, hs, 0 } };
  struct rsjob j = {
    .config = VIVS_RS_CONFIG_SOURCE_FORMAT (RS_FORMAT_A8R8G8B8) | VIVS_RS_CONFIG_DEST_FORMAT (RS_FORMAT_A8R8G8B8)
	      | VIVS_RS_CONFIG_DEST_TILED,
    .sstride = SPS, .dstride = (SPS << 2) | VIVS_RS_DEST_STRIDE_MULTI,
    .window = VIVS_RS_WINDOW_SIZE_WIDTH (SPW) | VIVS_RS_WINDOW_SIZE_HEIGHT (SPH / 2),
    .offset1 = VIVS_RS_PIPE_OFFSET_Y (SPH / 2),
    .src = { { 0, 0 }, { 0, 0 } },
    .dst = { { 1, 0 }, { 1, SPS * SPH / 2 } },
  };
  uint32_t fence = 0;
  int r = rs_job (&j, bos, 2, &fence);
  r = r ? r : wait_fence (fence, 300);
  if (!result (r == 0, "linear to split by the RS"))
    return;
  /* where each 4 x 4 tile went: the first pixel of each 64 bytes, in
     memory order, as x,y; and whether each holds a 4 x 4 block row by row */
  uint32_t odd = 0, untouched = 0;
  if (spw == 64)
    say ("  the split surface's 64-byte pieces, in memory order (x,y of the first pixel):\n");
  for (uint32_t t = 0; t < SPW * SPH / 16; t++)
    {
      const uint32_t *q = sp + t * 16;
      if (!(t % 8) && spw == 64)
	say ("   %4u:", t * 64);
      if (q[0] == 0x77777777)
	{
	  untouched++;
	  if (spw == 64)
	    say (" ------");
	}
      else if (spw == 64)
	say (" %2u,%-3u", q[0] & 0xff, (q[0] >> 8) & 0xff);
      for (uint32_t k = 1; k < 16; k++)
	if (q[k] != split_val ((q[0] & 0xff) + k % 4, ((q[0] >> 8) & 0xff) + k / 4))
	  {
	    odd++;
	    break;
	  }
      if (t % 8 == 7 && spw == 64)
	say ("\n");
    }
  say ("  %u pieces untouched, %u not a 4 x 4 block row by row\n", untouched, odd);
  /* the whole surface back, as Mesa resolves one */
  split_read ("the whole surface back (Mesa's resolve)", hs, hd, d, 0, 0, SPW, SPH, 1, 1, 0, SPS * SPH / 2);
  /* the layout as found on the ARMX6 (13 Dec): 8 x 4 blocks shared out
     like a chessboard, pipe ((x / 8) ^ (y / 4)) & 1; in each half, a band
     of 8 rows takes stride x 4 bytes, and in it each 16 pixels across
     take 4 tiles: the block from the band's first 4 rows, then the one
     from its last 4 */
  uint32_t fits = 0;
  for (uint32_t y = 0; y < SPH; y++)
    for (uint32_t x = 0; x < SPW; x++)
      {
	uint32_t half = ((x >> 3) ^ (y >> 2)) & 1;
	uint32_t o = half * SPS * SPH / 2 + (y >> 3) * SPS * 4
	  + (((x >> 4) * 4 + ((y >> 2) & 1) * 2 + ((x >> 2) & 1)) * 16 + (y & 3) * 4 + (x & 3)) * 4;
	fits += sp[o / 4] == split_val (x, y);
      }
  say ("  %u of %u pixels where the layout puts them\n", fits, SPW * SPH);
  result (fits == SPW * SPH, "the split layout as found");
  /* parts read by the RS from offset (y / 8) x stride x 4 + (x / 4) x 64
     into each half: x a multiple of 16, y of 8 */
#define SPO(x, y) (((y) / 8) * SPS * 4 + ((x) / 4) * 64)
  if (spw == 64)
    {
      split_read ("part (16,8) 32x8, dual", hs, hd, d, 16, 8, 32, 8, 1, 1, SPO (16, 8), SPS * SPH / 2 + SPO (16, 8));
      split_read ("part (16,8) 32x8, one pipe", hs, hd, d, 16, 8, 32, 8, 0, 1, SPO (16, 8), SPS * SPH / 2 + SPO (16, 8));
      split_read ("part (32,16) 16x16, dual", hs, hd, d, 32, 16, 16, 16, 1, 1, SPO (32, 16), SPS * SPH / 2 + SPO (32, 16));
      split_read ("part (16,8) 48x4, one pipe", hs, hd, d, 16, 8, 48, 4, 0, 1, SPO (16, 8), SPS * SPH / 2 + SPO (16, 8));
      split_read ("part (0,16) 64x12, one pipe", hs, hd, d, 0, 16, 64, 12, 0, 1, SPO (0, 16), SPS * SPH / 2 + SPO (0, 16));
      split_read ("part (48,0) 16x24, dual", hs, hd, d, 48, 0, 16, 24, 1, 1, SPO (48, 0), SPS * SPH / 2 + SPO (48, 0));
    }
  else
    {
      /* (kit 13, the second run) the parts present 0.13 asked of the
	 RS on the ARMX6 when two split cases failed: each way */
      static const struct { uint32_t x, y, w, h; } part[] = {
	{ 16, 8, 224, 96 }, { 16, 16, 224, 104 }, { 0, 8, 256, 112 }, { 0, 8, 256, 8 },
	{ 240, 16, 16, 104 }, { 0, 16, 16, 104 }, { 16, 16, 224, 96 }, { 16, 16, 224, 8 },
	{ 0, 0, 256, 128 }, { 224, 0, 32, 128 }, { 0, 64, 256, 64 }, { 128, 8, 128, 16 },
      };
      for (unsigned k = 0; k < sizeof part / sizeof part[0]; k++)
	for (int dual = 1; dual >= 0; dual--)
	  {
	    char what[64];
	    if (dual && (part[k].h & 7))
	      continue;
	    snprintf (what, sizeof what, "part (%u,%u) %ux%u, %s", part[k].x, part[k].y, part[k].w,
		      part[k].h, dual ? "dual" : "one pipe");
	    uint32_t o = SPO (part[k].x, part[k].y);
	    split_read (what, hs, hd, d, part[k].x, part[k].y, part[k].w, part[k].h, dual, 1, o, SPS * SPH / 2 + o);
	  }
    }
  close_bo (hl);
  close_bo (hs);
  close_bo (hd);
}

static void
split_test (void)
{
  spw = 64, sph = 32;
  split_surface ();
  spw = 256, sph = 128;
  split_surface ();
}

/* ---- (kit 14) "extras": EtnaRender 0.15's, from V3DRender ---- */

static void
extras_test (int sleep)
{
  say ("X EtnaRender 0.15's waits, memory, fences and imports%s\n",
       sleep ? " (sleep on)" : "");
  if (!result (driver_version >= 15, "EtnaRender 0.15 or later"))
    return;
  if (sleep)
    result (!sys_command ("EtnaRender sleep on"), "*EtnaRender sleep on");

  say ("X1 A wait that lets other tasks run (OS_UpCall 6)\n");
  uint32_t *cpu = 0, h = new_bo (1920 * 1088 * 4, &cpu), fence = 0;
  unsigned asked = stats[ST_SLEEPS_ASKED], claimed = stats[ST_SLEEPS_CLAIMED], e0 = eintr;
  int ok = 1;
  for (int i = 0; i < 10 && ok; i++)
    ok = clear (h, 0, 1920, 1088, 0xff102030 + (unsigned) i, &fence) == 0;
  int r = ok ? wait_fence (fence, 500) : -1;
  say ("  UpCalls made %u, claimed %u (by a TaskWindow, say), asked again after EINTR %u\n",
       stats[ST_SLEEPS_ASKED] - asked, stats[ST_SLEEPS_CLAIMED] - claimed, eintr - e0);
  result (r == 0 && check_pixels (cpu, 1920 * 1088, 0xff102039, "the last clear"), "the clears finished, right");
  result (stats[ST_SLEEPS_ASKED] > asked, "the wait made OS_UpCall 6");
  close_bo (h);

  say ("X2 Memory kept: 64 buffers of 256 KB made and freed, twice\n");
  unsigned pool0 = stats[ST_BO_FROM_POOL], claim0 = stats[ST_PAGES_CLAIMED];
  unsigned t[2];
  uint32_t hs[64];
  for (int pass = 0; pass < 2; pass++)
    {
      unsigned t0 = now_cs ();
      uint32_t *dummy;
      for (int i = 0; i < 64; i++)
	hs[i] = new_bo (256 * 1024, &dummy);
      t[pass] = now_cs () - t0;
      for (int i = 0; i < 64; i++)
	close_bo (hs[i]);
      if (!pass)
	say ("  first: %u cs, %u pages claimed\n", t[0], stats[ST_PAGES_CLAIMED] - claim0);
    }
  say ("  again: %u cs, %u buffers from kept pages\n", t[1], stats[ST_BO_FROM_POOL] - pool0);
  result (stats[ST_BO_FROM_POOL] - pool0 >= 60, "the second time from kept pages");

  say ("X3 RESERVE ('R' 5): 16 MB claimed now\n");
  struct drm_riscos_reserve rs = { 16u << 20, DRM_RISCOS_RESERVE_NOW, 0 };
  unsigned t0 = now_cs ();
  r = io (DRM_IOCTL_RISCOS_RESERVE, &rs);
  say ("  %u cs, %u KB ready (answered %d)\n", now_cs () - t0, (unsigned) rs.ready_kb, r);
  result (r == 0 && rs.ready_kb >= 16384, "16 MB ready");
  rs.bytes = 0, rs.flags = 0;
  result (io (DRM_IOCTL_RISCOS_RESERVE, &rs) == 0, "withdrawn");

  say ("X4 Published fences ('R' 6)\n");
  struct drm_riscos_fences fs;
  memset (&fs, 0, sizeof fs);
  r = io (DRM_IOCTL_RISCOS_FENCES, &fs);
  if (result (r == 0 && fs.base && fs.version == 1 && fs.bo_stride == 8, "the area's place"))
    {
      const volatile uint32_t *done = (const volatile uint32_t *) (uintptr_t) (fs.base + fs.done_offset);
      h = new_bo (64 * 1024, &cpu);
      const volatile uint32_t *e = (const volatile uint32_t *) (uintptr_t) (fs.base + fs.bo_offset + (h - 1) * 8);
      r = clear (h, 0, 64, 256, 0x55aa55aa, &fence);
      uint32_t seen = e[0], wseen = e[1];
      say ("  the job's fence %u; its BO's entry %u, %u; done %u before the wait\n", (unsigned) fence,
	   (unsigned) seen, (unsigned) wseen, (unsigned) *done);
      result (r == 0 && seen == fence && wseen == fence, "the BO's entry, before SUBMIT returned");
      result (wait_fence (fence, 300) == 0 && (int32_t) (*done - fence) >= 0, "done, read in user mode");
      close_bo (h);
      result (e[0] == 0 && e[1] == 0, "the entry zeroed at the close");
    }

  say ("X5 An import (GEM_USERPTR): the program's own memory, cleared by the GPU\n");
  uint32_t *mem = sys_user_memory (64 * 1024);
  if (result (mem != 0, "64 KB of the program's memory"))
    {
      for (int i = 0; i < 16384; i++)
	mem[i] = 0x77777777;
      struct drm_etnaviv_gem_userptr up = { (uintptr_t) mem, 64 * 1024, ETNA_USERPTR_READ | ETNA_USERPTR_WRITE, 0 };
      r = io (IOC (RW, DRM_ETNAVIV_GEM_USERPTR, up), &up);
      say ("  answered %d, handle %u\n", r, (unsigned) up.handle);
      if (result (r == 0 && up.handle, "taken"))
	{
	  struct drm_etnaviv_gem_info gi = { up.handle, 0, 0 };
	  result (io (IOC (RW, DRM_ETNAVIV_GEM_INFO, gi), &gi) == 0 && gi.offset == (uintptr_t) mem,
		  "GEM_INFO gives the program's own address");
	  r = clear (up.handle, 0, 64, 128, 0x13579bdf, &fence);
	  r = r ? r : wait_fence (fence, 300);
	  struct drm_etnaviv_gem_cpu_prep cp = { up.handle, ETNA_PREP_READ, in_cs (100) };
	  io (IOC (_IOC_WRITE, DRM_ETNAVIV_GEM_CPU_PREP, cp), &cp);
	  int px = check_pixels (mem, 64 * 128, 0x13579bdf, "the cleared half");
	  int rest = check_pixels (mem + 64 * 128, 64 * 128, 0x77777777, "the other half");
	  result (r == 0 && px && rest, "the GPU wrote the program's memory, and only where asked");
	  struct drm_etnaviv_gem_cpu_fini cf = { up.handle, 0 };
	  io (IOC (_IOC_WRITE, DRM_ETNAVIV_GEM_CPU_FINI, cf), &cf);
	  close_bo (up.handle);
	}
    }
  if (sleep)
    sys_command ("EtnaRender sleep off");
  say ("  imports %u, pages RISC OS moved under them %u\n", stats[ST_IMPORTS], stats[ST_PAGES_MOVED]);
  counters ("at the end");
}

static uint32_t __attribute__ ((noinline))
read_words (const volatile uint32_t *p, uint32_t n)
{
  uint32_t a = 0, b = 0, c = 0, d = 0;
  for (uint32_t i = 0; i < n; i += 4)
    {
      a += p[i];
      b += p[i + 1];
      c += p[i + 2];
      d += p[i + 3];
    }
  return a + b + c + d;
}

static volatile uint32_t speed_sink;

/* MB/s of one operation over SPEED_BYTES: 0 write, 1 read, 2 copy from a to b */
static unsigned
speed_of (int what, uint32_t *a, uint32_t *b, int file_handle, int prep)
{
  unsigned best = 0;
  for (int run = 0; run < 3; run++)
    {
      unsigned t0, n = 0, t;
      t0 = now_cs ();
      do
	{
	  if (prep)
	    {
	      struct drm_etnaviv_gem_cpu_prep cp = { (uint32_t) file_handle,
		what == 0 ? ETNA_PREP_WRITE : ETNA_PREP_READ, in_cs (100) };
	      io (IOC (_IOC_WRITE, DRM_ETNAVIV_GEM_CPU_PREP, cp), &cp);
	    }
	  if (what == 0)
	    memset (a, (int) n, SPEED_BYTES);
	  else if (what == 1)
	    speed_sink += read_words (a, SPEED_BYTES / 4);
	  else
	    memcpy (b, a, SPEED_BYTES);
	  if (prep)
	    {
	      struct drm_etnaviv_gem_cpu_fini cf = { (uint32_t) file_handle, 0 };
	      io (IOC (_IOC_WRITE, DRM_ETNAVIV_GEM_CPU_FINI, cf), &cf);
	    }
	  n++;
	  t = now_cs () - t0;
	}
      while (t < 20 && n < 500);		/* (the build machine's model clock stands still) */
      unsigned mbs = t ? n * (SPEED_BYTES >> 20) * 100 / t : 0;
      if (mbs > best)
	best = mbs;
    }
  return best;
}

static void
speed_test (void)
{
  say ("Speed test: the processor and the GPU's buffers (4 MB each time)\n");
  uint32_t *mem = malloc (SPEED_BYTES), *mem2 = malloc (SPEED_BYTES);
  if (!result (mem && mem2, "8 MB of the program's own memory"))
    return;
  memset (mem, 1, SPEED_BYTES);
  memset (mem2, 2, SPEED_BYTES);
  say ("  the program's memory (cached): write %u MB/s, read %u MB/s, copy %u MB/s\n",
       speed_of (0, mem, 0, 0, 0), speed_of (1, mem, 0, 0, 0), speed_of (2, mem, mem2, 0, 0));
  static const struct { uint32_t flags; const char *name; } kinds[] = {
    { ETNA_BO_WC, "write-combined (Mesa's buffers)" },
    { ETNA_BO_CACHED, "cached (ETNA_BO_CACHED)" },
  };
  for (unsigned k = 0; k < 2; k++)
    {
      uint32_t *bo = 0, h = new_bo_flags (SPEED_BYTES, kinds[k].flags, &bo);
      if (!result (h != 0, kinds[k].name))
	continue;
      say ("  a GPU buffer, %s:\n", kinds[k].name);
      say ("    write %u MB/s, read %u MB/s, copied out %u MB/s, copied in %u MB/s\n",
	   speed_of (0, bo, 0, 0, 0), speed_of (1, bo, 0, 0, 0), speed_of (2, bo, mem, 0, 0),
	   speed_of (2, mem, bo, 0, 0));
      say ("    with GEM_CPU_PREP and GEM_CPU_FINI round each: read %u MB/s, copied out %u MB/s\n",
	   speed_of (1, bo, 0, (int) h, 1), speed_of (2, bo, mem, (int) h, 1));
      close_bo (h);

      /* the caches kept right: the CPU writes the whole picture and
	 says so (CPU_FINI), the GPU clears its top half, the CPU asks
	 to read (CPU_PREP): the top half must be the GPU's and the rest
	 the CPU's. Without the outer cache's clean and invalidate, the
	 CPU would still see its own top half. */
      uint32_t *pic = 0, hp = new_bo_flags (256 * 64 * 4, kinds[k].flags, &pic), fence = 0;
      if (!result (hp != 0, "a 256 x 64 picture"))
	continue;
      struct drm_etnaviv_gem_cpu_prep cp = { hp, ETNA_PREP_WRITE, in_cs (100) };
      io (IOC (_IOC_WRITE, DRM_ETNAVIV_GEM_CPU_PREP, cp), &cp);
      for (uint32_t i = 0; i < 256 * 64; i++)
	pic[i] = 0x12345678 + i;
      struct drm_etnaviv_gem_cpu_fini cf = { hp, 0 };
      io (IOC (_IOC_WRITE, DRM_ETNAVIV_GEM_CPU_FINI, cf), &cf);
      int r = clear (hp, 0, 256, 32, 0xff336699, &fence);
      r = r ? r : wait_fence (fence, 300);
      cp.op = ETNA_PREP_READ;
      cp.timeout = in_cs (100);
      r = r ? r : io (IOC (_IOC_WRITE, DRM_ETNAVIV_GEM_CPU_PREP, cp), &cp);
      uint32_t top = 0, bottom = 0;
      for (uint32_t i = 0; i < 256 * 32; i++)
	top += pic[i] != 0xff336699;
      for (uint32_t i = 256 * 32; i < 256 * 64; i++)
	bottom += pic[i] != 0x12345678 + i;
      if (top || bottom)
	say ("    %u of the GPU's pixels not seen, %u of the CPU's lost\n", (unsigned) top,
	     (unsigned) bottom);
      result (r == 0 && !top && !bottom, "the CPU sees the GPU's clear and keeps its own pixels");
      close_bo (hp);
    }
  free (mem);
  free (mem2);

  /* what a job costs the program: submit and wait, one at a time, and
     submits alone (the GPU behind) */
  uint32_t nops[4] = { OP_NOP, 0, OP_NOP, 0 }, fence = 0;
  unsigned t0 = now_cs (), n = 0;
  int ok = 1;
  while (ok && now_cs () - t0 < 100 && n < 100000)
    {
      ok = submit (nops, 4, 0, 0, 0, 0, &fence) == 0 && wait_fence (fence, 100) == 0;
      n++;
    }
  unsigned t = now_cs () - t0;
  if (result (ok, "jobs submitted and waited for, one at a time"))
    say ("  %u jobs in %u cs: %u us a job, submit to the end of its wait\n", n, t,
	 t ? t * 10000 / n : 0);
  t0 = now_cs ();
  n = 0;
  while (ok && now_cs () - t0 < 100 && n < 20000)
    {
      ok = submit (nops, 4, 0, 0, 0, 0, &fence) == 0;
      n++;
    }
  ok = ok && wait_fence (fence, 500) == 0;
  t = now_cs () - t0;
  if (result (ok, "jobs submitted without waiting"))
    say ("  %u jobs in %u cs: %u us a submit\n", n, t, t ? t * 10000 / n : 0);
}

/* (kit 15) What a submit the size of Mesa's costs, and where it goes
   (EtnaRender 0.16's timing): a 32 KB stream like a frame's share of
   draws (about 230 bytes and 2 addresses a draw), with 30 BOs listed,
   as riscos-mesa saw in 0 A.D. Nothing is drawn: the states are the
   colour and depth addresses and the viewport, loaded over and over. */
#define SC_BOS 30
#define SC_BLOCK 52			/* words: 2 addresses, 6 loads of 6 */

static uint32_t sc_stream[8192];
static struct drm_etnaviv_gem_submit_reloc sc_relocs[8192 / SC_BLOCK * 2];

static uint32_t
sc_build (int with_addresses, uint32_t *nrelocs)
{
  uint32_t n = 0, r = 0;
  while (n + SC_BLOCK <= 8192)
    {
      uint32_t at = n;
      if (with_addresses)
	{
	  sc_stream[n++] = LOAD (0x1430, 1);	/* PE_COLOR_ADDR */
	  sc_relocs[r].submit_offset = n * 4;
	  sc_relocs[r].reloc_idx = (at / SC_BLOCK) % SC_BOS;
	  sc_relocs[r].reloc_offset = 0;
	  sc_relocs[r++].flags = 0;
	  sc_stream[n++] = 0;
	  sc_stream[n++] = LOAD (0x1410, 1);	/* PE_DEPTH_ADDR */
	  sc_relocs[r].submit_offset = n * 4;
	  sc_relocs[r].reloc_idx = (at / SC_BLOCK + 7) % SC_BOS;
	  sc_relocs[r].reloc_offset = 4096;
	  sc_relocs[r++].flags = 0;
	  sc_stream[n++] = 0;
	}
      else
	for (int i = 0; i < 2; i++)
	  {
	    sc_stream[n++] = OP_NOP;
	    sc_stream[n++] = 0;
	  }
      for (int l = 0; l < 6; l++)
	{
	  sc_stream[n++] = LOAD (0x0A00, 6);	/* PA_VIEWPORT_SCALE_X on */
	  for (int i = 0; i < 6; i++)
	    sc_stream[n++] = 0;
	  sc_stream[n++] = 0;			/* (to 8 bytes) */
	}
    }
  *nrelocs = r;
  return n;
}

static void
sc_run (const char *what, uint32_t words, struct drm_etnaviv_gem_submit_bo *bos, uint32_t nbos,
	uint32_t nrelocs, int wait_each)
{
  uint32_t before[13], fence = 0;
  for (int i = 0; i < 13; i++)
    before[i] = stats[ST_SUB_TIMED + i];
  unsigned t0 = now_cs (), n = 0;
  int ok = 1;
  while (ok && now_cs () - t0 < 150 && n < 2000)
    {
      ok = submit (sc_stream, words, bos, nbos, nbos ? sc_relocs : 0, nrelocs, &fence) == 0;
      if (ok && wait_each)
	ok = wait_fence (fence, 200) == 0;
      n++;
    }
  ok = ok && wait_fence (fence, 500) == 0;
  unsigned t = now_cs () - t0;
  if (!result (ok, what))
    return;
  uint32_t d[13];
  for (int i = 0; i < 13; i++)
    d[i] = stats[ST_SUB_TIMED + i] - before[i];
  uint32_t m = d[0] ? d[0] : 1;
#define US(i) ((d[i] + m / 2) / m)
  say ("  %u submits in %u cs: %u us each as the program saw it%s\n", n, t, t * 10000 / n,
       wait_each ? ", with its wait" : "");
  say ("  the driver's time, us each: %u = taking a job %u + waiting for room %u + BOs %u\n",
       US (1) + US (2) + US (3) + US (4) + US (5) + US (6) + US (7) + US (8), US (1), US (2), US (3));
  say ("    + copy in %u + check %u + addresses %u + copy out %u + queue %u\n",
       US (4), US (5), US (6), US (7), US (8));
#undef US
}

static void
submit_cost_test (void)
{
  say ("Submit cost (kit 15): Mesa-sized streams, 32 KB\n");
  if (driver_version < 16)
    {
      say ("  (needs EtnaRender 0.16: skipped)\n");
      return;
    }
  struct drm_etnaviv_gem_submit_bo bos[SC_BOS];
  uint32_t handles[SC_BOS];
  int ok = 1;
  for (int i = 0; i < SC_BOS; i++)
    {
      uint32_t *cpu = 0;
      handles[i] = new_bo_flags (65536, ETNA_BO_WC, &cpu);
      ok = ok && handles[i];
      bos[i].flags = ETNA_SUBMIT_BO_READ | ETNA_SUBMIT_BO_WRITE;
      bos[i].handle = handles[i];
      bos[i].presumed = 0;
    }
  if (result (ok, "30 buffers of 64 KB"))
    {
      uint32_t nrelocs, words = sc_build (1, &nrelocs);
      say ("  a stream of %u bytes, %u addresses, %u BOs\n", words * 4, nrelocs, SC_BOS);
      sc_run ("S1 Mesa-sized submits, each waited for", words, bos, SC_BOS, nrelocs, 1);
      sc_run ("S2 Mesa-sized submits, back to back", words, bos, SC_BOS, nrelocs, 0);
      words = sc_build (0, &nrelocs);
      sc_run ("S3 the same size with no addresses or BOs, each waited for", words, 0, 0, 0, 1);
    }
  for (int i = 0; i < SC_BOS; i++)
    if (handles[i])
      close_bo (handles[i]);
}

/* (kit 18) The coherence soak test, for the i.MX6's cache errata
   (Multicore's note, 16 December 2026): for a while (60 s unless a
   number of seconds follows "coherence"), buffers of 16 KB to 1 MB,
   write-combined and cached by turns, each made new: the CPU fills it
   with a pattern, the GPU clears a band of it, and the CPU checks every
   word, twice a buffer (the second time over the first's results). Any
   word that isn't what the CPU or the GPU last wrote is reported. Meant
   to run with Multicore's streaming test busy on the other cores. */
#define CO_W 256			/* pixels a row: 1 KB */
static uint32_t co_seed = 0x2545F491;

static uint32_t
co_rand (void)
{
  co_seed ^= co_seed << 13;
  co_seed ^= co_seed >> 17;
  co_seed ^= co_seed << 5;
  return co_seed;
}

static void
co_prep (uint32_t h, uint32_t op, int cached)
{
  if (!cached)
    return;
  struct drm_etnaviv_gem_cpu_prep cp = { h, op, in_cs (300) };
  io (IOC (_IOC_WRITE, DRM_ETNAVIV_GEM_CPU_PREP, cp), &cp);
}

static void
co_fini (uint32_t h, int cached)
{
  if (!cached)
    return;
  struct drm_etnaviv_gem_cpu_fini cf = { h, 0 };
  io (IOC (_IOC_WRITE, DRM_ETNAVIV_GEM_CPU_FINI, cf), &cf);
}

static void
coherence_test (unsigned secs)
{
  static const uint32_t rows_of[] = { 16, 64, 256, 1024 };
  unsigned t0 = now_cs (), next = 1000, rounds = 0, jobs = 0, reported = 0;
  uint64_t words = 0;
  uint32_t wrong = 0, wrong_wc = 0, wrong_cached = 0, fails = 0;
  say ("Coherence soak test: %u s of GPU clears into new buffers, every word checked by the CPU\n"
       "  (start Multicore's memory streaming test on the other cores first)\n", secs);
  counters ("before");
  while (now_cs () - t0 < secs * 100 && rounds < secs * 400 && fails < 3)
    {
      int cached = rounds & 1;
      uint32_t rows = rows_of[(rounds >> 1) & 3], n = rows * CO_W, *pic = 0;
      uint32_t h = new_bo_flags (n * 4, cached ? ETNA_BO_CACHED : ETNA_BO_WC, &pic);
      if (!h)
	{
	  say ("  round %u: no %u KB buffer\n", rounds, (unsigned) (n / 256));
	  fails++;
	  rounds++;
	  continue;
	}
      uint32_t seed = co_rand ();
      co_prep (h, ETNA_PREP_WRITE, cached);
      for (uint32_t i = 0; i < n; i++)
	pic[i] = seed ^ (i * 2654435761u);
      co_fini (h, cached);
      for (int pass = 0; pass < 2; pass++)
	{
	  uint32_t band = rows > 512 ? 512 : rows;
	  uint32_t h2 = 16 * (1 + co_rand () % (band / 16));
	  uint32_t y0 = 16 * (co_rand () % ((rows - h2) / 16 + 1));
	  uint32_t colour = 0x80000000u | (co_rand () & 0x7fffffffu), fence = 0;
	  if (pass)
	    {
	      /* the CPU writes over the GPU's band before the GPU's next */
	      co_prep (h, ETNA_PREP_WRITE, cached);
	      for (uint32_t i = 0; i < n; i++)
		pic[i] = seed ^ (i * 2654435761u);
	      co_fini (h, cached);
	    }
	  int r = clear (h, y0 * CO_W * 4, CO_W, h2, colour, &fence);
	  r = r ? r : wait_fence (fence, 300);
	  jobs++;
	  if (r)
	    {
	      say ("  round %u: the clear failed (%d)\n", rounds, r);
	      fails++;
	      break;
	    }
	  co_prep (h, ETNA_PREP_READ, cached);
	  uint32_t lo = y0 * CO_W, hi = (y0 + h2) * CO_W, bad = 0;
	  for (uint32_t i = 0; i < n; i++)
	    {
	      uint32_t want = i >= lo && i < hi ? colour : seed ^ (i * 2654435761u);
	      uint32_t got = pic[i];
	      if (got != want)
		{
		  bad++;
		  if (reported < 8)
		    {
		      /* read again: a stale line can come right on a second look */
		      uint32_t again = pic[i];
		      say ("  round %u pass %d, %s %u KB buffer at &%08X, word %u (row %u, %s): "
			   "&%08X, wanted &%08X; read again &%08X\n", rounds, pass,
			   cached ? "cached" : "write-combined", (unsigned) (n / 256),
			   (unsigned) (uintptr_t) pic, (unsigned) i, (unsigned) (i / CO_W),
			   i >= lo && i < hi ? "the GPU's band" : "the CPU's", (unsigned) got,
			   (unsigned) want, (unsigned) again);
		      reported++;
		    }
		}
	    }
	  co_fini (h, cached);
	  words += n;
	  wrong += bad;
	  if (cached)
	    wrong_cached += bad;
	  else
	    wrong_wc += bad;
	}
      close_bo (h);
      rounds++;
      if (now_cs () - t0 >= next)
	{
	  say ("  %u s: %u buffers, %u jobs, %u MB checked, %u words wrong\n", next / 100, rounds,
	       jobs, (unsigned) (words >> 18), (unsigned) wrong);
	  next += 1000;
	}
    }
  unsigned t = now_cs () - t0;
  say ("  in %u cs: %u buffers, %u jobs, %u MB checked; words wrong: %u (write-combined %u,"
       " cached %u)\n", t, rounds, jobs, (unsigned) (words >> 18), (unsigned) wrong,
       (unsigned) wrong_wc, (unsigned) wrong_cached);
  counters ("after");
  result (!fails && rounds > 0, "every buffer made and every clear finished");
  result (!wrong, "every word the CPU or the GPU last wrote");
  result (stats[ST_TIMEOUTS] == 0 && stats[ST_RESETS] == 0 && stats[ST_MMU_FAULTS] == 0
	  && stats[ST_BUS_ERRORS] == 0, "no timeouts, resets, MMU faults or bus errors");
}

/* (kit 22) The YUV tiler, for zero-copy video (riscos-ffmpeg's ReelEGL,
   18 Dec 2026): a 4:2:0 picture in the program's own memory, imported
   (GEM_USERPTR) as the VPU's buffers would be, with the planes at
   offsets that aren't page-aligned; the GPU's YUV tiler (features bit
   13, YUV420_TILER) told to write it as YUY2 into a buffer, with the
   states Mesa's etna_try_yuv_blit sends (Gmeiner, 2019): YUV_CONFIG
   (&1678: enable, source format in bits 4-5), YUV_WINDOW_SIZE, the
   plane bases and strides (&1680-&1694), YUV_DEST_BASE and _STRIDE
   (&1698, &169C), RS_SOURCE_STRIDE 0, RS_CLEAR_CONTROL 0, RS_KICKER,
   then YUV_CONFIG 0. What the GPU wrote is compared with YUY2 laid out
   in 4x4 tiles and linearly, with U and V either way round, so a
   wrong guess at the layout still shows what the tiler did. Two
   source formats: 0 (three planes, Y U V) and 1 (two, Y and UV: NV12,
   as Mesa's tiler path names it). */
#define VIVS_YUV_CONFIG 0x01678
#define VIVS_YUV_WINDOW_SIZE 0x0167C
#define VIVS_YUV_Y_BASE 0x01680
#define VIVS_YUV_Y_STRIDE 0x01684
#define VIVS_YUV_U_BASE 0x01688
#define VIVS_YUV_U_STRIDE 0x0168C
#define VIVS_YUV_V_BASE 0x01690
#define VIVS_YUV_V_STRIDE 0x01694
#define VIVS_YUV_DEST_BASE 0x01698
#define VIVS_YUV_DEST_STRIDE 0x0169C

static uint8_t
yuv_y (unsigned x, unsigned y)
{
  return (uint8_t) (16 + ((x * 7 + y * 13) % 220));
}

static uint8_t
yuv_u (unsigned cx, unsigned cy)
{
  return (uint8_t) (32 + ((cx * 5 + cy * 3) % 192));
}

static uint8_t
yuv_v (unsigned cx, unsigned cy)
{
  return (uint8_t) (40 + ((cx * 11 + cy * 7) % 176));
}

/* the YUY2 byte pair a pixel should have: Y, then U (even x) or V */
static uint16_t
yuy2_px (unsigned x, unsigned y, int swap)
{
  uint8_t c = ((x & 1) ^ swap) ? yuv_v (x / 2, y / 2) : yuv_u (x / 2, y / 2);
  return (uint16_t) (yuv_y (x, y) | (c << 8));
}

static uint32_t
yuy2_compare (const uint16_t *got, unsigned w, unsigned h, int tiled, int swap)
{
  uint32_t right = 0;
  for (unsigned y = 0; y < h; y++)
    for (unsigned x = 0; x < w; x++)
      {
	unsigned i = tiled ? ((y / 4) * (w / 4) + x / 4) * 16 + (y % 4) * 4 + x % 4 : y * w + x;
	right += got[i] == yuy2_px (x, y, swap);
      }
  return right;
}

/* (kit 23) what's sent around the tiler, to find why the hardware's PE
   stays busy after it (kit 22: every tiler job's picture right, but the
   job's end, FE waiting on PE, never came, so each was reset):
   0 Mesa's states as they are; 1 both RS pipe offsets zeroed first (one
   pipe); 2 the RS window and pipe 1's offset set as a two-pipe clear
   would (h/2); 3 Mesa's, then the FE stalled on the PE before
   YUV_CONFIG 0; 4 as 1, plus RS_CONFIG and RS_EXTRA_CONFIG 0. */
static unsigned yuv_variant;

static int
yuv_one (unsigned w, unsigned h, unsigned format)
{
  unsigned ysize = w * h, csize = (w / 2) * (h / 2);
  uint32_t bytes = (ysize + 2 * csize + 4095) & ~4095u;
  uint8_t *mem = sys_user_memory (bytes);
  if (!result (mem != 0, "memory for the picture"))
    return 0;
  /* the picture: Y, then U and V (format 0) or UV interleaved (1) */
  for (unsigned y = 0; y < h; y++)
    for (unsigned x = 0; x < w; x++)
      mem[y * w + x] = yuv_y (x, y);
  for (unsigned cy = 0; cy < h / 2; cy++)
    for (unsigned cx = 0; cx < w / 2; cx++)
      if (format == 0)
	{
	  mem[ysize + cy * (w / 2) + cx] = yuv_u (cx, cy);
	  mem[ysize + csize + cy * (w / 2) + cx] = yuv_v (cx, cy);
	}
      else
	{
	  mem[ysize + cy * w + cx * 2] = yuv_u (cx, cy);
	  mem[ysize + cy * w + cx * 2 + 1] = yuv_v (cx, cy);
	}
  struct drm_etnaviv_gem_userptr up = { (uintptr_t) mem, bytes, ETNA_USERPTR_READ, 0 };
  int r = io (IOC (RW, DRM_ETNAVIV_GEM_USERPTR, up), &up);
  if (!result (r == 0 && up.handle, "the picture imported (GEM_USERPTR)"))
    return 0;
  uint32_t *dst = 0, dbytes = w * h * 2;
  uint32_t dh = new_bo_flags ((dbytes + 4095) & ~4095u, ETNA_BO_WC, &dst);
  if (!result (dh != 0, "a buffer for the YUY2 result"))
    {
      close_bo (up.handle);
      return 0;
    }
  for (uint32_t i = 0; i < dbytes / 4; i++)
    dst[i] = 0xEEEEEEEE;

  uint32_t s[64], n = 0, fence = 0;
  struct drm_etnaviv_gem_submit_bo bos[2] = {
    { ETNA_SUBMIT_BO_READ, up.handle, 0 }, { ETNA_SUBMIT_BO_WRITE, dh, 0 } };
  struct drm_etnaviv_gem_submit_reloc rel[4];
  memset (rel, 0, sizeof rel);
  unsigned nr = 0;
#define RELOC(bo, off) (rel[nr].submit_offset = n * 4, rel[nr].reloc_idx = (bo), \
			rel[nr].reloc_offset = (off), nr++, s[n++] = 0)
  if (yuv_variant == 1 || yuv_variant == 4)
    {
      s[n++] = LOAD (VIVS_RS_PIPE_OFFSET (0), 2); s[n++] = 0; s[n++] = 0; s[n++] = 0xdeadbeef;
    }
  if (yuv_variant == 4)
    {
      s[n++] = LOAD (VIVS_RS_CONFIG, 1); s[n++] = 0;
      s[n++] = LOAD (VIVS_RS_EXTRA_CONFIG, 1); s[n++] = 0;
    }
  if (yuv_variant == 2)
    {
      s[n++] = LOAD (VIVS_RS_PIPE_OFFSET (0), 2);
      s[n++] = 0; s[n++] = VIVS_RS_PIPE_OFFSET_Y (h / 2); s[n++] = 0xdeadbeef;
      s[n++] = LOAD (VIVS_RS_WINDOW_SIZE, 1);
      s[n++] = VIVS_RS_WINDOW_SIZE_WIDTH (w) | VIVS_RS_WINDOW_SIZE_HEIGHT (h / 2);
    }
  s[n++] = LOAD (VIVS_YUV_CONFIG, 1); s[n++] = (format << 4) | 1;
  s[n++] = LOAD (VIVS_YUV_WINDOW_SIZE, 1); s[n++] = (h << 16) | w;
  s[n++] = LOAD (VIVS_YUV_Y_BASE, 1); RELOC (0, 0);
  s[n++] = LOAD (VIVS_YUV_Y_STRIDE, 1); s[n++] = w;
  s[n++] = LOAD (VIVS_YUV_U_BASE, 1); RELOC (0, ysize);
  s[n++] = LOAD (VIVS_YUV_U_STRIDE, 1); s[n++] = format == 0 ? w / 2 : w;
  s[n++] = LOAD (VIVS_YUV_V_BASE, 1); RELOC (0, format == 0 ? ysize + csize : ysize);
  s[n++] = LOAD (VIVS_YUV_V_STRIDE, 1); s[n++] = format == 0 ? w / 2 : w;
  s[n++] = LOAD (VIVS_YUV_DEST_BASE, 1); RELOC (1, 0);
  s[n++] = LOAD (VIVS_YUV_DEST_STRIDE, 1); s[n++] = w * 2 * 4;	/* a row of 4x4 tiles */
  s[n++] = LOAD (VIVS_RS_SOURCE_STRIDE, 1); s[n++] = 0;
  s[n++] = LOAD (VIVS_RS_CLEAR_CONTROL, 1); s[n++] = 0;
  s[n++] = LOAD (VIVS_RS_KICKER, 1); s[n++] = 0xbadabeeb;
  if (yuv_variant == 3)
    {
      s[n++] = LOAD (0x03808, 1); s[n++] = 0x701;		/* GL_SEMAPHORE_TOKEN: FE from PE */
      s[n++] = 0x48000000; s[n++] = 0x701;			/* STALL */
    }
  s[n++] = LOAD (VIVS_YUV_CONFIG, 1); s[n++] = 0;
#undef RELOC
  unsigned t0 = now_cs (), to0 = stats[ST_TIMEOUTS];
  r = submit (s, n, bos, 2, rel, nr, &fence);
  r = r ? r : wait_fence (fence, 300);
  unsigned t = now_cs () - t0;
  unsigned to = stats[ST_TIMEOUTS] - to0;
  say ("  %ux%u, source format %u, way %u: the job answered %d (%u cs), timed out %u times\n",
       w, h, format, yuv_variant, r, t, to);
  int ok = 0;
  if (result (r == 0, "the tiler's job finished"))
    {
      const uint16_t *got = (const uint16_t *) dst;
      uint32_t untouched = 0;
      for (uint32_t i = 0; i < dbytes / 4; i++)
	untouched += dst[i] == 0xEEEEEEEE;
      uint32_t px = w * h;
      uint32_t tl = yuy2_compare (got, w, h, 1, 0), tls = yuy2_compare (got, w, h, 1, 1);
      uint32_t ln = yuy2_compare (got, w, h, 0, 0), lns = yuy2_compare (got, w, h, 0, 1);
      say ("  of %u pixels right as YUY2: tiled %u (U and V swapped %u), linear %u (swapped %u);"
	   " words left untouched %u of %u\n", (unsigned) px, (unsigned) tl, (unsigned) tls,
	   (unsigned) ln, (unsigned) lns, (unsigned) untouched, (unsigned) (dbytes / 4));
      say ("  the first words: %08X %08X %08X %08X %08X %08X %08X %08X\n",
	   (unsigned) dst[0], (unsigned) dst[1], (unsigned) dst[2], (unsigned) dst[3],
	   (unsigned) dst[4], (unsigned) dst[5], (unsigned) dst[6], (unsigned) dst[7]);
      say ("  wanted (tiled):  %04X%04X %04X%04X %04X%04X %04X%04X\n",
	   yuy2_px (1, 0, 0), yuy2_px (0, 0, 0), yuy2_px (3, 0, 0), yuy2_px (2, 0, 0),
	   yuy2_px (1, 1, 0), yuy2_px (0, 1, 0), yuy2_px (3, 1, 0), yuy2_px (2, 1, 0));
      ok = tl == px || tls == px || ln == px || lns == px;
      result (untouched < dbytes / 4, "the tiler wrote the buffer");
      result (ok, "the picture came out as YUY2 (one of the four layouts, every pixel)");
    }
  close_bo (dh);
  close_bo (up.handle);
  return ok;
}

static void
yuv_probe (void)
{
  say ("YUV tiler ways (kit 23): which states around the tiler let its job end\n");
  counters ("before");
  for (yuv_variant = 0; yuv_variant <= 4; yuv_variant++)
    {
      unsigned to0 = stats[ST_TIMEOUTS];
      yuv_one (64, 32, 0);
      yuv_one (256, 64, 0);
      say ("  way %u: %u timeouts\n", yuv_variant, (unsigned) (stats[ST_TIMEOUTS] - to0));
    }
  yuv_variant = 0;
  counters ("after");
}

static void
yuv_test (void)
{
  say ("YUV tiler (kit 22): an imported 4:2:0 picture to YUY2 by the GPU, the CPU idle\n");
  int has = (param (ETNAVIV_PARAM_GPU_FEATURES_0) & 0x2000) != 0;
  say ("  YUV420_TILER (features bit 13): %s\n", has ? "yes" : "no");
  if (!result (has, "the GPU has a YUV tiler"))
    return;
  counters ("before");
  yuv_one (64, 32, 0);
  yuv_one (64, 32, 1);
  yuv_one (256, 64, 0);
  yuv_one (1280, 720, 0);
  counters ("after");
  result (stats[ST_TIMEOUTS] == 0 && stats[ST_RESETS] == 0 && stats[ST_MMU_FAULTS] == 0
	  && stats[ST_BUS_ERRORS] == 0, "no timeouts, resets, MMU faults or bus errors");
}

/* (kit 23, EtnaRender 0.23) DRM_RISCOS_PRESENT_CLEAN_SRC, Strada's ask:
   a cached import the CPU writes (as Strada's frame memory), with only
   the rectangle that changed presented each round. With CLEAN_SRC the
   driver cleans what the rectangle reads out of the caches first, and
   every pixel on the screen must be the new colour; without it (0.22's
   way when the program makes no CPU_FINI), lines still dirty in the
   caches reach the screen stale, as the dashes Strada's owner saw. */
/* ---- (kit 26) the 2D core (the GC320): EtnaRender 0.26 ---- */

/* the test picture: luma a gradient, chroma one value per 16 x 16 block,
   so the chroma's siting doesn't matter away from a block's edge */
static uint8_t
tp_y (uint32_t x, uint32_t y)
{
  return (uint8_t) (16 + (x * 3 + y * 5) % 220);
}

static uint8_t
tp_u (uint32_t x, uint32_t y)
{
  return (uint8_t) (64 + ((x / 16) * 37 + (y / 16) * 11) % 128);
}

static uint8_t
tp_v (uint32_t x, uint32_t y)
{
  return (uint8_t) (64 + ((x / 16) * 13 + (y / 16) * 29) % 128);
}

static uint8_t
c8 (int v)
{
  return v < 0 ? 0 : v > 255 ? 255 : (uint8_t) v;
}

/* the references: 0 BT.601 video range, 1 BT.709 video range, 2 BT.601
   full range (&RRGGBB) */
#define G2D_REFS 3
static uint32_t
yuv_ref (int which, int y, int u, int v)
{
  int r, g, b;
  if (which == 2)
    {
      int d = u - 128, e = v - 128;
      r = (256 * y + 359 * e + 128) >> 8, g = (256 * y - 88 * d - 183 * e + 128) >> 8, b = (256 * y + 454 * d + 128) >> 8;
    }
  else
    {
      int c = y - 16, d = u - 128, e = v - 128;
      if (which == 1)
	r = (298 * c + 459 * e + 128) >> 8, g = (298 * c - 55 * d - 136 * e + 128) >> 8, b = (298 * c + 541 * d + 128) >> 8;
      else
	r = (298 * c + 409 * e + 128) >> 8, g = (298 * c - 100 * d - 208 * e + 128) >> 8, b = (298 * c + 516 * d + 128) >> 8;
    }
  return (uint32_t) c8 (r) << 16 | (uint32_t) c8 (g) << 8 | c8 (b);
}

static int
chan_err (uint32_t a, uint32_t b)
{
  int m = 0;
  for (int s = 0; s < 24; s += 8)
    {
      int d = (int) (a >> s & 255) - (int) (b >> s & 255);
      d = d < 0 ? -d : d;
      m = d > m ? d : m;
    }
  return m;
}

static const char *const g2d_why[] = { "off: *EtnaRender 2d on first", "up", "another driver has it (Geminus, IMXGC320)",
				       "no clock or power", "not a GC320", "didn't reset" };

static int
g2d_req (struct drm_riscos_etna_2d *a)
{
  return io (DRM_IOCTL_RISCOS_ETNA_2D, a);
}

#define TP_W 256
#define TP_H 64

/* the test picture into a source BO: I420 (Y, U, V) or NV12 (Y, UV).
   Its handle, or 0 */
static uint32_t
g2d_source (int nv12, uint32_t w, uint32_t h, struct drm_riscos_etna_2d *a)
{
  uint32_t ys = (w + 63) & ~63u, cs = nv12 ? ys : ys / 2;	/* (kit 38: it must be half) */
  uint32_t ybytes = ys * h, cbytes = cs * (h / 2);
  uint32_t *cpu = 0, handle = new_bo (ybytes + (nv12 ? 1 : 2) * cbytes, &cpu);
  if (!handle)
    return 0;
  uint8_t *p = (uint8_t *) cpu;
  for (uint32_t y = 0; y < h; y++)
    for (uint32_t x = 0; x < w; x++)
      p[y * ys + x] = tp_y (x, y);
  for (uint32_t y = 0; y < h / 2; y++)
    for (uint32_t x = 0; x < w / 2; x++)
      if (nv12)
	{
	  p[ybytes + y * cs + x * 2] = tp_u (x * 2, y * 2);
	  p[ybytes + y * cs + x * 2 + 1] = tp_v (x * 2, y * 2);
	}
      else
	{
	  p[ybytes + y * cs + x] = tp_u (x * 2, y * 2);
	  p[ybytes + cbytes + y * cs + x] = tp_v (x * 2, y * 2);
	}
  a->src_handle = handle;
  a->src_format = nv12 ? DRM_FORMAT_NV12 : DRM_FORMAT_YUV420;
  a->src_width = w, a->src_height = h;
  a->y_offset = 0, a->y_stride = ys;
  a->u_offset = ybytes, a->v_offset = nv12 ? 0 : ybytes + cbytes, a->c_stride = cs;
  return handle;
}

/* how a converted w x h picture (unscaled) compares with each
   reference, away from the chroma blocks' edges: the worst channel
   error, and the pixels more than 3 out. The best reference's number. */
static int
g2d_compare (const char *what, const uint32_t *px, uint32_t stride_px, uint32_t w, uint32_t h, int *worst_out)
{
  int worst[G2D_REFS] = { 0 }, best = 0;
  uint32_t off[G2D_REFS] = { 0 }, n = 0;
  static const char *const names[G2D_REFS] = { "BT.601 video", "BT.709 video", "BT.601 full" };
  for (uint32_t y = 0; y < h; y++)
    for (uint32_t x = 0; x < w; x++)
      {
	if (x % 16 < 2 || x % 16 > 13 || y % 16 < 2 || y % 16 > 13)
	  continue;
	n++;
	uint32_t got = px[y * stride_px + x] & 0xffffff;
	for (int r = 0; r < G2D_REFS; r++)
	  {
	    int e = chan_err (got, yuv_ref (r, tp_y (x, y), tp_u (x, y), tp_v (x, y)));
	    worst[r] = e > worst[r] ? e : worst[r];
	    off[r] += e > 3;
	  }
      }
  for (int r = 1; r < G2D_REFS; r++)
    if (off[r] < off[best] || (off[r] == off[best] && worst[r] < worst[best]))
      best = r;
  say ("  %s, %u pixels compared:", what, (unsigned) n);
  for (int r = 0; r < G2D_REFS; r++)
    say (" %s worst %d, %u over 3%s", names[r], worst[r], (unsigned) off[r], r + 1 < G2D_REFS ? ";" : "\n");
  say ("  closest: %s (first pixel &%06X, BT.601 video would be &%06X)\n", names[best],
       (unsigned) (px[0] & 0xffffff), (unsigned) yuv_ref (0, tp_y (0, 0), tp_u (0, 0), tp_v (0, 0)));
  *worst_out = worst[best];
  return off[best] == 0 ? best : -1 - best;
}

static void
g2d_run_report (const struct drm_riscos_etna_2d *a, int r)
{
  /* (kit 27) the interrupts EtnaRender took for the work, or ~0: its
     interrupt not claimed (the end found by looking) */
  char irqs[40];
  if (a->out[DRM_RISCOS_2D_OUT_IRQ] == ~0u)
    snprintf (irqs, sizeof irqs, "not claimed (polled)");
  else
    snprintf (irqs, sizeof irqs, "%u taken", (unsigned) a->out[DRM_RISCOS_2D_OUT_IRQ]);
  say ("  answer %d; %u us; interrupt register &%08X; interrupt 42 %s; idle &%08X; passes %u\n", r,
       (unsigned) a->out[DRM_RISCOS_2D_OUT_US], (unsigned) a->out[DRM_RISCOS_2D_OUT_ACK], irqs,
       (unsigned) a->out[DRM_RISCOS_2D_OUT_IDLE], (unsigned) a->out[DRM_RISCOS_2D_OUT_PASSES]);
}

static void
g2d_test (void)
{
  say ("The 2D core (GC320), kit 26: EtnaRender 0.26\n");
  if (driver_version < 26)
    {
      result (0, "EtnaRender 0.26 or later");
      return;
    }
  /* (the owner's setting is off by default: on for the test, off after) */
  const char *ce = sys_command ("EtnaRender 2d on");
  if (ce)
    say ("  (*EtnaRender 2d on: %s)\n", ce);
  struct drm_riscos_etna_2d a;
  memset (&a, 0, sizeof a);
  a.op = DRM_RISCOS_2D_INFO;
  int r = g2d_req (&a);
  uint32_t st = a.out[DRM_RISCOS_2D_OUT_STATE];
  say ("  state %u (%s); model &%X revision &%X date &%08X time &%08X; 2D clock %s\n", (unsigned) st,
       st <= 5 ? g2d_why[st] : "?", (unsigned) a.out[DRM_RISCOS_2D_OUT_MODEL], (unsigned) a.out[DRM_RISCOS_2D_OUT_REVISION],
       (unsigned) a.out[DRM_RISCOS_2D_OUT_DATE], (unsigned) a.out[DRM_RISCOS_2D_OUT_TIME],
       a.out[DRM_RISCOS_2D_OUT_CLOCK] == 2 ? "turned on by EtnaRender" : a.out[DRM_RISCOS_2D_OUT_CLOCK] == 1 ? "found on" : "?");
  uint32_t f = a.out[DRM_RISCOS_2D_OUT_FEATURES], m0 = a.out[DRM_RISCOS_2D_OUT_MINOR0], m1 = a.out[DRM_RISCOS_2D_OUT_MINOR0 + 1];
  uint32_t m2 = a.out[DRM_RISCOS_2D_OUT_MINOR0 + 2], m3 = a.out[DRM_RISCOS_2D_OUT_MINOR0 + 3];
  say ("  features &%08X, minor &%08X &%08X &%08X &%08X\n", (unsigned) f, (unsigned) m0, (unsigned) m1, (unsigned) m2,
       (unsigned) m3);
  say ("  YUV420_SCALER %d, 2DPE20 %d, SUPER_TILED %d, 2D_DITHER %d, NEW_2D %d, 2D_TILING %d, YUV_STANDARD %d,\n"
       "  YUV_CONVERSION %d, 2D_MULTI_SOURCE_BLT_EX %d\n",
       !!(f & (1u << 6)), !!(m0 & (1u << 7)), !!(m0 & (1u << 12)), !!(m1 & (1u << 16)), !!(m1 & (1u << 18)),
       !!(m2 & (1u << 17)), !!(m2 & (1u << 20)), !!(m2 & (1u << 22)), !!(m3 & (1u << 2)));
  if (!result (r == 0 && st == 1, "the 2D core up"))
    {
      sys_command ("EtnaRender 2d off");
      return;
    }

  /* a clear */
  uint32_t *cpu = 0, dh = new_bo (TP_W * TP_H * 4, &cpu);
  if (!result (dh != 0, "a buffer for it"))
    return;
  for (uint32_t i = 0; i < TP_W * TP_H; i++)
    cpu[i] = 0x5a5a5a5a;
  memset (&a, 0, sizeof a);
  a.op = DRM_RISCOS_2D_CLEAR;
  a.dst_handle = dh, a.dst_stride = TP_W * 4, a.dst_width = TP_W, a.dst_height = TP_H / 2;
  a.colour = 0xff336699;
  r = g2d_req (&a);
  say ("A clear by the 2D core, %u x %u of a %u x %u buffer\n", TP_W, TP_H / 2, TP_W, TP_H);
  g2d_run_report (&a, r);
  uint32_t wrong = 0, outside = 0;
  for (uint32_t i = 0; i < TP_W * TP_H; i++)
    if (i < TP_W * TP_H / 2)
      wrong += cpu[i] != 0xff336699u;
    else
      outside += cpu[i] != 0x5a5a5a5au;
  say ("  %u pixels not the colour (first &%08X), %u touched below it\n", (unsigned) wrong, (unsigned) cpu[0],
       (unsigned) outside);
  result (r == 0 && !wrong, "every pixel cleared");
  result (r == 0 && !outside, "nothing below the clear touched");
  result (r == 0 && (a.out[DRM_RISCOS_2D_OUT_ACK] & 2), "its event in the interrupt register");
  result (r == 0 && a.out[DRM_RISCOS_2D_OUT_IRQ] != ~0u && a.out[DRM_RISCOS_2D_OUT_IRQ] >= 1,
	  "its interrupt (42) claimed and taken");

  /* conversions at the same size: I420 601, 709, the YUVRGB bit, NV12 */
  static const struct { int nv12; uint32_t flags; const char *what; int want; } conv[] = {
    { 0, 0, "I420 to A8R8G8B8, BT.601", 0 },
    { 0, DRM_RISCOS_2D_F_BT709, "I420, BT.709 asked for", 1 },
    { 0, DRM_RISCOS_2D_F_YUVRGB, "I420, BT.601, YUVRGB set too", 0 },
    { 0, DRM_RISCOS_2D_F_BT709 | DRM_RISCOS_2D_F_YUVRGB, "I420, BT.709, YUVRGB set too", 1 },
    { 0, DRM_RISCOS_2D_F_NO_PE_CONTROL, "I420, DE_PE_CONTROL not written", -1 },
    { 1, 0, "NV12, BT.601", 0 },
  };
  int bt709_ok = 0;
  for (unsigned k = 0; k < sizeof conv / sizeof conv[0]; k++)
    {
      memset (&a, 0, sizeof a);
      uint32_t sh = g2d_source (conv[k].nv12, TP_W, TP_H, &a);
      if (!sh)
	{
	  result (0, "a source buffer");
	  break;
	}
      for (uint32_t i = 0; i < TP_W * TP_H; i++)
	cpu[i] = 0x5a5a5a5a;
      a.op = DRM_RISCOS_2D_YUV, a.flags = conv[k].flags;
      a.dst_handle = dh, a.dst_stride = TP_W * 4, a.dst_width = TP_W, a.dst_height = TP_H;
      r = g2d_req (&a);
      say ("%s, %u x %u\n", conv[k].what, TP_W, TP_H);
      g2d_run_report (&a, r);
      int worst = 0, best = r ? -9 : g2d_compare ("the result", cpu, TP_W, TP_W, TP_H, &worst);
      if (conv[k].want >= 0)
	{
	  int ok = r == 0 && best == conv[k].want;
	  if (conv[k].want == 1)
	    bt709_ok |= ok;
	  if (conv[k].want == 0 || k == 1)
	    result (ok, conv[k].want == 1 ? "BT.709 honoured (within 3 of the reference)"
		    : conv[k].nv12 ? "NV12 converted (within 3 of BT.601)" : "converted (within 3 of BT.601)");
	  else
	    say ("  (%s)\n", ok ? "BT.709 this way" : "not BT.709 this way either");
	}
      close_bo (sh);
    }
  if (!bt709_ok)
    say ("  BT.709 wasn't honoured any way tried: this core may convert BT.601 only\n");

  /* full range: refused */
  memset (&a, 0, sizeof a);
  uint32_t sh = g2d_source (0, TP_W, TP_H, &a);
  a.op = DRM_RISCOS_2D_YUV, a.flags = DRM_RISCOS_2D_F_FULL_RANGE;
  a.dst_handle = dh, a.dst_stride = TP_W * 4, a.dst_width = TP_W, a.dst_height = TP_H;
  result (g2d_req (&a) == -22, "full range refused (EINVAL)");

  /* the tiled destination: which layout comes out */
  say ("A tiled destination (DE_DEST_CONFIG TILED), %u x %u\n", TP_W, TP_H);
  static const struct { uint32_t flags, stride; const char *what; } til[] = {
    { DRM_RISCOS_2D_F_DST_TILED, TP_W * 4, "TILED, stride a pixel row's" },
    { DRM_RISCOS_2D_F_DST_TILED, TP_W * 16, "TILED, stride a tile row's" },
    { DRM_RISCOS_2D_F_DST_TILED | DRM_RISCOS_2D_F_DST_MINOR_TILED, TP_W * 4, "TILED and MINOR_TILED" },
  };
  int tiled_ok = 0;
  uint32_t *tcpu = 0, th = new_bo (TP_W * TP_H * 16, &tcpu);
  for (unsigned k = 0; th && k < sizeof til / sizeof til[0]; k++)
    {
      for (uint32_t i = 0; i < TP_W * TP_H * 4; i++)
	tcpu[i] = 0x5a5a5a5a;
      a.flags = til[k].flags, a.dst_handle = th, a.dst_stride = til[k].stride;
      r = g2d_req (&a);
      say ("  %s:\n", til[k].what);
      g2d_run_report (&a, r);
      /* which layout: Mesa's 4x4 tiles (tile rows 4 x the pixel row), the
	 same with the stride as the tile row, or plain rows */
      uint32_t match[3] = { 0, 0, 0 }, n = 0;
      for (uint32_t y = 2; y < TP_H; y += 16)
	for (uint32_t x = 2; x < TP_W; x += 5)
	  {
	    if (x % 16 < 2 || x % 16 > 13)
	      continue;
	    uint32_t want = yuv_ref (0, tp_y (x, y), tp_u (x, y), tp_v (x, y));
	    uint32_t mesa = (y / 4) * (TP_W * 16) / 4 + (x / 4) * 16 + (y % 4) * 4 + x % 4;
	    uint32_t tilerow = (y / 4) * (til[k].stride / 4) + (x / 4) * 16 + (y % 4) * 4 + x % 4;
	    uint32_t linear = y * (til[k].stride / 4) + x;
	    n++;
	    match[0] += mesa < TP_W * TP_H * 4 && chan_err (tcpu[mesa], want) <= 3;
	    match[1] += tilerow < TP_W * TP_H * 4 && chan_err (tcpu[tilerow], want) <= 3;
	    match[2] += linear < TP_W * TP_H * 4 && chan_err (tcpu[linear], want) <= 3;
	  }
      say ("  of %u pixels looked at: %u where Mesa's 4x4 tiles put them, %u where tiles with this stride\n"
	   "  as the tile row's put them, %u where plain rows put them\n", (unsigned) n, (unsigned) match[0],
	   (unsigned) match[1], (unsigned) match[2]);
      if (r == 0 && match[0] == n && til[k].stride == TP_W * 4)
	tiled_ok = 1;
      if (r == 0 && match[1] == n && til[k].stride == TP_W * 16)
	tiled_ok = 2;
    }
  if (th)
    close_bo (th);
  say ("  so: %s\n", tiled_ok == 1 ? "the GC320 writes Mesa's 4x4 tiled layout (stride a pixel row's): one pass for GL"
       : tiled_ok == 2 ? "the GC320 writes 4x4 tiles with the stride taken as a tile row's: one pass for GL"
       : "no 4x4 tiled layout came out: GL needs the RS pass");
  result (1, "the tiled destination looked at (see above)");

  /* scaled: 256 x 64 -> 320 x 96 (two passes) and -> 128 x 64 (one) */
  static const struct { uint32_t w, h; } sc[] = { { 320, 96 }, { 128, 64 } };
  uint32_t *scpu = 0, sdh = new_bo (320 * 96 * 4, &scpu);
  for (unsigned k = 0; sdh && k < 2; k++)
    {
      a.flags = 0, a.dst_handle = sdh, a.dst_stride = sc[k].w * 4, a.dst_width = sc[k].w, a.dst_height = sc[k].h;
      r = g2d_req (&a);
      say ("Scaled to %u x %u\n", (unsigned) sc[k].w, (unsigned) sc[k].h);
      g2d_run_report (&a, r);
      uint32_t near = 0, n = 0;
      for (uint32_t y = 0; y < sc[k].h; y++)
	for (uint32_t x = 0; x < sc[k].w; x++)
	  {
	    uint32_t sx = x * TP_W / sc[k].w, sy = y * TP_H / sc[k].h, got = scpu[y * sc[k].w + x] & 0xffffff;
	    if (sx % 16 < 2 || sx % 16 > 13 || sy % 16 < 2 || sy % 16 > 13)
	      continue;
	    n++;
	    int hit = 0;
	    for (int dy = -1; dy <= 1 && !hit; dy++)
	      for (int dx = -1; dx <= 1 && !hit; dx++)
		hit = chan_err (got, yuv_ref (0, tp_y (sx + dx, sy + dy), tp_u (sx, sy), tp_v (sx, sy))) <= 4;
	    near += hit;
	  }
      say ("  %u of %u pixels within 4 of a source pixel next to where it maps\n", (unsigned) near, (unsigned) n);
      result (r == 0 && n && near * 100 >= n * 95, "the scaled picture (95% or more)");
    }
  if (sdh)
    close_bo (sdh);

  /* to the screen */
  const char *e = sys_screen (&scr.base, &scr.stride, &scr.width, &scr.height, &scr.bpp, &scr.rgb, &scr.is565);
  if (!e && scr.bpp == 4)
    {
      const uint32_t X0 = 64, Y0 = 64;
      a.flags = DRM_RISCOS_2D_F_DST_SCREEN, a.dst_handle = 0, a.dst_x = X0, a.dst_y = Y0;
      a.dst_width = TP_W, a.dst_height = TP_H, a.dst_stride = 0;
      dirty (X0, Y0, TP_W, TP_H);
      r = g2d_req (&a);
      say ("Onto the screen at (%u, %u), %u x %u\n", (unsigned) X0, (unsigned) Y0, TP_W, TP_H);
      g2d_run_report (&a, r);
      uint32_t wrong = 0, n = 0;
      for (uint32_t y = 0; y < TP_H; y++)
	for (uint32_t x = 0; x < TP_W; x++)
	  {
	    if (x % 16 < 2 || x % 16 > 13 || y % 16 < 2 || y % 16 > 13)
	      continue;
	    n++;
	    uint32_t want = scr_colour (yuv_ref (0, tp_y (x, y), tp_u (x, y), tp_v (x, y)));
	    wrong += chan_err (scr_px (X0 + x, Y0 + y), want) > 3;
	  }
      say ("  %u of %u pixels more than 3 out\n", (unsigned) wrong, (unsigned) n);
      result (r == 0 && !wrong, "the picture on the screen");
    }
  else
    say ("  (not onto the screen: %s)\n", e ? e : "a 32 bpp screen wanted");

  /* the time: 1280 x 720 at its size, and down to 960 x 540 */
  memset (&a, 0, sizeof a);
  if (sh)
    close_bo (sh);
  sh = g2d_source (0, 1280, 720, &a);
  uint32_t *bcpu = 0, bh = sh ? new_bo (1280 * 720 * 4, &bcpu) : 0;
  static const struct { uint32_t w, h; } tm[] = { { 1280, 720 }, { 960, 540 } };
  for (unsigned k = 0; bh && k < 2; k++)
    {
      a.op = DRM_RISCOS_2D_YUV, a.flags = 0, a.dst_handle = bh;
      a.dst_stride = tm[k].w * 4, a.dst_width = tm[k].w, a.dst_height = tm[k].h;
      uint32_t best = ~0u;
      for (int i = 0; i < 10; i++)
	{
	  r = g2d_req (&a);
	  if (r)
	    break;
	  best = a.out[DRM_RISCOS_2D_OUT_US] < best ? a.out[DRM_RISCOS_2D_OUT_US] : best;
	}
      say ("1280 x 720 I420 to %u x %u: answer %d, best of 10 %u us", (unsigned) tm[k].w, (unsigned) tm[k].h, r,
	   (unsigned) best);
      if (!r && best && best != ~0u)
	say (" (%u frames a second)", (unsigned) (1000000u / best));
      say ("\n");
      result (r == 0, k ? "720p scaled to 540p" : "720p converted");
    }
  if (bh)
    close_bo (bh);
  if (sh)
    close_bo (sh);
  close_bo (dh);
  sys_command ("EtnaRender 2d off");
  memset (&a, 0, sizeof a);
  a.op = DRM_RISCOS_2D_CLEAR;
  result (g2d_req (&a) == -19 && a.out[DRM_RISCOS_2D_OUT_STATE] == 0, "off again: refused (ENODEV)");
  e = sys_redraw (dirty_x0, dirty_y0, dirty_x1 - dirty_x0, dirty_y1 - dirty_y0);
  if (e)
    say ("  (the screen not redrawn: %s)\n", e);
  result (stats[ST_TIMEOUTS] == 0 && stats[ST_RESETS] == 0 && stats[ST_MMU_FAULTS] == 0
	  && stats[ST_BUS_ERRORS] == 0, "no timeouts, resets, MMU faults or bus errors on the 3D core");
}

/* ---- (kit 27) EtnaRender 0.27: the 2D core's queue, fences and
   interrupt; RISC3D's YUV present ---- */

/* the pixels of an unscaled conversion more than 3 out of BT.601 (the
   middles of the blocks) */
static uint32_t
g2d_compare_quiet (const uint32_t *px, uint32_t w, uint32_t h)
{
  uint32_t off = 0;
  for (uint32_t y = 0; y < h; y++)
    for (uint32_t x = 0; x < w; x++)
      if (x % 16 >= 2 && x % 16 <= 13 && y % 16 >= 2 && y % 16 <= 13)
	off += chan_err (px[y * w + x] & 0xffffff, yuv_ref (0, tp_y (x, y), tp_u (x, y), tp_v (x, y))) > 3;
  return off;
}

/* stripes one pixel wide (Y 16 / 235, grey): what bilinear scaling
   turns to greys between, nearest doesn't */
static uint32_t
g2d_stripes (uint32_t w, uint32_t h, struct drm_riscos_etna_2d *a, int rows)
{
  uint32_t ys = (w + 63) & ~63u, cs = ys / 2, ybytes = ys * h, cbytes = cs * (h / 2);
  uint32_t *cpu = 0, handle = new_bo (ybytes + 2 * cbytes, &cpu);
  if (!handle)
    return 0;
  uint8_t *p = (uint8_t *) cpu;
  for (uint32_t y = 0; y < h; y++)
    for (uint32_t x = 0; x < w; x++)
      p[y * ys + x] = ((rows ? y : x) & 1) ? 235 : 16;
  memset (p + ybytes, 128, 2 * cbytes);
  a->src_handle = handle, a->src_format = DRM_FORMAT_YUV420, a->src_width = w, a->src_height = h;
  a->y_offset = 0, a->y_stride = ys, a->u_offset = ybytes, a->v_offset = ybytes + cbytes, a->c_stride = cs;
  return handle;
}

/* of a stripes picture scaled: the pixels neither near black nor near
   white (greys between), in hundredths */
static uint32_t
greys (const uint32_t *px, uint32_t stride_px, uint32_t w, uint32_t h)
{
  uint32_t n = 0, mid = 0;
  for (uint32_t y = 0; y < h; y++)
    for (uint32_t x = 1; x + 1 < w; x++)
      {
	uint32_t g = px[y * stride_px + x] >> 8 & 0xff;
	n++;
	mid += g > 24 && g < 231;
      }
  return n ? mid * 100 / n : 0;
}

/* the 2D core on, as RISC3D's Configure would turn it on (settings,
   reason 8): 1 by the setting, 2 by *EtnaRender 2d (the build machine),
   0 not at all */
static int
video2d (int on)
{
  uint32_t in[6] = { 1, 0, (uint32_t) on, 0, 0, 0 }, o[7];
  static const char key[] = "video2d";
  in[1] = (uint32_t) (uintptr_t) key;
  const char *e = sys_r3d (8, in, o);
  if (!e)
    return 1;
  e = sys_command (on ? "EtnaRender 2d on" : "EtnaRender 2d off");
  return e ? 0 : 2;
}

static void
caps_look (int want_yuv)
{
  struct r3d_gpu_caps c;
  memset (&c, 0, sizeof c);
  uint32_t in[6] = { (uint32_t) file, (uint32_t) (uintptr_t) &c, sizeof c, 0, 0, 0 }, o[7];
  const char *e = sys_r3d (R3D_DRIVER_CAPS, in, o);
  if (e)
    {
      say ("  (RISC3D_GPUCaps: %s)\n", e);
      return;
    }
  say ("  RISC3D_GPUCaps: formats &%X, present flags &%X, features &%X\n", (unsigned) c.formats,
       (unsigned) c.present_flags, (unsigned) c.features);
  int yuv = (c.formats & R3D_CAPS_FMT_I420) && (c.present_flags & R3D_PRESENT_SCALE)
    && (c.present_flags & R3D_PRESENT_BILINEAR) && (c.present_flags & R3D_PRESENT_BT709);
  if (want_yuv)
    result (yuv && (c.formats & R3D_CAPS_FMT_NV12) && !(c.features & R3D_CAPS_2D_GONE),
	    "caps: I420 and NV12 presents, SCALE, BILINEAR and BT709 (the setting on)");
  else
    result (!(c.formats & (R3D_CAPS_FMT_I420 | R3D_CAPS_FMT_NV12)) && !(c.present_flags & R3D_PRESENT_SCALE),
	    "caps: no YUV presents (the setting off)");
  if (driver_version >= 29)
    {
      say ("  (0.29) %u bytes filled; convert_layouts &%X\n", (unsigned) o[2], (unsigned) c.convert_layouts);
      if (want_yuv)
	result (o[2] == 44 && (c.features & R3D_CAPS_CONVERT) && c.convert_layouts == 1,
		"caps: 44 bytes, CONVERT, convert_layouts linear (the setting on)");
      else
	result (o[2] == 44 && !(c.features & R3D_CAPS_CONVERT), "caps: 44 bytes, no CONVERT (the setting off)");
    }
}

/* a YUV present (RISC3D_Present, reason 9) of the test picture */
static int
yuv_present (uint32_t handle, const struct drm_riscos_etna_2d *src, uint32_t flags, uint32_t sw, uint32_t sh,
	     const int32_t (*rects)[6], uint32_t n, uint32_t in_fence, uint32_t *fence)
{
  /* (the block and rectangles where a 32-bit address reaches) */
  struct r3d_present *bp = sys_low ();
  if (!bp || n > 64)
    return -12;
  int32_t (*rc)[6] = (int32_t (*)[6]) (bp + 1);
  memcpy (rc, rects, n * sizeof *rc);
  struct r3d_present b;
  memset (&b, 0, sizeof b);
  b.size = sizeof b;
  b.handle = handle;
  b.format = src->src_format == DRM_FORMAT_NV12 ? R3D_FORMAT_NV12 : R3D_FORMAT_YU12;
  b.layout = R3D_LAYOUT_LINEAR;
  b.pitch = src->y_stride, b.pitch2 = src->c_stride;
  b.plane1 = src->u_offset, b.plane2 = src->v_offset;
  b.width = src->src_width, b.height = src->src_height;
  b.flags = flags | R3D_PRESENT_FENCE | (in_fence ? R3D_PRESENT_IN_FENCE : 0);
  b.in_sync = in_fence;
  if (sw)
    b.flags |= R3D_PRESENT_SCALE, b.scaled_width = sw, b.scaled_height = sh;
  b.rect_count = n, b.rects = (uint32_t) (uintptr_t) rc;
  *bp = b;
  uint32_t in[6] = { (uint32_t) file, (uint32_t) (uintptr_t) bp, 0, 0, 0, 0 }, o[7];
  const char *e = sys_r3d (R3D_DRIVER_PRESENT, in, o);
  b = *bp;
  if (e)
    {
      say ("  (RISC3D_Present: %s)\n", e);
      return -38;
    }
  *fence = o[1];
  if ((int) o[0] == 0 && b.fence != o[1])
    say ("  (the block's fence %u, r1's %u)\n", (unsigned) b.fence, (unsigned) o[1]);
  return (int) o[0];
}

static int
r3d_wait (uint32_t fence, uint32_t cs)
{
  uint32_t in[6] = { (uint32_t) file, fence, cs, 0, 0, 0 }, o[7];
  const char *e = sys_r3d (R3D_DRIVER_WAIT, in, o);
  return e ? wait_fence (fence, cs) : (int) o[0];
}

/* the screen's pixels (x0, y0) w x h against the test picture (scaled
   from TP_W x TP_H to sw x sh, nearest: the middles of its blocks
   only): those more than 4 out */
static uint32_t
screen_vs_picture (uint32_t x0, uint32_t y0, uint32_t w, uint32_t h, uint32_t fx, uint32_t fy, uint32_t sw,
		   uint32_t sh, uint32_t *n_out)
{
  uint32_t wrong = 0, n = 0;
  for (uint32_t y = 0; y < h; y++)
    for (uint32_t x = 0; x < w; x++)
      {
	uint32_t px = (fx + x) * TP_W / sw, py = (fy + y) * TP_H / sh;
	if (px % 16 < 3 || px % 16 > 12 || py % 16 < 3 || py % 16 > 12)
	  continue;
	n++;
	uint32_t want = scr_colour (yuv_ref (0, tp_y (px, py), tp_u (px, py), tp_v (px, py)));
	wrong += chan_err (scr_px (x0 + x, y0 + y), want) > 4;
      }
  *n_out = n;
  return wrong;
}

/* (kit 30) RISC3D_Convert, driver reason 16 (EtnaRender 0.29) */
static int
r3d_convert_call (struct r3d_convert *cv, uint32_t *fence)
{
  struct r3d_convert *bp = sys_low ();
  if (!bp)
    return -12;
  *bp = *cv;
  uint32_t in[6] = { (uint32_t) file, (uint32_t) (uintptr_t) bp, 0, 0, 0, 0 }, o[7];
  const char *e = sys_r3d (R3D_DRIVER_CONVERT, in, o);
  if (e)
    {
      say ("  (RISC3D_Convert: %s)\n", e);
      return -38;
    }
  *cv = *bp;
  *fence = o[1];
  return (int) o[0];
}

static void
convert_block (struct r3d_convert *cv, const struct drm_riscos_etna_2d *src, uint32_t dh, uint32_t dw, uint32_t dhh)
{
  memset (cv, 0, sizeof *cv);
  cv->size = sizeof *cv;
  cv->src_handle = src->src_handle;
  cv->src_format = src->src_format == DRM_FORMAT_NV12 ? R3D_FORMAT_NV12 : R3D_FORMAT_YU12;
  cv->src_offset = src->y_offset, cv->src_pitch = src->y_stride;
  cv->plane1 = src->u_offset, cv->plane2 = src->v_offset, cv->pitch2 = src->c_stride;
  cv->src_width = src->src_width, cv->src_height = src->src_height;
  cv->dst_handle = dh, cv->dst_pitch = dw * 4, cv->dst_format = DRM_FORMAT_XRGB8888;
  cv->dst_width = dw, cv->dst_height = dhh;
  cv->flags = R3D_CONVERT_FENCE;
}

static void
convert_tests (uint32_t sh, const struct drm_riscos_etna_2d *a, uint32_t dh, uint32_t *dc)
{
  say ("RISC3D_Convert (reason 16, kit 30)\n");
  struct r3d_convert cv;
  uint32_t f = 0;
  (void) sh;
  /* the whole picture */
  memset (dc, 0x5a, TP_W * TP_H * 4);
  convert_block (&cv, a, dh, TP_W, TP_H);
  int r = r3d_convert_call (&cv, &f);
  int w = r ? -1 : r3d_wait (f, 300);
  say ("  the whole %u x %u: answer %d, fence %u (block %u), wait %d\n", TP_W, TP_H, r, (unsigned) f,
       (unsigned) cv.fence, w);
  result (!r && f && cv.fence == f && !w && g2d_compare_quiet (dc, TP_W, TP_H) == 0,
	  "converted, the fence in r1 and the block (within 3 of BT.601)");
  /* a part: (32, 16) 128 x 32, then (40, 18) 96 x 30, at its size; then
     the first scaled to 192 x 48. (Kit 31) the three ways a part can
     be given to the GC320 (*EtnaRender 2d crop 0-2), so the Results
     show which are right; 0, EtnaRender's own, must be */
  static const struct { uint32_t x, y, w, h, dw, dh; } part[] = {
    { 32, 16, 128, 32, 128, 32 }, { 40, 18, 96, 30, 96, 30 }, { 32, 16, 128, 32, 192, 48 } };
  static const char *const mode_name[3] = { "the VR's source rectangle and origin",
    "the source rectangle, origin 0", "the planes' addresses moved (0.29)" };
  int mode0_ok = 1;
  for (int mode = 0; mode < 3; mode++)
    {
      char cmd[40];
      snprintf (cmd, sizeof cmd, "EtnaRender 2d crop %d", mode);
      sys_command (cmd);
      uint32_t offs[3] = { 0, 0, 0 }, ns[3] = { 0, 0, 0 };
      int rs[3];
      for (int k = 0; k < 3; k++)
	{
	  memset (dc, 0x5a, TP_W * TP_H * 4);
	  convert_block (&cv, a, dh, part[k].dw, part[k].dh);
	  cv.src_x = part[k].x, cv.src_y = part[k].y, cv.src_width = part[k].w, cv.src_height = part[k].h;
	  rs[k] = r3d_convert_call (&cv, &f);
	  if (!rs[k] && !r3d_wait (f, 300))
	    for (uint32_t y = 0; y < part[k].dh; y++)
	      for (uint32_t x = 0; x < part[k].dw; x++)
		{
		  uint32_t sx = part[k].x + x * part[k].w / part[k].dw, sy = part[k].y + y * part[k].h / part[k].dh;
		  if (sx % 16 < 3 || sx % 16 > 12 || sy % 16 < 3 || sy % 16 > 12)
		    continue;
		  ns[k]++;
		  int e = 99;
		  for (int dy = -1; dy <= 1; dy++)
		    for (int dx = -1; dx <= 1; dx++)
		      {
			int e2 = chan_err (dc[y * part[k].dw + x] & 0xffffff,
					   yuv_ref (0, tp_y (sx + dx, sy + dy), tp_u (sx, sy), tp_v (sx, sy)));
			e = e2 < e ? e2 : e;
		      }
		  offs[k] += e > 4;
		}
	}
      say ("  parts, %s (crop %d): answers %d %d %d; more than 4 out: %u of %u, %u of %u, %u of %u (scaled)\n",
	   mode_name[mode], mode, rs[0], rs[1], rs[2], (unsigned) offs[0], (unsigned) ns[0], (unsigned) offs[1],
	   (unsigned) ns[1], (unsigned) offs[2], (unsigned) ns[2]);
      if (mode == 0)
	for (int k = 0; k < 3; k++)
	  mode0_ok &= !rs[k] && ns[k] && offs[k] * 100 <= ns[k];
    }
  sys_command ("EtnaRender 2d crop 0");
  result (mode0_ok, "parts of the frame converted, at their size and scaled (99%)");
  /* refused */
  convert_block (&cv, a, dh, TP_W, TP_H);
  cv.flags |= R3D_CONVERT_FULL_RANGE;
  int r1 = r3d_convert_call (&cv, &f);
  convert_block (&cv, a, dh, TP_W, TP_H);
  cv.dst_layout = 5;
  int r2 = r3d_convert_call (&cv, &f);
  convert_block (&cv, a, dh, TP_W, TP_H);
  cv.dst_pitch = TP_W * 4 + 16;
  int r3 = r3d_convert_call (&cv, &f);
  say ("  full range %d, a tiled destination %d, a pitch not a multiple of 64 %d\n", r1, r2, r3);
  result (r1 == -22 && r2 == -22 && r3 == -22, "refused (EINVAL): full range, tiled, the pitch");
  /* its in-fence: a 3D clear of the destination first, 10 rounds */
  uint32_t bad = 0;
  for (int k = 0; k < 10; k++)
    {
      uint32_t f3 = 0;
      if (clear (dh, 0, TP_W, TP_H, 0xff00ff00u, &f3))
	{
	  bad++;
	  continue;
	}
      convert_block (&cv, a, dh, TP_W, TP_H);
      cv.in_fence = f3;
      if (r3d_convert_call (&cv, &f) || r3d_wait (f, 300))
	{
	  bad++;
	  continue;
	}
      bad += g2d_compare_quiet (dc, TP_W, TP_H) != 0;
    }
  result (!bad, "with a 3D clear's fence as its in-fence: the conversion last, 10 rounds");
  /* the other way: a 720p conversion, then at once a 3D clear of the
     same buffer: the clear held in the queue until the conversion has
     ended (0.29), not waited for in the submit */
  struct drm_riscos_etna_2d big;
  memset (&big, 0, sizeof big);
  uint32_t bs = g2d_source (0, 1280, 720, &big);
  uint32_t *bc = 0, bh = bs ? new_bo (1280 * 720 * 4, &bc) : 0;
  uint32_t held0 = stats[ST_JOBS_HELD_2D], wrong = 0, fails = 0;
  for (int k = 0; bh && k < 10; k++)
    {
      convert_block (&cv, &big, bh, 1280, 720);
      uint32_t f3 = 0, colour = 0xff000000u | (uint32_t) (k * 0x111111);
      if (r3d_convert_call (&cv, &f) || clear (bh, 0, 1280, 720, colour, &f3) || wait_fence (f3, 300))
	{
	  fails++;
	  continue;
	}
      for (uint32_t i = 0; i < 1280 * 720; i += 997)
	wrong += bc[i] != colour;
    }
  uint32_t held = stats[ST_JOBS_HELD_2D] - held0;
  say ("  a 720p conversion, then a 3D clear of the same buffer at once (10 rounds): %u clears held for it,\n"
       "  %u sampled pixels not the clear's colour, %u refused\n", (unsigned) held, (unsigned) wrong, (unsigned) fails);
  result (bh && !fails && !wrong, "the 3D clear landed after the 2D conversion every time");
  result (held >= 1, "... held in the queue for it (not waited for in the submit)");
  if (bh)
    close_bo (bh);
  if (bs)
    close_bo (bs);
  /* the time: 720p converted, queued, ten at once */
  bs = g2d_source (0, 1280, 720, &big);
  bh = bs ? new_bo (1280 * 720 * 4, &bc) : 0;
  unsigned t0 = now_cs ();
  uint32_t last = 0;
  for (int k = 0; bh && k < 10; k++)
    {
      convert_block (&cv, &big, bh, 1280, 720);
      fails += r3d_convert_call (&cv, &f) != 0;
      last = f;
    }
  r3d_wait (last, 300);
  unsigned dt = now_cs () - t0;
  say ("  10 converts of 1280 x 720, queued: %u cs\n", dt);
  if (bh)
    close_bo (bh);
  if (bs)
    close_bo (bs);
}

static void
video_test (void)
{
  say ("The 2D core for video, kits 27 and 28: EtnaRender 0.28's queue, fences, interrupt and YUV presents\n");
  if (driver_version < 28)
    {
      result (0, "EtnaRender 0.28 or later");
      return;
    }
  caps_look (0);
  int how = video2d (1);
  say ("  the 2D core turned on %s\n", how == 1 ? "by the setting video2d (RISC3D's reason 8)"
       : how == 2 ? "by *EtnaRender 2d on" : "(couldn't be)");
  if (!result (how != 0, "the setting video2d on"))
    return;
  struct drm_riscos_etna_2d a;
  memset (&a, 0, sizeof a);
  a.op = DRM_RISCOS_2D_INFO;
  if (!result (g2d_req (&a) == 0 && a.out[DRM_RISCOS_2D_OUT_STATE] == 1, "the 2D core up"))
    {
      video2d (0);
      return;
    }
  caps_look (1);

  /* 0.26's request (140 bytes) still taken */
  memset (&a, 0, sizeof a);
  uint32_t sh = g2d_source (0, TP_W, TP_H, &a);
  uint32_t *cpu = 0, dh = new_bo (TP_W * TP_H * 4, &cpu);
  if (!result (sh && dh, "buffers"))
    return;
  a.op = DRM_RISCOS_2D_YUV, a.dst_handle = dh, a.dst_stride = TP_W * 4, a.dst_width = TP_W, a.dst_height = TP_H;
  memset (cpu, 0x5a, TP_W * TP_H * 4);
  int worst = 0;
  int r = io (_IOC (_IOC_READ | _IOC_WRITE, DRM_RISCOS_IOCTL_BASE, 0x20, DRM_RISCOS_2D_V1_SIZE), &a);
  result (r == 0 && g2d_compare ("0.26's 140-byte request", cpu, TP_W, TP_W, TP_H, &worst) == 0,
	  "0.26's request (140 bytes) still converts");

  /* the queue: 6 conversions at once (F_ASYNC), each its own
     destination; their fences in order; the last waited for */
  say ("Six conversions queued at once (F_ASYNC)\n");
  uint32_t *qc[6], qh[6], qf[6], j0 = stats[ST_G2D_JOBS], i0 = stats[ST_G2D_IRQ_SEEN];
  int qr = 0, inorder = 1;
  for (int k = 0; k < 6; k++)
    {
      qh[k] = new_bo (TP_W * TP_H * 4, &qc[k]);
      memset (qc[k], 0x5a, TP_W * TP_H * 4);
      a.dst_handle = qh[k], a.flags = DRM_RISCOS_2D_F_ASYNC | (k & 1 ? DRM_RISCOS_2D_F_BT709 : 0);
      a.fence = 0;
      int rr = g2d_req (&a);
      qf[k] = a.fence;
      qr |= rr || !qf[k];
      if (k && (int32_t) (qf[k] - qf[k - 1]) <= 0)
	inorder = 0;
    }
  uint32_t early = 0;
  for (int k = 0; k < 6; k++)
    early += r3d_wait (qf[k], 0) == 0;
  say ("  fences %u..%u; %u of 6 ended when looked at straight away\n", (unsigned) qf[0], (unsigned) qf[5],
       (unsigned) early);
  int wr = r3d_wait (qf[5], 300);
  result (!qr && inorder, "six queued, each a fence, in order");
  result (wr == 0, "the last fence waited for (RISC3D_Wait)");
  uint32_t good = 0;
  for (int k = 0; k < 6; k++)
    {
      int w2 = 0;
      good += r3d_wait (qf[k], 0) == 0 && g2d_compare (k & 1 ? "BT.709" : "BT.601", qc[k], TP_W, TP_W, TP_H, &w2)
	== (k & 1);
    }
  result (good == 6, "all six right once their fences passed");
  uint32_t jobs = stats[ST_G2D_JOBS] - j0, irqs = stats[ST_G2D_IRQ_SEEN] - i0;
  say ("  %u jobs run, %u interrupts taken\n", (unsigned) jobs, (unsigned) irqs);
  result (jobs >= 6 && irqs >= 6, "an interrupt for each");
  /* an etnaviv wait (DRM_ETNAVIV_WAIT_FENCE) on a 2D fence too */
  a.dst_handle = qh[0], a.flags = DRM_RISCOS_2D_F_ASYNC;
  r = g2d_req (&a);
  result (r == 0 && a.fence && wait_fence (a.fence, 300) == 0, "a 2D fence waited for as an etnaviv fence");

  /* 3D then 2D: a 3D clear of a buffer, then a conversion into it with
     the clear's fence as its in-fence. 20 rounds: the conversion must
     land last */
  say ("A 3D clear, then a 2D conversion over it with the clear's fence as its in-fence (20 rounds)\n");
  uint32_t bad_rounds = 0, refused = 0;
  for (int k = 0; k < 20; k++)
    {
      uint32_t f3 = 0;
      if (clear (qh[1], 0, TP_W, TP_H, 0xff00ff00u, &f3))
	{
	  refused++;
	  continue;
	}
      a.dst_handle = qh[1], a.flags = DRM_RISCOS_2D_F_ASYNC | DRM_RISCOS_2D_F_IN_FENCE, a.in_fence = f3;
      if (g2d_req (&a) || r3d_wait (a.fence, 300))
	{
	  refused++;
	  continue;
	}
      bad_rounds += g2d_compare_quiet (qc[1], TP_W, TP_H) != 0;
    }
  a.in_fence = 0;
  result (!refused && !bad_rounds, "every round: the conversion over the clear");

  /* 2D then 3D: a conversion, then 'R' 4's present of its result with
     the 2D fence as the present's in-fence */
  uint8_t *sb = 0;
  const char *e = sys_screen (&scr.base, &scr.stride, &scr.width, &scr.height, &scr.bpp, &scr.rgb, &scr.is565);
  (void) sb;
  const uint32_t X0 = 64, Y0 = 64;
  if (!e && scr.bpp == 4)
    {
      say ("A 2D conversion, then a 3D present of it with the 2D fence as the in-fence (10 rounds)\n");
      dirty (X0, Y0, 400, 240);
      bad_rounds = refused = 0;
      for (int k = 0; k < 10; k++)
	{
	  memset (qc[2], 0, TP_W * TP_H * 4);
	  a.dst_handle = qh[2], a.flags = DRM_RISCOS_2D_F_ASYNC;
	  if (g2d_req (&a))
	    {
	      refused++;
	      continue;
	    }
	  struct drm_riscos_present_rect pr = { (int32_t) X0, (int32_t) Y0, TP_W, TP_H, 0, 0 };
	  struct drm_riscos_present p;
	  memset (&p, 0, sizeof p);
	  p.handle = qh[2], p.format = DRM_FORMAT_ARGB8888, p.width = TP_W, p.height = TP_H;
	  p.uif_height_or_stride = TP_W * 4, p.rect_count = 1, p.rects = (uintptr_t) &pr;
	  p.flags = DRM_RISCOS_PRESENT_IN_FENCE, p.in_sync = a.fence;
	  if (io (DRM_IOCTL_RISCOS_PRESENT_FENCE, &p))
	    {
	      refused++;
	      continue;
	    }
	  r3d_wait (p.out_sync ? p.out_sync : a.fence, 300);
	  uint32_t n = 0;
	  bad_rounds += screen_vs_picture (X0, Y0, TP_W, TP_H, 0, 0, TP_W, TP_H, &n) != 0;
	}
      result (!refused && !bad_rounds, "every round: the 3D present waited for the 2D conversion");
    }

  if (driver_version >= 29)
    convert_tests (sh, &a, qh[4], qc[4]);

  /* bilinear: stripes scaled 2x across, and 2x down */
  struct drm_riscos_etna_2d s;
  for (int rows = 0; rows < 2; rows++)
    {
      memset (&s, 0, sizeof s);
      uint32_t st = g2d_stripes (64, 32, &s, rows);
      uint32_t *bc = 0, bh = new_bo (128 * 64 * 4, &bc);
      uint32_t dw = rows ? 64 : 128, dhh = rows ? 64 : 32, g[2];
      for (int bl = 0; bl < 2; bl++)
	{
	  s.op = DRM_RISCOS_2D_YUV, s.dst_handle = bh, s.dst_stride = dw * 4, s.dst_width = dw, s.dst_height = dhh;
	  s.flags = bl ? DRM_RISCOS_2D_F_BILINEAR : 0;
	  r = g2d_req (&s);
	  g[bl] = r ? 999 : greys (bc, dw, dw, dhh);
	}
      say ("Stripes one pixel %s, scaled 2x %s: greys between %u%% nearest, %u%% bilinear\n", rows ? "high" : "wide",
	   rows ? "down" : "across", (unsigned) g[0], (unsigned) g[1]);
      result (g[0] < 10 && g[1] >= 30 && g[1] != 999, rows ? "bilinear down (two passes) smooths" : "bilinear across smooths");
      close_bo (bh);
      close_bo (st);
    }

  /* RISC3D's YUV presents */
  if (!e && scr.bpp == 4)
    {
      say ("RISC3D YUV presents (reason 9)\n");
      uint32_t f = 0, n = 0, w;
      int32_t one[1][6] = { { (int32_t) X0, (int32_t) Y0, TP_W, TP_H, 0, 0 } };
      uint32_t whole0 = stats[ST_G2D_PRESENTS_WHOLE], pieces0 = stats[ST_G2D_PRESENTS_PIECES];
      r = yuv_present (sh, &a, 0, 0, 0, (const int32_t (*)[6]) one, 1, 0, &f);
      w = r ? 1 : (r3d_wait (f, 300), screen_vs_picture (X0, Y0, TP_W, TP_H, 0, 0, TP_W, TP_H, &n));
      say ("  I420, the whole frame: answer %d, fence %u, %u of %u pixels more than 4 out\n", r, (unsigned) f,
	   (unsigned) w, (unsigned) n);
      result (!r && f && !w && n, "I420 whole frame on the screen");
      result (stats[ST_G2D_PRESENTS_WHOLE] - whole0 == 1, "... straight onto it (one pass)");
      struct drm_riscos_etna_2d nv;
      memset (&nv, 0, sizeof nv);
      uint32_t nh = g2d_source (1, TP_W, TP_H, &nv);
      r = yuv_present (nh, &nv, 0, 0, 0, (const int32_t (*)[6]) one, 1, 0, &f);
      w = r ? 1 : (r3d_wait (f, 300), screen_vs_picture (X0, Y0, TP_W, TP_H, 0, 0, TP_W, TP_H, &n));
      result (!r && !w, "NV12 whole frame on the screen");
      close_bo (nh);
      /* scaled 1.5x (bilinear): the whole frame at (X0, Y0), straight
	 on; then three pieces of it (a window partly covered) below,
	 through the frame buffer: each piece's pixels the whole's */
      const uint32_t SW = 384, SH = 96, Y1 = Y0 + SH + 16;
      int32_t whole[1][6] = { { (int32_t) X0, (int32_t) Y0, (int32_t) SW, (int32_t) SH, 0, 0 } };
      int32_t three[3][6] = {
	{ (int32_t) X0, (int32_t) Y1, 384, 40, 0, 0 },
	{ (int32_t) X0, (int32_t) Y1 + 40, 100, 56, 0, 40 },
	{ (int32_t) X0 + 200, (int32_t) Y1 + 60, 184, 36, 200, 60 },
      };
      dirty (X0, Y0, SW, SH * 2 + 16);
      r = yuv_present (sh, &a, R3D_PRESENT_BILINEAR, SW, SH, (const int32_t (*)[6]) whole, 1, 0, &f);
      uint32_t wr3 = 0, n3 = 0, wrs = 0, ns = 0;
      if (!r)
	{
	  r3d_wait (f, 300);
	  wrs = screen_vs_picture (X0, Y0, SW, SH, 0, 0, SW, SH, &ns);
	  r = yuv_present (sh, &a, R3D_PRESENT_BILINEAR, SW, SH, (const int32_t (*)[6]) three, 3, 0, &f);
	}
      if (!r)
	{
	  r3d_wait (f, 300);
	  for (int k = 0; k < 3; k++)
	    for (int32_t y = 0; y < three[k][3]; y++)
	      for (int32_t x = 0; x < three[k][2]; x++)
		{
		  uint32_t got = scr_px ((uint32_t) (three[k][0] + x), (uint32_t) (three[k][1] + y));
		  uint32_t want = scr_px (X0 + (uint32_t) (three[k][4] + x), Y0 + (uint32_t) (three[k][5] + y));
		  n3++;
		  wr3 += chan_err (got, want) > 1;
		}
	}
      say ("  scaled to %u x %u (bilinear): the whole, %u of %u block middles more than 4 from the picture\n"
	   "  (the filter's own blend: a guide); three pieces below: answer %d, %u of %u pixels not the whole's\n",
	   (unsigned) SW, (unsigned) SH, (unsigned) wrs, (unsigned) ns, r, (unsigned) wr3, (unsigned) n3);
      result (!r && n3 && !wr3, "scaled, three pieces: each the whole frame's pixels");
      result (stats[ST_G2D_PRESENTS_PIECES] - pieces0 == 1, "... through the frame buffer");
      /* partly off the screen's left: clipped */
      int32_t off[1][6] = { { -40, (int32_t) Y0, TP_W, TP_H, 0, 0 } };
      r = yuv_present (sh, &a, 0, 0, 0, (const int32_t (*)[6]) off, 1, 0, &f);
      w = r ? 1 : (r3d_wait (f, 300), screen_vs_picture (0, Y0, TP_W - 40, TP_H, 40, 0, TP_W, TP_H, &n));
      result (!r && !w, "partly off the screen: the rest drawn");
      if (driver_version >= 35)
	{
	  /* (kit 37) Where the picture goes: the whole frame, then parts of
	     it, at each of 16 places along, every pixel against the frame's
	     own at a round place; by the target window (0.35's way) and by
	     moving the address (before: exp 8) */
	  static uint32_t ref[TP_H][TP_W];
	  r = yuv_present (sh, &a, 0, 0, 0, (const int32_t (*)[6]) one, 1, 0, &f);
	  if (!r)
	    r3d_wait (f, 300);
	  for (uint32_t y = 0; y < TP_H; y++)
	    for (uint32_t x = 0; x < TP_W; x++)
	      ref[y][x] = scr_px (X0 + x, Y0 + y);
	  static const int32_t cut[5][4] = {	/* from, size */
	    { 0, 0, TP_W, TP_H }, { 0, 0, 101, 31 }, { 32, 16, 64, 32 }, { 2, 6, 64, 32 }, { 130, 38, 57, 17 } };
	  uint32_t worst0 = 0, y3 = Y0 + TP_H + 16;
	  dirty (X0, y3, TP_W + 16, TP_H + 1);
	  for (int way = 0; way < 2; way++)
	    {
	      sys_command (way ? "EtnaRender 2d exp 8" : "EtnaRender 2d exp 0");
	      say ("  pixels wrong at places 0 to 15 along, %s:\n", way ? "the address moved (before 0.35)" : "by the target window");
	      for (int c = 0; c < 5; c++)
		{
		  say ("    (%d,%d) %dx%d:", (int) cut[c][0], (int) cut[c][1], (int) cut[c][2], (int) cut[c][3]);
		  for (int32_t at = 0; at < 16; at++)
		    {
		      int32_t pr[1][6] = { { (int32_t) X0 + at, (int32_t) y3 + (at & 1), cut[c][2], cut[c][3], cut[c][0], cut[c][1] } };
		      uint32_t wrong = 0;
		      r = yuv_present (sh, &a, 0, 0, 0, (const int32_t (*)[6]) pr, 1, 0, &f);
		      if (!r)
			r3d_wait (f, 300);
		      for (int32_t y = 0; y < cut[c][3]; y++)
			for (int32_t x = 0; x < cut[c][2]; x++)
			  wrong += r != 0 || chan_err (scr_px ((uint32_t) (pr[0][0] + x), (uint32_t) (pr[0][1] + y)),
						       ref[cut[c][1] + y][cut[c][0] + x]) > 1;
		      say (" %u", (unsigned) wrong);
		      if (!way)
			worst0 = wrong > worst0 ? wrong : worst0;
		    }
		  say ("\n");
		}
	    }
	  sys_command ("EtnaRender 2d exp 0");
	  result (!worst0, "the picture right wherever it goes on the screen");
	}
      if (driver_version >= 34)
	{
	  /* (kit 36) at its own size in pieces that start on even pixels:
	     each straight onto the screen; odd places and sizes there. Then
	     an odd start: through the frame buffer */
	  uint32_t d0 = stats[ST_G2D_PRESENTS_DIRECT], y2 = Y0 + TP_H + 16;
	  int32_t ev[4][6] = {
	    { (int32_t) X0 + 1, (int32_t) y2, 101, 30, 0, 0 },
	    { (int32_t) X0 + 3, (int32_t) y2 + 33, 57, 31, 2, 32 },
	    { (int32_t) X0 + 130, (int32_t) y2 + 5, 90, 17, 130, 6 },
	    { (int32_t) X0 + 133, (int32_t) y2 + 40, 7, 9, 134, 40 },
	  };
	  uint32_t bad[4], all = 0, nn;
	  dirty (X0, y2, TP_W, TP_H + 8);
	  r = yuv_present (sh, &a, 0, 0, 0, (const int32_t (*)[6]) ev, 4, 0, &f);
	  if (!r)
	    r3d_wait (f, 300);
	  for (int k = 0; k < 4; k++)
	    all += bad[k] = r ? 1 : screen_vs_picture ((uint32_t) ev[k][0], (uint32_t) ev[k][1], (uint32_t) ev[k][2],
						       (uint32_t) ev[k][3], (uint32_t) ev[k][4], (uint32_t) ev[k][5],
						       TP_W, TP_H, &nn);
	  say ("  four pieces at the frame's own size: answer %d, pixels more than 4 out: %u %u %u %u\n", r,
	       (unsigned) bad[0], (unsigned) bad[1], (unsigned) bad[2], (unsigned) bad[3]);
	  result (!r && !all && stats[ST_G2D_PRESENTS_DIRECT] - d0 == 1, "... each converted straight onto the screen");
	  int32_t od[1][6] = { { (int32_t) X0, (int32_t) y2, 99, 40, 1, 3 } };
	  r = yuv_present (sh, &a, 0, 0, 0, (const int32_t (*)[6]) od, 1, 0, &f);
	  w = r ? 1 : (r3d_wait (f, 300), screen_vs_picture (X0, y2, 99, 40, 1, 3, TP_W, TP_H, &n));
	  result (!r && !w && stats[ST_G2D_PRESENTS_DIRECT] - d0 == 1, "a piece from an odd pixel: through the frame buffer");
	}
      /* an in-fence: a 3D clear of the source's Y plane first? (the
	 source is the CPU's here: a 2D job's fence instead) */
      a.dst_handle = qh[3], a.flags = DRM_RISCOS_2D_F_ASYNC;
      g2d_req (&a);
      r = yuv_present (sh, &a, 0, 0, 0, (const int32_t (*)[6]) one, 1, a.fence, &f);
      result (!r && f && r3d_wait (f, 300) == 0, "an in-fence taken");
      r = yuv_present (sh, &a, R3D_PRESENT_FULL_RANGE, 0, 0, (const int32_t (*)[6]) one, 1, 0, &f);
      result (r == -22, "full range refused (EINVAL)");
      if (driver_version >= 33)
	{
	  /* (kit 35) VSYNC: timed to the display's blank. The whole frame
	     (one piece of work at the blank), scaled (the second pass at the
	     blank) and in pieces (the copies at the blank) */
	  uint32_t p0 = stats[ST_G2D_VSYNC_PRESENTS], s0 = stats[ST_G2D_VSYNC_STARTED],
	    n0 = stats[ST_G2D_VSYNC_NONE];
	  unsigned tv = now_cs ();
	  int rv = 0, wv = 0;
	  uint32_t nv = 0;
	  for (int k = 0; k < 10 && !rv; k++)
	    {
	      rv = yuv_present (sh, &a, R3D_PRESENT_VSYNC, 0, 0, (const int32_t (*)[6]) one, 1, 0, &f);
	      if (!rv)
		r3d_wait (f, 300);
	    }
	  unsigned dv = now_cs () - tv;
	  if (!rv)
	    wv = (int) screen_vs_picture (X0, Y0, TP_W, TP_H, 0, 0, TP_W, TP_H, &nv);
	  int rs = rv ? rv : yuv_present (sh, &a, R3D_PRESENT_VSYNC | R3D_PRESENT_BILINEAR, SW, SH,
					  (const int32_t (*)[6]) whole, 1, 0, &f);
	  if (!rs)
	    r3d_wait (f, 300);
	  int rp = rs ? rs : yuv_present (sh, &a, R3D_PRESENT_VSYNC | R3D_PRESENT_BILINEAR, SW, SH,
					  (const int32_t (*)[6]) three, 3, 0, &f);
	  uint32_t wp = 0, np = 0;
	  if (!rp)
	    {
	      r3d_wait (f, 300);
	      for (int k = 0; k < 3; k++)
		for (int32_t y = 0; y < three[k][3]; y++)
		  for (int32_t x = 0; x < three[k][2]; x++)
		    {
		      np++;
		      wp += chan_err (scr_px ((uint32_t) (three[k][0] + x), (uint32_t) (three[k][1] + y)),
				      scr_px (X0 + (uint32_t) (three[k][4] + x), Y0 + (uint32_t) (three[k][5] + y))) > 1;
		    }
	    }
	  uint32_t pv = stats[ST_G2D_VSYNC_PRESENTS] - p0, sv = stats[ST_G2D_VSYNC_STARTED] - s0,
	    zv = stats[ST_G2D_VSYNC_NONE] - n0;
	  say ("  VSYNC: 10 whole presents, each waited for, %u cs (%u ms each: about a frame each if the blank is waited\n"
	       "  for); answers %d %d %d; %u timed, %u started at the VSync event, %u at once (no events)\n",
	       dv, dv, rv, rs, rp, (unsigned) pv, (unsigned) sv, (unsigned) zv);
	  result (!rv && !rs && !rp && !wv && nv && np && !wp, "VSYNC presents right: whole, scaled, in pieces");
	  if (!sv)
	    say ("  (no VSync events came: the display driver may not raise them; presents went at once)\n");
	}
      /* 720p presents: the time for 30, queued without waiting */
      struct drm_riscos_etna_2d big;
      memset (&big, 0, sizeof big);
      uint32_t bh = g2d_source (0, 1280, 720, &big);
      uint32_t pw = scr.width < 1280 ? scr.width : 1280, ph = scr.height < 720 ? scr.height : 720;
      int32_t full[1][6] = { { 0, 0, (int32_t) pw, (int32_t) ph, 0, 0 } };
      dirty (0, 0, pw, ph);
      unsigned t0 = now_cs ();
      uint32_t last = 0, fails = 0;
      for (int k = 0; bh && k < 30; k++)
	{
	  fails += yuv_present (bh, &big, 0, 0, 0, (const int32_t (*)[6]) full, 1, 0, &f) != 0;
	  last = f;
	}
      r3d_wait (last, 500);
      unsigned dt = now_cs () - t0;
      say ("  30 presents of 1280 x 720 I420 (%u x %u shown), queued: %u cs", (unsigned) pw, (unsigned) ph, dt);
      if (dt)
	say (" (%u frames a second)", 3000u / dt);
      say ("\n");
      result (bh && !fails, "30 720p presents queued");
      if (bh)
	close_bo (bh);
    }
  for (int k = 0; k < 6; k++)
    close_bo (qh[k]);
  close_bo (dh);
  close_bo (sh);
  video2d (0);
  caps_look (0);
  e = sys_redraw (dirty_x0, dirty_y0, dirty_x1 - dirty_x0, dirty_y1 - dirty_y0);
  if (e)
    say ("  (the screen not redrawn: %s)\n", e);
  result (stats[ST_G2D_TIMEOUTS] == 0, "no 2D timeouts");
  result (stats[ST_TIMEOUTS] == 0 && stats[ST_RESETS] == 0 && stats[ST_MMU_FAULTS] == 0
	  && stats[ST_BUS_ERRORS] == 0, "no timeouts, resets, MMU faults or bus errors on the 3D core");
}

/* ---- (kit 29) a real VPU frame (ReelHWAccel's HWVTest -B): imported
   as a player will (uncached, no CPU reads or writes), presented
   through RISC3D's YUV present 1:1 and scaled, and checked against
   HWVTest's packed I420 copy converted by the kit (BT.601 video) ---- */

struct vpu_frame
{
  uintptr_t base;			/* (the build machine's pointers are 64-bit) */
  uint32_t width, height, size, y_off, y_stride, u_off, u_stride, v_off, v_stride;
  char yuv[264];
  uint8_t *packed;			/* w x h Y, then U, V (w/2 x h/2) */
};

static int
vpu_read (const char *path, struct vpu_frame *v)
{
  memset (v, 0, sizeof *v);
  FILE *fp = fopen (path, "r");
  if (!fp)
    return 0;
  char line[300];
  while (fgets (line, sizeof line, fp))
    {
      char key[32], val[260];
      if (sscanf (line, "%31s %259s", key, val) != 2)
	continue;
      uint32_t n = (uint32_t) strtoul (val[0] == '&' ? val + 1 : val, 0, val[0] == '&' ? 16 : 10);
      if (!strcmp (key, "width")) v->width = n;
      else if (!strcmp (key, "height")) v->height = n;
      else if (!strcmp (key, "base")) v->base = n;
      else if (!strcmp (key, "size")) v->size = n;
      else if (!strcmp (key, "y_offset")) v->y_off = n;
      else if (!strcmp (key, "y_stride")) v->y_stride = n;
      else if (!strcmp (key, "u_offset")) v->u_off = n;
      else if (!strcmp (key, "u_stride")) v->u_stride = n;
      else if (!strcmp (key, "v_offset")) v->v_off = n;
      else if (!strcmp (key, "v_stride")) v->v_stride = n;
      else if (!strcmp (key, "yuv")) snprintf (v->yuv, sizeof v->yuv, "%s", val);
    }
  fclose (fp);
  return v->width && v->height && v->base && v->size;
}

/* the kit's reference for screen pixel (x, y) of the frame scaled to
   sw x sh (nearest), from the packed copy */
static uint32_t
vpu_ref (const struct vpu_frame *v, uint32_t x, uint32_t y, uint32_t sw, uint32_t sh)
{
  uint32_t w = v->width, h = v->height;
  uint32_t px = sw == w ? x : x * w / sw, py = sh == h ? y : y * h / sh;
  const uint8_t *Y = v->packed, *U = Y + w * h, *V = U + (w / 2) * (h / 2);
  return yuv_ref (0, Y[py * w + px], U[(py / 2) * (w / 2) + px / 2], V[(py / 2) * (w / 2) + px / 2]);
}

/* the screen at (x0, y0) against the reference: pixels more than 3 and
   more than 8 out (every pixel of the frame, or every 4th row and column
   when it's big) */
static void
vpu_compare (const struct vpu_frame *v, uint32_t x0, uint32_t y0, uint32_t sw, uint32_t sh, uint32_t *n,
	     uint32_t *over3, uint32_t *over8, int *worst)
{
  uint32_t step = sw * sh > 400000 ? 4 : 1;
  /* (kit 35) sw x sh is the picture's size on the screen: the frame's own
     size when it isn't scaled, even if only part fits */
  *n = *over3 = *over8 = 0, *worst = 0;
  for (uint32_t y = 0; y < sh && y0 + y < scr.height; y += step)
    for (uint32_t x = 0; x < sw && x0 + x < scr.width; x += step)
      {
	int e = chan_err (scr_px (x0 + x, y0 + y), scr_colour (vpu_ref (v, x, y, sw, sh)));
	(*n)++;
	*over3 += e > 3;
	*over8 += e > 8;
	*worst = e > *worst ? e : *worst;
      }
}

static void
vpu_test_frame (struct vpu_frame *v, const char *hold)
{
  say ("  %u x %u at &%08X (%u bytes); Y %u / %u, U %u / %u, V %u / %u\n", (unsigned) v->width, (unsigned) v->height,
       (unsigned) v->base, (unsigned) v->size, (unsigned) v->y_off, (unsigned) v->y_stride, (unsigned) v->u_off,
       (unsigned) v->u_stride, (unsigned) v->v_off, (unsigned) v->v_stride);
  /* the import, as a player will: RISC3D_Import (reason 11) flags 7,
     else GEM_USERPTR with RISC OS's 0x70000 */
  uint32_t handle = 0, iova = 0, in[6] = { (uint32_t) file, (uint32_t) v->base, v->size, 7, 0, 0 }, o[7];
  const char *e = sys_r3d (R3D_DRIVER_IMPORT, in, o);
  int ri;
  if (!e)
    ri = (int) o[0], handle = o[1], iova = o[2];
  else
    {
      struct drm_etnaviv_gem_userptr up = { v->base, v->size, ETNA_USERPTR_READ | 0x70000, 0 };
      ri = io (IOC (RW, DRM_ETNAVIV_GEM_USERPTR, up), &up);
      handle = up.handle;
    }
  say ("  imported (%s, uncached, no CPU reads or writes): answer %d, handle %u, GPU address &%08X\n",
       e ? "GEM_USERPTR" : "RISC3D_Import", ri, (unsigned) handle, (unsigned) iova);
  if (!result (!ri && handle, "the VPU's buffer imported"))
    return;
  struct drm_riscos_etna_2d a;
  memset (&a, 0, sizeof a);
  a.src_format = DRM_FORMAT_YUV420, a.src_width = v->width, a.src_height = v->height;
  a.y_offset = v->y_off, a.y_stride = v->y_stride, a.u_offset = v->u_off, a.v_offset = v->v_off;
  a.c_stride = v->u_stride;
  if (v->u_stride != v->v_stride)
    say ("  (U and V strides differ: one chroma stride is all the present takes)\n");
  uint32_t sw = v->width < scr.width ? v->width : scr.width, sh = v->height < scr.height ? v->height : scr.height;
  /* (kit 35) the reference's size: the frame's own (shown 1:1, cut by
     the screen) */
  uint32_t rw = v->width, rh = v->height;
  uint32_t X0 = v->width + 64 <= scr.width ? 64 : 0, Y0 = v->height + 64 <= scr.height ? 64 : 0;
  int32_t one[1][6] = { { (int32_t) X0, (int32_t) Y0, (int32_t) sw, (int32_t) sh, 0, 0 } };
  dirty (X0, Y0, sw, sh);
  uint32_t f = 0;
  int r = yuv_present (handle, &a, 0, 0, 0, (const int32_t (*)[6]) one, 1, 0, &f);
  uint32_t n = 0, o3 = 0, o8 = 0;
  int worst = 0;
  if (!r)
    {
      r3d_wait (f, 300);
      if (v->packed)
	vpu_compare (v, X0, Y0, rw, rh, &n, &o3, &o8, &worst);
    }
  say ("  1:1 at (%u, %u): answer %d; %u pixels compared, %u more than 3 out, %u more than 8, worst %d\n",
       (unsigned) X0, (unsigned) Y0, r, (unsigned) n, (unsigned) o3, (unsigned) o8, worst);
  if (r == -22)
    say ("  refused (EINVAL): Reel would need to copy such a frame, or the present to take it\n");
  else
    result (!r && n && o8 * 100 <= n, v->packed ? "the frame on the screen as the CPU converts it (99% within 8)"
	    : "the frame presented (no reference to compare)");
  if (!r)
    {
      /* its time: 10 presents, each waited for */
      unsigned t0 = now_cs ();
      int fails = 0;
      for (int k = 0; k < 10; k++)
	{
	  fails += yuv_present (handle, &a, 0, 0, 0, (const int32_t (*)[6]) one, 1, 0, &f) != 0;
	  r3d_wait (f, 300);
	}
      unsigned dt = now_cs () - t0;
      say ("  10 presents 1:1, each waited for: %u cs (about %u ms each)%s\n", dt, dt, fails ? ", some refused" : "");
      /* scaled to half (bilinear), where it fits */
      uint32_t hw = (v->width / 2) & ~1u, hh = (v->height / 2) & ~1u;
      int32_t half[1][6] = { { (int32_t) X0, (int32_t) Y0, (int32_t) hw, (int32_t) hh, 0, 0 } };
      r = yuv_present (handle, &a, R3D_PRESENT_BILINEAR, hw, hh, (const int32_t (*)[6]) half, 1, 0, &f);
      if (!r)
	{
	  r3d_wait (f, 300);
	  if (v->packed)
	    vpu_compare (v, X0, Y0, hw, hh, &n, &o3, &o8, &worst);
	}
      say ("  scaled to %u x %u, bilinear: answer %d; %u pixels compared, %u more than 8 out of the nearest\n"
	   "  source pixel (a guide: the filter blends), worst %d\n", (unsigned) hw, (unsigned) hh, r, (unsigned) n,
	   (unsigned) o8, worst);
      result (!r, "scaled to half, bilinear, presented (the pixels above a guide only)");
    }
  close_bo (handle);
  (void) hold;
}

static void
vpu_test (const char *hold)
{
  say ("A real VPU frame (kit 29): %s\n", hold);
  if (driver_version < 28)
    {
      result (0, "EtnaRender 0.28 or later");
      return;
    }
  const char *e = sys_screen (&scr.base, &scr.stride, &scr.width, &scr.height, &scr.bpp, &scr.rgb, &scr.is565);
  if (!result (!e && scr.bpp == 4, "a 32 bpp screen"))
    return;
  struct vpu_frame v;
  int self = !strncmp (hold, "self:", 5);
  if (self)
    {
      /* (the build machine) a frame laid out as the VPU's: w x h from
	 "self:WxH", the strides the width rounded up to 16 (chroma
	 half), U after the height rounded up to 16 */
      memset (&v, 0, sizeof v);
      unsigned w = 0, h = 0;
      sscanf (hold + 5, "%ux%u", &w, &h);
      v.width = w, v.height = h;
      v.y_stride = (w + 15) & ~15u, v.u_stride = v.v_stride = v.y_stride / 2;
      uint32_t ph = (h + 15) & ~15u;
      v.u_off = v.y_stride * ph, v.v_off = v.u_off + v.u_stride * ph / 2;
      v.size = (v.v_off + v.v_stride * ph / 2 + 4095) & ~4095u;
      uint8_t *mem = sys_user_memory (v.size), *packed = malloc (w * h * 3 / 2);
      if (!result (mem && packed, "memory for a frame"))
	return;
      v.base = (uintptr_t) mem;
      for (uint32_t y = 0; y < h; y++)
	for (uint32_t x = 0; x < w; x++)
	  mem[y * v.y_stride + x] = packed[y * w + x] = tp_y (x, y);
      for (uint32_t y = 0; y < h / 2; y++)
	for (uint32_t x = 0; x < w / 2; x++)
	  {
	    mem[v.u_off + y * v.u_stride + x] = packed[w * h + y * (w / 2) + x] = tp_u (x * 2, y * 2);
	    mem[v.v_off + y * v.v_stride + x] = packed[w * h + (w / 2) * (h / 2) + y * (w / 2) + x] = tp_v (x * 2, y * 2);
	  }
      v.packed = packed;
    }
  else if (!result (vpu_read (hold, &v), "HWVTest's file read (width, height, base, size)"))
    return;
  if (!self && v.yuv[0])
    {
      size_t bytes = (size_t) v.width * v.height * 3 / 2;
      FILE *fp = fopen (v.yuv, "rb");
      v.packed = fp ? malloc (bytes) : 0;
      if (v.packed && fread (v.packed, 1, bytes, fp) != bytes)
	{
	  free (v.packed);
	  v.packed = 0;
	}
      if (fp)
	fclose (fp);
      say ("  the packed copy %s: %s\n", v.yuv, v.packed ? "read" : "couldn't be read (no reference)");
    }
  int how = video2d (1);
  if (!result (how != 0, "the setting video2d on"))
    return;
  vpu_test_frame (&v, hold);
  video2d (0);
  free (v.packed);
  if (!self)
    {
      /* the frame given back: HWVTest ends when its file goes */
      say ("  %s deleted (the frame given back to HWVTest): %s\n", hold, remove (hold) ? "couldn't be" : "done");
    }
  e = sys_redraw (dirty_x0, dirty_y0, dirty_x1 - dirty_x0, dirty_y1 - dirty_y0);
  if (e)
    say ("  (the screen not redrawn: %s)\n", e);
  result (stats[ST_G2D_TIMEOUTS] == 0 && stats[ST_TIMEOUTS] == 0 && stats[ST_RESETS] == 0
	  && stats[ST_MMU_FAULTS] == 0 && stats[ST_BUS_ERRORS] == 0, "no timeouts, resets, MMU faults or bus errors");
}

/* ---- (kit 35) where a present's time goes: the call alone, a present
   whose fence is looked at until it has passed (RISC3D_Wait, 0 cs), and
   a present waited for (RISC3D_Wait, 300 cs); against the GC320's own
   time (stats 123-129, EtnaRender 0.32) ---- */

/* ---- (kit 38) where a source's planes may start, and their rows ---- */
#define SRC_ROOM (128u * 1024u)
/* the picture written at these places, converted, and its pixels over 3
   out counted (away from the chroma blocks' edges). -1: refused */
static int part_on;
static uint32_t part_x, part_y, part_first, part_last;	/* the first and last wrong columns */
static int
source_try (uint8_t *p, uint32_t sh, uint32_t dh, uint32_t *dc, int nv12, uint32_t yo, uint32_t ys, uint32_t uo,
	    uint32_t vo, uint32_t cs, uint32_t w, uint32_t h, uint32_t dhh)
{
  /* (kit 39) a part of it: from (part_x, part_y), 64 x 32 */
  uint32_t px = part_on ? part_x : 0, py = part_on ? part_y : 0, dw = part_on ? 64 : w;
  if (part_on)
    dhh = dhh == h ? 32 : 64;
  memset (p, 0xee, SRC_ROOM);
  for (uint32_t y = 0; y < h; y++)
    for (uint32_t x = 0; x < w; x++)
      p[yo + y * ys + x] = tp_y (x, y);
  for (uint32_t y = 0; y < h / 2; y++)
    for (uint32_t x = 0; x < w / 2; x++)
      if (nv12)
	{
	  p[uo + y * cs + x * 2] = tp_u (x * 2, y * 2);
	  p[uo + y * cs + x * 2 + 1] = tp_v (x * 2, y * 2);
	}
      else
	{
	  p[uo + y * cs + x] = tp_u (x * 2, y * 2);
	  p[vo + y * cs + x] = tp_v (x * 2, y * 2);
	}
  struct drm_riscos_etna_2d a;
  memset (&a, 0, sizeof a);
  a.src_handle = sh, a.src_format = nv12 ? DRM_FORMAT_NV12 : DRM_FORMAT_YUV420;
  a.src_width = w, a.src_height = h, a.y_offset = yo, a.y_stride = ys, a.u_offset = uo, a.v_offset = vo;
  a.c_stride = cs;
  struct r3d_convert cv;
  convert_block (&cv, &a, dh, (dw + 15) & ~15u, dhh);
  cv.dst_width = dw;
  if (part_on)
    cv.src_x = px, cv.src_y = py, cv.src_width = 64, cv.src_height = 32;
  uint32_t f = 0;
  if (r3d_convert_call (&cv, &f) || r3d_wait (f, 300))
    return -1;
  int wrong = 0;
  part_first = 999, part_last = 0;
  for (uint32_t y = 0; y < dhh; y++)
    for (uint32_t dx = 0; dx < dw; dx++)
      {
	uint32_t x = px + dx, sy = py + (part_on ? y * 32 / dhh : y * h / dhh);
	if (x % 16 < 3 || x % 16 > 12 || sy % 16 < 3 || sy % 16 > 12)
	  continue;
	uint32_t got = dc[y * ((dw + 15) & ~15u) + dx] & 0xffffff;
	int e = 99;			/* (scaled: between two rows) */
	int scaled = dhh != (part_on ? 32 : h);
	for (int dy = scaled ? -1 : 0; dy <= scaled; dy++)
	  {
	    int e2 = chan_err (got, yuv_ref (0, tp_y (x, sy + (uint32_t) dy), tp_u (x, sy), tp_v (x, sy)));
	    e = e2 < e ? e2 : e;
	  }
	if (e > 4)
	  {
	    wrong++;
	    part_first = dx < part_first ? dx : part_first;
	    part_last = dx > part_last ? dx : part_last;
	  }
      }
  return wrong;
}

static void
source_test (void)
{
  say ("Where a YUV source's planes may start, and how long their rows may be (kit 38)\n");
  uint32_t *pc = 0, *dc = 0;
  uint32_t sh = new_bo (SRC_ROOM, &pc), dh = new_bo (TP_W * TP_H * 2 * 4, &dc);
  if (!result (driver_version >= 30 && sh && dh && video2d (1), "the setting video2d on, and buffers"))
    return;
  uint8_t *p = (uint8_t *) pc;
  static const uint32_t step[8] = { 0, 8, 16, 24, 32, 40, 48, 56 };
  const uint32_t U = 32768, V = 65536;
  int all = 0, refused = 0, mistaken = 0;
  for (int two = 0; two < 2; two++)
    {
      static const char *const what[12] = { "Y starts at 64n +", "U starts at 64n +", "V starts at 64n +", "Y rows of 256 +",
	"U, V rows of 128 +", "NV12: UV starts at 64n +", "NV12: UV rows of 256 +",
	"Y rows 256 + 2n, U, V half", "NV12: both rows 256 +", "NV12: Y starts at 64n +",
	"192 wide: Y starts at 64n +", "  and NV12" };
      say ("  %s: pixels wrong at + 0, 8, 16, 24, 32, 40, 48, 56 (-1: refused)\n",
	   two ? "scaled to twice the height" : "at its own size");
      for (int c = 0; c < 12; c++)
	{
	  say ("    %-27s", what[c]);
	  for (int k = 0; k < 8; k++)
	    {
	      uint32_t s = step[k];
	      int nv = c == 5 || c == 6 || c == 8 || c == 9 || c == 11;
	      uint32_t yrow = c == 3 || c == 8 ? 256 + s : c == 7 ? 256 + 2 * s : 256;
	      uint32_t crow = c == 4 ? 128 + s : c == 6 || c == 8 ? 256 + s : c == 7 ? 128 + s : nv ? 256 : 128;
	      int n = source_try (p, sh, dh, dc, nv, c == 0 || c >= 9 ? s : 0, yrow, c == 1 || c == 5 ? U + s : U,
				  c == 2 ? V + s : V, crow, c >= 10 ? 192 : TP_W, TP_H, two ? TP_H * 2 : TP_H);
	      say (" %d", n);
	      all += n > 0, refused += n < 0;
	      /* (0.37) what must be taken: all but uneven rows, a Y start
		 with no room for it in the rows, and I420's at an odd 8 */
	      if (driver_version >= 37)
		mistaken += (n < 0) != ((s && (c == 3 || c == 4 || c == 6 || c == 0 || c == 9)) || (c == 10 && (s & 8)));
	    }
	  say ("\n");
	}
    }
  /* (kit 39) parts of the picture, with the chroma at every 8 */
  static const uint32_t from[7][2] = { { 0, 0 }, { 2, 6 }, { 8, 0 }, { 16, 16 }, { 40, 18 }, { 64, 0 }, { 130, 30 } };
  part_on = 1;
  for (int nv = 0; nv < 2; nv++)
    for (int two = 0; two < 2; two++)
      {
	say ("  a part, 64 x 32, %s%s: wrong with the chroma at 64n + 0, 8 ... 56 (which columns)\n", nv ? "NV12" : "I420",
	     two ? ", twice the height" : "");
	for (int c = 0; c < 7; c++)
	  {
	    part_x = from[c][0], part_y = from[c][1];
	    say ("    from (%u,%u):", (unsigned) part_x, (unsigned) part_y);
	    for (int k = 0; k < 8; k++)
	      {
		int n = source_try (p, sh, dh, dc, nv, 0, 256, U + step[k], V + step[k], nv ? 256 : 128, TP_W, TP_H,
				    two ? TP_H * 2 : TP_H);
		if (n > 0)
		  say (" %d (%u-%u)", n, (unsigned) part_first, (unsigned) part_last);
		else
		  say (" %d", n);
		all += n > 0, refused += n < 0;
	      }
	    say ("\n");
	  }
      }
  part_on = 0;
  /* widths a video can have, its rows packed as a decoder might */
  static const uint32_t size[6][2] = { { 256, 64 }, { 250, 62 }, { 242, 64 }, { 234, 48 }, { 176, 64 }, { 98, 64 } };
  say ("  other widths, rows rounded up to 8 and to 64:");
  for (int k = 0; k < 6; k++)
    for (int r = 8; r <= 64; r += 56)
      {
	uint32_t w = size[k][0], h = size[k][1], m = (uint32_t) r - 1;
	uint32_t crow = (w / 2 + m) & ~m;	/* (the luma's rows twice the chroma's) */
	int n = source_try (p, sh, dh, dc, 0, 0, crow * 2, U, V, crow, w, h, h);
	say (" %u: %d", (unsigned) w, n);
	all += n > 0, refused += n < 0, mistaken += n < 0;
      }
  say ("\n");
  result (!all, "every place taken gives the right picture");
  result (!mistaken, "only what the core can't do is refused");
  say ("  (%d refused)\n", refused);
  video2d (0);
}

static void
waits_test (void)
{
  say ("Where a YUV present's time goes (kit 35)\n");
  if (driver_version < 32)
    {
      result (0, "EtnaRender 0.32 or later");
      return;
    }
  const char *e = sys_screen (&scr.base, &scr.stride, &scr.width, &scr.height, &scr.bpp, &scr.rgb, &scr.is565);
  if (!result (!e && scr.bpp == 4, "a 32 bpp screen") || !result (video2d (1) != 0, "the setting video2d on"))
    return;
  struct drm_riscos_etna_2d a;
  memset (&a, 0, sizeof a);
  uint32_t w = scr.width < 1280 ? scr.width & ~15u : 1280, h = scr.height < 720 ? scr.height & ~15u : 720;
  uint32_t sh = g2d_source (0, w, h, &a);
  if (!result (sh != 0, "a picture"))
    return;
  int32_t one[1][6] = { { 0, 0, (int32_t) w, (int32_t) h, 0, 0 } };
  dirty (0, 0, w, h);
  const int N = 50;
  uint32_t f = 0, fails = 0;
  sys_command ("EtnaRender 2d zero");
  /* 1: the calls alone, then one wait */
  unsigned t0 = now_cs ();
  for (int k = 0; k < N; k++)
    fails += yuv_present (sh, &a, 0, 0, 0, (const int32_t (*)[6]) one, 1, 0, &f) != 0;
  unsigned t1 = now_cs ();
  r3d_wait (f, 300);
  unsigned t2 = now_cs ();
  uint32_t timed = stats[ST_G2D_TIMED], run = stats[ST_G2D_RUN_US];
  say ("  %d presents of %u x %u, not waited for: the calls %u cs (%u us each); all done %u cs later\n", N,
       (unsigned) w, (unsigned) h, t1 - t0, (t1 - t0) * 10000u / N, t2 - t1);
  say ("  the GC320's own time: %u us each\n", timed ? (unsigned) (run / timed) : 0u);
  /* 2: each looked at until done (0 cs waits) */
  uint32_t looks = 0;
  t0 = now_cs ();
  for (int k = 0; k < N; k++)
    {
      fails += yuv_present (sh, &a, 0, 0, 0, (const int32_t (*)[6]) one, 1, 0, &f) != 0;
      while (r3d_wait (f, 0) != 0 && now_cs () - t0 < 2000)
	looks++;
    }
  t1 = now_cs ();
  say ("  %d presents, each looked at until done (RISC3D_Wait 0 cs, %u looks): %u cs (%u us each)\n", N,
       (unsigned) looks, t1 - t0, (t1 - t0) * 10000u / N);
  /* 3: each waited for */
  t0 = now_cs ();
  for (int k = 0; k < N; k++)
    {
      fails += yuv_present (sh, &a, 0, 0, 0, (const int32_t (*)[6]) one, 1, 0, &f) != 0;
      r3d_wait (f, 300);
    }
  t1 = now_cs ();
  say ("  %d presents, each waited for (RISC3D_Wait 300 cs): %u cs (%u us each)\n", N, t1 - t0,
       (t1 - t0) * 10000u / N);
  /* 4: each waited for by the etnaviv wait */
  t0 = now_cs ();
  for (int k = 0; k < N; k++)
    {
      fails += yuv_present (sh, &a, 0, 0, 0, (const int32_t (*)[6]) one, 1, 0, &f) != 0;
      wait_fence (f, 300);
    }
  t1 = now_cs ();
  say ("  %d presents, each waited for (DRM_ETNAVIV_WAIT_FENCE): %u cs (%u us each)\n", N, t1 - t0,
       (t1 - t0) * 10000u / N);
  /* 5 (kit 36): the same as 3 with no OS_UpCall 6: EtnaRender's own
     wait alone. The difference is the UpCall's handler's */
  sys_command ("EtnaRender upcalls off");
  t0 = now_cs ();
  for (int k = 0; k < N; k++)
    {
      fails += yuv_present (sh, &a, 0, 0, 0, (const int32_t (*)[6]) one, 1, 0, &f) != 0;
      r3d_wait (f, 300);
    }
  t1 = now_cs ();
  sys_command ("EtnaRender upcalls on");
  say ("  %d presents, each waited for with *EtnaRender upcalls off: %u cs (%u us each)\n", N, t1 - t0,
       (t1 - t0) * 10000u / N);
  timed = stats[ST_G2D_TIMED];
  say ("  in all: %u pieces timed, on the core %u us each (longest %u), waiting to start %u us each (longest %u)\n",
       (unsigned) timed, timed ? (unsigned) (stats[ST_G2D_RUN_US] / timed) : 0u, (unsigned) stats[ST_G2D_RUN_MAX],
       timed ? (unsigned) (stats[ST_G2D_WAIT_US] / timed) : 0u, (unsigned) stats[ST_G2D_WAIT_MAX]);
  result (!fails, "every present taken");
  close_bo (sh);
  video2d (0);
  e = sys_redraw (dirty_x0, dirty_y0, dirty_x1 - dirty_x0, dirty_y1 - dirty_y0);
  if (e)
    say ("  (the screen not redrawn: %s)\n", e);
}

/* ---- (kit 32) a 1080p picture scaled: what each case costs, and kit
   32's experiments (*EtnaRender 2d exp 1-5) against 0.30's two passes ---- */

/* n conversions, each waited for (the 'R' 0x20 request's own time):
   best and mean in us; 0 or the request's answer */
static uint32_t scale_wall;		/* us each by RISC OS's clock, waits and all */
static int
scale_time (struct drm_riscos_etna_2d *a, int n, uint32_t *best, uint32_t *mean)
{
  uint64_t sum = 0;
  unsigned t0 = now_cs ();		/* (kit 36) RISC OS's clock beside the driver's own times */
  *best = ~0u;
  for (int k = 0; k < n; k++)
    {
      int r = g2d_req (a);
      if (r)
	return r;
      uint32_t us = a->out[DRM_RISCOS_2D_OUT_US];
      sum += us;
      *best = us < *best ? us : *best;
    }
  *mean = (uint32_t) (sum / (uint64_t) n);
  scale_wall = (now_cs () - t0) * 10000u / (unsigned) n;
  return 0;
}

static void
scale_test (int experiments, const char *label)
{
  say ("A 1920 x 1080 picture scaled (kit 32)%s%s\n", label ? ": " : "", label ? label : "");
  if (driver_version < 31)
    {
      result (0, "EtnaRender 0.31 or later");
      return;
    }
  const char *e = sys_screen (&scr.base, &scr.stride, &scr.width, &scr.height, &scr.bpp, &scr.rgb, &scr.is565);
  int screen_ok = !e && scr.bpp == 4 && scr.width >= 1920 && scr.height >= 1080;
  if (!result (video2d (1) != 0, "the setting video2d on"))
    return;
  struct drm_riscos_etna_2d a;
  memset (&a, 0, sizeof a);
  uint32_t sh = g2d_source (0, 1920, 1080, &a);
  uint32_t *dc = 0, dh = sh ? new_bo (1920 * 1080 * 4, &dc) : 0;
  if (!result (sh && dh, "buffers for a 1080p picture"))
    {
      video2d (0);
      return;
    }
  static const uint32_t size[][2] = { { 1920, 1080 }, { 1440, 1080 }, { 1440, 810 }, { 1280, 720 }, { 960, 540 } };
  say ("  case            to memory: best / mean us    to the screen: best / mean us   by RISC OS's clock, memory / screen (10 each, bilinear)\n");
  int fails = 0;
  if (screen_ok)
    dirty (0, 0, 1920, 1080);
  for (unsigned k = 0; k < sizeof size / sizeof size[0]; k++)
    {
      uint32_t b1 = 0, m1 = 0, b2 = 0, m2 = 0;
      a.op = DRM_RISCOS_2D_YUV, a.flags = DRM_RISCOS_2D_F_BILINEAR;
      a.dst_handle = dh, a.dst_stride = size[k][0] * 4, a.dst_width = size[k][0], a.dst_height = size[k][1];
      a.dst_x = a.dst_y = 0;
      int r1 = scale_time (&a, 10, &b1, &m1), r2 = -1;
      uint32_t wall1 = scale_wall;
      if (screen_ok)
	{
	  a.flags |= DRM_RISCOS_2D_F_DST_SCREEN;
	  r2 = scale_time (&a, 10, &b2, &m2);
	}
      say ("  %4u x %4u     %s%6u / %6u          %s%6u / %6u     %6u / %6u\n", (unsigned) size[k][0], (unsigned) size[k][1],
	   r1 ? "!" : " ", (unsigned) b1, (unsigned) m1, r2 ? "!" : " ", (unsigned) b2, (unsigned) m2,
	   (unsigned) wall1, screen_ok ? (unsigned) scale_wall : 0u);
      fails += r1 != 0 || (screen_ok && r2 != 0);
    }
  result (!fails, "every case converted");
  if (experiments)
    {
      /* 1920 x 1080 -> 1440 x 810: 0.30's way, kept, then each
	 experiment against it */
      static const char *const exp_name[8] = { "two passes, A8R8G8B8 between (0.32: 32-pixel columns)", "the one-pass blit",
	"the one-pass blit, ONE_PASS_FILTER_BLT command", "two passes, YUY2 between",
	"two passes, vertical in 16-pixel columns", "two passes, vertical in 32-pixel columns",
	"two passes, the hardware's own columns (0.30)", "two passes, down first, then along the rows (0.34)" };
      uint32_t *ref = malloc (1440 * 810 * 4);
      for (int x = 0; ref && x < (driver_version >= 34 ? 8 : 6); x++)
	{
	  char cmd[32];
	  snprintf (cmd, sizeof cmd, "EtnaRender 2d exp %d", x);
	  sys_command (cmd);
	  memset (dc, 0x5a, 1440 * 810 * 4);
	  a.op = DRM_RISCOS_2D_YUV, a.flags = DRM_RISCOS_2D_F_BILINEAR;
	  a.dst_handle = dh, a.dst_stride = 1440 * 4, a.dst_width = 1440, a.dst_height = 810;
	  uint32_t g0 = stats[ST_G2D_TIMEOUTS];
	  int r = g2d_req (&a);
	  /* (kit 33) was it finished when the request said so? The last
	     pixel, and how many of the last row's, at once and 50 cs on */
	  volatile uint32_t *last = dc + 1440 * 809;
	  uint32_t now_last = last[1439], now_row = 0, later_row = 0;
	  for (int i = 0; i < 1440; i++)
	    now_row += last[i] != 0x5a5a5a5au;
	  uint32_t idle = a.out[DRM_RISCOS_2D_OUT_IDLE], us1 = a.out[DRM_RISCOS_2D_OUT_US];
	  unsigned t1 = now_cs ();
	  while (now_cs () - t1 < 50)
	    ;
	  for (int i = 0; i < 1440; i++)
	    later_row += last[i] != 0x5a5a5a5au;
	  say ("  exp %d: request %u us, idle &%08X; the last row written: %u of 1440 at once, %u after 50 cs"
	       " (last pixel at once &%08X)\n", x, (unsigned) us1, (unsigned) idle, (unsigned) now_row,
	       (unsigned) later_row, (unsigned) now_last);
	  uint32_t over8 = 0, worst = 0, best = 0, mean = 0;
	  if (!r)
	    {
	      if (!x)
		memcpy (ref, dc, 1440 * 810 * 4);
	      else
		for (uint32_t i = 0; i < 1440 * 810; i++)
		  {
		    uint32_t err = (uint32_t) chan_err (dc[i] & 0xffffff, ref[i] & 0xffffff);
		    over8 += err > 8;
		    worst = err > worst ? err : worst;
		  }
	      r = scale_time (&a, 10, &best, &mean);
	    }
	  say ("  exp %d, %s: answer %d%s; %u of 1166400 pixels more than 8 from 0.30's (worst %u); best %u us, mean %u us; %u by RISC OS's clock\n",
	       x, exp_name[x], r, stats[ST_G2D_TIMEOUTS] != g0 ? " (timed out: the core reset)" : "",
	       (unsigned) over8, (unsigned) worst, (unsigned) best, (unsigned) mean, (unsigned) scale_wall);
	}
      free (ref);
      sys_command ("EtnaRender 2d exp 0");
      result (1, "the experiments run (see above: right if 0 pixels are far out)");
    }
  close_bo (dh);
  close_bo (sh);
  video2d (0);
  if (screen_ok)
    {
      e = sys_redraw (dirty_x0, dirty_y0, dirty_x1 - dirty_x0, dirty_y1 - dirty_y0);
      if (e)
	say ("  (the screen not redrawn: %s)\n", e);
    }
}

/* (kit 25) RISC3D 0.18's IN_FENCE, as Strada will use it: another
   file (the web task's) clears a cached import of the program's memory
   with the GPU; this file presents the same memory, imported here too,
   at once with the clear's fence as its in-fence, without waiting.
   Queue order must put the clear first. The CPU has read the memory
   just before (its lines in the caches), which the GPU's copy doesn't
   see. Every other round out of step (the edges through the driver's
   buffer). 20 rounds, every pixel checked. */
#define PF_W 256
#define PF_H 64
static void
present_in_fence_test (void)
{
  say ("  An in-fence (kit 25): another file's GPU clear presented at once, not waited for\n");
  if (driver_version < 25)
    {
      say ("  (EtnaRender 0.25 or later: not tested)\n");
      return;
    }
  int mine = file, other = -1;
  const char *e = sys_open (&other);
  if (!result (!e, "a second file (the other task's)"))
    return;
  uint32_t *mem = sys_user_memory (PF_W * PF_H * 4);
  if (!result (mem != 0, "memory for the source"))
    {
      sys_close (other);
      return;
    }
  memset (mem, 0, PF_W * PF_H * 4);
  struct drm_etnaviv_gem_userptr ub = { (uintptr_t) mem, PF_W * PF_H * 4, ETNA_USERPTR_READ | ETNA_USERPTR_WRITE, 0 };
  file = other;
  int rb = io (IOC (RW, DRM_ETNAVIV_GEM_USERPTR, ub), &ub);
  file = mine;
  struct drm_etnaviv_gem_userptr ua = { (uintptr_t) mem, PF_W * PF_H * 4, ETNA_USERPTR_READ, 0 };
  int ra = io (IOC (RW, DRM_ETNAVIV_GEM_USERPTR, ua), &ua);
  if (!result (!rb && ub.handle && !ra && ua.handle, "the memory imported by both files"))
    {
      sys_close (other);
      return;
    }
  const uint32_t X0 = 64, Y0 = 64;
  dirty (X0, Y0, PF_W + 16, PF_H);
  uint32_t f0 = stats[ST_IN_FENCES];
  uint32_t wrong = 0, wrong_rounds = 0, refused = 0, sum = 0;
  for (int k = 0; k < 20; k++)
    {
      /* the CPU reads it (lines in the caches, from before the GPU writes) */
      for (uint32_t i = 0; i < PF_W * PF_H; i += 8)
	sum += mem[i];
      uint32_t colour = pat ((uint32_t) k * 11 + 5, 9), fence = 0;
      file = other;
      int rc = clear (ub.handle, 0, PF_W, PF_H, src_word (colour), &fence);
      file = mine;
      uint32_t dx = X0 + (k & 1);	/* odd rounds out of step: the edges */
      struct drm_riscos_present_rect r = { (int32_t) dx, (int32_t) Y0, PF_W, PF_H, 0, 0 };
      struct drm_riscos_present p;
      memset (&p, 0, sizeof p);
      p.handle = ua.handle, p.format = src_format (), p.width = PF_W, p.height = PF_H;
      p.uif_height_or_stride = PF_W * 4, p.rect_count = 1, p.rects = (uintptr_t) &r;
      p.flags = DRM_RISCOS_PRESENT_IN_FENCE, p.in_sync = fence;
      int ret = rc ? rc : io (DRM_IOCTL_RISCOS_PRESENT_FENCE, &p);
      if (ret)
	{
	  refused++;
	  continue;
	}
      wait_fence (p.out_sync ? p.out_sync : fence, 300);
      uint32_t bad = 0, want = scr_colour (colour);
      for (uint32_t y = 0; y < PF_H; y++)
	for (uint32_t x = 0; x < PF_W; x++)
	  bad += scr_px (dx + x, Y0 + y) != want;
      wrong += bad;
      wrong_rounds += bad != 0;
    }
  say ("  20 rounds of %u pixels: %u wrong in %u rounds; %u refused; %u presents with an in-fence"
       " (the CPU's sum %u)\n", (unsigned) (PF_W * PF_H), (unsigned) wrong, (unsigned) wrong_rounds,
       (unsigned) refused, (unsigned) (stats[ST_IN_FENCES] - f0), (unsigned) (sum & 0xff));
  result (!refused && !wrong, "every pixel of the other file's clear reached the screen");
  /* a fence not yet issued: refused */
  struct drm_riscos_present_rect r = { (int32_t) X0, (int32_t) Y0, 16, 4, 0, 0 };
  struct drm_riscos_present p;
  memset (&p, 0, sizeof p);
  p.handle = ua.handle, p.format = src_format (), p.width = PF_W, p.height = PF_H;
  p.uif_height_or_stride = PF_W * 4, p.rect_count = 1, p.rects = (uintptr_t) &r;
  p.flags = DRM_RISCOS_PRESENT_IN_FENCE, p.in_sync = stats[ST_JOBS] + 1000000;
  result (io (DRM_IOCTL_RISCOS_PRESENT_FENCE, &p) == -22, "a fence not yet issued: refused (EINVAL)");
  close_bo (ua.handle);
  file = other;
  close_bo (ub.handle);
  file = mine;
  sys_close (other);
}

#define PC_W 256
#define PC_H 128

/* (kit 24) One big rectangle a frame, as Strada's scrolling page: 600 x
   400 of a 1280-pixel-wide source (rows of 2,400 bytes in a 5,120-byte
   stride, which 0.23 cleaned row by row: 400 ranges, each after a DSB).
   50 rounds with CLEAN_SRC, every pixel checked; the time taken and how
   EtnaRender cleaned (0.24 plans by cost: rows, one span, or the whole
   cache). */
#define PB_W 1280
#define PB_H 400
static void
present_clean_big (void)
{
  say ("  One big rectangle a frame (kit 24): 600 x 400 of a 1280 x 400 source\n");
  uint32_t *mem = sys_user_memory (PB_W * PB_H * 4);
  if (!result (mem != 0, "memory for the big source"))
    return;
  memset (mem, 0, PB_W * PB_H * 4);
  struct drm_etnaviv_gem_userptr up = { (uintptr_t) mem, PB_W * PB_H * 4, ETNA_USERPTR_READ, 0 };
  if (!result (io (IOC (RW, DRM_ETNAVIV_GEM_USERPTR, up), &up) == 0 && up.handle, "the big source imported"))
    return;
  const uint32_t X0 = 64, Y0 = 64;
  uint32_t rw = 600, rh = 400;
  if (X0 + rw > scr.width)
    rw = scr.width - X0;
  if (Y0 + rh > scr.height)
    rh = scr.height - Y0;
  dirty (X0, Y0, rw, rh);
  uint32_t c0 = stats[ST_CLEANS], r0 = stats[ST_CLEAN_RANGES], k0 = stats[ST_CLEAN_KB],
    w0 = stats[ST_CLEAN_WHOLES], s0 = driver_version >= 24 ? stats[ST_CLEAN_SPANS] : 0;
  uint32_t wrong = 0, wrong_rounds = 0, refused = 0, cs = 0;
  for (int k = 0; k < 50; k++)
    {
      uint32_t colour = pat ((uint32_t) k * 7 + 3, 5);
      uint32_t word = src_word (colour);
      for (uint32_t y = 0; y < rh; y++)
	for (uint32_t x = 0; x < rw; x++)
	  mem[y * PB_W + 100 + x] = word;
      struct drm_riscos_present_rect r = { (int32_t) X0, (int32_t) Y0, (int32_t) rw, (int32_t) rh, 100, 0 };
      struct drm_riscos_present p;
      memset (&p, 0, sizeof p);
      p.handle = up.handle, p.format = src_format (), p.width = PB_W, p.height = PB_H;
      p.uif_height_or_stride = PB_W * 4, p.rect_count = 1, p.rects = (uintptr_t) &r;
      p.flags = DRM_RISCOS_PRESENT_CLEAN_SRC;
      unsigned t0 = now_cs ();
      int ret = io (DRM_IOCTL_RISCOS_PRESENT_FENCE, &p);
      cs += now_cs () - t0;
      if (ret)
	{
	  refused++;
	  continue;
	}
      if (p.out_sync)
	wait_fence (p.out_sync, 300);
      uint32_t bad = 0, want = scr_colour (colour);
      for (uint32_t y = 0; y < rh; y++)
	for (uint32_t x = 0; x < rw; x++)
	  bad += scr_px (X0 + x, Y0 + y) != want;
      wrong += bad;
      wrong_rounds += bad != 0;
    }
  uint32_t n = stats[ST_CLEANS] - c0;
  say ("  50 rounds, %u pixels each: %u wrong in %u rounds; %u refused\n", (unsigned) (rw * rh),
       (unsigned) wrong, (unsigned) wrong_rounds, (unsigned) refused);
  say ("  the presents took %u cs in all (cleaning and starting the copy)\n", (unsigned) cs);
  say ("  cleaned: %u presents, %u ranges (%u spans), %u KB, the whole cache %u times\n", (unsigned) n,
       (unsigned) (stats[ST_CLEAN_RANGES] - r0),
       (unsigned) (driver_version >= 24 ? stats[ST_CLEAN_SPANS] - s0 : 0),
       (unsigned) (stats[ST_CLEAN_KB] - k0), (unsigned) (stats[ST_CLEAN_WHOLES] - w0));
  result (!refused && !wrong, "every pixel of the big rectangle reached the screen");
  close_bo (up.handle);
}

static void
present_clean_test (void)
{
  say ("Presents of a cached import the CPU writes (kits 23 and 24): CLEAN_SRC; an in-fence (kit 25)\n");
  const char *e = sys_screen (&scr.base, &scr.stride, &scr.width, &scr.height, &scr.bpp,
			      &scr.rgb, &scr.is565);
  if (!result (!e, e ? e : "the screen's mode read") || !result (scr.bpp == 4, "a 32 bpp screen"))
    return;
  uint32_t *mem = sys_user_memory (PC_W * PC_H * 4);
  if (!result (mem != 0, "memory for the source"))
    return;
  for (uint32_t i = 0; i < PC_W * PC_H; i++)
    mem[i] = src_word (pat (i % PC_W, i / PC_W));
  struct drm_etnaviv_gem_userptr up = { (uintptr_t) mem, PC_W * PC_H * 4, ETNA_USERPTR_READ, 0 };
  if (!result (io (IOC (RW, DRM_ETNAVIV_GEM_USERPTR, up), &up) == 0 && up.handle, "the memory imported"))
    return;
  const uint32_t X0 = 64, Y0 = 64;
  dirty (X0, Y0, PC_W, PC_H);
  counters ("before");
  unsigned seed = 12345;
  for (int phase = 0; phase < 2; phase++)
    {
      uint32_t wrong = 0, wrong_rounds = 0, pixels = 0, refused = 0;
      for (int k = 0; k < 300; k++)
	{
	  seed = seed * 1103515245u + 12345u;
	  uint32_t rw = 8 + (seed >> 8) % 57, rh = 1 + (seed >> 16) % 32;
	  uint32_t rx = (seed >> 4) % (PC_W - rw), ry = (seed >> 20) % (PC_H - rh);
	  uint32_t colour = pat ((uint32_t) k, (uint32_t) phase);
	  for (uint32_t y = ry; y < ry + rh; y++)
	    for (uint32_t x = rx; x < rx + rw; x++)
	      mem[y * PC_W + x] = src_word (colour);
	  struct drm_riscos_present_rect r = { (int32_t) (X0 + rx), (int32_t) (Y0 + ry), (int32_t) rw,
					       (int32_t) rh, (int32_t) rx, (int32_t) ry };
	  struct drm_riscos_present p;
	  memset (&p, 0, sizeof p);
	  p.handle = up.handle, p.format = src_format (), p.width = PC_W, p.height = PC_H;
	  p.uif_height_or_stride = PC_W * 4, p.rect_count = 1, p.rects = (uintptr_t) &r;
	  p.flags = phase == 0 ? DRM_RISCOS_PRESENT_CLEAN_SRC : 0;
	  if (io (DRM_IOCTL_RISCOS_PRESENT_FENCE, &p))
	    {
	      refused++;
	      continue;
	    }
	  if (p.out_sync)
	    wait_fence (p.out_sync, 300);
	  uint32_t bad = 0, want = scr_colour (colour);
	  for (uint32_t y = 0; y < rh; y++)
	    for (uint32_t x = 0; x < rw; x++)
	      bad += scr_px (X0 + rx + x, Y0 + ry + y) != want;
	  wrong += bad;
	  wrong_rounds += bad != 0;
	  pixels += rw * rh;
	}
      say ("  %s: 300 rounds, %u pixels, %u wrong in %u rounds; %u refused\n",
	   phase == 0 ? "with CLEAN_SRC" : "without (no cleaning: stale lines show)",
	   (unsigned) pixels, (unsigned) wrong, (unsigned) wrong_rounds, (unsigned) refused);
      if (phase == 0)
	{
	  result (!refused, "every present with CLEAN_SRC taken (EtnaRender 0.23 or later)");
	  result (!wrong, "every changed pixel reached the screen");
	}
    }
  close_bo (up.handle);
  present_clean_big ();			/* (kit 24) */
  present_in_fence_test ();		/* (kit 25) */
  counters ("after");
  e = sys_redraw (dirty_x0, dirty_y0, dirty_x1 - dirty_x0, dirty_y1 - dirty_y0);
  if (e)
    say ("  (the screen not redrawn: %s)\n", e);
  result (stats[ST_TIMEOUTS] == 0 && stats[ST_RESETS] == 0 && stats[ST_MMU_FAULTS] == 0
	  && stats[ST_BUS_ERRORS] == 0, "no timeouts, resets, MMU faults or bus errors");
}

int
main (int argc, char **argv)
{
  int hang = 0, platform = 0, presents = 0, speeds = 0, splits = 0, extras = 0;
  unsigned coherence = 0;		/* (kit 18) seconds */
  int yuv = 0;				/* (kit 22) */
  int pclean = 0;			/* (kit 23) */
  int g2dmode = 0;			/* (kit 26) */
  const char *vpu_hold = 0;		/* (kit 29) */
  const char *scale_label = 0;		/* (kit 32) */
  for (int i = 1; i < argc; i++)
    if (!strcmp (argv[i], "hang"))
      hang = 1;
    else if (!strcmp (argv[i], "present"))
      presents = 1;
    else if (!strcmp (argv[i], "speed"))
      speeds = 1;
    else if (!strcmp (argv[i], "split"))
      splits = 1;
    else if (!strcmp (argv[i], "extras"))
      extras = 1;
    else if (!strcmp (argv[i], "extras-sleep"))
      extras = 2;
    else if (!strcmp (argv[i], "yuv"))
      yuv = 1;
    else if (!strcmp (argv[i], "yuvprobe"))
      yuv = 2;
    else if (!strcmp (argv[i], "presentclean"))
      pclean = 1;
    else if (!strcmp (argv[i], "gc320"))	/* (kit 26) */
      g2dmode = 1;
    else if (!strcmp (argv[i], "video"))	/* (kit 27) */
      g2dmode = 2;
    else if (!strcmp (argv[i], "source"))	/* (kit 38) */
      g2dmode = 7;
    else if (!strcmp (argv[i], "waits"))	/* (kit 35) */
      g2dmode = 6;
    else if (!strcmp (argv[i], "scale"))	/* (kit 32) */
      g2dmode = 4;
    else if (!strcmp (argv[i], "scale-exp"))	/* (kit 32) and the experiments */
      g2dmode = 5;
    else if (!strcmp (argv[i], "-label") && i + 1 < argc)
      scale_label = argv[++i];
    else if (!strcmp (argv[i], "vpu") && i + 1 < argc)	/* (kit 29) */
      g2dmode = 3, vpu_hold = argv[++i];
    else if (!strcmp (argv[i], "coherence"))
      {
	coherence = 60;
	if (i + 1 < argc && argv[i + 1][0] >= '1' && argv[i + 1][0] <= '9')
	  coherence = (unsigned) atoi (argv[++i]);
      }
    else if (!strcmp (argv[i], "platform"))
      platform = 1;
    else if (!strcmp (argv[i], "-o") && i + 1 < argc)
      out = fopen (argv[++i], "a");

  if (platform)
    {
      /* before the module is loaded: what RISC OS calls this machine
	 (EtnaRender goes by the name: see the ReadMe) */
      unsigned class_number = 0;
      const char *name = sys_platform (&class_number);
      say ("Machine: \"%s\" (platform class %u)\n", name, class_number);
      if (out)
	fclose (out);
      return 0;
    }
  say ("EtnaCheck (EtnaRender's hardware test kit 39)\n");
  unsigned version = 0, model = 0, revision = 0, hz = 0;
  const char *e = sys_info (&version, &model, &revision, &hz, &stats);
  say ("1 The driver\n");
  if (!result (!e, e ? e : "EtnaRender answers"))
    goto done;
  driver_version = version;
  say ("  EtnaRender %u.%02u, Vivante GC%X revision %X, core clock %u MHz\n", version / 100,
       version % 100, model, revision, hz / 1000000);
  e = sys_open (&file);
  if (!result (!e, e ? e : "a file opened"))
    goto done;

  say ("2 The GPU's description\n");
  static const char *const names[] = { "", "model", "revision", "features", "minor 0",
    "minor 1", "minor 2", "minor 3", "minor 4", "minor 5" };
  for (uint32_t p = ETNAVIV_PARAM_GPU_MODEL; p <= ETNAVIV_PARAM_GPU_FEATURES_6; p++)
    say ("  %-9s &%08X\n", names[p], (unsigned) param (p));
  pixel_pipes = (unsigned) param (ETNAVIV_PARAM_GPU_PIXEL_PIPES);
  say ("  streams %u, registers %u, threads %u, vertex cache %u, shader cores %u,\n"
       "  pixel pipes %u, vertex output buffer %u, instructions %u, constants %u, varyings %u\n",
       (unsigned) param (ETNAVIV_PARAM_GPU_STREAM_COUNT),
       (unsigned) param (ETNAVIV_PARAM_GPU_REGISTER_MAX),
       (unsigned) param (ETNAVIV_PARAM_GPU_THREAD_COUNT),
       (unsigned) param (ETNAVIV_PARAM_GPU_VERTEX_CACHE_SIZE),
       (unsigned) param (ETNAVIV_PARAM_GPU_SHADER_CORE_COUNT), pixel_pipes,
       (unsigned) param (ETNAVIV_PARAM_GPU_VERTEX_OUTPUT_BUFFER_SIZE),
       (unsigned) param (ETNAVIV_PARAM_GPU_INSTRUCTION_COUNT),
       (unsigned) param (ETNAVIV_PARAM_GPU_NUM_CONSTANTS),
       (unsigned) param (ETNAVIV_PARAM_GPU_NUM_VARYINGS));
  char name[16] = "";
  struct drm_version v;
  memset (&v, 0, sizeof v);
  v.name = name;
  v.name_len = sizeof name - 1;
  int r = io (DRM_IOCTL_VERSION, &v);
  say ("  DRM driver \"%s\" %d.%d\n", name, v.version_major, v.version_minor);
  result (r == 0 && !strcmp (name, "etnaviv") && v.version_major == 1 && v.version_minor >= 4,
	  "the driver Mesa expects (etnaviv 1.4 or later)");
  result (param (ETNAVIV_PARAM_GPU_MODEL) == model && model != 0, "the same model both ways");
  result ((param (ETNAVIV_PARAM_GPU_FEATURES_0) & 4) != 0, "a 3D core (the 3D pipe feature)");

  say ("3 Buffers\n");
  uint32_t *a = 0, *b = 0;
  uint32_t ha = new_bo (1 << 20, &a), hb = new_bo (4096, &b);
  if (!result (ha && hb && a && b && a != b, "two buffers made"))
    goto done;
  int zero = 1;
  for (uint32_t i = 0; i < (1 << 18); i++)
    zero &= a[i] == 0;
  result (zero, "a new buffer is zeroed");
  for (uint32_t i = 0; i < (1 << 18); i++)
    a[i] = i * 2654435761u;
  int same = 1;
  for (uint32_t i = 0; i < (1 << 18); i++)
    same &= a[i] == i * 2654435761u;
  result (same, "1 MB written and read back");
  struct drm_etnaviv_gem_new none = { 0, 0, 0 };
  result (io (IOC (RW, DRM_ETNAVIV_GEM_NEW, none), &none) == -22, "an empty buffer is refused");
  close_bo (ha);
  close_bo (hb);

  if (hang)
    {
      hang_test ();
      goto done;
    }
  if (presents)
    {
      present_test ();
      goto done;
    }
  if (speeds)
    {
      speed_test ();
      submit_cost_test ();		/* (kit 15) */
      goto done;
    }
  if (splits)
    {
      split_test ();
      goto done;
    }
  if (extras)
    {
      extras_test (extras == 2);
      goto done;
    }
  if (pclean)
    {
      present_clean_test ();
      goto done;
    }
  if (g2dmode)
    {
      if (g2dmode == 7)
	source_test ();
      else if (g2dmode == 6)
	waits_test ();
      else if (g2dmode >= 4)
	scale_test (g2dmode == 5, scale_label);
      else if (g2dmode == 3)
	vpu_test (vpu_hold);
      else if (g2dmode == 2)
	video_test ();
      else
	g2d_test ();
      goto done;
    }
  if (yuv)
    {
      if (yuv == 2)
	yuv_probe ();
      else
	yuv_test ();
      goto done;
    }
  if (coherence)
    {
      coherence_test (coherence);
      goto done;
    }

  say ("4 The first job\n");
  uint32_t nops[4] = { OP_NOP, 0, OP_NOP, 0 }, fence = 0;
  unsigned irqs = stats[ST_IRQS], t0 = now_cs ();
  r = submit (nops, 4, 0, 0, 0, 0, &fence);
  if (!result (r == 0 && fence != 0, "the stream was taken"))
    goto done;
  r = wait_fence (fence, 300);
  say ("  the wait ended after %u cs with %d\n", now_cs () - t0, r);
  counters ("after");
  if (!result (r == 0, "the job finished"))
    {
      if (stats[ST_IRQS] == irqs && driver_version < 2)
	say ("  No interrupt arrived from the GPU. Either the front end never ran\n"
	     "  the job, or the interrupt's device number is wrong: see the ReadMe\n"
	     "  (the IRQ option). Please send this file and *EtnaRender's output.\n");
      else if (stats[ST_IRQS] == irqs)
	say ("  The GPU never reported the job done, by its interrupt or when the\n"
	     "  driver looked: the front end didn't run it. Please send this file.\n");
      goto done;
    }
  if (!result (stats[ST_IRQS] > irqs, "its interrupt arrived"))
    say ("  The job ran, and the driver found it finished by looking at the GPU:\n"
	 "  the GPU works. But its interrupt didn't reach the driver, most likely\n"
	 "  because the interrupt's device number is wrong (see the ReadMe: the\n"
	 "  IRQ option). The rest of the tests go on without it.\n");

  say ("5 200 jobs\n");
  t0 = now_cs ();
  int ok = 1;
  for (int i = 0; i < 200 && ok; i++)
    ok = submit (nops, 4, 0, 0, 0, 0, &fence) == 0;
  r = ok ? wait_fence (fence, 500) : -1;
  say ("  %u cs\n", now_cs () - t0);
  if (!result (ok && r == 0, "all finished"))
    goto done;

  say ("6 A clear by the GPU, 128 x 128 (%s)\n",
       pixel_pipes > 1 ? "two pixel pipes" : "one pixel pipe");
  uint32_t *cpu = 0, h = new_bo (4096 + 128 * 128 * 4 + 4096, &cpu);
  if (!result (h != 0, "a buffer for it"))
    goto done;
  for (uint32_t i = 0; i < 1024 + 128 * 128 + 1024; i++)
    cpu[i] = 0x77777777;
  r = clear (h, 4096, 128, 128, 0x44332211, &fence);
  r = r ? r : wait_fence (fence, 300);
  counters ("after");
  if (!result (r == 0, "the job finished"))
    goto done;
  int px = check_pixels (cpu + 1024, 128 * 128, 0x44332211, "the picture");
  if (!px)
    {
      /* which rows changed says a lot (one pipe's half, say) */
      for (int y = 0; y < 128; y += 16)
	say ("  row %3d starts &%08X &%08X\n", y, (unsigned) cpu[1024 + y * 128],
	     (unsigned) cpu[1024 + y * 128 + 1]);
    }
  result (px, "every pixel has the colour");
  result (check_pixels (cpu, 1024, 0x77777777, "the 4 KB before")
	  & check_pixels (cpu + 1024 + 128 * 128, 1024, 0x77777777, "the 4 KB after"),
	  "nothing outside the picture was touched");
  close_bo (h);
  if (!px)
    goto done;

  say ("7 Clears, 1920 x 1088\n");
  h = new_bo (1920 * 1088 * 4, &cpu);
  if (!result (h != 0, "an 8 MB buffer"))
    goto done;
  t0 = now_cs ();
  ok = 1;
  for (int i = 0; i < 20 && ok; i++)
    ok = clear (h, 0, 1920, 1088, i & 1 ? 0xff0000ff : 0xff00ff00, &fence) == 0;
  r = ok ? wait_fence (fence, 1000) : -1;
  unsigned cs = now_cs () - t0;
  say ("  20 frames in %u cs", cs);
  if (cs)
    say (" (%u frames a second, %u MB/s)", 2000 / cs, 20 * 8 * 100 / cs);
  say ("\n");
  result (ok && r == 0, "all finished");
  result (check_pixels (cpu, 1920 * 1088, 0xff0000ff, "the last frame"), "the last frame is right");
  close_bo (h);

  say ("8 A stream the driver must refuse\n");
  uint32_t link[2] = { OP_LINK | 2, 0 };
  result (submit (link, 2, 0, 0, 0, 0, 0) == -22, "a LINK from a program is refused");

  say ("9 Nothing went wrong on the way\n");
  counters ("at the end");
  result (stats[ST_TIMEOUTS] == 0 && stats[ST_RESETS] == 0 && stats[ST_MMU_FAULTS] == 0
	  && stats[ST_BUS_ERRORS] == 0,
	  "no timeouts, resets, MMU faults or bus errors since EtnaRender started");

done:
  if (file)
    sys_close (file);
  say ("\n");
  sys_status ();
  say ("EtnaCheck%s: %d passed, %d failed\n", hang ? " hang" : presents ? " present" : speeds ? " speed" : splits ? " split" : extras ? " extras" : coherence ? " coherence" : yuv ? " yuv" : pclean ? " presentclean" : "",
       passed, failed);
  if (out)
    fclose (out);
  return failed != 0;
}
