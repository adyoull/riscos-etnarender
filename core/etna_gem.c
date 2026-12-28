/* etna_gem.c: buffer objects and files.

   Linux's etnaviv BOs (etnaviv_gem.c) are shmem pages, mapped into the
   GPU's address space when a submit first uses them. Here the platform
   keeps one memory area for all of them, and a BO is a run of pages in
   it: the same run is its range of the GPU's address space (GPU address
   = &80000000 + its offset in the area), and programs reach it at the
   same offset from the area's start, so no mapping is made per BO.

   Pages are claimed one by one from RISC OS and need not be contiguous:
   the GPU's MMU joins them up. Like Linux's shmem BOs they start zeroed.

   Every BO is mapped for the CPU without caching (write-combined, what
   Linux gives ETNA_BO_WC), whatever cache mode is asked: see
   docs/INTERFACE.md.

   A file is what Linux calls an open DRM file: its own BO handles.

   SPDX-License-Identifier: GPL-2.0-only
   Copyright (C) 2015-2018 Etnaviv Project (the Linux driver this follows)
   Copyright (c) 2026 Andrew Youll */
#include "etna.h"

static void
mark (struct etna_dev *gpu, uint32_t first, uint32_t n, int used)
{
  for (uint32_t p = first; p < first + n; p++)
    if (used)
      gpu->page_map[p >> 5] |= 1u << (p & 31);
    else
      gpu->page_map[p >> 5] &= ~(1u << (p & 31));
}

static int
bit (const uint32_t *map, uint32_t p)
{
  return (map[p >> 5] >> (p & 31)) & 1;
}

static void
set_bits (uint32_t *map, uint32_t first, uint32_t n, int on)
{
  for (uint32_t p = first; p < first + n; p++)
    if (on)
      map[p >> 5] |= 1u << (p & 31);
    else
      map[p >> 5] &= ~(1u << (p & 31));
}

/* (0.15) avoid: kept pages count as taken, so a new place leaves them
   for BOs that can use them */
static uint32_t
taken_word (struct etna_dev *gpu, uint32_t w, int avoid)
{
  return gpu->page_map[w] | (avoid ? gpu->page_backed[w] : 0);
}

/* first fit; whole free or full words are skipped 32 pages at a time */
static int
find_pages (struct etna_dev *gpu, uint32_t n, uint32_t *first, int avoid)
{
  uint32_t run = 0, start = 0;
  for (uint32_t p = 0; p < gpu->area_pages;)
    {
      if ((p & 31) == 0 && p + 32 <= gpu->area_pages)
	{
	  uint32_t w = taken_word (gpu, p >> 5, avoid);
	  if (w == 0)
	    {
	      if (!run)
		start = p;
	      run += 32;
	      p += 32;
	      if (run >= n)
		break;
	      continue;
	    }
	  if (w == ~0u)
	    {
	      run = 0;
	      p += 32;
	      continue;
	    }
	}
      if ((taken_word (gpu, p >> 5, avoid) >> (p & 31)) & 1)
	run = 0;
      else
	{
	  if (!run)
	    start = p;
	  if (++run >= n)
	    break;
	}
      p++;
    }
  if (run < n)
    return 0;
  *first = start;
  return 1;
}

/* ---- (0.15) the page pool (V3DRender 0.25-0.51, VC4Render 0.04-0.06) ----
   Claiming a BO's pages from RISC OS (OS_DynamicArea 21 and 22, a page
   at a time) is the slow part of making one, and all of it lands on the
   program's frames (V3DRender: 60-115 us a page on a Pi 4; Strada's
   first page load spent 3 s in it). So a freed BO's pages stay claimed
   and mapped where they are: up to the "keep" setting between programs;
   for each running program up to the most its BOs have held (or its
   RESERVE); and more are claimed ahead, a chunk at a time, while no
   program is calling, once one has used the GPU ("ahead", and what
   programs' RESERVEs ask for). */

/* pages of word w that are kept (claimed, not in use) and of this kind */
static uint32_t
pooled_word (struct etna_dev *gpu, uint32_t w, int cached)
{
  uint32_t c = gpu->page_backed_cached[w];
  return gpu->page_backed[w] & ~gpu->page_map[w] & (cached ? c : ~c);
}

