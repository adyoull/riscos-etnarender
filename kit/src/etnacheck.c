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

   Usage: EtnaCheck [hang | platform] [-o file]   (the file is appended to)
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
       ST_POLLED = 56 /* EtnaRender 0.02 on */ };

static FILE *out;
static int file, passed, failed;
static const uint32_t *stats;
static unsigned pixel_pipes, driver_version;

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
  int r = sys_ioctl (file, request, arg, &err);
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
new_bo (uint32_t bytes, uint32_t **cpu)
{
  struct drm_etnaviv_gem_new n = { bytes, ETNA_BO_WC, 0 };
  if (io (IOC (RW, DRM_ETNAVIV_GEM_NEW, n), &n))
    return 0;
  struct drm_etnaviv_gem_info i = { n.handle, 0, 0 };
  if (io (IOC (RW, DRM_ETNAVIV_GEM_INFO, i), &i))
    return 0;
  *cpu = (uint32_t *) (uintptr_t) i.offset;
  return n.handle;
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

int
main (int argc, char **argv)
{
  int hang = 0, platform = 0;
  for (int i = 1; i < argc; i++)
    if (!strcmp (argv[i], "hang"))
      hang = 1;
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
  say ("EtnaCheck (EtnaRender's hardware test kit 6)\n");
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
  say ("EtnaCheck%s: %d passed, %d failed\n", hang ? " hang" : "", passed, failed);
  if (out)
    fclose (out);
  return failed != 0;
}
