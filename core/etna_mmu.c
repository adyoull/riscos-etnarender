/* etna_mmu.c: the GPU's MMU (version 1) and the command memory.

   After Linux's etnaviv_iommu.c (MMU version 1), etnaviv_mmu.c and
   etnaviv_cmdbuf.c.

   MMU version 1 (GC880, GC2000 and the other cores of their time): GPU
   addresses below &80000000 are the "linear window": physical address =
   GPU address + the memory base register. Addresses from &80000000 go
   through one flat table of 524,288 32-bit entries (2 MB, physically
   contiguous), each the physical address of a 4 KB page. The table
   can't be swapped while the GPU runs, so Linux gives every program the
   same one, and so does this.

   Linux maps a BO into the table when a submit first uses it. Here a
   BO's place in the table is fixed by its place in the BO area (GPU
   address = &80000000 + its offset there), and its entries are written
   when it is made and pointed back at the "bad page" when it is freed.
   Linux also lets a physically contiguous BO be reached through the
   linear window instead (unless ETNA_BO_FORCE_MMU is asked); that isn't
   done here: every BO goes through the table.

   The command memory (256 KB, physically contiguous, Linux's "cmdbuf
   suballoc") holds the ring and a copy of each submitted stream. MMU
   version 1 reaches it only through the linear window.

   Not supported: MMU version 2 (i.MX8M's GC7000 and later cores).

   SPDX-License-Identifier: GPL-2.0-only
   Copyright (C) 2014-2018 Etnaviv Project
   Copyright (c) 2026 Andrew Youll */
#include "etna.h"

/* Linux's etnaviv_iommu_global_init and etnaviv_iommuv1_context_alloc */
int
etnaviv_iommu_global_init (struct etna_dev *gpu)
{
  if (gpu->identity.minor_features1 & chipMinorFeatures1_MMU_VERSION)
    {
      plat_log (gpu, "MMU version 2 isn't supported", gpu->identity.minor_features1);
      return -ETNA_EOPNOTSUPP;
    }

  for (u32 i = 0; i < SZ_4K / sizeof (u32); i++)
    gpu->bad_page[i] = 0xdead55aa;
  for (u32 i = 0; i < PT_ENTRIES; i++)
    gpu->pt[i] = gpu->bad_page_pa;
  plat_barrier ();
  gpu->memory_base = 0;
  gpu->mmu_flush_seq = 0;
  gpu->mmu_restored = 0;
  return 0;
}

/* Linux's etnaviv_iommuv1_map: one 4 KB page */
void
etnaviv_iommuv1_map (struct etna_dev *gpu, u32 iova, u32 paddr)
{
  unsigned int index = (iova - GPU_MEM_START) / SZ_4K;

  gpu->pt[index] = paddr;
}

void
etnaviv_iommuv1_unmap (struct etna_dev *gpu, u32 iova)
{
  unsigned int index = (iova - GPU_MEM_START) / SZ_4K;

  gpu->pt[index] = gpu->bad_page_pa;
}

/* Linux's etnaviv_iommuv1_restore */
void
etnaviv_iommuv1_restore (struct etna_dev *gpu)
{
  u32 pgtable;

  gpu->mmu_restored = 1;	/* Linux: gpu->mmu_context = context */

  /* set base addresses */
  gpu_write (gpu, VIVS_MC_MEMORY_BASE_ADDR_RA, gpu->memory_base);
  gpu_write (gpu, VIVS_MC_MEMORY_BASE_ADDR_FE, gpu->memory_base);
  gpu_write (gpu, VIVS_MC_MEMORY_BASE_ADDR_TX, gpu->memory_base);
  gpu_write (gpu, VIVS_MC_MEMORY_BASE_ADDR_PEZ, gpu->memory_base);
  gpu_write (gpu, VIVS_MC_MEMORY_BASE_ADDR_PE, gpu->memory_base);

  /* set page table address in MC */
  pgtable = gpu->pt_pa;
  gpu_write (gpu, VIVS_MC_MMU_FE_PAGE_TABLE, pgtable);
  gpu_write (gpu, VIVS_MC_MMU_TX_PAGE_TABLE, pgtable);
  gpu_write (gpu, VIVS_MC_MMU_PE_PAGE_TABLE, pgtable);
  gpu_write (gpu, VIVS_MC_MMU_PEZ_PAGE_TABLE, pgtable);
  gpu_write (gpu, VIVS_MC_MMU_RA_PAGE_TABLE, pgtable);
}

/* ---- the command memory (Linux's etnaviv_cmdbuf.c) ---- */

/* Linux's etnaviv_cmdbuf_get_va: for MMU version 1 the mapping's iova is
   the physical address less the memory base
   (etnaviv_iommu_get_suballoc_va) */
u32
etnaviv_cmdbuf_get_va (struct etna_dev *gpu, struct etnaviv_cmdbuf *buf)
{
  return gpu->cmdbuf_iova + buf->suballoc_offset;
}

u32
etnaviv_cmdbuf_get_pa (struct etna_dev *gpu, struct etnaviv_cmdbuf *buf)
{
  return gpu->cmd_pa + buf->suballoc_offset;
}

/* Linux's order_base_2 (ALIGN (size, GRANULE) / GRANULE) */
static unsigned
granule_order (u32 size)
{
  u32 n = ALIGN (size, SUBALLOC_GRANULE) / SUBALLOC_GRANULE;
  unsigned order = 0;
  while ((1u << order) < n)
    order++;
  return order;
}

static int
granules_free (struct etna_dev *gpu, unsigned at, unsigned n)
{
  for (unsigned g = at; g < at + n; g++)
    if (gpu->granule_map[g >> 5] & (1u << (g & 31)))
      return 0;
  return 1;
}

/* Linux's etnaviv_cmdbuf_init: a power-of-two run of 4 KB granules, at a
   multiple of its size (bitmap_find_free_region). Linux waits here (10 s)
   when there is none; the caller does that (etna_submit), since waiting
   means running the service routine. -ENOSPC: none free now. */
int
etnaviv_cmdbuf_init (struct etna_dev *gpu, struct etnaviv_cmdbuf *cmdbuf, u32 size)
{
  unsigned order = granule_order (size), n = 1u << order;

  unsigned granules = gpu->cmd_bytes / SUBALLOC_GRANULE;	/* (0.17) */
  if (n > granules)
    return -ETNA_EINVAL;
  for (unsigned at = 0; at + n <= granules; at += n)
    if (granules_free (gpu, at, n))
      {
	for (unsigned g = at; g < at + n; g++)
	  gpu->granule_map[g >> 5] |= 1u << (g & 31);
	cmdbuf->size = size;
	cmdbuf->user_size = 0;
	cmdbuf->suballoc_offset = at * SUBALLOC_GRANULE;
	cmdbuf->vaddr = gpu->cmd + cmdbuf->suballoc_offset / 4;
	cmdbuf->allocated = 1;
	return 0;
      }
  return -ETNA_ENOSPC;
}

/* Linux's etnaviv_cmdbuf_free */
void
etnaviv_cmdbuf_free (struct etna_dev *gpu, struct etnaviv_cmdbuf *cmdbuf)
{
  if (!cmdbuf->allocated)
    return;
  unsigned n = 1u << granule_order (cmdbuf->size);
  unsigned at = cmdbuf->suballoc_offset / SUBALLOC_GRANULE;
  for (unsigned g = at; g < at + n; g++)
    gpu->granule_map[g >> 5] &= ~(1u << (g & 31));
  cmdbuf->allocated = 0;
}
