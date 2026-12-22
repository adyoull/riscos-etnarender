/* etna_submit.c: submitted command streams as jobs, their fences, and
   the service routine.

   After Linux's etnaviv_gem_submit.c (etnaviv_ioctl_gem_submit and
   submit_reloc), etnaviv_gpu.c (etnaviv_gpu_submit, the fence waits) and
   etnaviv_sched.c. Linux hands each submit to the DRM scheduler, which
   keeps at most etnaviv_hw_jobs_limit (4) of them on the GPU; that
   limit is also what keeps the 4 KB ring from being rewritten under the
   front end. Here the jobs are one list, oldest first; the first four
   not yet finished are on the GPU, and the next is put there by the
   interrupt handler as one finishes.

   Since everything runs through the one front end in the order it was
   submitted, Linux's "implicit" waits between jobs that share a buffer
   need nothing here: a job always runs after every job submitted before
   it.

   SPDX-License-Identifier: GPL-2.0-only
   Copyright (C) 2015-2018 Etnaviv Project (the Linux driver this follows)
   Copyright (c) 2026 Andrew Youll */
#include "etna.h"

#define ETNA_HW_JOBS_LIMIT 4		/* Linux's etnaviv_hw_jobs_limit */
#define ETNA_EALREADY 114

static void *
uptr (uint64_t p)
{
  return (void *) (uintptr_t) p;
}

static int
fence_after (u32 a, u32 b)
{
  return (int32_t) (a - b) > 0;
}

int
etna_fence_done (struct etna_dev *gpu, uint32_t seq)
{
  /* (0.27) a number may be the 2D core's (one sequence for the GPU):
     its own record first. A number past the 3D core's last job's isn't
     the 3D core's, so it ended (its record gone from the ring) */
  int s = etna_2d_fence_state (gpu, seq);
  if (s >= 0)
    return s;
  return !fence_after (seq, gpu->completed_fence) || fence_after (seq, gpu->last_3d_seq);
}

/* (0.24) RISC3D 0.17: a fence whose job a reset ended (the hung one, or
   all of them when the reset was asked for) is "not done, and won't
   be": RISC3D_Wait says -EIO. Jobs the reset ran again aren't lost. */
int
etna_fence_lost (struct etna_dev *gpu, uint32_t seq)
{
  if (!seq)
    return 0;
  for (int i = 0; i < ETNA_MAX_JOBS; i++)
    if (gpu->lost_seq[i] == seq)
      return 1;
  return 0;
}

static int
event_alloc (struct etna_dev *gpu)
{
  for (int i = 0; i < ETNA_NR_EVENTS; i++)
    if (!(gpu->event_bitmap & (1u << i)))
      {
	gpu->event_bitmap |= 1u << i;
	return i;
      }
  return -1;
}

/* Linux's etnaviv_gpu_submit: the job's stream linked into the ring,
   with the event that will say it has finished. Interrupts are off. */
static void
job_run (struct etna_dev *gpu, struct etna_job *job)
{
  int event = event_alloc (gpu);
  if (event < 0)
    return;				/* (can't be: four jobs, thirty events) */

  if (gpu->state == ETNA_GPU_STATE_INITIALIZED)
    etnaviv_gpu_start_fe_idleloop (gpu);

  gpu->event[event] = job;
  job->event = (int8_t) event;
  job->cmdbuf.user_size = job->cmdbuf.size - 8;
  etnaviv_buffer_queue (gpu, job->exec_state, (unsigned) event, &job->cmdbuf);
}

/* Jobs not yet on the GPU are put there, oldest first, while fewer than
   the limit are. Interrupts are off (the interrupt handler calls this
   too). Nothing is started on a GPU that has faulted: the service
   routine resets it first. */
void
etna_pump (struct etna_dev *gpu)
{
  int on_gpu = 0;
  if (gpu->state != ETNA_GPU_STATE_INITIALIZED && gpu->state != ETNA_GPU_STATE_RUNNING)
    return;
  if (gpu->hold)			/* (0.15) pages an import uses are moving */
    return;
  for (struct etna_job *job = gpu->head; job; job = job->next)
    {
      if (job->done)
	continue;
      if (job->event < 0)
	{
	  if (on_gpu >= ETNA_HW_JOBS_LIMIT)
	    break;
	  /* (0.29) held for 2D work (implicit sync, or a present's
	     in-fence): the 2D core's interrupt pumps again when it ends.
	     Nothing behind it goes first */
	  if (job->wait_2d && etna_2d_fence_state (gpu, job->wait_2d) == 0)
	    break;
	  job_run (gpu, job);
	  if (job->event < 0)
	    break;
	}
      on_gpu++;
    }
}