/* first fit of n kept pages of the kind */
static int
find_pooled (struct etna_dev *gpu, uint32_t n, int cached, uint32_t *first)
{
  uint32_t start = 0, run = 0;
  for (uint32_t p = 0; p < gpu->area_pages;)
    {
      uint32_t w = pooled_word (gpu, p >> 5, cached);
      if ((p & 31) == 0 && p + 32 <= gpu->area_pages && (w == 0 || w == ~0u))
	{
	  if (w == 0)
	    run = 0;
	  else
	    {
	      if (!run)
		start = p;
	      run += 32;
	    }
	  p += 32;
	}
      else
	{
	  if ((w >> (p & 31)) & 1)
	    {
	      if (!run)
		start = p;
	      run++;
	    }
	  else
	    run = 0;
	  p++;
	}
      if (run >= n)
	{
	  *first = start;
	  return 1;
	}
    }
  return 0;
}

/* kept pages first..first+n-1 back to RISC OS (a cached mapping's lines
   were cleaned when its BO was freed) */
static void
unpool (struct etna_dev *gpu, uint32_t first, uint32_t n)
{
  plat_pages_release (gpu, first, n);
  set_bits (gpu->page_backed, first, n, 0);
  set_bits (gpu->page_backed_cached, first, n, 0);
  gpu->pool_pages -= n;
  gpu->stats.pages_released += n;
}

void
etna_pool_trim (struct etna_dev *gpu, uint32_t keep)
{
  if (!gpu->page_backed || gpu->pool_pages <= keep)
    return;
  for (uint32_t p = 0; p < gpu->area_pages && gpu->pool_pages > keep;)
    {
      uint32_t w = gpu->page_backed[p >> 5] & ~gpu->page_map[p >> 5];
      if ((p & 31) == 0 && w == 0)
	{
	  p += 32;
	  continue;
	}
      if (!((w >> (p & 31)) & 1))
	{
	  p++;
	  continue;
	}
      uint32_t n = 1;
      int c = bit (gpu->page_backed_cached, p);
      while (p + n < gpu->area_pages && gpu->pool_pages - n > keep
	     && bit (gpu->page_backed, p + n) && !bit (gpu->page_map, p + n)
	     && bit (gpu->page_backed_cached, p + n) == c)
	n++;
      unpool (gpu, p, n);
      p += n;
    }
}

/* pages wanted claimed ahead: what programs have said they will make
   (RESERVE) less what their BOs hold, or the "ahead" setting once a
   program has used the GPU, whichever is more; no more than half the
   area */
uint32_t
etna_ahead_target (struct etna_dev *gpu)
{
  uint32_t asked = 0;
  for (int f = 0; f < ETNA_MAX_FILES; f++)
    {
      const struct etna_file *fl = &gpu->files[f];
      if (fl->used && !fl->keep_only && fl->reserve > fl->pages)
	asked += fl->reserve - fl->pages;
    }
  uint32_t own = gpu->program_seen ? gpu->pool_reserve : 0;
  uint32_t want = asked > own ? asked : own;
  return want < gpu->area_pages / 2 ? want : gpu->area_pages / 2;
}

/* pages to keep when BOs are freed: the "keep" setting; what is wanted
   ahead; and for each running program, what it has freed below its own
   peak or its RESERVE (David Sharp's Doom 3 made its BOs in bursts on
   entering each area, and by the next burst a pool had gone back to
   RISC OS), no more than keep_cap */
uint32_t
etna_pool_keep (struct etna_dev *gpu)
{
  uint32_t want = etna_ahead_target (gpu), peaks = 0;
  uint32_t cap = gpu->keep_cap;		/* (0: none kept for peaks) */
  for (int f = 0; f < ETNA_MAX_FILES; f++)
    {
      const struct etna_file *fl = &gpu->files[f];
      uint32_t most = fl->reserve > fl->peak ? fl->reserve : fl->peak;
      if (fl->used && most > fl->pages)
	peaks += most - fl->pages;
    }
  if (peaks > cap)
    peaks = cap;
  if (want < peaks)
    want = peaks;
  return want > gpu->pool_max ? want : gpu->pool_max;
}

