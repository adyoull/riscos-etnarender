/* corestest.c: big cached buffers and threads on other cores (kit 40,
   EtnaRender 0.38). A clean of the whole cache works by set and way, so
   it reaches this core's L1 and the shared L2, not another core's L1.
   Through RISC3D, on the real screen, with a thread on one of MWC's
   cores:
   1. it draws part of a 1920 x 1080 frame, the frame is presented, and
      the screen is read back: whether what its L1 still held got there;
   2. it reads that part, the GPU converts a picture over the whole
      frame, RISC3D_CPURead says the CPU is about to read, and it reads
      again: whether it sees the new pixels;
   3. what a whole frame's present, and its call alone, cost;
   4. (kit 42) the frame lent to the GPU 60 times over, 475 MB of GPU
      addresses, and each of the last and first drawn through: EtnaRender
      0.39 and before had 256 MB for these and its buffers together.
   Runs with older EtnaRenders too, to compare. Writes over part of the
   screen, then asks the Wimp to redraw. Needs *EtnaRender 2d on for 2.

   CoresTest [-i] [-o file]	(-i: only 3 and 4, no thread)

   After V3DRender's CacheTest.
   SPDX-License-Identifier: GPL-2.0-only
   Copyright (c) 2026 Andrew Youll */
#include <pthread.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <kernel.h>
#include <swis.h>
#include "risc3d/r3d_present.h"

/* riscos-unixlib 5.0.3.13: this program's threads on MWC's cores */
extern int pthread_mwc_default_np (int on);

static FILE *out;
static unsigned fails, ctx;

static int
r3d (const char *name, unsigned a0, unsigned a1, unsigned a2, unsigned a3, unsigned *o1)
{
  int n = 0, r0 = 0, r1 = 0;
  if (_swix (OS_SWINumberFromString, _IN (1) | _OUT (0), name, &n))
    return -25;
  if (_swix (n, _INR (0, 3) | _OUT (0) | _OUT (1), a0, a1, a2, a3, &r0, &r1))
    return -25;
  if (o1)
    *o1 = (unsigned) r1;
  return r0;
}

#define FW 1920u
#define FH 1080u
#define PITCH (FW * 4)
#define FOURCC_XRGB 0x34325258u
#define DX 64
#define DY 64
#define WW 640u			/* the part the other core draws and reads */
#define WH 400u
#define ROUNDS 40u

static uint32_t *frame;
static unsigned handle, yuv_handle;
static uint8_t *yuv;

static uint64_t
now_us (void)
{
  struct timespec t;
  clock_gettime (CLOCK_MONOTONIC, &t);
  return (uint64_t) t.tv_sec * 1000000u + (uint32_t) t.tv_nsec / 1000u;
}

static int
show (const int32_t *r, uint32_t n, uint64_t *call_us)
{
  uint32_t b[18];
  memset (b, 0, sizeof b);
  b[0] = 72, b[1] = handle, b[2] = FOURCC_XRGB, b[4] = PITCH, b[5] = FW, b[6] = FH;
  b[7] = 8 | 16, b[10] = n, b[11] = (uint32_t) (uintptr_t) r;	/* CPU_WROTE, FENCE */
  uint64_t t0 = now_us ();
  int e = r3d ("RISC3D_Present", ctx, (unsigned) (uintptr_t) b, 0, 0, 0);
  if (e == -116)
    e = r3d ("RISC3D_Present", ctx, (unsigned) (uintptr_t) b, 0, 0, 0);
  if (call_us)
    *call_us += now_us () - t0;
  return e ? e : r3d ("RISC3D_Wait", ctx, b[15], 200, 0, 0);
}

/* ---- the thread on another core: job 1 draws, 2 reads ---- */

static volatile unsigned asked, done, job, stop, odd_pixels, first_pixel;
static void barrier (void) { __asm__ volatile ("dmb ish" ::: "memory"); }

static uint32_t
want (unsigned n, uint32_t x, uint32_t y)
{
  return (n * 0x030B1Du + x * 0x000103u + y * 0x010700u) & 0xFFFFFFu;
}

static void *
other (void *arg)
{
  (void) arg;
  unsigned n = 0;
  while (!stop)
    {
      if (asked == n)
	continue;
      barrier ();
      n = asked;
      if (job == 1)
	{
	  for (uint32_t y = 0; y < WH; y++)
	    for (uint32_t x = 0; x < WW; x++)
	      frame[y * FW + x] = want (n, x, y);
	}
      else
	{
	  /* every pixel should be the picture's one colour. The last rows
	     read stay in this core's L1 for the next round */
	  const volatile uint32_t *f = frame;
	  uint32_t c = f[(FH - 8) * FW + FW / 2] & 0xFFFFFFu;	/* (far from the part) */
	  unsigned odd = 0;
	  for (uint32_t y = 0; y < WH; y++)
	    for (uint32_t x = 0; x < WW; x++)
	      odd += (f[y * FW + x] & 0xFFFFFFu) != c;
	  first_pixel = c;
	  odd_pixels = odd;
	}
      barrier ();
      done = n;
    }
  return 0;
}

