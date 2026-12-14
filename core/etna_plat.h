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
/* (0.13) the same, safe in the interrupt (no SWI, not timed) */
void plat_cache_clean_inval_irq (struct etna_dev *gpu, const void *p, uint32_t bytes);
/* after claim: the page's physical address (MMU version 1's entries are
   32 bits: 0 if it is beyond 4 GB or not there) */
uint32_t plat_page_pa (struct etna_dev *gpu, uint32_t page);

void plat_udelay (uint32_t us);		/* at least this long; interrupts off too */
uint32_t plat_time_cs (void);		/* a monotonic centisecond clock */
void plat_barrier (void);		/* the CPU's writes are in memory (Linux's mb) */
unsigned plat_irq_off (void);
void plat_irq_restore (unsigned state);
void plat_wait (void);			/* until an interrupt, or a moment */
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