/* (0.29) the latest 2D work not yet ended that bos[] (or extra, a fence)
   wait for, or 0. 2D work ends in order, so the latest is enough */
static uint32_t
wait_2d_for (struct etna_dev *gpu, const uint16_t *bos, uint32_t n, uint32_t extra)
{
  uint32_t w = 0;
  if (!gpu->g2d.count)
    return 0;
  if (extra && etna_2d_fence_state (gpu, extra) == 0)
    w = extra;
  for (uint32_t i = 0; i < n; i++)
    {
      uint32_t q = gpu->bos[bos[i]].last_seq;
      if (q && etna_2d_fence_state (gpu, q) == 0 && (!w || (int32_t) (q - w) > 0))
	w = q;
    }
  return w;
}

static struct etna_job *
job_alloc (struct etna_dev *gpu)
{
  struct etna_job *job = gpu->free_jobs;
  if (job)
    {
      gpu->free_jobs = job->next;
      memset (job, 0, sizeof *job);
      job->event = -1;
      job->file = -1;
    }
  return job;
}

static void
job_free (struct etna_dev *gpu, struct etna_job *job)
{
  etnaviv_cmdbuf_free (gpu, &job->cmdbuf);
  for (uint32_t i = 0; i < job->nbos; i++)
    etna_bo_put (gpu, job->bos[i]);
  if (job->bos != job->bos_in)
    plat_free (job->bos);
  job->bos = 0;
  job->next = gpu->free_jobs;
  gpu->free_jobs = job;
}

int
etna_idle (struct etna_dev *gpu)
{
  for (struct etna_job *job = gpu->head; job; job = job->next)
    if (!job->done)
      return 0;
  return 1;
}

/* The oldest job still on the GPU, or 0 */
static struct etna_job *
oldest_running (struct etna_dev *gpu)
{
  for (struct etna_job *job = gpu->head; job; job = job->next)
    if (!job->done)
      return job->event >= 0 ? job : 0;
  return 0;
}

/* A hung (or faulted) GPU: Linux's etnaviv_sched_timedout_job from
   "block scheduler" on. The GPU is reset; the oldest job, taken to be
   the cause, ends as failed; the others that were on the GPU run again
   (Linux's drm_sched_resubmit_jobs), unless the reset was asked for. */
static void
recover (struct etna_dev *gpu, struct etna_job *guilty, int all)
{
  unsigned s = plat_irq_off ();
  if (guilty)
    etna_record_hang (gpu, guilty);
  etna_pctr_sample (gpu);		/* (0.07) what the counters held */
  etnaviv_gpu_recover_hang (gpu);
  for (struct etna_job *job = gpu->head; job; job = job->next)
    {
      if (job->done)
	continue;
      if (job == guilty || all)
	{
	  job->guilty = job == guilty;
	  job->failed = 1;
	  gpu->lost_seq[gpu->lost_next++ % ETNA_MAX_JOBS] = job->seq;	/* (0.24) */
	  job->event = -1;
	  if (fence_after (job->seq, gpu->completed_fence))
	    gpu->completed_fence = job->seq;
	  job->done = 1;
	  if (job->guilty && job->file >= 0 && gpu->files[job->file].used)
	    gpu->files[job->file].resets++;
	}
      else if (job->event >= 0)
	{
	  job->event = -1;		/* to run again */
	  gpu->stats.requeued++;
	}
    }
  etna_pctr_program (gpu);		/* (0.07) the reset set the counters back */
  etna_present_edges (gpu);		/* (0.13) (failed jobs' too: what they staged) */
  etna_pub_done (gpu);			/* (0.15) */
  if (gpu->sleepers)
    etna_sleep_wake (gpu, -1);		/* (0.15) */
  etna_pump (gpu);
  plat_irq_restore (s);
}

/* What can't be done with interrupts off: finished jobs' memory let go,
   and the watch for a hung GPU (Linux's 500 ms job timeout). Called at
   the start of every request and while waiting. */