/* Pages first..first+n-1 (none in use) claimed and mapped as `cached`
   says: kept pages of that kind stay, kept pages of the other kind go
   back first (their mapping differs), the rest are claimed. Pages it
   claims before a failure stay kept. */
static int
back_pages (struct etna_dev *gpu, uint32_t first, uint32_t n, int cached)
{
  uint32_t end = first + n;
  for (uint32_t p = first; p < end;)
    {
      int b = bit (gpu->page_backed, p);
      if (b && bit (gpu->page_backed_cached, p) == (cached != 0))
	{
	  p++;
	  continue;
	}
      uint32_t k = 1;
      while (p + k < end && bit (gpu->page_backed, p + k) == b
	     && (!b || bit (gpu->page_backed_cached, p + k) != (cached != 0)))
	k++;
      if (b)
	unpool (gpu, p, k);
      if (plat_pages_claim (gpu, p, k, cached))
	return -1;
      set_bits (gpu->page_backed, p, k, 1);
      set_bits (gpu->page_backed_cached, p, k, cached);
      gpu->pool_pages += k;		/* (taken out of the pool by the caller) */
      gpu->stats.pages_claimed += k;
      p += k;
    }
  return 0;
}

int
etna_pool_ahead_due (struct etna_dev *gpu)
{
  uint32_t now = plat_time_cs ();
  return gpu->page_map && gpu->pool_pages < etna_ahead_target (gpu)
    && now - gpu->last_call_cs >= ETNA_AHEAD_IDLE_CS && (int32_t) (now - gpu->ahead_retry_cs) >= 0;
}

/* a chunk claimed ahead, uncached (most BOs are), clear of kept pages;
   after a failure, not again for a second. Not with interrupts off. */
void
etna_pool_ahead (struct etna_dev *gpu)
{
  if (!etna_pool_ahead_due (gpu))
    return;
  uint32_t k = etna_ahead_target (gpu) - gpu->pool_pages, first;
  if (k > ETNA_AHEAD_CHUNK)
    k = ETNA_AHEAD_CHUNK;
  if (!find_pages (gpu, k, &first, 1) || back_pages (gpu, first, k, 0))
    {
      gpu->ahead_retry_cs = plat_time_cs () + 100;
      gpu->stats.ahead_fails++;
      return;
    }
  gpu->stats.pages_ahead += k;
}

int
etna_reserve (struct etna_dev *gpu, int f, uint64_t bytes, uint32_t flags, uint32_t *ready_kb)
{
  if (!etna_file_valid (gpu, f) || (flags & ~(ETNA_RESERVE_NOW | ETNA_RESERVE_KEEP_ONLY)))
    return -ETNA_EINVAL;
  uint64_t pages = (bytes + ETNA_PAGE - 1) / ETNA_PAGE;
  struct etna_file *fl = &gpu->files[f];
  fl->reserve = pages > 0xFFFFFFu ? 0xFFFFFFu : (uint32_t) pages;
  fl->keep_only = !!(flags & ETNA_RESERVE_KEEP_ONLY);
  gpu->stats.reserves++;
  if ((flags & ETNA_RESERVE_NOW) && !fl->keep_only)
    {
      /* claimed now, a chunk at a time, until there or RISC OS says no */
      while (gpu->pool_pages < etna_ahead_target (gpu))
	{
	  uint32_t before = gpu->pool_pages;
	  gpu->ahead_retry_cs = gpu->last_call_cs = plat_time_cs () - ETNA_AHEAD_IDLE_CS;
	  etna_pool_ahead (gpu);
	  if (gpu->pool_pages == before)
	    break;
	}
      gpu->last_call_cs = plat_time_cs ();
    }
  else
    etna_pool_trim (gpu, etna_pool_keep (gpu));	/* (a withdrawal) */
  *ready_kb = gpu->pool_pages * (ETNA_PAGE / 1024);
  return 0;
}

uint32_t
etna_bo_iova (struct etna_dev *gpu, int bo)
{
  return GPU_MEM_START + gpu->bos[bo].first * ETNA_PAGE;
}