static int
ask (int what)			/* 0: done while this core only looked */
{
  static unsigned n;
  job = (unsigned) what;
  barrier ();
  asked = ++n;
  uint64_t t0 = now_us ();
  while (done != n)
    if (now_us () - t0 > 2000000u)
      return -1;
  barrier ();
  return 0;
}

static void
result (int ok, const char *what)
{
  fprintf (out, "  %s: %s\n", ok ? "passed" : "FAILED", what);
  fails += !ok;
}

static void
drawn_there (const uint8_t *base, uint32_t stride, int rgb)
{
  int32_t r[6] = { DX, DY, WW, WH, 0, 0 };
  unsigned bad_frames = 0, bad = 0;
  for (unsigned k = 0; k < ROUNDS; k++)
    {
      if (ask (1))
	{
	  fprintf (out, "  the thread didn't draw while this core waited: not on another core (MWC?); skipped\n");
	  return;
	}
      int e = show (r, 1, 0);
      if (e)
	{
	  fprintf (out, "  present or wait gave %d\n", e);
	  result (0, "drawn on another core, presented");
	  return;
	}
      unsigned b0 = bad;
      for (uint32_t y = 0; y < WH; y++)
	{
	  const volatile uint32_t *p = (const volatile uint32_t *) (const void *) (base + (DY + y) * stride + DX * 4);
	  for (uint32_t x = 0; x < WW; x++)
	    {
	      uint32_t w = want (asked, x, y), g = p[x] & 0xFFFFFFu;
	      if (!rgb)
		w = (w & 0xFF00u) | (w >> 16) | (w & 0xFFu) << 16;
	      bad += g != w;
	    }
	}
      bad_frames += bad != b0;
    }
  fprintf (out, "  %u of %u frames had wrong pixels, %u in all\n", bad_frames, ROUNDS, bad);
  result (!bad, "drawn on another core, presented: all of it reached the screen");
}

static int
convert (int y)			/* the whole frame one grey */
{
  memset (yuv, y, 64 * 64);
  struct r3d_convert c;
  memset (&c, 0, sizeof c);
  c.size = sizeof c, c.src_handle = yuv_handle, c.src_format = 0x32315559;	/* YU12 */
  c.src_pitch = 64, c.plane1 = 64 * 64, c.plane2 = 64 * 64 + 32 * 32, c.pitch2 = 32;
  c.src_width = c.src_height = 64;
  c.dst_handle = handle, c.dst_pitch = PITCH, c.dst_format = FOURCC_XRGB;
  c.dst_width = FW, c.dst_height = FH;
  unsigned f = 0;
  int e = r3d ("RISC3D_Convert", ctx, (unsigned) (uintptr_t) &c, 0, 0, &f);
  return e ? e : r3d ("RISC3D_Wait", ctx, f, 300, 0, 0);
}

static void
read_there (void)
{
  unsigned bad_frames = 0, bad = 0, same = 0, last = 0xFFFFFFFFu;
  memset (yuv, 0x80, 64 * 64 * 3 / 2);
  for (unsigned k = 0; k < ROUNDS; k++)
    {
      int e = convert (k & 1 ? 60 : 180);
      if (!e)
	e = r3d ("RISC3D_CPURead", ctx, (unsigned) (uintptr_t) frame, PITCH * FH, 0, 0);
      if (e)
	{
	  fprintf (out, "  convert, wait or CPURead gave %d%s\n", e, e == -19 ? " (*EtnaRender 2d on?)" : "");
	  if (e != -19)
	    result (0, "converted by the GPU, read on another core");
	  return;
	}
      if (ask (2))
	{
	  fprintf (out, "  the thread didn't read: skipped\n");
	  return;
	}
      bad += odd_pixels;
      bad_frames += odd_pixels != 0;
      same += first_pixel == last;
      last = first_pixel;
    }
  fprintf (out, "  %u of %u frames had old pixels, %u in all (%u frames all old)\n", bad_frames, ROUNDS, bad, same);
  result (!bad && !same, "converted by the GPU, read on another core: the new pixels");
}

