/* etna_pctr.c (0.07): the GPU's performance counters, for RISC3D's
   reason 7 (RISC3D_Counters) and *EtnaRender counters.

   As V3DRender 0.45 and VC4Render 0.02 count them: one selection for
   everyone (the last select wins), counted for every job from the
   select on, the hardware's 32-bit values turned into 64-bit totals by
   adding the difference since the last look.

   The events and how each is read are Linux's (etnaviv_perfmon.c,
   doms_3d; core/etna_pctr_names.h is made from it by tools/mkpctr.py).
   A Vivante counter is free running: a domain's profile-configuration
   field chooses which of its counters the domain's read register shows,
   and choosing doesn't clear it (Linux and Mesa take the difference of
   two samples taken around a job, as here). Some counters are kept per
   pixel pipe; the pipe shown is chosen in VIVS_HI_CLOCK_CONTROL, and
   Linux sums the pipes and then chooses pipe 0 again "to prevent GPU
   hang".

   Where this differs from Linux:
   - Linux samples only at a sync point, with the front end stopped
     between two jobs. Here a look comes with every request, every turn
     of a wait, and once a second while a selection is counting (the
     module's ticker), so that a counter can't go round (2^32) unseen: the
     core clock's count goes round in about 7 s. Counters that need the
     pixel pipe chosen are read only when no job is on the GPU (the front
     end is then in its wait loop); while the GPU stays busy they are
     read at the next idle moment, so one of them could only be lost by
     going round 2^32 within one busy stretch.
   - Linux turns module clock gating off around a sampled job. Here it is
     off for as long as a selection is counting (and on again when it
     stops), so that the counters of an idle module can be read.
   - A reset of the GPU (a hang, *EtnaReset) loses what the counters held:
     what had been counted up to the reset is kept, and counting starts
     again from what they hold after it.

   SPDX-License-Identifier: GPL-2.0-only
   Copyright (C) 2017 Etnaviv Project, Zodiac Inflight Innovations (the
   Linux code this follows)
   Copyright (c) 2026 Andrew Youll */

#include "etna.h"
#include "etna_pctr_names.h"

uint32_t
etna_pctr_count (void)
{
  return ETNA_PCTR_EVENTS;
}

const char *
etna_pctr_name (uint32_t event, const char **description)
{
  if (event >= ETNA_PCTR_EVENTS)
    return 0;
  const struct etna_pctr_event *e = &etna_pctr_events[event];
  if (description)
    *description = etna_pctr_text + e->desc;
  return etna_pctr_text + e->name;
}

/* Linux's pipe_select */
static void
pipe_select (struct etna_dev *gpu, u32 clock, unsigned pipe)
{
  clock &= ~VIVS_HI_CLOCK_CONTROL_DEBUG_PIXEL_PIPE__MASK;
  clock |= VIVS_HI_CLOCK_CONTROL_DEBUG_PIXEL_PIPE (pipe);
  gpu_write (gpu, VIVS_HI_CLOCK_CONTROL, clock);
}

static int
is_gc2000_class (struct etna_dev *gpu)
{
  return gpu->identity.model == chipModel_GC880
    || gpu->identity.model == chipModel_GC2000
    || gpu->identity.model == chipModel_GC2100;
}

/* One event's value now: Linux's sample functions. Interrupts are off.
   The pipe kinds only when the GPU is idle (see above). */
static u32
read_event (struct etna_dev *gpu, const struct etna_pctr_event *e)
{
  switch (e->kind)
    {
    case ETNA_PCTR_PERF:			/* perf_reg_read */
      gpu_write (gpu, e->config, e->data);
      return gpu_read (gpu, e->read);
    case ETNA_PCTR_CYCLES:			/* hi_total_cycle_read */
      return gpu_read (gpu, is_gc2000_class (gpu) ? VIVS_MC_PROFILE_CYCLE_COUNTER
		       : VIVS_HI_PROFILE_TOTAL_CYCLES);
    case ETNA_PCTR_IDLE:			/* hi_total_idle_cycle_read */
      return gpu_read (gpu, is_gc2000_class (gpu) ? VIVS_HI_PROFILE_TOTAL_CYCLES
		       : VIVS_HI_PROFILE_IDLE_CYCLES);
    }
  /* pipe_perf_reg_read, pipe_reg_read */
  u32 clock = gpu_read (gpu, VIVS_HI_CLOCK_CONTROL), value = 0;
  unsigned pipes = gpu->identity.pixel_pipes ? gpu->identity.pixel_pipes : 1;
  for (unsigned i = 0; i < pipes; i++)
    {
      pipe_select (gpu, clock, i);
      if (e->kind == ETNA_PCTR_PIPE_PERF)
	{
	  gpu_write (gpu, e->config, e->data);
	  value += gpu_read (gpu, e->read);
	}
      else
	value += gpu_read (gpu, e->data);
    }
  /* switch back to pixel pipe 0 to prevent GPU hang (Linux) */
  pipe_select (gpu, clock, 0);
  return value;
}