void *
etna_bo_cpu (struct etna_dev *gpu, int bo)
{
  if (gpu->bos[bo].imported)		/* (0.15) the program's own address */
    return (void *) gpu->bos[bo].cpu;
  return gpu->area + (size_t) gpu->bos[bo].first * ETNA_PAGE;
}

/* A new BO with one reference. 0 or -errno. (0.15) Where kept pages of
   its kind are, if there are enough together; else clear of the kept
   pages; else anywhere free. */
int
etna_bo_create (struct etna_dev *gpu, uint32_t bytes, uint32_t flags, int *bo_out)
{
  if (bytes == 0 || bytes > gpu->area_pages * ETNA_PAGE)
    {
      gpu->stats.refused_addresses += bytes != 0;
      return bytes ? -ETNA_ENOMEM : -ETNA_EINVAL;
    }
  uint32_t n = (bytes + ETNA_PAGE - 1) / ETNA_PAGE, first;
  int bo;
  for (bo = 1; bo < ETNA_MAX_BOS; bo++)
    if (!gpu->bos[bo].used)
      break;
  if (bo == ETNA_MAX_BOS)
    {
      gpu->stats.refused_slots++;
      return -ETNA_ENOMEM;
    }
  /* (0.09) ETNA_BO_CACHED is honoured when the platform can keep the
     caches right (Linux maps it cached and syncs it in CPU_PREP and
     CPU_FINI); otherwise, and for WC and UNCACHED, write-combined */
  int cached = (flags & ETNA_BO_CACHED) && plat_cache_ok ();
  int pooled = find_pooled (gpu, n, cached, &first);
  if (!pooled && !find_pages (gpu, n, &first, 1) && !find_pages (gpu, n, &first, 0))
    {
      gpu->stats.refused_addresses++;
      return -ETNA_ENOMEM;
    }
  if (back_pages (gpu, first, n, cached))
    {
      /* RISC OS had too little: the kept pages elsewhere go back, and
	 once more */
      etna_pool_trim (gpu, 0);
      if (!find_pages (gpu, n, &first, 0) || back_pages (gpu, first, n, cached))
	{
	  etna_pool_trim (gpu, etna_pool_keep (gpu));
	  gpu->stats.refused_memory++;
	  return -ETNA_ENOMEM;
	}
    }
  if (pooled)
    gpu->stats.bo_from_pool++;

  /* each page where the GPU's MMU can find it (Linux:
     etnaviv_iommu_map, a page at a time on version 1) */
  for (uint32_t i = 0; i < n; i++)
    {
      uint32_t pa = plat_page_pa (gpu, first + i);
      if (!pa)
	{
	  for (uint32_t j = 0; j < i; j++)
	    etnaviv_iommuv1_unmap (gpu, GPU_MEM_START + (first + j) * ETNA_PAGE);
	  etna_pool_trim (gpu, etna_pool_keep (gpu));
	  return -ETNA_ENOMEM;
	}
      etnaviv_iommuv1_map (gpu, GPU_MEM_START + (first + i) * ETNA_PAGE, pa);
    }
  /* (kept pages too: a BO starts zeroed, as Linux's) */
  memset (gpu->area + (size_t) first * ETNA_PAGE, 0, (size_t) n * ETNA_PAGE);
  if (cached)				/* the zeros to memory, for the GPU */
    plat_cache_clean_inval (gpu, gpu->area + (size_t) first * ETNA_PAGE, n * ETNA_PAGE);
  plat_barrier ();
  gpu->mmu_flush_seq++;

  mark (gpu, first, n, 1);
  gpu->pages_used += n;
  gpu->pool_pages -= n;
  struct etna_bo *b = &gpu->bos[bo];
  memset (b, 0, sizeof *b);
  b->used = 1;
  b->first = first;
  b->npages = n;
  b->refs = 1;
  b->flags = flags;
  b->cached = cached;
  b->file = -1;
  *bo_out = bo;
  return 0;
}

/* (0.40) n GPU addresses together for an import, page by page from the
   area's end. Imports took theirs from the area until 0.39, though they
   need none of RISC OS's: Strada's tabs filled its 256 MB with some 100
   MB of the machine's memory in it, and buffers were refused */
