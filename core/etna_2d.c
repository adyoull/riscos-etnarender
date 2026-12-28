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

   (0.27) No ring: each piece of work is a stream of its own in the
   command memory, ending with an event and END; the front end is
   started at the oldest waiting one when the core is free (and its
   in-fence has passed), from the request, the core's interrupt (42), a
   3D job's end or the service routine. Work is numbered from the
   GPU-wide fence sequence, so RISC3D_Wait, IN_FENCE and WAIT_FENCE take
   its numbers; etna_fence_done asks here first. Work that hasn't
   ended in a second is ended by a reset, and its number is lost (-EIO
   to Wait and IN_FENCE, as for the 3D core). The core shares the 3D core's
   MMU table (MMU version 1: one table, read by both), so every buffer
   has the same GPU address on both; the 2D core's TLB is flushed at
   the start of each piece of work.

   How the filter blit is programmed follows etna_viv's
   attic/test2d/filterblt2d_fromplanar.c (the GC320 on an i.MX6). Its
   kernel here is the identity (each output pixel is the nearest
   source pixel's), so a frame at its own size comes out exactly
   converted; scaling can ask for the bilinear one (0.27). */

#include "etna.h"
#include "linux/state_2d.xml.h"
#include "risc3d/r3d_present.h"

#define G2D_TIMEOUT_CS 100u
#define G2D_CMD_BYTES 4096u		/* the most a piece of work's stream takes */
#define G2D_EVENT 1u			/* the event its work ends with */
#define G2D_JOBS 8u
#define G2D_DONE_RING 64u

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
   fix-up ("cacheable, no allocate"; not for the ARMX6's, whose time
   is &02062400, as Linux says) */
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
      /* (0.27) gone (Turbo Graphics, its clock or power): its registers
	 not touched again, its interrupt let go; queued work ends lost
	 at the next service */
      unsigned st = plat_irq_off ();
      g->state = why;
      g->hw_up = 0;
      plat_irq_restore (st);
      if (g->irq_claimed)
	{
	  plat_2d_irq_claim (0);
	  g->irq_claimed = 0;
	}
      return -ETNA_ENODEV;
    }
  if (g->state == 1)
    return 0;
  if (g->count)
    return -ETNA_EBUSY;			/* (work from before still ending) */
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
  memory_setup (gpu);
  g->running = -1;
  g->hw_up = 1;
  if (!g->irq_claimed)
    g->irq_claimed = plat_2d_irq_claim (1);
  g->state = 1;
  return 0;
}

int
etna_2d_available (struct etna_dev *gpu)
{
  return up (gpu) == 0;
}

/* ---- the queue ---- */

static struct g2d_job *
job_at (struct etna2d *g, uint32_t n)
{
  return &g->jobs[(g->head + n) % G2D_JOBS];
}

static void
job_ended (struct etna_dev *gpu, struct g2d_job *j, int lost)
{
  struct etna2d *g = &gpu->g2d;
  j->state = 3;
  j->lost = (uint8_t) lost;
  g->done_seq[g->done_next++ % G2D_DONE_RING] = j->seq;
  if (lost)
    gpu->lost_seq[gpu->lost_next++ % ETNA_MAX_JOBS] = j->seq;
}

static uint32_t us_since (uint32_t t0);

/* work has ended (interrupts off): said to whoever waits for it */
static void
tell (struct etna_dev *gpu)
{
  etna_pub_done (gpu);
  etna_pump (gpu);			/* (0.29) 3D jobs held for it */
  if (gpu->sleepers)
    etna_sleep_wake (gpu, -1);
}

/* (0.33) the display's VSync event (interrupts off): the work waiting
   for the blank starts now */
void
etna_2d_vsync (struct etna_dev *gpu)
{
  struct etna2d *g = &gpu->g2d;
  g->vsyncs++;
  g->last_vsync_cs = plat_time_cs ();
  if (!g->count)
    return;
  g->vsync_now = 1;
  etna_2d_kick (gpu);
  g->vsync_now = 0;
}

/* (work accepted goes on while the core is up, the setting turned off
   or not: state 0 is the setting alone) */
static int
runnable (const struct etna2d *g)
{
  return g->hw_up && (g->state == 1 || g->state == 0);
}

/* the oldest waiting piece of work started, if the core is free and its
   in-fence has passed (interrupts off). (0.34) None while RISC OS moves
   pages an import uses (gpu->hold), as for the 3D core */
void
etna_2d_kick (struct etna_dev *gpu)
{
  struct etna2d *g = &gpu->g2d;
  int ended = 0;
  if (!runnable (g) || g->running >= 0 || gpu->hold)
    return;
  for (uint32_t n = 0; n < g->count; n++)
    {
      struct g2d_job *j = job_at (g, n);
      if (j->state != 1)
	continue;
      if (j->skip)
	{
	  job_ended (gpu, j, 0);	/* (0.34) nowhere to draw it now */
	  ended = 1;
	  continue;
	}
      if ((j->after && etna_fence_lost (gpu, j->after)) || (j->in_fence && etna_fence_lost (gpu, j->in_fence)))
	{
	  job_ended (gpu, j, 1);	/* (what it was to show was lost) */
	  ended = 1;
	  continue;
	}
      if (j->in_fence && !etna_fence_done (gpu, j->in_fence))
	break;				/* (in order: nothing behind it goes first) */
      /* (0.33) timed to the blank: held until the VSync event, while the
	 events are coming (one in the last 5 cs); started at once if they
	 aren't, so a display that gives none never stalls video (0.34:
	 the ticker looks too) */
      if (j->at_vsync && !g->vsync_now)
	{
	  if (g->vsyncs && plat_time_cs () - g->last_vsync_cs <= 5)
	    break;
	  gpu->stats.g2d_vsync_none++;
	}
      else if (j->at_vsync)
	gpu->stats.g2d_vsync_started++;
      j->state = 2;
      g->running = (int) (j - g->jobs);
      j->t0 = plat_ticks ();
      {
	/* (0.32) the time it waited in the queue */
	uint32_t w = us_since (j->tq);
	gpu->stats.g2d_wait_us += w;
	if (w > gpu->stats.g2d_wait_max_us)
	  gpu->stats.g2d_wait_max_us = w;
      }
      j->cs0 = plat_time_cs ();
      j->irqs0 = g->irqs;
      (void) etna2d_rd (VIVS_HI_INTR_ACKNOWLEDGE);	/* nothing left over */
      gpu->stats.g2d_jobs++;
      etna2d_wr (VIVS_FE_COMMAND_ADDRESS, etnaviv_cmdbuf_get_va (gpu, &j->cmd));
      etna2d_wr (VIVS_FE_COMMAND_CONTROL, VIVS_FE_COMMAND_CONTROL_ENABLE
		 | VIVS_FE_COMMAND_CONTROL_PREFETCH ((j->words + 1) / 2));	/* (64-bit words) */
      break;
    }
  if (ended)
    tell (gpu);				/* (0.34) */
}

static uint32_t
us_since (uint32_t t0)
{
  uint32_t per_ms = plat_ticks_per_ms ();
  if (!per_ms)
    return 0;
  uint32_t d = plat_ticks () - t0;
  if (per_ms == 1000)
    return d;
  /* (no 64-bit division in the module: microseconds a tick, << 20) */
  uint32_t mul = (1000u << 20) / per_ms;
  return (uint32_t) (((uint64_t) d * mul) >> 20);
}

/* the running work has ended: by its event (ack), or found idle at the
   END by looking (interrupts off) */
static void
running_ended (struct etna_dev *gpu, uint32_t ack)
{
  struct etna2d *g = &gpu->g2d;
  struct g2d_job *j = &g->jobs[g->running];
  j->us = us_since (j->t0);
  gpu->stats.g2d_run_us += j->us;	/* (0.32) */
  gpu->stats.g2d_timed++;
  if (j->us > gpu->stats.g2d_run_max_us)
    gpu->stats.g2d_run_max_us = j->us;
  j->ack = ack;
  j->irqs = g->irqs - j->irqs0;
  g->last_us = j->us, g->last_ack = ack, g->last_irq = g->irq_claimed ? j->irqs : ~0u;
  g->last_idle = etna2d_rd (VIVS_HI_IDLE_STATE);
  job_ended (gpu, j, 0);
  g->running = -1;
  etna_2d_kick (gpu);
  tell (gpu);
}