static void
lent_many (uint32_t bytes)
{
  static unsigned h[60];
  unsigned n = 0, mine = handle;
  int e = 0;
  while (n < 60 && !(e = r3d ("RISC3D_Import", ctx, (unsigned) (uintptr_t) frame, bytes, 0, &h[n])))
    n++;
  fprintf (out, "  the frame lent %u times of 60 (%u MB of GPU addresses)", n, n * (bytes >> 12) / 256);
  fprintf (out, e ? ", then %d\n" : "\n", e);
  unsigned wrong = 0;
  for (unsigned k = 0; k < 2 && n; k++)
    {
      handle = h[k ? 0 : n - 1];
      memset (frame, 0, bytes);
      int g = convert (k ? 200 : 90);
      if (!g)
	g = r3d ("RISC3D_CPURead", ctx, (unsigned) (uintptr_t) frame, bytes, 0, 0);
      uint32_t c = frame[0] & 0xFFFFFFu;
      for (uint32_t i = 0; i < FW * FH; i++)
	wrong += (frame[i] & 0xFFFFFFu) != c;
      if (g || !c)
	{
	  fprintf (out, "  drawing through it gave %d, colour &%X%s\n", g, (unsigned) c, g == -19 ? " (*EtnaRender 2d on?)" : "");
	  wrong++;
	}
    }
  handle = mine;
  while (n)
    r3d ("RISC3D_Release", ctx, h[--n], 0, 0, 0);
  result (!e && !wrong, "lent 60 times, and drawn through the last and the first");
}

static void *
pages (uint32_t bytes)
{
  uint8_t *raw = malloc (bytes + 8192);
  return raw ? (void *) (((uintptr_t) raw + 4095) & ~(uintptr_t) 4095) : 0;
}

int
main (int argc, char **argv)
{
  out = stdout;
  int no_thread = 0;
  for (int i = 1; i < argc; i++)
    if (!strcmp (argv[i], "-i"))
      no_thread = 1;
    else if (!strcmp (argv[i], "-o") && i + 1 < argc)
      out = fopen (argv[++i], "a");
  if (!out)
    return 1;
  int e = r3d ("RISC3D_Open", 0, 0, 0, 0, 0), file = 0;
  if (e <= 0)
    {
      fprintf (out, "CoresTest: RISC3D_Open gave %d\n", e);
      return 1;
    }
  (void) file;
  ctx = (unsigned) e;
  fprintf (out, "Big cached buffers and other cores (CoresTest, kit 42)\n");
  uint32_t bytes = (PITCH * FH + 4095) & ~4095u;
  frame = pages (bytes);
  yuv = pages (8192);
  if (!frame || !yuv
      || r3d ("RISC3D_Import", ctx, (unsigned) (uintptr_t) frame, bytes, 0, &handle)
      || r3d ("RISC3D_Import", ctx, (unsigned) (uintptr_t) yuv, 8192, 0, &yuv_handle))
    {
      fprintf (out, "  FAILED: memory, or RISC3D_Import\n");
      return 1;
    }
  int vars[] = { 0, 6, 9, 11, 12, 149, -1 };	/* flags, bytes a row, log2 bpp, limits, start */
  unsigned v[6];
  if (_swix (OS_ReadVduVariables, _INR (0, 1), vars, v))
    return 1;
  memset (yuv, 0x80, 64 * 64 * 3 / 2);
  if (no_thread)
    fprintf (out, "  no thread asked for: the other core's tests left out\n");
  else if (v[2] == 5 && v[3] + 1 >= DX + WW && v[4] + 1 >= DY + WH)
    {
      pthread_t t;
      pthread_mwc_default_np (1);
      if (pthread_create (&t, 0, other, 0))
	fprintf (out, "  no thread\n");
      else
	{
	  drawn_there ((const uint8_t *) v[5], v[1], (v[0] >> 14) & 1);
	  read_there ();
	  stop = 1;
	  pthread_join (t, 0);
	}
    }
  else
    fprintf (out, "  needs a 32 bpp screen of 704 x 464 or more: skipped\n");
  int32_t whole[6] = { 0, 0, FW, FH, 0, 0 };
  uint64_t all = 0, call = 0;
  int bad = 0;
  for (int k = 0; k < 20; k++)
    {
      memset (frame, 0x30 + k, PITCH * FH);	/* the program draws */
      uint64_t t0 = now_us ();
      bad |= show (whole, 1, &call);
      all += now_us () - t0;
    }
  fprintf (out, "  a whole 1920 x 1080 frame presented: the call %u us, to the end of the wait %u us\n",
	   (unsigned) (call / 20), (unsigned) (all / 20));
  result (!bad, "whole frames presented");
  lent_many (bytes);
  r3d ("RISC3D_Release", ctx, handle, 0, 0, 0);
  r3d ("RISC3D_Release", ctx, yuv_handle, 0, 0, 0);
  r3d ("RISC3D_Close", ctx, 0, 0, 0, 0);
  _swix (Wimp_ForceRedraw, _INR (0, 4), -1, 0, 0, 0x7FFF, 0x7FFF);
  fprintf (out, fails ? "CoresTest: %u failed\n" : "CoresTest: all passed\n", fails);
  if (out != stdout)
    fclose (out);
  return fails != 0;
}