void
etna_service (struct etna_dev *gpu)
{
  uint32_t now = plat_time_cs ();

  /* the GPU's finished work, should its interrupt not have told us */
  if (!gpu->no_poll)
    {
      unsigned s = plat_irq_off ();
      etna_poll (gpu);
      plat_irq_restore (s);
    }

  /* (0.13) presents' ragged edges whose jobs were found ended */
  etna_present_edges (gpu);

  /* (0.27) the 2D core: work ended found, work hung ended, ended work
     retired */
  etna_2d_service (gpu);

  /* (0.07) the performance counters' totals */
  if (gpu->pctr.n)
    etna_pctr_sample (gpu);

  /* GPU time, for the statistics: the time since the last look counts
     as busy, to the file whose job was on the GPU then, if one was. An
     estimate to the centisecond: looks come with every request and
     every turn of a wait. */
  if (gpu->busy_file >= 0)
    {
      uint32_t d = now - gpu->busy_last_cs;
      gpu->stats.busy_cs += d;
      if (gpu->files[gpu->busy_file].used)
	gpu->files[gpu->busy_file].busy_cs += d;
    }

  /* reap, oldest first */
  for (;;)
    {
      unsigned s = plat_irq_off ();
      struct etna_job *job = gpu->head;
      if (job && job->done)
	{
	  gpu->head = job->next;
	  if (!gpu->head)
	    gpu->tail = 0;
	}
      else
	job = 0;
      plat_irq_restore (s);
      if (!job)
	break;
      gpu->stats.jobs++;
      if (job->file >= 0 && gpu->files[job->file].used)
	gpu->files[job->file].jobs++;
      job_free (gpu, job);
    }

  /* the watch */
  unsigned s = plat_irq_off ();
  struct etna_job *job = oldest_running (gpu);
  int fault = gpu->fault;
  gpu->busy_last_cs = now;
  gpu->busy_file = job ? job->file : -1;
  plat_irq_restore (s);
  if (!job)
    {
      gpu->watch_seq = 0;
      if (fault)
	recover (gpu, 0, 0);		/* a fault with nothing running: reset */
      return;
    }
  if (job->seq != gpu->watch_seq)
    {
      gpu->watch_seq = job->seq;
      gpu->watch_cs = gpu->watch_first_cs = now;
      if (!fault)
	return;
    }
  if (!fault)
    {
      if (now - gpu->watch_cs < ETNA_TIMEOUT_CS)
	return;
      /* If the GPU managed to complete this job's fence, the timeout is
	 spurious (Linux) */
      if (job->done)
	return;
      if (now - gpu->watch_first_cs < ETNA_HARD_TIMEOUT_CS && etna_job_progressing (gpu, job))
	{
	  gpu->watch_cs = now;
	  return;
	}
      gpu->stats.timeouts++;
    }
  gpu->watch_seq = 0;
  recover (gpu, job, 0);
}

/* Every job ended as failed and the GPU reset: for a GPU or a program
   that has gone wrong (the module's *command). */
void
etna_cancel_all (struct etna_dev *gpu)
{
  gpu->reset_asked = 1;
  recover (gpu, 0, 1);
  gpu->reset_asked = 0;
  etna_service (gpu);
}

/* the clock of absolute timeouts: see drm.h */
static int
expired (const struct drm_etnaviv_timespec *t)
{
  if (t->tv_sec < 0)
    return 1;
  if (t->tv_sec > 40000000)
    return 0;				/* beyond the clock: for ever */
  uint64_t cs = (uint64_t) t->tv_sec * 100
    + (t->tv_nsec > 0 ? (uint32_t) t->tv_nsec / 10000000u : 0);
  return cs <= plat_time_cs ();
}

/* an absolute timeout as a centisecond deadline (0: none, for ever) */
static uint32_t
deadline_cs (const struct drm_etnaviv_timespec *t)
{
  if (t->tv_sec < 0)
    return 1;
  if (t->tv_sec > 40000000)
    return 0;
  uint32_t cs = (uint32_t) ((uint64_t) t->tv_sec * 100
			    + (t->tv_nsec > 0 ? (uint32_t) t->tv_nsec / 10000000u : 0));
  return cs ? cs : 1;
}

/* ---- (0.15) published fences (V3DRender 0.59) ---- */

void
etna_pub_done (struct etna_dev *gpu)
{
  if (!gpu->pub)
    return;
  __asm__ volatile ("" ::: "memory");
  /* (0.27) never past a 2D number not yet ended */
  uint32_t done = gpu->completed_fence, pending = etna_2d_oldest_pending (gpu);
  if (pending && !fence_after (pending, done))
    done = pending - 1;
  *(volatile uint32_t *) (gpu->pub + ETNA_PUB_DONE) = done;
}