static int
find_import (struct etna_dev *gpu, uint32_t n, uint32_t *first)
{
  uint32_t run = 0;
  for (uint32_t p = 0; p < gpu->import_space; p++)
    {
      if (!(p & 31) && gpu->import_map[p >> 5] == ~0u)
	{
	  run = 0;
	  p += 31;
	  continue;
	}
      run = bit (gpu->import_map, p) ? 0 : run + 1;
      if (run >= n)
	{
	  *first = gpu->area_pages + p + 1 - n;
	  return 1;
	}
    }
  return 0;
}

/* (0.15) Linux's etnaviv_gem_new_userptr, and V3DRender's import (its
   0.11): the program's own memory, page-aligned, in the GPU's address
   space (0.40: addresses of its own, not the area's), and the GPU's MMU points them
   at the memory's physical pages, found now in the caller's context.
   Linux pins the pages; RISC OS has no pinning, but says before it
   moves any (etna_pages_unsafe). Cached unless the program says the CPU
   doesn't cache it: the CPU's writes are cleaned to memory now, and
   GEM_CPU_PREP and GEM_CPU_FINI keep it right after, as for a cached
   BO (both in the program's own requests, where its addresses are its
   own). */
int
etna_bo_import (struct etna_dev *gpu, uintptr_t cpu, uint32_t bytes, uint32_t flags, int *bo_out)
{
  if (bytes == 0 || (cpu & (ETNA_PAGE - 1)) || (bytes & (ETNA_PAGE - 1))
      || (flags & ~(ETNA_IMPORT_UNCACHED | ETNA_IMPORT_NO_CPU_WRITES | ETNA_IMPORT_NO_CPU_READS)))
    return -ETNA_EINVAL;
  uint32_t n = bytes / ETNA_PAGE, first;
  int bo;
  for (bo = 1; bo < ETNA_MAX_BOS; bo++)
    if (!gpu->bos[bo].used)
      break;
  if (bo == ETNA_MAX_BOS)
    {
      gpu->stats.refused_slots++;
      return -ETNA_ENOMEM;
    }
  if (!find_import (gpu, n, &first))
    {
      gpu->stats.refused_addresses++;
      return -ETNA_ENOMEM;
    }
  uint32_t *pa = plat_alloc (n * sizeof *pa);
  if (!pa)
    return -ETNA_ENOMEM;
  for (uint32_t i = 0; i < n; i++)
    if (!(pa[i] = plat_virt_pa (cpu + (uintptr_t) i * ETNA_PAGE)))
      {
	plat_free (pa);
	return -ETNA_EFAULT;
      }
  int cached = !(flags & ETNA_IMPORT_UNCACHED) && plat_cache_ok ();
  if (cached)				/* the CPU's writes to memory, for the GPU */
    plat_cache_clean_inval (gpu, (const void *) cpu, bytes);
  set_bits (gpu->import_map, first - gpu->area_pages, n, 1);
  gpu->import_pages += n;
  if (gpu->import_pages > gpu->stats.import_pages_most)
    gpu->stats.import_pages_most = gpu->import_pages;
  struct etna_bo *b = &gpu->bos[bo];
  memset (b, 0, sizeof *b);
  b->used = 1;
  b->first = first;
  b->npages = n;
  b->refs = 1;
  b->flags = cached ? ETNA_BO_CACHED : ETNA_BO_UNCACHED;
  b->cached = (uint8_t) cached;
  b->imported = 1;
  b->no_cpu_writes = !!(flags & ETNA_IMPORT_NO_CPU_WRITES);
  b->no_cpu_reads = !!(flags & ETNA_IMPORT_NO_CPU_READS);
  b->file = -1;
  b->cpu = cpu;
  b->pa = pa;
  for (uint32_t i = 0; i < n; i++)
    etnaviv_iommuv1_map (gpu, GPU_MEM_START + (first + i) * ETNA_PAGE, pa[i]);
  plat_barrier ();
  gpu->mmu_flush_seq++;
  gpu->stats.imports++;
  *bo_out = bo;
  return 0;
}