/* a job on the GPU (not one only waiting to go on) */
static int
gpu_busy (struct etna_dev *gpu)
{
  for (struct etna_job *job = gpu->head; job; job = job->next)
    if (!job->done && job->event >= 0)
      return 1;
  return gpu->fault;
}

static int
counting (struct etna_dev *gpu)
{
  return gpu->pctr.n
    && (gpu->state == ETNA_GPU_STATE_INITIALIZED || gpu->state == ETNA_GPU_STATE_RUNNING);
}

void
etna_pctr_sample (struct etna_dev *gpu)
{
  struct etna_pctr *pc = &gpu->pctr;
  unsigned s = plat_irq_off ();
  if (counting (gpu))
    {
      int idle = !gpu_busy (gpu);
      pc->samples++;
      for (uint32_t i = 0; i < pc->n; i++)
	{
	  const struct etna_pctr_event *e = &etna_pctr_events[pc->events[i]];
	  if (!idle && (e->kind == ETNA_PCTR_PIPE_PERF || e->kind == ETNA_PCTR_PIPE_REG))
	    {
	      pc->pipe_waits++;
	      continue;
	    }
	  u32 v = read_event (gpu, e);
	  if (pc->have & (1u << i))
	    pc->total[i] += (u32) (v - pc->last[i]);
	  pc->last[i] = v;
	  pc->have |= 1u << i;
	}
    }
  plat_irq_restore (s);
}

/* The selection put to the hardware: module clock gating off and the
   debug registers on while it counts, each counter's starting value
   read. Also after a reset (which sets gating on again and the counters
   back) and at power-up. */
void
etna_pctr_program (struct etna_dev *gpu)
{
  struct etna_pctr *pc = &gpu->pctr;
  unsigned s = plat_irq_off ();
  if (gpu->state == ETNA_GPU_STATE_INITIALIZED || gpu->state == ETNA_GPU_STATE_RUNNING)
    {
      u32 ppc = gpu_read_power (gpu, VIVS_PM_POWER_CONTROLS);
      if (pc->n)
	{
	  if (ppc & VIVS_PM_POWER_CONTROLS_ENABLE_MODULE_CLOCK_GATING)
	    {
	      gpu_write_power_sync (gpu, VIVS_PM_POWER_CONTROLS,
				    ppc & ~VIVS_PM_POWER_CONTROLS_ENABLE_MODULE_CLOCK_GATING);
	      pc->gating_off = 1;
	    }
	  u32 clock = gpu_read (gpu, VIVS_HI_CLOCK_CONTROL);
	  if (clock & VIVS_HI_CLOCK_CONTROL_DISABLE_DEBUG_REGISTERS)
	    gpu_write (gpu, VIVS_HI_CLOCK_CONTROL,
		       clock & ~VIVS_HI_CLOCK_CONTROL_DISABLE_DEBUG_REGISTERS);
	}
      else if (pc->gating_off)
	{
	  gpu_write_power_sync (gpu, VIVS_PM_POWER_CONTROLS,
				ppc | VIVS_PM_POWER_CONTROLS_ENABLE_MODULE_CLOCK_GATING);
	  pc->gating_off = 0;
	}
    }
  pc->have = 0;				/* each counter's starting point read again */
  plat_irq_restore (s);
  etna_pctr_sample (gpu);
}

int
etna_pctr_select (struct etna_dev *gpu, const uint32_t *events, uint32_t n, unsigned owner)
{
  struct etna_pctr *pc = &gpu->pctr;
  if (n > ETNA_PCTR_MAX)
    return -ETNA_EINVAL;
  for (uint32_t i = 0; i < n; i++)
    if (events[i] >= ETNA_PCTR_EVENTS)
      return -ETNA_EINVAL;
  unsigned s = plat_irq_off ();
  uint8_t gating_off = pc->gating_off;
  uint32_t selects = pc->selects;
  memset (pc, 0, sizeof *pc);
  pc->gating_off = gating_off;
  pc->selects = selects + 1;
  pc->n = n;
  pc->owner = owner;
  for (uint32_t i = 0; i < n; i++)
    pc->events[i] = events[i];
  plat_irq_restore (s);
  etna_pctr_program (gpu);
  return 0;
}