void
etna_pub_bo (struct etna_dev *gpu, int bo)
{
  struct etna_bo *b = &gpu->bos[bo];
  if (!gpu->pub || b->file < 0 || !b->handle || b->handle > ETNA_MAX_HANDLES
      || !gpu->files[b->file].pub_on)
    return;
  volatile uint32_t *e = (volatile uint32_t *) (gpu->pub + ETNA_PUB_HEADER
						 + (uint32_t) b->file * ETNA_PUB_FILE + (b->handle - 1) * 8);
  int live = b->used && gpu->files[b->file].used;
  e[1] = live ? b->last_write_seq : 0;
  e[0] = live ? b->last_seq : 0;
}

/* ---- (0.15) waits that let other threads run (V3DRender 0.52-0.58) ---- */

/* Interrupts off. Sets the marked poll words of a file (or of every
   file, file -1) and unmarks them. */
void
etna_sleep_wake (struct etna_dev *gpu, int file)
{
  int woke = 0;
  for (int f = 0; f < ETNA_MAX_FILES; f++)
    if ((file < 0 || f == file) && gpu->sleep_mask[f])
      {
	uint32_t m = gpu->sleep_mask[f];
	for (int i = 0; i < ETNA_SLEEP_SLOTS; i++)
	  if (m & (1u << i))
	    {
	      gpu->poll[f][i] = 1;
	      gpu->sleepers--;
	    }
	gpu->sleep_mask[f] = 0;
	woke = 1;
      }
  if (woke)
    {
      if (!gpu->no_upcalls)
	plat_wake ();			/* (0.18) not with upcalls off */
    }
}

/* From the ticker, interrupts off: the waits whose deadlines have passed */
void
etna_sleep_deadlines (struct etna_dev *gpu)
{
  if (!gpu->sleepers)
    return;
  uint32_t now = plat_time_cs ();
  int woke = 0;
  for (int f = 0; f < ETNA_MAX_FILES; f++)
    for (int i = 0; gpu->sleep_mask[f] && i < ETNA_SLEEP_SLOTS; i++)
      if ((gpu->sleep_mask[f] & (1u << i)) && gpu->sleep_deadline[f][i]
	  && (int32_t) (now - gpu->sleep_deadline[f][i]) >= 0)
	{
	  gpu->poll[f][i] = 1;
	  gpu->sleep_mask[f] &= ~(1u << i);
	  gpu->sleepers--;
	  woke = 1;
	}
  if (woke)
    {
      if (!gpu->no_upcalls)
	plat_wake ();			/* (0.18) not with upcalls off */
    }
}

/* a word for this wait: the next one not marked (a marked one is a
   parked thread's; all marked: share the next, as all are set at once) */
static int
sleep_slot (struct etna_dev *gpu, int file)
{
  unsigned s = plat_irq_off ();
  int i = gpu->sleep_next[file] % ETNA_SLEEP_SLOTS;
  for (int n = 0; n < ETNA_SLEEP_SLOTS; n++, i = (i + 1) % ETNA_SLEEP_SLOTS)
    if (!(gpu->sleep_mask[file] & (1u << i)))
      break;
  gpu->sleep_next[file] = (uint8_t) ((i + 1) % ETNA_SLEEP_SLOTS);
  plat_irq_restore (s);
  return i;
}

static void
sleep_mark (struct etna_dev *gpu, int file, int slot, uint32_t deadline)
{
  unsigned s = plat_irq_off ();
  gpu->poll[file][slot] = 0;
  if (!(gpu->sleep_mask[file] & (1u << slot)))
    {
      gpu->sleep_mask[file] |= 1u << slot;
      gpu->sleepers++;
    }
  gpu->sleep_deadline[file][slot] = deadline;
  plat_irq_restore (s);
}

static void
sleep_unmark (struct etna_dev *gpu, int file, int slot)
{
  unsigned s = plat_irq_off ();
  if (gpu->sleep_mask[file] & (1u << slot))
    {
      gpu->sleep_mask[file] &= ~(1u << slot);
      gpu->sleepers--;
    }
  plat_irq_restore (s);
}

/* (0.34) until an interrupt, unless the fence has passed: looked at with
   interrupts off, so one that comes after the look ends the wait at once
   instead of being missed until the next */
static void
wait_for (struct etna_dev *gpu, uint32_t seq)
{
  unsigned s = plat_irq_off ();
  if (!etna_fence_done (gpu, seq))
    plat_wait ();
  plat_irq_restore (s);
}

