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
#define SIM_SCREEN_PA 0x30000000u	/* (0.06) the screen memory */
#define SIM_SCREEN_BYTES 0x400000u	/* 4 MB */
#define SIM_USER_PA 0x38000000u		/* (0.15) a program's memory, for imports */
#define SIM_USER_BYTES (2u << 20)	/* (kit 22) 2 MB: a 720p picture */

struct simgpu
{
  int stale_clear;
  int yuv_tiles;			/* (kit 22) */		/* (kit 18) SIM_STALE: this clear leaves one word stale */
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
  uint32_t ticks;		/* (0.16) the fine clock */
  int no_ticks;			/* (0.16) as if there were none */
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
  uint32_t cmd[SUBALLOC_MAX / 4];
  uint32_t cmd_bytes;			/* (0.17) what the platform gives: 0 = SUBALLOC_MAX */
  int fail_claims;			/* plat_pages_claim fails this many times */
  /* (0.09) cached BOs */
  int no_cache;				/* plat_cache_ok says no */
  int cache_ops;			/* plat_cache_clean_inval calls */
  uint32_t clean_off[64], clean_len[64];	/* (0.23) the last ranges cleaned in the program's memory */
  int clean_n;
  int clean_dsbs, clean_wholes;		/* (0.24) a present's barriers and whole-cache cleans */
  struct plat_clean_cost clean_cost;	/* (0.24) what plat_clean_cost gives (0s: the module's defaults) */
  uint8_t cached[SIM_AREA_PAGES];	/* pages mapped cached */
  int errors;				/* things a real GPU would have got wrong */
  char last_log[128];
  uint32_t last_log_value;
  /* (0.06) the screen: plat_present_screen gives screen (cpu and pa
     filled in from these) unless screen_ret is set (it starts as
     -ENOTTY: no present) */
  uint8_t *screen_mem;			/* SIM_SCREEN_BYTES at SIM_SCREEN_PA */
  struct etna_screen screen;		/* .cpu: 0 = the start of screen_mem */
  uint32_t screen_offset;		/* the top left pixel's offset in screen_mem */
  int screen_ret;
  int screen_no_pa;			/* the GPU can't reach it (pa 0) */
  int rs_copies;			/* resolve engine copies (not clears) */
  int rs_pixels;
  int rs_tiled_reads;			/* of which from a tiled source */
  int run_on_wait_only;			/* the GPU runs only in plat_wait, not when interrupts come back on */
  /* (0.15) OS_UpCall 6 */
  int sleep_claim;			/* plat_sleep says it was claimed */
  int sleep_runs;			/* ... and the GPU runs in it */
  int sleeps, wakes;
  int no_pub;				/* plat_pub_area fails */
  int udelay_runs;			/* (0.15) the GPU runs in plat_udelay */
  uint8_t *user_mem;			/* (0.15) the program's memory (SIM_USER_BYTES), or 0 */
  uint32_t user_pa[SIM_USER_BYTES / ETNA_PAGE];	/* a page's physical address if moved (0: SIM_USER_PA + offset) */
  uint32_t pub_bytes;
  /* (0.07) the performance counters: free running, a domain's profile
     configuration field choosing which one its read register shows.
     Each job (its event) adds sim_pctr_step (read register, field,
     pipe) x pctr_scale to every counter; the cycle counter runs with the
     clock (pctr_mhz per microsecond: now_cs x 10000 x pctr_mhz). A soft
     reset sets them all to 0. */
  uint32_t pctr[0x80][32][2];		/* [read register / 4 - 0x100][field][pipe] */
  uint32_t pctr_bytes[2][2];		/* HI_PROFILE_READ/WRITE_BYTES8, by pipe */
  uint32_t pctr_scale;			/* (1 if 0) */
  uint32_t pctr_mhz;			/* the core clock (528 if 0) */
  uint32_t pctr_cycles_base;		/* the cycle counter's value at now_cs 0, less the resets */
  int pctr_gated_reads;			/* counters read with module clock gating on (they read 0) */
  int pctr_busy_pipe_selects;		/* pixel pipe chosen (not 0) while a job was on the GPU */
  /* (0.26) the 2D core (a GC320): its registers, run when its front end
     is started (to the END at once) */
  struct
  {
    uint32_t regs[0x4000 / 4];
    int no_clock, turbo;		/* plat_2d_up: 3, 2 */
    int irq;				/* its interrupt line */
    int no_irq_status;			/* plat_2d_irq_asserted can't say */
    int hang;				/* the front end never ends */
    int runs, clears, vr_passes, resets, ends, pipe_2d, mmu_flushes;
    int tiled_mode;			/* how a TILED destination's stride is taken: 0 a pixel row's
					   (Mesa's), 1 a tile row's, 2 ignored (linear) */
    uint32_t pc;
    /* (0.27) */
    int defer;				/* work started waits for sim_2d_complete () */
    int pending;			/* started, not yet run */
    int claimed, no_claim;		/* its interrupt claimed; claims refused */
    int blits;				/* BIT_BLT rectangles */
    int bilinear_passes;
    int on_wait_only;
    int vsync_claimed;			/* (0.33) the VSync event claimed */			/* (0.29) its work ends only when the driver waits (plat_wait) */			/* filter blits with a kernel not the identity */
  } g2d;
};

extern struct simgpu sim;
void sim_2d_complete (void);		/* (0.27) deferred 2D work runs, its interrupt delivered if claimed */
void sim_reset_machine (void);		/* a fresh machine; then sim_dev () */
void sim_dev (struct etna_dev *gpu);	/* fill in what the platform sets */
void sim_step (struct etna_dev *gpu, int budget);	/* the front end runs */
void sim_poll (struct etna_dev *gpu);	/* run, and deliver the interrupt if enabled */
uint32_t sim_page_pa (uint32_t page);
uint32_t sim_pctr_step (uint32_t read_reg, uint32_t field, uint32_t pipe);	/* (0.07) */
uint32_t sim_pctr_cycles (void);
void *sim_gpu_ptr (uint32_t addr, int write);	/* as the GPU's engines see memory */
/* (0.06) where pixel (x, y) is in a surface laid out as the present's
   flags say (DRM_RISCOS_PRESENT_SRC_*), stride Mesa's: the model's
   layouts (4x4 tiles as Mesa's etnaviv_tiling.c; the supertile and
   split layouts are the model's own, see simgpu.c) */
uint32_t sim_layout_offset (uint32_t layout, uint32_t stride, uint32_t padded_h,
			    uint32_t bpp, uint32_t x, uint32_t y);

#endif