/* ---- (0.15) pages RISC OS moves (V3DRender 0.23, 0.60) ----
   RISC OS may move a physical page out from under any memory that isn't
   locked, copying it and remapping its logical address (to give a
   dynamic area the specific pages it asked for, as this driver's own
   claims do). An import is used by the GPU through its physical pages,
   so a moved page would leave the GPU writing the old one, which now
   belongs to someone else (V3DRender: the web browser's frames
   overwrote render control lists, 21 Nov 2026). RISC OS says before
   (Service_PagesUnsafe) and after (Service_PagesSafe), as for any DMA. */

/* (0.40) its pages among pa[] marked as moving (bit 0), for
   etna_pages_lost */
static int
bo_uses (struct etna_bo *b, const uint32_t *pa, uint32_t n)
{
  int hit = 0;
  for (uint32_t i = 0; i < b->npages; i++)
    for (uint32_t j = 0; j < n; j++)
      if (b->pa[i] && (b->pa[i] & ~1u) == pa[j])
	{
	  b->pa[i] |= 1;
	  hit = 1;
	}
  return hit;
}

int
etna_pages_unsafe (struct etna_dev *gpu, const uint32_t *pa, uint32_t n)
{
  int hit = 0;
  for (int bo = 1; bo < ETNA_MAX_BOS; bo++)
    if (gpu->bos[bo].used && gpu->bos[bo].imported && gpu->bos[bo].pa)
      hit |= bo_uses (&gpu->bos[bo], pa, n);
  if (!hit)
    return 0;
  if (gpu->hold)
    return 1;				/* (0.40: more of the same move; nothing has started since) */
  gpu->hold = 1;
  gpu->stats.page_moves++;
  /* the jobs on the GPU now finish; the interrupt is looked for here,
     since this may come with interrupts off (and RISC OS's clock then
     stands still: a count of looks bounds it, about a second) */
  for (uint32_t looks = 0; looks < 1000000; looks++)
    {
      unsigned s = plat_irq_off ();
      etna_poll (gpu);
      int busy = 0;
      for (struct etna_job *job = gpu->head; job; job = job->next)
	busy |= !job->done && job->event >= 0;
      busy |= etna_2d_poll (gpu);	/* (0.34) the 2D core too */
      plat_irq_restore (s);
      if (!busy)
	return 1;
      plat_udelay (1);
    }
  plat_log (gpu, "Pages moving while the GPU is still busy", 0);
  return 1;
}

void
etna_pages_moved (struct etna_dev *gpu, const uint32_t *old, const uint32_t *new_, uint32_t n)
{
  for (int bo = 1; bo < ETNA_MAX_BOS; bo++)
    {
      struct etna_bo *b = &gpu->bos[bo];
      if (!b->used || !b->imported || !b->pa)
	continue;
      int changed = 0;
      for (uint32_t i = 0; i < b->npages; i++)
	for (uint32_t j = 0; j < n; j++)
	  if (b->pa[i] && (b->pa[i] & ~1u) == old[j] && old[j] != new_[j])
	    {
	      b->pa[i] = new_[j];
	      etnaviv_iommuv1_map (gpu, GPU_MEM_START + (b->first + i) * ETNA_PAGE, new_[j]);
	      changed = 1;
	      gpu->stats.pages_moved++;
	      break;
	    }
      if (changed)
	{
	  plat_barrier ();
	  gpu->mmu_flush_seq++;		/* (the next job's flush: none runs till then) */
	}
    }
}

/* (0.40) The marks off. Lost: those pages may be anyone's now, so the
   GPU's MMU has the bad page in their place, for good */
static void
unmark_moving (struct etna_dev *gpu, int lost)
{
  for (int bo = 1; bo < ETNA_MAX_BOS; bo++)
    {
      struct etna_bo *b = &gpu->bos[bo];
      if (!b->used || !b->imported || !b->pa)
	continue;
      for (uint32_t i = 0; i < b->npages; i++)
	if (b->pa[i] & 1)
	  {
	    b->pa[i] = lost ? 0 : b->pa[i] & ~1u;
	    if (lost)
	      etnaviv_iommuv1_unmap (gpu, GPU_MEM_START + (b->first + i) * ETNA_PAGE);
	  }
    }
  if (lost)
    {
      plat_barrier ();
      gpu->mmu_flush_seq++;
    }
}