int
etna_wait_fence_file (struct etna_dev *gpu, int file, uint32_t seq,
		      const struct drm_etnaviv_timespec *timeout)
{
  if (fence_after (seq, gpu->next_fence))
    return 0;
  int may = timeout && file >= 0 && file < ETNA_MAX_FILES;
  /* (0.18) upcalls off: the plain wait, as before 0.15 (no OS_UpCall 6,
     no poll word, so nothing for the interrupt to wake) */
  if (!may || gpu->no_upcalls)
    return etna_wait_fence (gpu, seq, timeout);
  int slot = sleep_slot (gpu, file), ends = gpu->sleep_on;
  uint32_t deadline = deadline_cs (timeout);
  for (;;)
    {
      etna_service (gpu);
      /* marked before looking, so a job finishing from here on sets the
	 word */
      sleep_mark (gpu, file, slot, deadline);
      if (etna_fence_done (gpu, seq))
	{
	  sleep_unmark (gpu, file, slot);
	  return 0;
	}
      if (expired (timeout))
	{
	  sleep_unmark (gpu, file, slot);
	  return -ETNA_ETIMEDOUT;
	}
      /* (V3DRender 0.58) a wait made from inside another wait's UpCall 6
	 on the same file (MWC serves forwarded SWIs there) mustn't block
	 the outer one: EINTR at once, and the program asks again */
      if (gpu->in_upcall[file])
	{
	  sleep_unmark (gpu, file, slot);
	  gpu->stats.nested_eintr++;
	  return -ETNA_EINTR;
	}
      gpu->stats.sleeps_asked++;
      gpu->in_upcall[file]++;
      int taken = plat_sleep (&gpu->poll[file][slot], ends);
      if (gpu->in_upcall[file])		/* (0.34: the file may have closed meanwhile) */
	gpu->in_upcall[file]--;
      if (taken)
	{
	  gpu->stats.sleeps_claimed++;
	  /* A handler that slept here itself (TaskWindow) comes back with
	     the word set: look again. UnixLib's comes back at once: the
	     word stays marked, so it is set when a job finishes, and the
	     program asks again. */
	  etna_service (gpu);
	  if (etna_fence_done (gpu, seq))
	    {
	      sleep_unmark (gpu, file, slot);
	      return 0;
	    }
	  if (ends)
	    return -ETNA_EINTR;
	}
      wait_for (gpu, seq);
    }
}

/* Linux's etnaviv_gpu_wait_fence_interruptible. timeout 0: only test. */
int
etna_wait_fence (struct etna_dev *gpu, uint32_t seq, const struct drm_etnaviv_timespec *timeout)
{
  /* (Linux: a fence it has no record of is one that finished) */
  if (fence_after (seq, gpu->next_fence))
    return 0;
  for (;;)
    {
      etna_service (gpu);
      if (etna_fence_done (gpu, seq))
	return 0;
      if (!timeout)
	return -ETNA_EBUSY;
      if (expired (timeout))
	return -ETNA_ETIMEDOUT;
      wait_for (gpu, seq);
    }
}

/* Linux's submit_reloc: process the reloc's and patch up the cmdstream
   as needed. size is in words. */
static int
submit_reloc (struct etna_dev *gpu, struct etna_job *job, u32 *ptr, u32 size,
	      const struct drm_etnaviv_gem_submit_reloc *relocs, u32 nr_relocs)
{
  u32 i, last_offset = 0;

  for (i = 0; i < nr_relocs; i++)
    {
      const struct drm_etnaviv_gem_submit_reloc *r = relocs + i;
      u32 off;

      if (r->flags)
	return -ETNA_EINVAL;		/* invalid reloc flags */
      if (r->submit_offset % 4)
	return -ETNA_EINVAL;		/* non-aligned reloc offset */

      /* offset in dwords: */
      off = r->submit_offset / 4;
      if (off >= size || off < last_offset)
	return -ETNA_EINVAL;		/* invalid offset */

      if (r->reloc_idx >= job->nbos)
	return -ETNA_EINVAL;		/* invalid buffer index */
      struct etna_bo *bo = &gpu->bos[job->bos[r->reloc_idx]];

      if (r->reloc_offset > (u64) bo->npages * ETNA_PAGE - sizeof (*ptr))
	return -ETNA_EINVAL;		/* relocation outside object */

      ptr[off] = etna_bo_iova (gpu, job->bos[r->reloc_idx]) + (u32) r->reloc_offset;

      last_offset = off;
    }
  return 0;
}

/* (0.16) fine-clock ticks as microseconds (a 64-bit multiply, no
   64-bit division: the module has no library for that) */
static uint32_t
ticks_us (uint32_t ticks, uint32_t per_ms)
{
  uint32_t mul = (1000u << 20) / per_ms;	/* microseconds a tick, << 20 */
  return (uint32_t) (((uint64_t) ticks * mul) >> 20);
}