/* the running work at its END and the core idle */
static int
at_end (struct etna_dev *gpu)
{
  struct etna2d *g = &gpu->g2d;
  struct g2d_job *j = &g->jobs[g->running];
  uint32_t end = etnaviv_cmdbuf_get_va (gpu, &j->cmd) + (j->words - 2) * 4;
  uint32_t dma = etna2d_rd (VIVS_FE_DMA_ADDRESS);
  return (etna2d_rd (VIVS_HI_IDLE_STATE) & 7) == 7 && dma >= end && dma <= end + 16;
}

/* its interrupt (interrupts off) */
void
etna_2d_irq (struct etna_dev *gpu)
{
  struct etna2d *g = &gpu->g2d;
  /* (the acknowledge read whatever the state, once the core has been
     up: the setting turned off doesn't stop work already running, and
     an interrupt left unacknowledged would come back at once) */
  if (!g->hw_up)
    return;
  uint32_t ack = etna2d_rd (VIVS_HI_INTR_ACKNOWLEDGE);
  g->irqs++;
  gpu->stats.g2d_irq_seen++;
  if (g->running >= 0 && (ack & (1u << G2D_EVENT)))
    running_ended (gpu, ack);
}

/* The service routine's look: work ended found by looking (an
   interrupt not claimed or missed), work that hung ended by a reset,
   ended work retired (its stream and buffers let go: interrupts on). */
void
etna_2d_service (struct etna_dev *gpu)
{
  struct etna2d *g = &gpu->g2d;
  if (!g->count)
    return;
  unsigned st = plat_irq_off ();
  if (!runnable (g))
    {
      /* the core gone (Turbo Graphics, its clock or power, a failed
	 reset): what was queued ends lost (-EIO for its waits) */
      for (uint32_t n = 0; n < g->count; n++)
	if (job_at (g, n)->state != 3)
	  job_ended (gpu, job_at (g, n), 1);
      g->running = -1;
      tell (gpu);
    }
  else if (g->running >= 0)
    {
      struct g2d_job *j = &g->jobs[g->running];
      if (at_end (gpu))
	running_ended (gpu, etna2d_rd (VIVS_HI_INTR_ACKNOWLEDGE));
      else if (plat_time_cs () - j->cs0 > G2D_TIMEOUT_CS)
	{
	  g->last_idle = etna2d_rd (VIVS_HI_IDLE_STATE);
	  gpu->stats.g2d_timeouts++;
	  job_ended (gpu, j, 1);
	  g->running = -1;
	  if (!reset (gpu))
	    memory_setup (gpu);
	  else
	    g->state = 5;
	  etna_2d_kick (gpu);
	  tell (gpu);
	}
    }
  else
    etna_2d_kick (gpu);			/* (an in-fence passed) */
  plat_irq_restore (st);
  /* retire, oldest first */
  while (g->count && job_at (g, 0)->state == 3)
    {
      struct g2d_job *j = job_at (g, 0);
      etnaviv_cmdbuf_free (gpu, &j->cmd);
      for (int k = 0; k < 4; k++)
	if (j->bo[k] > 0)
	  etna_bo_put (gpu, j->bo[k]);
      /* (0.34) cleared and taken out of the queue in one: an interrupt
	 between saw a waiting piece of work numbered 0, and published
	 everything as done */
      st = plat_irq_off ();
      memset (j, 0, sizeof *j);
      g->head = (g->head + 1) % G2D_JOBS;
      g->count--;
      plat_irq_restore (st);
    }
}

/* (0.34) */
int
etna_2d_poll (struct etna_dev *gpu)
{
  struct etna2d *g = &gpu->g2d;
  if (!runnable (g) || g->running < 0)
    return 0;
  if (at_end (gpu))
    running_ended (gpu, etna2d_rd (VIVS_HI_INTR_ACKNOWLEDGE));
  return g->running >= 0;
}

/* (0.34) Work held for a blank that isn't coming (the display off, or
   changing mode) goes even when no program calls; and work whose
   interrupt couldn't be claimed is seen to end */
void
etna_2d_tick (struct etna_dev *gpu)
{
  struct etna2d *g = &gpu->g2d;
  if (!g->count)
    return;
  if (g->running < 0)
    etna_2d_kick (gpu);
  else if (!g->irq_claimed)
    etna_2d_poll (gpu);
}

/* (0.34) The screen mode is about to change: work queued to draw on the
   old screen isn't run (its fence passes when its turn comes: the
   program's next frame draws the new one), and what's drawing now ends
   first (a fifth of a second at most) */
void
etna_2d_mode_change (struct etna_dev *gpu)
{
  struct etna2d *g = &gpu->g2d;
  unsigned st = plat_irq_off ();
  for (uint32_t n = 0; n < g->count; n++)
    if (job_at (g, n)->state == 1 && job_at (g, n)->screen)
      job_at (g, n)->skip = 1;
  etna_2d_kick (gpu);
  plat_irq_restore (st);
  for (int looks = 0; looks < 200000; looks++)
    {
      st = plat_irq_off ();
      int busy = g->running >= 0 && g->jobs[g->running].screen && etna_2d_poll (gpu)
	&& g->jobs[g->running].screen;
      plat_irq_restore (st);
      if (!busy)
	break;
      plat_udelay (1);
    }
}

/* (0.34) */
void
etna_2d_quiet (struct etna_dev *gpu)
{
  if (gpu->g2d.hw_up)
    etna2d_wr (VIVS_HI_INTR_ENBL, 0);
}

int
etna_2d_fence_state (struct etna_dev *gpu, uint32_t seq)
{
  struct etna2d *g = &gpu->g2d;
  if (!seq)
    return -1;
  for (uint32_t n = 0; n < g->count; n++)
    {
      struct g2d_job *j = job_at (g, n);
      if (j->seq == seq)
	return j->state == 3;
    }
  for (uint32_t i = 0; i < G2D_DONE_RING; i++)
    if (g->done_seq[i] == seq)
      return 1;
  return -1;
}

/* (0.40) */
uint32_t
etna_2d_bo_pending (struct etna_dev *gpu, int bo)
{
  struct etna2d *g = &gpu->g2d;
  for (uint32_t n = g->count; n-- > 0;)
    {
      const struct g2d_job *j = job_at (g, n);
      if (j->state == 3)
	continue;
      for (int k = 0; k < 4; k++)
	if (j->bo[k] == bo)
	  return j->seq;
    }
  return 0;
}

uint32_t
etna_2d_oldest_pending (struct etna_dev *gpu)
{
  struct etna2d *g = &gpu->g2d;
  for (uint32_t n = 0; n < g->count; n++)
    if (job_at (g, n)->state != 3)
      return job_at (g, n)->seq;
  return 0;
}

/* a piece of work queued: its stream copied in, its buffers held.
   -> *seq. Waits (a second at most) for room when the queue is full.
   (0.34) how: SUB_x; after: 2D work it needs (lost if that's lost) */
#define SUB_VSYNC 1u			/* started at the display's blank */
#define SUB_SCREEN 2u			/* it writes the screen */
static int
submit (struct etna_dev *gpu, struct g2d_stream *s, const int *bos, int nbos, uint32_t in_fence,
	uint32_t how, uint32_t after, uint32_t *seq)
{
  struct etna2d *g = &gpu->g2d;
  if (s->overflow)
    return -ETNA_ENOSPC;
  if (in_fence && (int32_t) (in_fence - gpu->next_fence) > 0)
    return -ETNA_EINVAL;
  /* (0.29) the in-fence the queue holds it for: the 3D work its buffers
     wait for (g->dep), and the caller's if it's the 3D core's (a 2D
     one is kept by the queue's order) */
  if (in_fence && etna_2d_fence_state (gpu, in_fence) >= 0)
    {
      if (!after)
	after = in_fence;		/* (0.34: but lost with it) */
      in_fence = 0;
    }
  if (g->dep && (!in_fence || (int32_t) (g->dep - in_fence) > 0))
    in_fence = g->dep;
  g->dep = 0;
  uint32_t t0 = plat_time_cs ();
  while (g->count == G2D_JOBS)
    {
      etna_2d_service (gpu);
      if (g->count < G2D_JOBS)
	break;
      if (plat_time_cs () - t0 > G2D_TIMEOUT_CS * 2)
	return -ETNA_ETIMEDOUT;
      plat_wait ();
    }
  struct g2d_job *j = job_at (g, g->count);
  memset (j, 0, sizeof *j);
  int r = etnaviv_cmdbuf_init (gpu, &j->cmd, (s->n * 4 + 63) & ~63u);
  if (r)
    return r;
  memcpy (j->cmd.vaddr, s->p, s->n * 4);
  j->words = s->n;
  for (int k = 0; k < nbos && k < 4; k++)
    if (bos[k] > 0)
      {
	etna_bo_get (gpu, bos[k]);
	j->bo[k] = bos[k];
      }
  j->in_fence = in_fence;
  j->after = after;
  j->at_vsync = (how & SUB_VSYNC) != 0;	/* (0.33) */
  j->screen = (how & SUB_SCREEN) != 0;
  if (j->at_vsync && !g->vsync_claimed)
    {
      /* (0.35) the first event is waited for too, up to 5 cs, as if one
	 had just come (since 0.34's quicker waits, a program's first
	 dozen presents went before it did) */
      g->vsync_claimed = plat_vsync_claim (1);
      g->vsyncs += g->vsync_claimed != 0;
      g->last_vsync_cs = plat_time_cs ();
    }
  unsigned st = plat_irq_off ();
  j->seq = ++gpu->next_fence;
  j->state = 1;
  j->tq = plat_ticks ();		/* (0.32) */
  if (g->running >= 0)
    gpu->stats.g2d_behind++;		/* (0.32) another still running */
  if (in_fence && !etna_fence_done (gpu, in_fence))
    gpu->stats.g2d_held_3d++;		/* (0.32) held for the 3D core */
  g->count++;
  etna_2d_kick (gpu);
  plat_irq_restore (st);
  *seq = j->seq;
  return 0;
}

