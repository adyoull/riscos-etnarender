/* checkhost.c: the kit's EtnaCheck on the build machine, against the
   core and the simulated GC2000. "hang" as EtnaCheck's own; with
   SIM_GC880 set in the environment the GPU is a one-pipe core (the
   i.MX6 DualLite's GC880).
   SPDX-License-Identifier: GPL-2.0-only
   Copyright (c) 2026 Andrew Youll */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
  gpu = calloc (1, sizeof *gpu);
  sim_dev (gpu);
  if (etna_init (gpu))
    return "the core didn't start";
  *version = 6;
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