/* Linux's etnaviv_ioctl_gem_submit */
int
etna_submit (struct etna_dev *gpu, int f, struct drm_etnaviv_gem_submit *args)
{
  int ret;
  /* (0.16) the time of each step, for the statistics */
  uint32_t per_ms = plat_ticks_per_ms ();
  uint32_t tk[8] = { 0 };
  if (per_ms)
    tk[0] = plat_ticks ();

  if (args->pipe >= ETNA_MAX_PIPES)
    return -ETNA_EINVAL;
  if (args->pipe != 0)
    return -ETNA_ENXIO;			/* the one core is pipe 0 */
  if (args->stream_size % 4)
    return -ETNA_EINVAL;
  if (args->exec_state != ETNA_PIPE_3D && args->exec_state != ETNA_PIPE_2D
      && args->exec_state != ETNA_PIPE_VG)
    return -ETNA_EINVAL;
  if (args->flags & ~ETNA_SUBMIT_FLAGS)
    return -ETNA_EINVAL;
  if (args->flags & ETNA_SUBMIT_SOFTPIN)
    return -ETNA_EINVAL;		/* softpin requested on incompatible MMU */
  /* not Linux: no sync files here (see docs/INTERFACE.md) */
  if (args->flags & (ETNA_SUBMIT_FENCE_FD_IN | ETNA_SUBMIT_FENCE_FD_OUT))
    return -ETNA_EINVAL;
  if (args->stream_size > SZ_128K || args->nr_relocs > SZ_128K
      || args->nr_bos > SZ_128K || args->nr_pmrs > 128)
    return -ETNA_EINVAL;
  /* not Linux: no performance monitor here, so no request for one is valid */
  if (args->nr_pmrs)
    return -ETNA_EINVAL;
  if (args->nr_bos > ETNA_MAX_HANDLES)
    return -ETNA_EINVAL;
  if ((args->nr_bos && !args->bos) || (args->nr_relocs && !args->relocs)
      || (args->stream_size && !args->stream))
    return -ETNA_EFAULT;

  const struct drm_etnaviv_gem_submit_bo *bos = uptr (args->bos);
  struct drm_etnaviv_gem_submit_reloc *relocs = uptr (args->relocs);

  /* a job and room for its stream in the command memory, waiting for
     the GPU to finish others if there is none (Linux waits 10 s for
     command memory) */
  struct etna_job *job = 0;
  uint32_t t0 = plat_time_cs ();
  int waited = 0;
  for (;;)
    {
      etna_service (gpu);
      if (!job)
	job = job_alloc (gpu);
      if (job)
	{
	  ret = etnaviv_cmdbuf_init (gpu, &job->cmdbuf, ALIGN (args->stream_size, 8) + 8);
	  if (ret != -ETNA_ENOSPC)
	    break;
	}
      if (!waited++)
	gpu->stats.space_waits++;
      if (plat_time_cs () - t0 >= ETNA_SPACE_TIMEOUT_CS)
	{
	  ret = -ETNA_ETIMEDOUT;
	  break;
	}
      plat_wait ();
    }
  if (ret)
    {
      if (job)
	job_free (gpu, job);
      return ret;
    }
  /* (a wait longer than a centisecond is timed by the centiseconds,
     as the fine clock only times shorter steps right) */
  uint32_t room_cs = waited ? plat_time_cs () - t0 : 0;
  if (per_ms)
    tk[1] = plat_ticks ();
  job->file = (int16_t) f;
  job->exec_state = (uint8_t) args->exec_state;

  /* Linux's submit_lookup_objects (and the lock that refuses a buffer
     listed twice) */
  if (args->nr_bos)
    {
      job->bos = args->nr_bos <= ETNA_JOB_BOS ? job->bos_in : plat_alloc (args->nr_bos * sizeof (uint16_t));
      if (!job->bos)
	{
	  ret = -ETNA_ENOMEM;
	  goto fail;
	}
    }
  /* (0.34) listed twice? Each BO is marked with this submit's number */
  uint32_t mark = ++gpu->submit_mark ? gpu->submit_mark : ++gpu->submit_mark;
  for (u32 i = 0; i < args->nr_bos; i++)
    {
      if (bos[i].flags & ~(u32) (ETNA_SUBMIT_BO_READ | ETNA_SUBMIT_BO_WRITE))
	{
	  ret = -ETNA_EINVAL;
	  goto fail;
	}
      int bo = etna_lookup_bo (gpu, f, bos[i].handle);
      if (!bo)
	{
	  ret = -ETNA_EINVAL;
	  goto fail;
	}
      if (gpu->bos[bo].mark == mark)
	{
	  ret = -ETNA_EALREADY;
	  goto fail;
	}
      gpu->bos[bo].mark = mark;
      etna_bo_get (gpu, bo);
      job->bos[job->nbos++] = (uint16_t) bo;
    }
  if (per_ms)
    tk[2] = plat_ticks ();

  /* the stream: checked where the program has it, then copied once to
     where the GPU reads it and its addresses filled in there. (0.17:
     Linux copies it into the kernel first, so that the program can't
     change it once checked; a RISC OS program can write any memory, the
     command memory included, so that copy only cost time: 0 A.D.'s
     46 KB streams took 116 us each to copy in.) The checker only reads
     the stream. */
  u32 *stream = uptr (args->stream);
  if (per_ms)
    tk[3] = plat_ticks ();
  if (!etnaviv_cmd_validate_one (gpu, stream, args->stream_size / 4, relocs, args->nr_relocs))
    {
      gpu->stats.stream_refused++;
      ret = -ETNA_EINVAL;
      goto fail;
    }
  if (per_ms)
    tk[4] = plat_ticks ();
  memcpy (job->cmdbuf.vaddr, stream, args->stream_size);
  if (per_ms)
    tk[5] = plat_ticks ();
  ret = submit_reloc (gpu, job, job->cmdbuf.vaddr, args->stream_size / 4, relocs, args->nr_relocs);
  if (ret)
    goto fail;
  uint32_t tk_relocs = per_ms ? plat_ticks () : 0;
  /* (the word of padding before the link back, if the stream is an odd
     number of words: Linux leaves what was there) */
  for (u32 w = args->stream_size / 4; w < (job->cmdbuf.size - 8) / 4; w++)
    job->cmdbuf.vaddr[w] = 0;

  /* (0.05, not Linux) The kit's hang test: asked for through the
     module's Debug SWI, never through a request a program can make. The
     job's first two words, already checked, become a LINK to themselves,
     so the front end goes round them for ever and its address stops
     moving: the hang watch's case. On the ARMX6 a lone STALL, which
     kit 4 used, didn't hang the GC2000. */
  if (gpu->hang_next == f + 1 && args->stream_size >= 8)
    {
      job->cmdbuf.vaddr[0] = VIV_FE_LINK_HEADER_OP_LINK | VIV_FE_LINK_HEADER_PREFETCH (1);
      job->cmdbuf.vaddr[1] = etnaviv_cmdbuf_get_va (gpu, &job->cmdbuf);
      gpu->hang_next = 0;
    }

  /* (0.27) implicit sync with the 2D core, as Linux's reservation
     objects give: a buffer 2D work still uses (writes, or reads one
     this job may write) comes first. (0.29) Held in the queue (wait_2d)
     until that work has ended, and sent from the 2D core's interrupt:
     not waited for here */
  job->wait_2d = wait_2d_for (gpu, job->bos, job->nbos, 0);
  gpu->stats.jobs_held_2d += job->wait_2d != 0;

  if (per_ms)
    tk[6] = plat_ticks ();

  /* Linux's etnaviv_sched_push_job and submit_attach_object_fences */
  unsigned s = plat_irq_off ();
  job->seq = ++gpu->next_fence;
  gpu->last_3d_seq = job->seq;	/* (0.27) */
  for (u32 i = 0; i < job->nbos; i++)
    {
      struct etna_bo *b = &gpu->bos[job->bos[i]];
      b->last_seq = job->seq;
      if (bos[i].flags & ETNA_SUBMIT_BO_WRITE)
	b->last_write_seq = job->seq;
      etna_pub_bo (gpu, job->bos[i]);	/* (0.15) */
    }
  job->next = 0;
  if (gpu->tail)
    gpu->tail->next = job;
  else
    gpu->head = job;
  gpu->tail = job;
  etna_pump (gpu);
  plat_irq_restore (s);

  args->fence_fd = -1;
  args->fence = job->seq;

  /* (0.16) the steps' times */
  if (per_ms)
    {
      struct etna_stats *st = &gpu->stats;
      tk[7] = plat_ticks ();
      st->sub_timed++;
      if (waited)
	st->sub_us_room += room_cs >= 2 ? room_cs * 10000u : ticks_us (tk[1] - tk[0], per_ms);
      else
	st->sub_us_service += ticks_us (tk[1] - tk[0], per_ms);
      st->sub_us_lookup += ticks_us (tk[2] - tk[1], per_ms);
      st->sub_us_copy_in += ticks_us (tk[3] - tk[2], per_ms);
      st->sub_us_check += ticks_us (tk[4] - tk[3], per_ms);
      /* (0.17) copy out: the copy to the GPU's memory and the
	 padding after it; the addresses are filled in between. Copy in
	 is now nothing (the stream is checked where it is). */
      st->sub_us_copy_out += ticks_us (tk[5] - tk[4], per_ms) + ticks_us (tk[6] - tk_relocs, per_ms);
      st->sub_us_relocs += ticks_us (tk_relocs - tk[5], per_ms);
      st->sub_us_queue += ticks_us (tk[7] - tk[6], per_ms);
      uint32_t lo = st->sub_bytes_lo + args->stream_size;
      st->sub_bytes_hi += lo < st->sub_bytes_lo;
      st->sub_bytes_lo = lo;
      st->sub_bos += args->nr_bos;
      st->sub_relocs += args->nr_relocs;
    }
  return 0;

fail:
  job_free (gpu, job);
  return ret;
}

