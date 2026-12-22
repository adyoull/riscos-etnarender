/* checkhost.c: the kit's EtnaCheck on the build machine, against the
   core and the simulated GC2000. "hang" as EtnaCheck's own; with
   SIM_GC880 set in the environment the GPU is a one-pipe core (the
   i.MX6 DualLite's GC880).
   SPDX-License-Identifier: GPL-2.0-only
   Copyright (c) 2026 Andrew Youll */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "simgpu.h"
#include "etnacheck.h"

static struct etna_dev *gpu;

const char *
sys_info (unsigned *version, unsigned *model, unsigned *revision, unsigned *hz,
	  const uint32_t **stats)
{
  sim_reset_machine ();
  if (getenv ("SIM_GC880"))
    {
      sim.model = 0x880;
      sim.revision = 0x5106;
      sim.specs[0] &= ~(7u << 25);
      sim.specs[0] |= 1u << 25;
    }
  sim.freeze_at_stall = !getenv ("SIM_STALLPASSES");	/* (as the real GC2000 does) */
  sim.irq_dead = getenv ("SIM_NOIRQ") != 0;
  sim.g2d.defer = !getenv ("SIM_2D_NOW");	/* (0.27) the 2D core's work ends later */
  sim.g2d.no_claim = getenv ("SIM_2D_NOCLAIM") != 0;
  sim.g2d.on_wait_only = sim.g2d.defer;	/* (0.29) */
  sim.stale_clear = getenv ("SIM_STALE") ? atoi (getenv ("SIM_STALE")) : 0;	/* (kit 18) */
  /* (kit 6) a model screen for "present": 1024 x 768, 32 bpp, RISC OS's
     usual TBGR (SIM_SCREEN16: 16 bpp 5:6:5); 3 MB of the 4 MB, from
     the second row of a 4 KB-aligned start, so the stride isn't the
     width */
  int s16 = getenv ("SIM_SCREEN16") != 0;
  sim.screen_ret = 0;
  sim.screen = (struct etna_screen) { 0, 0, s16 ? 2048 + 64 : 4096 + 64, 1024, 768, s16 ? 2 : 4,
				      1, (uint8_t) s16, 0, 0 };
  sim.screen_offset = sim.screen.stride;
  gpu = calloc (1, sizeof *gpu);
  sim_dev (gpu);
  if (etna_init (gpu))
    return "the core didn't start";
  /* (kit 14) memory kept as the module's settings have it (on the
     model's 32 MB area: 8 MB, and peaks up to a quarter); SIM_WAITS: the
     GPU runs only while waited for, so waits wait */
  gpu->pool_max = 2048;
  gpu->keep_cap = gpu->area_pages / 4;
  sim.run_on_wait_only = getenv ("SIM_WAITS") != 0;
  *version = getenv ("SIM_OLDMODULE") ? 4 : 36;	/* (kit 13: P4's split cases and P5c need 0.13 on) */
  *model = gpu->identity.model;
  *revision = gpu->identity.revision;
  *hz = gpu->base_rate_core;
  *stats = (const uint32_t *) &gpu->stats;
  return 0;
}

const char *
sys_open (int *file)
{
  int f = etna_open (gpu, 0);
  *file = f + 1;
  return f < 0 ? "no file" : 0;
}

void
sys_close (int file)
{
  etna_close (gpu, file - 1);
}

int
sys_ioctl (int file, uint32_t request, void *arg, const char **err)
{
  *err = 0;
  return etna_ioctl (gpu, file - 1, request, arg);
}

/* (SIM_OLDMODULE: as EtnaRender 0.04, which had no Debug 3) */
const char *
sys_hang_next (int file)
{
  if (getenv ("SIM_OLDMODULE"))
    return "Unknown EtnaRender operation";
  gpu->hang_next = file;
  return 0;
}

const char *
sys_present_debug (unsigned flags)
{
  gpu->present_debug = flags;
  return 0;
}

const char *
sys_screen (uint8_t **base, uint32_t *stride, uint32_t *width, uint32_t *height,
	    uint32_t *bpp, int *rgb, int *is565)
{
  *base = sim.screen_mem + sim.screen_offset;
  *stride = sim.screen.stride;
  *width = sim.screen.width;
  *height = sim.screen.height;
  *bpp = sim.screen.bpp;
  *rgb = sim.screen.rgb;
  *is565 = sim.screen.is565;
  return 0;
}

const char *
sys_redraw (uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
  (void) x; (void) y; (void) w; (void) h;
  return "no desktop on the build machine";
}

unsigned
now_cs (void)
{
  return sim.now_cs;
}

void
sys_status (void)
{
  etna_fini (gpu);
  printf ("(simulated GPU: %d errors, %d resets, %d clears)\n", sim.errors, sim.resets, sim.rs_kicks);
  if (sim.errors)
    exit (1);
}

const char *
sys_platform (unsigned *class_number)
{
  *class_number = 0;
  return "the build machine";
}

/* (kit 14) *EtnaRender sleep on|off and memory, as the module takes them */
const char *
sys_command (const char *command)
{
  if (!strcmp (command, "EtnaRender sleep on"))
    gpu->sleep_on = 1;
  else if (!strcmp (command, "EtnaRender sleep off"))
    gpu->sleep_on = 0;
  else if (!strncmp (command, "EtnaRender 2d exp ", 18))	/* (kit 32) */
    etna_2d_scale_exp (atoi (command + 18));
  else if (!strncmp (command, "EtnaRender 2d crop ", 19))	/* (kit 31) */
    etna_2d_crop_mode (atoi (command + 19));
  else if (!strcmp (command, "EtnaRender 2d on"))	/* (kit 26) */
    gpu->g2d.enabled = 1;
  else if (!strcmp (command, "EtnaRender 2d off"))
    gpu->g2d.enabled = 0;
  return 0;
}

/* the program's memory the model's GPU can reach (sim.user_mem) */
void *
sys_user_memory (uint32_t bytes)
{
  if (bytes > SIM_USER_BYTES)
    return 0;
  if (!sim.user_mem)
    sim.user_mem = aligned_alloc (4096, SIM_USER_BYTES);
  return sim.user_mem;
}

/* (kit 27) RISC3D's present (9) and wait (12); the rest are the
   module's */
const char *
sys_r3d (unsigned reason, const uint32_t in[6], uint32_t out[7])
{
  memset (out, 0, 7 * sizeof *out);
  if (reason == 9)
    {
      uint32_t fence = 0;
      out[0] = (uint32_t) etna_present_r3d (gpu, (int) in[0] - 1, (struct r3d_present *) (uintptr_t) in[1], &fence);
      out[1] = fence;
      return 0;
    }
  if (reason == 16)			/* (kit 30) */
    {
      uint32_t fence = 0;
      out[0] = (uint32_t) etna_2d_convert_r3d (gpu, (int) in[0] - 1, (struct r3d_convert *) (uintptr_t) in[1], &fence);
      out[1] = fence;
      return 0;
    }
  if (reason == 12)
    {
      uint32_t seq = in[1];
      for (int i = 0; seq && !etna_fence_done (gpu, seq) && i < 1000; i++)
	{
	  plat_wait ();
	  etna_service (gpu);
	}
      out[0] = !seq || etna_fence_done (gpu, seq) ? 0 : (uint32_t) -110;
      if (seq && etna_fence_lost (gpu, seq))
	out[0] = (uint32_t) -5;
      return 0;
    }
  return "not on the build machine";
}

void *
sys_low (void)
{
  static void *p;
  if (!p)
    {
      p = mmap (0, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
      if (p == MAP_FAILED)
	p = 0;
    }
  return p;
}