/* (0.40) RISC OS said pages were moving and never said they were safe
   (its copy aborted: Multicore saw it on the ARMX6, 28 Dec 2026), and
   the call that moved them has gone. Until now every job then waited
   for the next page move of any program to end */
void
etna_pages_lost (struct etna_dev *gpu)
{
  if (!gpu->hold)
    return;
  gpu->stats.moves_lost++;
  unmark_moving (gpu, 1);
  plat_log (gpu, "RISC OS never finished moving pages; the GPU goes on", 0);
  etna_pages_safe (gpu);
}

void
etna_pages_safe (struct etna_dev *gpu)
{
  if (!gpu->hold)
    return;
  unmark_moving (gpu, 0);
  gpu->hold = 0;
  unsigned s = plat_irq_off ();
  etna_pump (gpu);
  etna_2d_kick (gpu);			/* (0.34) */
  plat_irq_restore (s);
}

void
etna_bo_get (struct etna_dev *gpu, int bo)
{
  gpu->bos[bo].refs++;
}

/* The last reference gone: out of the GPU's page table (the next submit
   has the GPU flush its MMU: Linux's context->flush_seq) and the pages
   back to RISC OS. Not with interrupts off. */
void
etna_bo_put (struct etna_dev *gpu, int bo)
{
  struct etna_bo *b = &gpu->bos[bo];
  if (!b->used || --b->refs)
    return;
  for (uint32_t i = 0; i < b->npages; i++)
    etnaviv_iommuv1_unmap (gpu, GPU_MEM_START + (b->first + i) * ETNA_PAGE);
  plat_barrier ();
  gpu->mmu_flush_seq++;
  if (b->imported)
    {
      /* (0.15) the program's memory is its own again: only the GPU
	 addresses go */
      unsigned s = plat_irq_off ();
      uint32_t *pa = b->pa;
      b->pa = 0;
      plat_irq_restore (s);
      plat_free (pa);
      set_bits (gpu->import_map, b->first - gpu->area_pages, b->npages, 0);
      gpu->import_pages -= b->npages;
      b->used = 0;
      return;
    }
  if (b->cached)			/* no dirty lines left over for the pages' next use */
    plat_cache_clean_inval (gpu, etna_bo_cpu (gpu, bo), b->npages * ETNA_PAGE);
  /* (0.15) the pages stay claimed, kept, down to what's wanted kept */
  mark (gpu, b->first, b->npages, 0);
  gpu->pages_used -= b->npages;
  gpu->pool_pages += b->npages;
  b->used = 0;
  etna_pool_trim (gpu, etna_pool_keep (gpu));
}

int
etna_bo_init (struct etna_dev *gpu)
{
  gpu->page_map = plat_alloc ((gpu->area_pages + 31) / 32 * 4);
  gpu->page_backed = plat_alloc ((gpu->area_pages + 31) / 32 * 4);	/* (0.15) */
  gpu->page_backed_cached = plat_alloc ((gpu->area_pages + 31) / 32 * 4);
  gpu->scratch = plat_alloc (ETNA_MAX_STREAM);
  /* (0.40) the imports' addresses: after the area's, below the screen's */
  uint32_t room = (ETNA_SCREEN_IOVA - GPU_MEM_START) / ETNA_PAGE;
  room = gpu->area_pages < room ? room - gpu->area_pages : 0;
  gpu->import_space = (room < ETNA_IMPORT_SPACE / ETNA_PAGE ? room : ETNA_IMPORT_SPACE / ETNA_PAGE) & ~31u;
  gpu->import_pages = 0;
  gpu->import_map = plat_alloc (gpu->import_space / 32 * 4 + 4);
  return gpu->import_map && gpu->page_map && gpu->page_backed && gpu->page_backed_cached && gpu->scratch
    ? 0 : -ETNA_ENOMEM;
}

