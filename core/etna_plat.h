/* etna_plat.h: what the core needs from the machine it runs on. The
   RISC OS module (riscos/plat_imx6.c) and the host test (test/host)
   provide these.

   SPDX-License-Identifier: GPL-2.0-only
   Copyright (c) 2026 Andrew Youll */
#ifndef ETNA_PLAT_H
#define ETNA_PLAT_H

struct etna_dev;

/* the GPU core's registers (Linux's readl/writel on gpu->mmio) */
uint32_t etna_rd (struct etna_dev *gpu, uint32_t reg);
void etna_wr (struct etna_dev *gpu, uint32_t reg, uint32_t val);
/* (0.26) the 2D core (the GC320, at &00134000 on the i.MX6), its
   registers once plat_2d_up has said yes */
uint32_t etna2d_rd (uint32_t reg);
void etna2d_wr (uint32_t reg, uint32_t val);
/* 0 the core is there to use (its registers mapped, the domain powered,
   its clock on: *clock 1 found on, 2 turned on here); or
   DRM_RISCOS_2D_OUT_STATE's 2 (Turbo Graphics has it) or 3 (no clock
   or power, or no mapping) */
int plat_2d_up (uint32_t *clock);
void plat_2d_down (void);		/* its clock off again if plat_2d_up turned it on */
/* its interrupt line (i.MX6: 42) asserted now: 1 or 0; -1 if the
   platform can't say */
int plat_2d_irq_asserted (void);
/* (0.27) its interrupt claimed (on 1) or let go (0): 1 if it's claimed
   now (then etna_2d_irq is called from it) */
int plat_2d_irq_claim (int on);
/* (0.33) the display's VSync event (EventV, event 4) on or off: on, it
   calls etna_2d_vsync. -> 1 claimed */
int plat_vsync_claim (int on);

/* BO pages: claim and map (writable by programs, not cached, bufferable)
   pages first .. first+n-1 of the area, or unmap and release them.
   0, or -1 if the memory can't be had. */
int plat_pages_claim (struct etna_dev *gpu, uint32_t first, uint32_t n, int cached);
void plat_pages_release (struct etna_dev *gpu, uint32_t first, uint32_t n);
/* (0.09) whether cached BOs can be offered (the platform can clean and
   invalidate the CPU's caches, the outer one too, over a range), and
   that clean and invalidate: the CPU's copy written back to memory and
   dropped, so the GPU sees the CPU's writes and the CPU then sees the
   GPU's. Not with interrupts off. */
int plat_cache_ok (void);
void plat_cache_clean_inval (struct etna_dev *gpu, const void *p, uint32_t bytes);
uint32_t plat_cache_threshold (void);	/* (0.23) bytes from which a clean is of the whole cache */
/* (0.24) A present's clean, planned by cost: what a range costs to
   start, what each KB of it costs, and what the whole cache costs
   (measured at load where there is a fine clock). The plan's ranges go
   after one barrier (Cortex-A9 erratum 764369 asks for a DSB before
   maintenance by address, not one per range: Linux's v7_dma_clean_range
   has one before its loop), each by address and never turned into the
   whole cache; or the whole cache once. */
struct plat_clean_cost
{
  uint32_t range_ns, kb_ns, whole_ns;
  uint32_t measured;			/* 0: the defaults */
  uint32_t l1_kb_ns;			/* (0.38) a KB of the L1s by address, beside a whole clean */
};
const struct plat_clean_cost *plat_clean_cost (void);
void plat_cache_range_dsb (void);
void plat_cache_clean_inval_range (struct etna_dev *gpu, const void *p, uint32_t bytes);
/* (0.38) The whole cache, for the sake of these bytes. It works by set
   and way: this core's L1 and the shared L2. When other cores may run a
   program's threads (MWC), the bytes are cleaned from every L1 by
   address too: before (the CPU's writes on their way to the GPU), or
   after (the GPU's on their way to the CPU) */
void plat_cache_clean_inval_whole (struct etna_dev *gpu, const void *p, uint32_t bytes, int for_cpu);
uint32_t plat_clean_whole_ns (uint32_t bytes);	/* what that costs now */
/* (0.38) as plat_cache_clean_inval, for the CPU to read what the GPU wrote */
void plat_cache_for_cpu (struct etna_dev *gpu, const void *p, uint32_t bytes);
/* (0.13) the same, safe in the interrupt (no SWI, not timed) */
void plat_cache_clean_inval_irq (struct etna_dev *gpu, const void *p, uint32_t bytes);
/* after claim: the page's physical address (MMU version 1's entries are
   32 bits: 0 if it is beyond 4 GB or not there) */
uint32_t plat_page_pa (struct etna_dev *gpu, uint32_t page);
/* (0.15) a logical address's physical address, in the caller's context
   (0 if none, or beyond 4 GB) */
uint32_t plat_virt_pa (uintptr_t va);

void plat_udelay (uint32_t us);		/* at least this long; interrupts off too */
uint32_t plat_time_cs (void);		/* a monotonic centisecond clock */
/* (0.16) A fine clock for timing short steps: a count that goes up,
   plat_ticks_per_ms of them a millisecond, wrapping at 2^32.
   plat_ticks_per_ms 0: there is none. */
uint32_t plat_ticks (void);
uint32_t plat_ticks_per_ms (void);
void plat_barrier (void);		/* the CPU's writes are in memory (Linux's mb) */
unsigned plat_irq_off (void);
void plat_irq_restore (unsigned state);
void plat_wait (void);			/* until an interrupt, or a moment */
/* (0.15) Asks whoever runs this program's threads (or tasks) to run
   others until *word isn't 0 (OS_UpCall 6, marked as a RISC3D driver's
   GPU wait: V3DRender's mark): 1 if it was taken, 0 if not. `ends`: a
   claim ends the request with EINTR (sleep on), or the wait carries on.
   plat_wake asks for that to be looked at soon (OS_SetCallBack); from
   the interrupt too. */
int plat_sleep (volatile uint32_t *word, int ends);
void plat_wake (void);
/* (0.15) the published fences' area: made, or grown to at least bytes
   (user mode may only read it, every task; its address never changes
   once made). 0 if RISC OS won't give it. */
void *plat_pub_area (uint32_t bytes);
void *plat_alloc (size_t bytes);	/* zeroed; not with interrupts off */
void plat_free (void *p);
void plat_log (struct etna_dev *gpu, const char *msg, uint32_t value);
/* (0.06) the screen now, for a present (struct etna_screen: etna.h).
   0, or -errno: -ENOTTY no present here; -EINVAL a screen no present is
   for; -EBUSY the CPU caches the screen, so the GPU's writes would be
   lost in it. */
struct etna_screen;
int plat_present_screen (struct etna_dev *gpu, struct etna_screen *scr);

#endif
