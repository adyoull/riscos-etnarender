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

static int
page_used (struct etna_dev *gpu, uint32_t p)
{
  return (gpu->page_map[p >> 5] >> (p & 31)) & 1;
}

static void
mark (struct etna_dev *gpu, uint32_t first, uint32_t n, int used)
{
  for (uint32_t p = first; p < first + n; p++)
    if (used)
      gpu->page_map[p >> 5] |= 1u << (p & 31);
    else
      gpu->page_map[p >> 5] &= ~(1u << (p & 31));
}

/* first fit; whole free or full words are skipped 32 pages at a time */
static int
find_pages (struct etna_dev *gpu, uint32_t n, uint32_t *first)
{
  uint32_t run = 0, start = 0;
  for (uint32_t p = 0; p < gpu->area_pages;)
    {
      if ((p & 31) == 0 && p + 32 <= gpu->area_pages)
	{
	  uint32_t w = gpu->page_map[p >> 5];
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
      if (page_used (gpu, p))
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

uint32_t
etna_bo_iova (struct etna_dev *gpu, int bo)
{
  return GPU_MEM_START + gpu->bos[bo].first * ETNA_PAGE;
}

void *
etna_bo_cpu (struct etna_dev *gpu, int bo)
{
  return gpu->area + (size_t) gpu->bos[bo].first * ETNA_PAGE;
}

/* A new BO with one reference. 0 or -errno. */
int
etna_bo_create (struct etna_dev *gpu, uint32_t bytes, uint32_t flags, int *bo_out)
{
  if (bytes == 0 || bytes > gpu->area_pages * ETNA_PAGE)
    return bytes ? -ETNA_ENOMEM : -ETNA_EINVAL;
  uint32_t n = (bytes + ETNA_PAGE - 1) / ETNA_PAGE, first;
  int bo;
  for (bo = 1; bo < ETNA_MAX_BOS; bo++)
    if (!gpu->bos[bo].used)
      break;
  if (bo == ETNA_MAX_BOS || !find_pages (gpu, n, &first))
    return -ETNA_ENOMEM;
  /* (0.09) ETNA_BO_CACHED is honoured when the platform can keep the
     caches right (Linux maps it cached and syncs it in CPU_PREP and
     CPU_FINI); otherwise, and for WC and UNCACHED, write-combined */
  int cached = (flags & ETNA_BO_CACHED) && plat_cache_ok ();
  if (plat_pages_claim (gpu, first, n, cached))
    return -ETNA_ENOMEM;

  /* each page where the GPU's MMU can find it (Linux:
     etnaviv_iommu_map, a page at a time on version 1) */
  for (uint32_t i = 0; i < n; i++)
    {
      uint32_t pa = plat_page_pa (gpu, first + i);
      if (!pa)
	{
	  for (uint32_t j = 0; j < i; j++)
	    etnaviv_iommuv1_unmap (gpu, GPU_MEM_START + (first + j) * ETNA_PAGE);
	  plat_pages_release (gpu, first, n);
	  return -ETNA_ENOMEM;
	}
      etnaviv_iommuv1_map (gpu, GPU_MEM_START + (first + i) * ETNA_PAGE, pa);
    }
  memset (gpu->area + (size_t) first * ETNA_PAGE, 0, (size_t) n * ETNA_PAGE);
  if (cached)				/* the zeros to memory, for the GPU */
    plat_cache_clean_inval (gpu, gpu->area + (size_t) first * ETNA_PAGE, n * ETNA_PAGE);
  plat_barrier ();
  gpu->mmu_flush_seq++;

  mark (gpu, first, n, 1);
  gpu->pages_used += n;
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
  if (b->cached)			/* no dirty lines left over for the pages' next use */
    plat_cache_clean_inval (gpu, etna_bo_cpu (gpu, bo), b->npages * ETNA_PAGE);
  plat_pages_release (gpu, b->first, b->npages);
  mark (gpu, b->first, b->npages, 0);
  gpu->pages_used -= b->npages;
  b->used = 0;
}

int
etna_bo_init (struct etna_dev *gpu)
{
  gpu->page_map = plat_alloc ((gpu->area_pages + 31) / 32 * 4);
  gpu->scratch = plat_alloc (ETNA_MAX_STREAM);
  return gpu->page_map && gpu->scratch ? 0 : -ETNA_ENOMEM;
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
  plat_free (gpu->page_map);
  plat_free (gpu->scratch);
  gpu->page_map = 0;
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
	return f;
      }
  return -ETNA_ENOSPC;
}

/* The file's handles go; BOs that jobs still use last until those jobs
   are reaped. */
void
etna_close (struct etna_dev *gpu, int f)
{
  if (!etna_file_valid (gpu, f))
    return;
  struct etna_file *file = &gpu->files[f];
  for (int h = 0; h < ETNA_MAX_HANDLES; h++)
    if (file->handles[h])
      etna_bo_put (gpu, file->handles[h]);
  plat_free (file->handles);
  file->handles = 0;
  file->used = 0;
}

/* handle (from 1) -> BO, or 0 */
int
etna_lookup_bo (struct etna_dev *gpu, int file, uint32_t handle)
{
  if (handle == 0 || handle > ETNA_MAX_HANDLES)
    return 0;
  return gpu->files[file].handles[handle - 1];
}