void
etna_bo_fini (struct etna_dev *gpu)
{
  for (int bo = 1; bo < ETNA_MAX_BOS; bo++)
    if (gpu->bos[bo].used)
      {
	gpu->bos[bo].refs = 1;
	etna_bo_put (gpu, bo);
      }
  /* (0.15) every kept page back to RISC OS */
  for (int f = 0; f < ETNA_MAX_FILES; f++)
    gpu->files[f].used = 0;
  uint32_t max = gpu->pool_max, ahead = gpu->pool_reserve;
  gpu->pool_max = gpu->pool_reserve = 0;
  gpu->program_seen = 0;
  if (gpu->page_backed)
    etna_pool_trim (gpu, 0);
  gpu->pool_max = max, gpu->pool_reserve = ahead;
  plat_free (gpu->page_map);
  plat_free (gpu->import_map);
  gpu->import_map = 0;
  plat_free (gpu->page_backed);
  plat_free (gpu->page_backed_cached);
  plat_free (gpu->scratch);
  gpu->page_map = gpu->page_backed = gpu->page_backed_cached = 0;
  gpu->scratch = 0;
}

/* ---- files ---- */

int
etna_file_valid (struct etna_dev *gpu, int file)
{
  return file >= 0 && file < ETNA_MAX_FILES && gpu->files[file].used;
}

int
etna_open (struct etna_dev *gpu, uint32_t owner)
{
  for (int f = 0; f < ETNA_MAX_FILES; f++)
    if (!gpu->files[f].used)
      {
	struct etna_file *file = &gpu->files[f];
	memset (file, 0, sizeof *file);
	file->handles = plat_alloc (ETNA_MAX_HANDLES * sizeof (uint16_t));
	if (!file->handles)
	  return -ETNA_ENOMEM;
	file->used = 1;
	file->owner = owner;
	gpu->in_upcall[f] = 0;		/* (0.34: a task killed in a wait left it up) */
	return f;
      }
  return -ETNA_ENOSPC;
}

/* The file's handles go; BOs that jobs still use last until those jobs
   are reaped. */
/* (0.15) an imported BO's memory goes back to the program when its
   handle closes: the GPU's last use of it has to have ended first
   (V3DRender 0.60: up to 2 s; then it's let go all the same). (0.40)
   Both cores' last uses: last_seq is only the newest, and the 3D core
   can end its work before older work of the 2D core's has */
void
etna_import_idle (struct etna_dev *gpu, int bo)
{
  struct etna_bo *b = &gpu->bos[bo];
  if (!b->imported)
    return;
  uint32_t t = plat_time_cs () + 200, waited = 0, seq;
  struct drm_etnaviv_timespec ts = { t / 100, (int64_t) (t % 100) * 10000000 };
  if (b->last_seq && !etna_fence_done (gpu, b->last_seq))
    {
      waited = 1;
      etna_wait_fence (gpu, b->last_seq, &ts);
    }
  if ((seq = etna_2d_bo_pending (gpu, bo)))
    {
      waited = 1;
      etna_wait_fence (gpu, seq, &ts);
    }
  gpu->stats.import_waits += waited;
}

void
etna_close (struct etna_dev *gpu, int f)
{
  if (!etna_file_valid (gpu, f))
    return;
  struct etna_file *file = &gpu->files[f];
  /* (0.15) its published table zeroed */
  if (gpu->pub && file->pub_on)
    memset ((uint8_t *) gpu->pub + ETNA_PUB_HEADER + (uint32_t) f * ETNA_PUB_FILE, 0, ETNA_PUB_FILE);
  file->pub_on = 0;
  /* (0.15) any of its waits parked in OS_UpCall 6 come back */
  unsigned s = plat_irq_off ();
  etna_sleep_wake (gpu, f);
  plat_irq_restore (s);
  for (int h = 0; h < ETNA_MAX_HANDLES; h++)
    if (file->handles[h])
      {
	/* (0.15) the program's memory: the GPU's last use ends first */
	etna_import_idle (gpu, file->handles[h]);
	etna_bo_put (gpu, file->handles[h]);
      }
  plat_free (file->handles);
  file->handles = 0;
  file->used = 0;
  file->reserve = file->peak = 0;
  file->keep_only = 0;
  etna_pool_trim (gpu, etna_pool_keep (gpu));	/* (0.15) what it alone wanted kept goes back */
}

/* handle (from 1) -> BO, or 0 */
int
etna_lookup_bo (struct etna_dev *gpu, int file, uint32_t handle)
{
  if (handle == 0 || handle > ETNA_MAX_HANDLES)
    return 0;
  return gpu->files[file].handles[handle - 1];
}