/* the work's own record, while it's still in the queue */
static struct g2d_job *
job_of (struct etna2d *g, uint32_t seq)
{
  for (uint32_t n = 0; n < g->count; n++)
    if (job_at (g, n)->seq == seq)
      return job_at (g, n);
  return 0;
}

/* waited for (two seconds at most): 0, -EIO (lost), -ETIMEDOUT */
static int
wait_done (struct etna_dev *gpu, uint32_t seq)
{
  uint32_t t = plat_time_cs () + G2D_TIMEOUT_CS * 2;
  struct drm_etnaviv_timespec ts = { t / 100, (int64_t) (t % 100) * 10000000 };
  int r = etna_wait_fence (gpu, seq, &ts);
  if (!r && etna_fence_lost (gpu, seq))
    r = -ETNA_EIO;
  return r;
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
   cached BO the CPU may write written back first */
static int
bo_ready (struct etna_dev *gpu, int bo, int clean)
{
  struct etna_bo *b = &gpu->bos[bo];
  /* (0.29) the 3D core's use not waited for here: the work's in-fence
     (g->dep, the latest such 3D job; the 3D core ends its jobs in
     order) holds it in the 2D queue instead. 2D work is in order
     already */
  if (b->last_seq && !etna_fence_done (gpu, b->last_seq) && etna_2d_fence_state (gpu, b->last_seq) < 0)
    {
      struct etna2d *g = &gpu->g2d;
      if (!g->dep || (int32_t) (b->last_seq - g->dep) > 0)
	g->dep = b->last_seq;
    }
  if (clean && (b->cached || (b->imported && !b->no_cpu_writes && !b->no_cpu_reads)))
    plat_cache_clean_inval (gpu, etna_bo_cpu (gpu, bo), b->npages * ETNA_PAGE);
  return 0;
}

/* the middle buffer, at least bytes; a new one when it's too small (the
   old one held by the work that uses it) */
static int
temp_buffer (struct etna_dev *gpu, uint32_t bytes)
{
  struct etna2d *g = &gpu->g2d;
  if (g->temp_bo && g->temp_bytes >= bytes)
    return g->temp_bo;
  if (g->temp_bo)
    etna_bo_put (gpu, g->temp_bo);
  g->temp_bo = 0;
  int tbo;
  bytes = (bytes + ETNA_PAGE - 1) & ~(ETNA_PAGE - 1);
  int r = etna_bo_create (gpu, bytes, ETNA_BO_WC, &tbo);
  if (r)
    return r;
  g->temp_bo = tbo;
  g->temp_bytes = bytes;
  return tbo;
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

/* (0.27) the bilinear filter: phase r is (0.5 - r/32) of a pixel, so
   the middle tap takes 1 - that and the one before it the rest
   (etna_viv's layout: tap 4 the middle; its kernel runs over x = tap -
   4 + phase) */
static void
bilinear_kernel (uint32_t *k)
{
  for (int i = 0; i < FB_DWORDS; i++)
    k[i] = 0;
  for (int row = 0; row < FB_ROWS; row++)
    {
      uint32_t ofs = 8192u - (uint32_t) row * 512u;	/* 1.14 */
      int p3 = row * FB_TAPS + 3, p4 = row * FB_TAPS + 4;
      k[p3 / 2] |= ofs << ((p3 & 1) * 16);
      k[p4 / 2] |= (16384u - ofs) << ((p4 & 1) * 16);
    }
}

/* (0.30) a part of the source, for the next horizontal pass: the VR's
   source rectangle and origin, the planes' addresses the frame's own
   (mode 0: the origin at the part, 16.16; 1: the origin 0; mode 2, set
   by the convert itself, moves the planes' addresses instead, as 0.29
   did). *EtnaRender 2d crop <mode> picks, for the kit */
static uint32_t crop_x, crop_y;
static uint32_t plane_x;		/* (0.36) the source's x0 (yuv_source sets it) */
static int crop_origin_mode;

/* (0.31) kit 32's experiments with a scale that changes the height
   (*EtnaRender 2d exp <n>): 0 two passes through an A8R8G8B8 buffer; 1
   the one-pass blit; 2 the one-pass blit with DE_DEST_CONFIG's
   ONE_PASS_FILTER_BLT command; 3 two passes through a YUY2 buffer; 4 and
   5 two passes, the vertical one in 16- or 32-pixel columns; 6 in the
   hardware's own; (0.34) 7 the vertical pass first, so the last one goes
   along the rows; (0.35) 8 the destination's address moved to the
   picture's place, as before 0.35 */
static int scale_exp;

void
etna_2d_scale_exp (int mode)
{
  scale_exp = mode >= 0 && mode <= 8 ? mode : 0;
}

void
etna_2d_crop_mode (int mode)
{
  crop_origin_mode = mode;
}

/* one filter-blit pass: source (format, planes) -> destination, through
   the video rasterizer */
enum { VR_ACROSS, VR_DOWN, VR_ONE, VR_DOWN_FIRST, VR_ACROSS_LAST };
static void
vr_pass (struct g2d_stream *s, int how, uint32_t src_format, uint32_t y_addr, uint32_t y_stride,
	 uint32_t u_addr, uint32_t u_stride, uint32_t v_addr, uint32_t v_stride, uint32_t src_w, uint32_t src_h,
	 uint32_t dst_addr, uint32_t dst_stride, uint32_t dst_config, uint32_t dst_x, uint32_t dst_y,
	 uint32_t dst_w, uint32_t dst_h)
{
  /* (0.35) the place in the destination is the target window's, and the
     address its start. Moving the address to the place (before 0.35;
     exp 8, for the kit) gives wrong pixels unless it's 16-byte aligned
     (kit 36) */
  if (scale_exp == 8)
    {
      dst_addr += dst_y * dst_stride + dst_x * 4;
      dst_x = dst_y = 0;
    }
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
  int second = how == VR_DOWN || how == VR_ACROSS_LAST;	/* (from the middle buffer: all of it) */
  uint32_t x0 = second ? 0 : crop_x + plane_x, y0 = second ? 0 : crop_y;
  int origin = x0 | y0 ? crop_origin_mode == 0 : 0;
  load (s, VIVS_DE_VR_SOURCE_IMAGE_LOW, VIVS_DE_VR_SOURCE_IMAGE_LOW_LEFT (x0) | VIVS_DE_VR_SOURCE_IMAGE_LOW_TOP (y0));
  load (s, VIVS_DE_VR_SOURCE_IMAGE_HIGH, VIVS_DE_VR_SOURCE_IMAGE_HIGH_RIGHT (x0 + src_w)
	| VIVS_DE_VR_SOURCE_IMAGE_HIGH_BOTTOM (y0 + src_h));
  load (s, VIVS_DE_VR_SOURCE_ORIGIN_LOW, VIVS_DE_VR_SOURCE_ORIGIN_LOW_X (origin ? x0 << 16 : 0));
  load (s, VIVS_DE_VR_SOURCE_ORIGIN_HIGH, VIVS_DE_VR_SOURCE_ORIGIN_HIGH_Y (origin ? y0 << 16 : 0));
  load (s, VIVS_DE_VR_TARGET_WINDOW_LOW, VIVS_DE_VR_TARGET_WINDOW_LOW_LEFT (dst_x)
	| VIVS_DE_VR_TARGET_WINDOW_LOW_TOP (dst_y));
  load (s, VIVS_DE_VR_TARGET_WINDOW_HIGH, VIVS_DE_VR_TARGET_WINDOW_HIGH_RIGHT (dst_x + dst_w)
	| VIVS_DE_VR_TARGET_WINDOW_HIGH_BOTTOM (dst_y + dst_h));
  /* (0.31) 2: the one-pass blit (kit 32's experiment) */
  load (s, VIVS_DE_VR_CONFIG, how == VR_ONE ? VIVS_DE_VR_CONFIG_START_ONE_PASS_BLIT
	: how == VR_DOWN || how == VR_DOWN_FIRST ? VIVS_DE_VR_CONFIG_START_VERTICAL_BLIT : VIVS_DE_VR_CONFIG_START_HORIZONTAL_BLIT);
}

/* ---- the operations ---- */

#define G2D_SCRATCH_WORDS 12288u	/* a stream is made here, then copied to its own memory */

static uint32_t *
scratch (struct etna_dev *gpu)
{
  static uint32_t *p;			/* (one module, one GPU) */
  (void) gpu;
  if (!p)
    p = plat_alloc (G2D_SCRATCH_WORDS * 4);
  return p;
}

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

/* a YUV source, checked: planes inside the BO, even sizes */
struct yuv_src
{
  uint32_t x0;			/* (0.36) where along its rows the picture starts */
  uint32_t format;			/* DE_FORMAT_YV12 or _NV12 */
  uint32_t y, ys, u, v, cs;		/* GPU addresses, strides */
  uint32_t w, h;
  int bo;
};

static int
yuv_source (struct etna_dev *gpu, int f, uint32_t handle, uint32_t fourcc, uint32_t w, uint32_t h,
	    uint32_t y_off, uint32_t ys, uint32_t u_off, uint32_t v_off, uint32_t cs, int clean,
	    struct yuv_src *src)
{
  struct etna2d *g = &gpu->g2d;
  int nv12 = fourcc == DRM_FORMAT_NV12;
  if (fourcc == DRM_FORMAT_YUV420 || fourcc == DRM_FORMAT_YVU420)
    src->format = DE_FORMAT_YV12;
  else if (nv12)
    src->format = DE_FORMAT_NV12;
  else
    return -ETNA_EINVAL;
  if ((nv12 && !(g->minor[0] & chipMinorFeatures0_2DPE20)) || !(g->features & chipFeatures_YUV420_SCALER))
    return -ETNA_EINVAL;
  if (!w || !h || (w | h) & 1 || w > 4096 || h > 4096 || !ys || !cs || ys < w || cs < (nv12 ? w : w / 2)
      || ((y_off | u_off | v_off | ys | cs) & 7))
    return -ETNA_EINVAL;
  /* (0.36) The core goes by the luma's row length alone: the chroma's
     rows must be half as long (NV12's as long), whatever its own stride
     registers say. Before, others were taken and came out as garbage
     (kit 38) */
  if (ys != (nv12 ? cs : cs * 2))
    return -ETNA_EINVAL;
  uint64_t y_end = y_off + (uint64_t) ys * (h - 1) + w;
  uint64_t c_rows = h / 2, c_bytes = nv12 ? w : w / 2;
  uint64_t u_end = u_off + (uint64_t) cs * (c_rows - 1) + c_bytes;
  uint64_t v_end = nv12 ? 0 : v_off + (uint64_t) cs * (c_rows - 1) + c_bytes;
  uint64_t need = y_end > u_end ? y_end : u_end;
  need = need > v_end ? need : v_end;
  int bo = bo_span (gpu, f, handle, 0, need);
  if (bo < 0)
    return bo;
  int r = bo_ready (gpu, bo, clean);
  if (r)
    return r;
  uint32_t base = etna_bo_iova (gpu, bo);
  /* (0.36) The luma must start on 64 bytes (kit 38; the chroma needn't):
     one that doesn't is given from the 64 before, and the pass reads from
     that far along; the chroma starts as much earlier, so both agree.
     (Nothing before the picture is read: the source rectangle starts at
     it.) I420's chroma moves half as far, so it's by 16s there. (0.37)
     The rows must have room for it: past their end the core reads the
     wrong place (kit 38: a strip at the right edge) */
  uint32_t in = (base + y_off) & 63;
  if (in && ((in & (nv12 ? 7 : 15)) || in + w > ys))
    return -ETNA_EINVAL;
  src->y = base + y_off - in, src->ys = ys, src->x0 = in;
  src->u = base + u_off - (nv12 ? in : in / 2), src->v = nv12 ? 0 : base + v_off - in / 2, src->cs = cs;
  src->w = w, src->h = h, src->bo = bo;
  plane_x = in;
  return 0;
}

/* the filter blit's state for a w x h source scaled to dw x dh */
static void
vr_setup (struct g2d_stream *s, uint32_t w, uint32_t h, uint32_t dw, uint32_t dh, int two, uint32_t flags)
{
  uint32_t kernel[FB_DWORDS];
  if ((flags & DRM_RISCOS_2D_F_BILINEAR) && (dw != w || dh != h))
    bilinear_kernel (kernel);
  else
    identity_kernel (kernel);
  de_common (s);
  load (s, VIVS_DE_CLIP_TOP_LEFT, 0);
  load (s, VIVS_DE_CLIP_BOTTOM_RIGHT, 0);
  load (s, VIVS_DE_SRC_SIZE, 0);
  load (s, VIVS_DE_SRC_ORIGIN, 0);
  /* (the register keeps its last value: always written) */
  if (!(flags & DRM_RISCOS_2D_F_NO_PE_CONTROL))
    load (s, VIVS_DE_PE_CONTROL, (flags & DRM_RISCOS_2D_F_BT709 ? VIVS_DE_PE_CONTROL_YUV_709 : 0)
	  | (flags & DRM_RISCOS_2D_F_YUVRGB ? VIVS_DE_PE_CONTROL_YUVRGB_ENABLE : 0));
  /* (0.32) the vertical pass in 32-pixel columns: kit 32 found it right
     and 6% faster than the hardware's own choice (exp 6 gives that back) */
  load (s, VIVS_DE_VR_CONFIG_EX, two && scale_exp == 4 ? VIVS_DE_VR_CONFIG_EX_VERTICAL_LINE_WIDTH_PIXELS16
	: two && scale_exp == 6 ? VIVS_DE_VR_CONFIG_EX_VERTICAL_LINE_WIDTH_AUTO
	: two ? VIVS_DE_VR_CONFIG_EX_VERTICAL_LINE_WIDTH_PIXELS32 : 0);
  /* the stretch factors: 16.16, (in - 1) / (out - 1) */
  load (s, VIVS_DE_STRETCH_FACTOR_LOW,
	VIVS_DE_STRETCH_FACTOR_LOW_X (dw > 1 ? ((w - 1) << 16) / (dw - 1) : 1u << 16));
  load (s, VIVS_DE_STRETCH_FACTOR_HIGH,
	VIVS_DE_STRETCH_FACTOR_HIGH_Y (dh > 1 ? ((h - 1) << 16) / (dh - 1) : 1u << 16));
  load_n (s, VIVS_DE_FILTER_KERNEL (0), kernel, FB_DWORDS);
}

/* what the middle buffer takes (0: none) */
static uint32_t
mid_bytes (uint32_t w, uint32_t h, uint32_t dw, uint32_t dh)
{
  if (dh == h)
    return 0;
  if (scale_exp == 7)
    return ((w + 7) & ~7u) * 4 * dh;
  return ((dw + 7) & ~7u) * 4 * h;
}

/* the conversion (and scaling) of a whole source to dw x dh at dst:
   one pass when the height is the same, else across into the middle
   buffer (at mid, or a temporary one of its own if that's 0) and down.
   The kernel: the identity at the same size (exact), else bilinear or
   the identity (nearest). -> the middle BO used (0: none), or -errno */
static int
emit_convert (struct etna_dev *gpu, struct g2d_stream *s, const struct yuv_src *src, uint32_t dst,
	      uint32_t dstride, uint32_t dconfig, uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh,
	      uint32_t flags, uint32_t mid)
{
  uint32_t w = src->w, h = src->h;
  int two = dh != h, mbo = 0;
  uint32_t mstride = ((dw + 7) & ~7u) * 4;
  const uint32_t mconfig = VIVS_DE_DEST_CONFIG_FORMAT (DE_FORMAT_A8R8G8B8)
    | VIVS_DE_DEST_CONFIG_SWIZZLE (DE_SWIZZLE_ARGB);
  if (two && !mid)
    {
      mbo = temp_buffer (gpu, mid_bytes (w, h, dw, dh));
      if (mbo < 0)
	return mbo;
      mid = etna_bo_iova (gpu, mbo);
    }
  vr_setup (s, w, h, dw, dh, two, flags);
  if (two && (scale_exp == 1 || scale_exp == 2))
    vr_pass (s, VR_ONE, src->format, src->y, src->ys, src->u, src->cs, src->v, src->cs, w, h, dst, dstride,
	     dconfig | (scale_exp == 2 ? VIVS_DE_DEST_CONFIG_COMMAND_ONE_PASS_FILTER_BLT : 0), dx, dy, dw, dh);
  else if (two && scale_exp == 3)
    {
      /* YUY2 between the passes: 2 bytes a pixel (the buffer is the
	 A8R8G8B8 one's size, so there's room) */
      uint32_t ystride = ((dw + 15) & ~15u) * 2;
      vr_pass (s, VR_ACROSS, src->format, src->y, src->ys, src->u, src->cs, src->v, src->cs, w, h,
	       mid, ystride, VIVS_DE_DEST_CONFIG_FORMAT (DE_FORMAT_YUY2), 0, 0, dw, h);
      vr_pass (s, VR_DOWN, DE_FORMAT_YUY2, mid, ystride, 0, 0, 0, 0, dw, h, dst, dstride, dconfig, dx, dy, dw, dh);
    }
  else if (two && scale_exp == 7)
    {
      mstride = ((w + 7) & ~7u) * 4;
      vr_pass (s, VR_DOWN_FIRST, src->format, src->y, src->ys, src->u, src->cs, src->v, src->cs, w, h,
	       mid, mstride, mconfig, 0, 0, w, dh);
      vr_pass (s, VR_ACROSS_LAST, DE_FORMAT_A8R8G8B8, mid, mstride, 0, 0, 0, 0, w, dh, dst, dstride, dconfig,
	       dx, dy, dw, dh);
    }
  else if (two)
    {
      vr_pass (s, VR_ACROSS, src->format, src->y, src->ys, src->u, src->cs, src->v, src->cs, w, h,
	       mid, mstride, mconfig, 0, 0, dw, h);
      vr_pass (s, VR_DOWN, DE_FORMAT_A8R8G8B8, mid, mstride, 0, 0, 0, 0, dw, h, dst, dstride, dconfig, dx, dy, dw, dh);
    }
  else
    vr_pass (s, VR_ACROSS, src->format, src->y, src->ys, src->u, src->cs, src->v, src->cs, w, h,
	     dst, dstride, dconfig, dx, dy, dw, dh);
  return mbo;
}

/* a bit blit of rectangles from an A8R8G8B8 frame to the destination:
   rect i from (sx, sy) in the frame to (dx, dy), w x h (already clipped) */
static void
emit_blits (struct g2d_stream *s, uint32_t frame, uint32_t fstride, uint32_t dst, uint32_t dstride,
	    uint32_t dconfig, uint32_t clip_w, uint32_t clip_h, const int32_t (*r)[6], uint32_t n)
{
  load (s, VIVS_DE_SRC_ADDRESS, frame);
  load (s, VIVS_DE_SRC_STRIDE, fstride);
  load (s, VIVS_DE_SRC_CONFIG, VIVS_DE_SRC_CONFIG_SOURCE_FORMAT (DE_FORMAT_A8R8G8B8)
	| VIVS_DE_SRC_CONFIG_LOCATION_MEMORY | VIVS_DE_SRC_CONFIG_PE10_SOURCE_FORMAT (DE_FORMAT_A8R8G8B8)
	| VIVS_DE_SRC_CONFIG_SWIZZLE (DE_SWIZZLE_ARGB));
  load (s, VIVS_DE_SRC_COLOR_BG, 0);
  load (s, VIVS_DE_SRC_COLOR_FG, 0);
  load (s, VIVS_DE_STRETCH_FACTOR_LOW, 0);
  load (s, VIVS_DE_STRETCH_FACTOR_HIGH, 0);
  load (s, VIVS_DE_DEST_ADDRESS, dst);
  load (s, VIVS_DE_DEST_STRIDE, dstride);
  load (s, VIVS_DE_DEST_ROTATION_CONFIG, 0);
  load (s, VIVS_DE_DEST_CONFIG, dconfig | VIVS_DE_DEST_CONFIG_COMMAND_BIT_BLT);
  load (s, VIVS_DE_CLIP_TOP_LEFT, 0);
  load (s, VIVS_DE_CLIP_BOTTOM_RIGHT, VIVS_DE_CLIP_BOTTOM_RIGHT_X (clip_w) | VIVS_DE_CLIP_BOTTOM_RIGHT_Y (clip_h));
  load (s, VIVS_DE_PE_CONTROL, 0);
  for (uint32_t i = 0; i < n; i++)
    {
      load (s, VIVS_DE_SRC_ORIGIN, VIVS_DE_SRC_ORIGIN_X (r[i][4]) | VIVS_DE_SRC_ORIGIN_Y (r[i][5]));
      load (s, VIVS_DE_SRC_SIZE, VIVS_DE_SRC_SIZE_X (r[i][2]) | VIVS_DE_SRC_SIZE_Y (r[i][3]));
      align8 (s);
      out (s, VIV_FE_DRAW_2D_HEADER_OP_DRAW_2D | VIV_FE_DRAW_2D_HEADER_COUNT (1));
      out (s, 0);
      out (s, VIV_FE_DRAW_2D_TOP_LEFT_X (r[i][0]) | VIV_FE_DRAW_2D_TOP_LEFT_Y (r[i][1]));
      out (s, VIV_FE_DRAW_2D_BOTTOM_RIGHT_X (r[i][0] + r[i][2]) | VIV_FE_DRAW_2D_BOTTOM_RIGHT_Y (r[i][1] + r[i][3]));
      for (int k = 0; k < 3; k++)
	load (s, 4, 0);
    }
}

/* the screen as the destination: its address, stride, size and config */
static int
screen_dest (struct etna_dev *gpu, uint32_t *addr, uint32_t *stride, uint32_t *w, uint32_t *h, uint32_t *config)
{
  struct etna_screen scr;
  uint32_t iova;
  int r = etna_screen_target (gpu, &scr, &iova);
  if (r)
    return r;
  if (scr.bpp != 4)
    return -ETNA_EOPNOTSUPP;
  *addr = iova, *stride = scr.stride, *w = scr.width, *h = scr.height;
  *config = VIVS_DE_DEST_CONFIG_FORMAT (DE_FORMAT_X8R8G8B8)
    | VIVS_DE_DEST_CONFIG_SWIZZLE (scr.rgb ? DE_SWIZZLE_ABGR : DE_SWIZZLE_ARGB);
  return 0;
}

/* After the work is queued: what the request gives back, waiting for
   it unless F_ASYNC */
static int
finish_request (struct etna_dev *gpu, struct drm_riscos_etna_2d *a, uint32_t size, uint32_t seq, uint32_t passes)
{
  struct etna2d *g = &gpu->g2d;
  if (size >= sizeof *a && (a->flags & DRM_RISCOS_2D_F_ASYNC))
    {
      a->fence = seq;
      a->out[DRM_RISCOS_2D_OUT_PASSES] = passes;
      return 0;
    }
  int r = wait_done (gpu, seq);
  etna_2d_service (gpu);
  struct g2d_job *j = job_of (g, seq);
  a->out[DRM_RISCOS_2D_OUT_US] = j ? j->us : g->last_us;
  a->out[DRM_RISCOS_2D_OUT_ACK] = j ? j->ack : g->last_ack;
  a->out[DRM_RISCOS_2D_OUT_IRQ] = g->irq_claimed ? (j ? j->irqs : g->last_irq) : ~0u;
  a->out[DRM_RISCOS_2D_OUT_IDLE] = g->last_idle;
  a->out[DRM_RISCOS_2D_OUT_PASSES] = passes;
  if (size >= sizeof *a)
    a->fence = 0;
  return r;
}

/* 'R' 0x20's destination: a BO (linear or tiled) or a place on the screen */
static int
request_dest (struct etna_dev *gpu, int f, const struct drm_riscos_etna_2d *a, uint32_t *addr,
	      uint32_t *stride, uint32_t *config, int *bo_out)
{
  *bo_out = 0;
  if (!a->dst_width || !a->dst_height || a->dst_width > 8192 || a->dst_height > 8192)
    return -ETNA_EINVAL;
  if (a->flags & DRM_RISCOS_2D_F_DST_SCREEN)
    {
      uint32_t base, sstride, sw, sh;
      if (a->flags & (DRM_RISCOS_2D_F_DST_TILED | DRM_RISCOS_2D_F_DST_MINOR_TILED))
	return -ETNA_EINVAL;
      int r = screen_dest (gpu, &base, &sstride, &sw, &sh, config);
      if (r)
	return r;
      if (a->dst_x < 0 || a->dst_y < 0 || (uint64_t) a->dst_x + a->dst_width > sw
	  || (uint64_t) a->dst_y + a->dst_height > sh)
	return -ETNA_EINVAL;
      *addr = base + (uint32_t) a->dst_y * sstride + (uint32_t) a->dst_x * 4u;
      *stride = sstride;
      return 0;
    }
  int tiled = !!(a->flags & (DRM_RISCOS_2D_F_DST_TILED | DRM_RISCOS_2D_F_DST_MINOR_TILED));
  if ((a->dst_offset & 63) || !a->dst_stride || (a->dst_stride & 15) || a->dst_stride < a->dst_width * 4u
      || (tiled && ((a->dst_width & 3) || (a->dst_height & 3))))
    return -ETNA_EINVAL;
  int bo = bo_span (gpu, f, a->dst_handle, a->dst_offset,
		    (uint64_t) a->dst_stride * ((a->dst_height + 3) & ~3u));
  if (bo < 0)
    return bo;
  int r = bo_ready (gpu, bo, 1);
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

static int
op_clear (struct etna_dev *gpu, int f, struct drm_riscos_etna_2d *a, uint32_t size, uint32_t in_fence)
{
  uint32_t addr, stride, config;
  int bo, r = request_dest (gpu, f, a, &addr, &stride, &config, &bo);
  if (r)
    return r;
  struct g2d_stream s = { scratch (gpu), 0, G2D_SCRATCH_WORDS, 0 };
  if (!s.p)
    return -ETNA_ENOMEM;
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
  uint32_t seq;
  int bos[1] = { bo };
  r = submit (gpu, &s, bos, 1, in_fence, a->flags & DRM_RISCOS_2D_F_DST_SCREEN ? SUB_SCREEN : 0, 0, &seq);
  if (r)
    return r;
  if (bo > 0)
    gpu->bos[bo].last_write_seq = gpu->bos[bo].last_seq = seq;
  r = finish_request (gpu, a, size, seq, 0);
  if (bo > 0 && !(a->flags & DRM_RISCOS_2D_F_ASYNC))
    bo_ready (gpu, bo, 1);		/* (the CPU's lines dropped again) */
  return r;
}

static int
op_yuv (struct etna_dev *gpu, int f, struct drm_riscos_etna_2d *a, uint32_t size, uint32_t in_fence)
{
  if (a->flags & DRM_RISCOS_2D_F_FULL_RANGE)
    return -ETNA_EINVAL;		/* (this core's conversion is video range only) */
  struct yuv_src src;
  int r = yuv_source (gpu, f, a->src_handle, a->src_format, a->src_width, a->src_height, a->y_offset,
		      a->y_stride, a->u_offset, a->v_offset, a->c_stride, 1, &src);
  if (r)
    return r;
  uint32_t dst, dstride, dconfig;
  int dbo;
  r = request_dest (gpu, f, a, &dst, &dstride, &dconfig, &dbo);
  if (r)
    return r;
  struct g2d_stream s = { scratch (gpu), 0, G2D_SCRATCH_WORDS, 0 };
  if (!s.p)
    return -ETNA_ENOMEM;
  begin (&s);
  uint32_t dx = 0, dy = 0;
  if (a->flags & DRM_RISCOS_2D_F_DST_SCREEN)
    {
      /* (0.35) (request_dest gave the place's address) */
      dx = (uint32_t) a->dst_x, dy = (uint32_t) a->dst_y;
      dst -= dy * dstride + dx * 4;
    }
  int mbo = emit_convert (gpu, &s, &src, dst, dstride, dconfig, dx, dy, a->dst_width, a->dst_height, a->flags, 0);
  if (mbo < 0)
    return mbo;
  finish (&s);
  uint32_t seq;
  int bos[3] = { src.bo, dbo, mbo };
  r = submit (gpu, &s, bos, 3, in_fence, a->flags & DRM_RISCOS_2D_F_DST_SCREEN ? SUB_SCREEN : 0, 0, &seq);
  if (r)
    return r;
  if (dbo > 0)
    gpu->bos[dbo].last_write_seq = gpu->bos[dbo].last_seq = seq;
  gpu->bos[src.bo].last_seq = seq;
  if (a->flags & DRM_RISCOS_2D_F_DST_SCREEN)
    gpu->last_present_seq = seq;
  r = finish_request (gpu, a, size, seq, a->dst_height != a->src_height ? 2 : 1);
  if (dbo > 0 && !(a->flags & DRM_RISCOS_2D_F_ASYNC))
    bo_ready (gpu, dbo, 1);
  return r;
}

/* ---- RISC3D's YUV present (reason 9, a YU12 or NV12 source) ---- */

int
etna_2d_present_r3d (struct etna_dev *gpu, int f, const struct r3d_present *b, uint32_t size, uint32_t *fence)
{
  *fence = 0;
  gpu->g2d.dep = 0;
  gpu->stats.presents++;
  gpu->stats.g2d_presents++;
  /* (0.33) VSYNC: the part that writes the screen starts at the
     display's next blank (the VSync event), so it races ahead of the
     beam instead of across it. The fence passes when it's on the screen */
  uint32_t allowed = R3D_PRESENT_SCALE | R3D_PRESENT_BILINEAR | R3D_PRESENT_CPU_WROTE | R3D_PRESENT_FENCE
    | R3D_PRESENT_IN_FENCE | R3D_PRESENT_BT709 | R3D_PRESENT_VSYNC;
  int r = 0;
  int vsync = !!(b->flags & R3D_PRESENT_VSYNC);
  if (size < 72 || (b->flags & ~allowed) || b->layout != R3D_LAYOUT_LINEAR || b->out_sync
	   || (b->in_sync && !(b->flags & R3D_PRESENT_IN_FENCE)) || !b->rect_count || b->rect_count > 256
	   || ((b->flags & R3D_PRESENT_BILINEAR) && !(b->flags & R3D_PRESENT_SCALE)))
    r = -ETNA_EINVAL;
  if (!r && up (gpu))
    r = -ETNA_ENODEV;
  uint32_t in_fence = b->flags & R3D_PRESENT_IN_FENCE ? b->in_sync : 0;
  if (!r && in_fence && (int32_t) (in_fence - gpu->next_fence) > 0)
    r = -ETNA_EINVAL;
  if (!r && in_fence && etna_fence_lost (gpu, in_fence))
    r = -ETNA_EIO;
  struct yuv_src src;
  if (!r)
    r = yuv_source (gpu, f, b->handle, b->format, b->width, b->height, 0, b->pitch, b->plane1, b->plane2,
		    b->pitch2, !!(b->flags & R3D_PRESENT_CPU_WROTE), &src);
  uint32_t sw = b->width, sh = b->height;
  if (!r && (b->flags & R3D_PRESENT_SCALE))
    {
      sw = b->scaled_width, sh = b->scaled_height;
      if (!sw || !sh || sw > 4096 || sh > 4096)
	r = -ETNA_EINVAL;
    }
  uint32_t scr, sstride, scr_w, scr_h, sconfig;
  if (!r)
    r = screen_dest (gpu, &scr, &sstride, &scr_w, &scr_h, &sconfig);
  if (r)
    {
      gpu->stats.present_refused++;
      return r;
    }
  /* the rectangles clipped to the screen and the (scaled) frame */
  static int32_t rc[256][6];
  uint32_t n = 0;
  const struct drm_riscos_present_rect *in = (const struct drm_riscos_present_rect *) (uintptr_t) b->rects;	/* (as etna_present.c's uptr) */
  if (!in)
    return -ETNA_EFAULT;
  for (uint32_t i = 0; i < b->rect_count; i++)
    {
      int64_t dx = in[i].dst_x, dy = in[i].dst_y, w = in[i].width, h = in[i].height;
      int64_t sx = in[i].src_x, sy = in[i].src_y;
      if (w <= 0 || h <= 0)
	continue;
      if (dx < 0)
	sx -= dx, w += dx, dx = 0;
      if (dy < 0)
	sy -= dy, h += dy, dy = 0;
      if (sx < 0)
	dx -= sx, w += sx, sx = 0;
      if (sy < 0)
	dy -= sy, h += sy, sy = 0;
      if (dx + w > scr_w)
	w = scr_w - dx;
      if (dy + h > scr_h)
	h = scr_h - dy;
      if (sx + w > sw)
	w = sw - sx;
      if (sy + h > sh)
	h = sh - sy;
      if (w <= 0 || h <= 0)
	continue;
      rc[n][0] = (int32_t) dx, rc[n][1] = (int32_t) dy, rc[n][2] = (int32_t) w, rc[n][3] = (int32_t) h;
      rc[n][4] = (int32_t) sx, rc[n][5] = (int32_t) sy;
      n++;
    }
  gpu->stats.present_rects += n;
  if (!n)
    return 0;				/* (nothing on the screen) */
  uint32_t flags = (b->flags & R3D_PRESENT_BT709 ? DRM_RISCOS_2D_F_BT709 : 0)
    | (b->flags & R3D_PRESENT_BILINEAR ? DRM_RISCOS_2D_F_BILINEAR : 0);
  struct g2d_stream s = { scratch (gpu), 0, G2D_SCRATCH_WORDS, 0 };
  if (!s.p)
    return -ETNA_ENOMEM;
  begin (&s);
  int bos[3] = { src.bo, 0, 0 }, fbo = 0;
  uint32_t seq, frame = 0, fstride = ((sw + 7) & ~7u) * 4;
  const uint32_t at_blank = vsync ? SUB_VSYNC : 0;
  int scaled = sw != src.w || sh != src.h;
  int whole = n == 1 && rc[0][4] == 0 && rc[0][5] == 0 && (uint32_t) rc[0][2] == sw && (uint32_t) rc[0][3] == sh;
  int even = !scaled;
  for (uint32_t i = 0; i < n && even; i++)
    even = !((rc[i][4] | rc[i][5]) & 1);
  if (whole && vsync && sh != src.h)
    {
      /* (0.35) the whole frame, its height changed, at the blank: the
	 pass down goes first, now, into a buffer, and the pass across,
	 along the screen's rows, starts at the blank. (The usual order
	 ends with a pass down the screen a column at a time, which the
	 beam cuts across. Kit 36: this order's picture is the same) */
      uint32_t mstride = ((src.w + 7) & ~7u) * 4;
      int mbo = temp_buffer (gpu, mstride * sh);
      if (mbo < 0)
	return mbo;
      uint32_t mid = etna_bo_iova (gpu, mbo);
      vr_setup (&s, src.w, src.h, sw, sh, 1, flags);
      vr_pass (&s, VR_DOWN_FIRST, src.format, src.y, src.ys, src.u, src.cs, src.v, src.cs, src.w, src.h,
	       mid, mstride, VIVS_DE_DEST_CONFIG_FORMAT (DE_FORMAT_A8R8G8B8)
	       | VIVS_DE_DEST_CONFIG_SWIZZLE (DE_SWIZZLE_ARGB), 0, 0, src.w, sh);
      finish (&s);
      bos[1] = mbo;
      r = submit (gpu, &s, bos, 2, in_fence, 0, 0, &seq);
      if (r)
	return r;
      gpu->bos[src.bo].last_seq = seq;
      s.n = 0;
      begin (&s);
      vr_setup (&s, src.w, src.h, sw, sh, 1, flags);
      vr_pass (&s, VR_ACROSS_LAST, DE_FORMAT_A8R8G8B8, mid, mstride, 0, 0, 0, 0, src.w, sh, scr, sstride,
	       sconfig, (uint32_t) rc[0][0], (uint32_t) rc[0][1], sw, sh);
      bos[0] = mbo, bos[1] = 0;
      in_fence = seq;			/* (lost if the first is) */
      gpu->stats.g2d_presents_whole++;
    }
  else if (whole)
    {
      /* the whole frame on the screen: converted straight onto it */
      int mbo = emit_convert (gpu, &s, &src, scr, sstride, sconfig, (uint32_t) rc[0][0], (uint32_t) rc[0][1],
			      sw, sh, flags, 0);
      if (mbo < 0)
	return mbo;
      bos[1] = mbo;
      gpu->stats.g2d_presents_whole++;
    }
  else if (even)
    {
      /* (0.34) at its own size, in pieces that start on even pixels (the
	 chroma's): each converted straight onto the screen, with no
	 frame buffer and nothing converted that isn't seen */
      vr_setup (&s, src.w, src.h, sw, sh, 0, flags);
      for (uint32_t i = 0; i < n; i++)
	{
	  crop_x = (uint32_t) rc[i][4], crop_y = (uint32_t) rc[i][5];
	  vr_pass (&s, VR_ACROSS, src.format, src.y, src.ys, src.u, src.cs, src.v, src.cs, (uint32_t) rc[i][2],
		   (uint32_t) rc[i][3], scr, sstride, sconfig, (uint32_t) rc[i][0], (uint32_t) rc[i][1],
		   (uint32_t) rc[i][2], (uint32_t) rc[i][3]);
	}
      crop_x = crop_y = 0;
      gpu->stats.g2d_presents_pieces++;
      gpu->stats.g2d_presents_direct++;
    }
  else
    {
      /* part of a scaled one (a window partly covered or off the
	 screen): the whole frame converted into the frame buffer (the
	 scaling's middle buffer after it, in the same BO), then each
	 piece copied from it */
      fbo = temp_buffer (gpu, fstride * sh + mid_bytes (src.w, src.h, sw, sh));
      if (fbo < 0)
	return fbo;
      frame = etna_bo_iova (gpu, fbo);
      emit_convert (gpu, &s, &src, frame, fstride, VIVS_DE_DEST_CONFIG_FORMAT (DE_FORMAT_A8R8G8B8)
		    | VIVS_DE_DEST_CONFIG_SWIZZLE (DE_SWIZZLE_ARGB), 0, 0, sw, sh, flags, frame + fstride * sh);
      bos[1] = fbo;
      gpu->stats.g2d_presents_pieces++;
      if (vsync)
	{
	  /* (0.33) timed to the blank: the conversion goes now, and the
	     copies to the screen are their own piece of work. (0.34) That
	     needs this one: if it's lost, so is that */
	  finish (&s);
	  r = submit (gpu, &s, bos, 2, in_fence, 0, 0, &seq);
	  if (r)
	    return r;
	  gpu->bos[src.bo].last_seq = seq;
	  s.n = 0;
	  begin (&s);
	  bos[0] = fbo, bos[1] = 0;
	  in_fence = seq;
	}
      emit_blits (&s, frame, fstride, scr, sstride, sconfig, scr_w, scr_h, (const int32_t (*)[6]) rc, n);
    }
  finish (&s);
  r = submit (gpu, &s, bos, 2, in_fence, SUB_SCREEN | at_blank, 0, &seq);
  if (r)
    return r;
  if (vsync)
    gpu->stats.g2d_vsync_presents++;
  gpu->bos[src.bo].last_seq = seq;
  gpu->last_present_seq = seq;
  *fence = seq;
  return 0;
}

/* ---- (0.29) RISC3D_Convert (reason 16): a YUV frame (or a part of
   it) into a linear RGB buffer for the 3D core to sample, queued: the
   fence back at once. The 3D core's jobs on either buffer, and the
   caller's in_fence, are waited for by the 2D queue, not here ---- */

int
etna_2d_convert_r3d (struct etna_dev *gpu, int f, struct r3d_convert *c, uint32_t *fence)
{
  struct etna2d *g = &gpu->g2d;
  struct r3d_convert b;
  *fence = 0;
  g->dep = 0;
  uint32_t size = c->size;
  if (size < 88)
    return -ETNA_EINVAL;
  memset (&b, 0, sizeof b);
  memcpy (&b, c, size < sizeof b ? size : sizeof b);
  uint32_t allowed = R3D_CONVERT_BILINEAR | R3D_CONVERT_FENCE | R3D_CONVERT_BT709 | R3D_CONVERT_FULL_RANGE;
  if ((b.flags & ~allowed) || (b.flags & R3D_CONVERT_FULL_RANGE) || b.dst_layout != R3D_LAYOUT_LINEAR
      || (b.dst_format != DRM_FORMAT_XRGB8888 && b.dst_format != DRM_FORMAT_ARGB8888)
      || (b.src_format != R3D_FORMAT_YU12 && b.src_format != R3D_FORMAT_NV12)
      || ((b.src_x | b.src_y) & 1) || !b.dst_width || !b.dst_height || b.dst_width > 4096 || b.dst_height > 4096
      || (b.dst_offset & 63) || !b.dst_pitch || (b.dst_pitch & 63) || b.dst_pitch < b.dst_width * 4u)
    {
      gpu->stats.g2d_refused++;
      return -ETNA_EINVAL;
    }
  if (up (gpu))
    {
      gpu->stats.g2d_refused++;
      return -ETNA_ENODEV;
    }
  if (b.in_fence && (int32_t) (b.in_fence - gpu->next_fence) > 0)
    return -ETNA_EINVAL;
  if (b.in_fence && etna_fence_lost (gpu, b.in_fence))
    return -ETNA_EIO;
  /* the source's part: (0.30) the planes the frame's own, as far as
     the part goes, and the part given to the VR (crop_x, crop_y). Kit
     30 found that moving the planes' addresses to the part (0.29; mode
     2 here, for the kit) gives a wrong picture on the GC320 */
  int nv12 = b.src_format == R3D_FORMAT_NV12;
  uint64_t yo = b.src_offset, uo = b.plane1, vo = nv12 ? 0 : b.plane2;
  uint64_t fw = (uint64_t) b.src_x + b.src_width, fh = (uint64_t) b.src_y + b.src_height;
  int moved = crop_origin_mode == 2;
  if (moved)
    {
      uint32_t cx = (b.src_x / 2) * (nv12 ? 2u : 1u), cy = b.src_y / 2;
      yo += (uint64_t) b.src_y * b.src_pitch + b.src_x;
      uo += (uint64_t) cy * b.pitch2 + cx;
      vo = nv12 ? 0 : vo + (uint64_t) cy * b.pitch2 + cx;
      fw = b.src_width, fh = b.src_height;
    }
  if ((yo | uo | vo | fw | fh) >> 32)
    return -ETNA_EINVAL;
  struct yuv_src src;
  int r = yuv_source (gpu, f, b.src_handle, nv12 ? DRM_FORMAT_NV12 : DRM_FORMAT_YUV420, (uint32_t) fw, (uint32_t) fh,
		      (uint32_t) yo, b.src_pitch, (uint32_t) uo, (uint32_t) vo, b.pitch2, 0, &src);
  if (!r && !moved)
    src.w = b.src_width, src.h = b.src_height;
  if (r)
    {
      gpu->stats.g2d_refused++;
      return r;
    }
  int dbo = bo_span (gpu, f, b.dst_handle, b.dst_offset, (uint64_t) b.dst_pitch * b.dst_height);
  if (dbo < 0)
    {
      gpu->stats.g2d_refused++;
      return dbo;
    }
  bo_ready (gpu, dbo, 1);
  uint32_t dst = etna_bo_iova (gpu, dbo) + b.dst_offset;
  uint32_t dconfig = VIVS_DE_DEST_CONFIG_FORMAT (DE_FORMAT_A8R8G8B8) | VIVS_DE_DEST_CONFIG_SWIZZLE (DE_SWIZZLE_ARGB);
  uint32_t flags = (b.flags & R3D_CONVERT_BT709 ? DRM_RISCOS_2D_F_BT709 : 0)
    | (b.flags & R3D_CONVERT_BILINEAR ? DRM_RISCOS_2D_F_BILINEAR : 0);
  struct g2d_stream s = { scratch (gpu), 0, G2D_SCRATCH_WORDS, 0 };
  if (!s.p)
    return -ETNA_ENOMEM;
  begin (&s);
  if (!moved)
    crop_x = b.src_x, crop_y = b.src_y;
  int mbo = emit_convert (gpu, &s, &src, dst, b.dst_pitch, dconfig, 0, 0, b.dst_width, b.dst_height, flags, 0);
  crop_x = crop_y = 0;
  if (mbo < 0)
    return mbo;
  finish (&s);
  uint32_t seq;
  int bos[3] = { src.bo, dbo, mbo };
  r = submit (gpu, &s, bos, 3, b.in_fence, 0, 0, &seq);
  if (r)
    return r;
  gpu->bos[dbo].last_write_seq = gpu->bos[dbo].last_seq = seq;
  gpu->bos[src.bo].last_seq = seq;
  gpu->stats.g2d_converts++;
  *fence = seq;
  if (b.flags & R3D_CONVERT_FENCE)
    c->fence = seq;
  return 0;
}

/* ---- the request ---- */

int
etna_2d_ioctl (struct etna_dev *gpu, int f, struct drm_riscos_etna_2d *a, uint32_t size)
{
  gpu->g2d.dep = 0;
  /* (0.27) ASYNC and IN_FENCE have their fields in the 148-byte form only */
  if (size < sizeof *a && (a->flags & (DRM_RISCOS_2D_F_ASYNC | DRM_RISCOS_2D_F_IN_FENCE)))
    return -ETNA_EINVAL;
  int r = up (gpu);
  describe (gpu, a);
  if (a->op == DRM_RISCOS_2D_INFO)
    return 0;
  if (r)
    {
      gpu->stats.g2d_refused++;
      return r;
    }
  uint32_t in_fence = 0;
  if (a->flags & (DRM_RISCOS_2D_F_ASYNC | DRM_RISCOS_2D_F_IN_FENCE))
    {
      if (a->flags & DRM_RISCOS_2D_F_IN_FENCE)
	{
	  in_fence = a->in_fence;
	  if (in_fence && (int32_t) (in_fence - gpu->next_fence) > 0)
	    return -ETNA_EINVAL;		/* (not yet issued) */
	  if (in_fence && etna_fence_lost (gpu, in_fence))
	    return -ETNA_EIO;
	}
    }
  switch (a->op)
    {
    case DRM_RISCOS_2D_CLEAR: r = op_clear (gpu, f, a, size, in_fence); break;
    case DRM_RISCOS_2D_YUV: r = op_yuv (gpu, f, a, size, in_fence); break;
    default: return -ETNA_EINVAL;
    }
  describe (gpu, a);
  return r;
}

void
etna_2d_fini (struct etna_dev *gpu)
{
  struct etna2d *g = &gpu->g2d;
  /* (its work let finish, a second at most) */
  uint32_t t0 = plat_time_cs ();
  while (g->count && plat_time_cs () - t0 < G2D_TIMEOUT_CS)
    {
      etna_2d_service (gpu);
      plat_wait ();
    }
  if (g->hw_up && g->state != 2 && g->state != 3)
    {
      unsigned st = plat_irq_off ();
      if (g->running >= 0)
	reset (gpu);			/* (0.34) still going: stopped before its memory goes */
      etna2d_wr (VIVS_HI_INTR_ENBL, 0);
      (void) etna2d_rd (VIVS_HI_INTR_ACKNOWLEDGE);
      plat_irq_restore (st);
    }
  g->hw_up = 0;
  g->state = -1;
  if (g->irq_claimed)
    {
      plat_2d_irq_claim (0);
      g->irq_claimed = 0;
    }
  if (g->vsync_claimed)
    {
      plat_vsync_claim (0);
      g->vsync_claimed = 0;
    }
  /* (anything still queued: let go) */
  for (uint32_t n = 0; n < g->count; n++)
    {
      struct g2d_job *j = job_at (g, n);
      if (j->cmd.allocated)
	etnaviv_cmdbuf_free (gpu, &j->cmd);
      for (int k = 0; k < 4; k++)
	if (j->bo[k] > 0)
	  etna_bo_put (gpu, j->bo[k]);
      memset (j, 0, sizeof *j);
    }
  g->count = 0;
  g->running = -1;
  if (g->temp_bo)
    {
      etna_bo_put (gpu, g->temp_bo);
      g->temp_bo = 0;
    }
  plat_2d_down ();
  g->state = -1;
}