/* (0.06, not Linux) A stream the driver built itself (the present's: see
   etna_present.c), queued as a job of file f's, after its earlier jobs:
   the one queue keeps it behind the program's drawing. It isn't checked
   by the validator: nothing in it came from a program but checked
   numbers. bos[]: the BOs it uses, held until it is reaped; bit i of
   writes: it writes bos[i] (their last_write_seq). */
int
etna_submit_kernel (struct etna_dev *gpu, int f, const u32 *stream, u32 words,
		    const int *bos, u32 nbos, u32 writes, uint32_t *seq)
{
  int ret;
  if (words == 0 || words > ETNA_MAX_STREAM / 4 || nbos > 32)
    return -ETNA_EINVAL;
  struct etna_job *job = 0;
  uint32_t t0 = plat_time_cs ();
  int waited = 0;
  for (;;)
    {
      etna_service (gpu);
      if (!job)
	job = job_alloc (gpu);
      if (job)
	{
	  ret = etnaviv_cmdbuf_init (gpu, &job->cmdbuf, ALIGN (words * 4, 8) + 8);
	  if (ret != -ETNA_ENOSPC)
	    break;
	}
      if (!waited++)
	gpu->stats.space_waits++;
      if (plat_time_cs () - t0 >= ETNA_SPACE_TIMEOUT_CS)
	{
	  ret = -ETNA_ETIMEDOUT;
	  break;
	}
      plat_wait ();
    }
  if (ret)
    {
      if (job)
	job_free (gpu, job);
      return ret;
    }
  job->file = (int16_t) f;
  job->exec_state = ETNA_PIPE_3D;
  if (nbos)
    {
      job->bos = nbos <= ETNA_JOB_BOS ? job->bos_in : plat_alloc (nbos * sizeof (uint16_t));
      if (!job->bos)
	{
	  job_free (gpu, job);
	  return -ETNA_ENOMEM;
	}
    }
  for (u32 i = 0; i < nbos; i++)
    {
      etna_bo_get (gpu, bos[i]);
      job->bos[job->nbos++] = (uint16_t) bos[i];
    }
  memcpy (job->cmdbuf.vaddr, stream, words * 4);
  for (u32 w = words; w < (job->cmdbuf.size - 8) / 4; w++)
    job->cmdbuf.vaddr[w] = 0;
  /* (0.29) held for 2D work its buffers wait for, or the present's
     in-fence (gpu->kernel_wait_2d) */
  job->wait_2d = wait_2d_for (gpu, job->bos, job->nbos, gpu->kernel_wait_2d);
  gpu->stats.jobs_held_2d += job->wait_2d != 0;

  unsigned s = plat_irq_off ();
  job->seq = ++gpu->next_fence;
  gpu->last_3d_seq = job->seq;	/* (0.27) */
  for (u32 i = 0; i < job->nbos; i++)
    {
      struct etna_bo *b = &gpu->bos[job->bos[i]];
      b->last_seq = job->seq;
      if (writes & (1u << i))
	b->last_write_seq = job->seq;
      etna_pub_bo (gpu, job->bos[i]);	/* (0.15) */
    }
  job->next = 0;
  if (gpu->tail)
    gpu->tail->next = job;
  else
    gpu->head = job;
  gpu->tail = job;
  etna_pump (gpu);
  plat_irq_restore (s);
  *seq = job->seq;
  return 0;
}
