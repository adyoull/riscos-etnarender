/* simgpu.h: a simulated Vivante GC2000 behind the core's platform calls
   (etna_plat.h), for the host tests.
   SPDX-License-Identifier: GPL-2.0-only
   Copyright (c) 2026 Andrew Youll */
#ifndef SIMGPU_H
#define SIMGPU_H
#include "etna.h"

#define SIM_AREA_PAGES 8192u		/* 32 MB of BO area */
#define SIM_CMD_PA 0x4F3C0000u		/* where the command memory "is" */
#define SIM_PT_PA 0x4E000000u
#define SIM_BAD_PA 0x4E200000u

struct simgpu
{
  uint32_t regs[0x4000 / 4];		/* the core's registers */
  uint32_t state[0x10000];		/* what load states last wrote, by state number */
  int running;				/* the front end has been started and not ended */
  uint32_t pc;				/* its address */
  int freeze;				/* the front end stops where it is (a hang) */
  int freeze_at_stall;			/* ... when it meets a STALL with no semaphore */
  int semaphore;			/* a token is on its way to the FE */
  int irqs_on;				/* the CPU's interrupts */
  int irq_dead;				/* the GPU's interrupt never reaches the CPU */
  uint32_t now_cs;
  /* counts */
  int resets, starts, events, flushes_mmu, flushes_cache, pipe_selects, rs_kicks, links;
  int steps, waits_seen, ends, logs, delays;
  uint32_t last_event;
  int mmu_exception_at;			/* raise an MMU exception after this many events (0: never) */
  /* identity: set before etna_init to try other cores */
  uint32_t model, revision, features, minor[6], specs[4];
  /* memory */
  uint8_t *area;			/* BO area (SIM_AREA_PAGES) */
  uint8_t claimed[SIM_AREA_PAGES];
  uint32_t pt[PT_ENTRIES], bad_page[1024];
  uint32_t cmd[SUBALLOC_SIZE / 4];
  int fail_claims;			/* plat_pages_claim fails this many times */
  int errors;				/* things a real GPU would have got wrong */
  char last_log[128];
  uint32_t last_log_value;
};

extern struct simgpu sim;
void sim_reset_machine (void);		/* a fresh machine; then sim_dev () */
void sim_dev (struct etna_dev *gpu);	/* fill in what the platform sets */
void sim_step (struct etna_dev *gpu, int budget);	/* the front end runs */
void sim_poll (struct etna_dev *gpu);	/* run, and deliver the interrupt if enabled */
uint32_t sim_page_pa (uint32_t page);
void *sim_gpu_ptr (uint32_t addr, int write);	/* as the GPU's engines see memory */

#endif
