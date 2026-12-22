/* etna_ioctl.c: the requests, as Linux's etnaviv driver takes them
   (etnaviv_drv.c's ioctls and etnaviv_gem.c), and the core's start and
   stop.

   SPDX-License-Identifier: GPL-2.0-only
   Copyright (C) 2015-2018 Etnaviv Project (the Linux driver this follows)
   Copyright (c) 2026 Andrew Youll */
#include "etna.h"

/* what Linux's driver says it is (etnaviv_drm_driver): Mesa looks the
   GPU up in its own table when the version is 1.4 or later */
#define DRIVER_NAME "etnaviv"
#define DRIVER_DESC "etnaviv DRM"
#define DRIVER_DATE "0"
#define DRIVER_MAJOR 1
#define DRIVER_MINOR 4

static int
get_param (struct etna_dev *gpu, struct drm_etnaviv_param *args)
{
  if (args->pipe >= ETNA_MAX_PIPES)
    return -ETNA_EINVAL;
  if (args->pipe != 0)
    return -ETNA_ENXIO;
  return etnaviv_gpu_get_param (gpu, args->param, &args->value);
}

static int
gem_new (struct etna_dev *gpu, int f, struct drm_etnaviv_gem_new *args)
{
  if (args->flags & ~(u32) (ETNA_BO_CACHED | ETNA_BO_WC | ETNA_BO_UNCACHED | ETNA_BO_FORCE_MMU))
    return -ETNA_EINVAL;
  if (args->size > 0x7FFFFFFFu)
    return -ETNA_ENOMEM;
  struct etna_file *file = &gpu->files[f];
  int h;
  for (h = 0; h < ETNA_MAX_HANDLES; h++)
    if (!file->handles[h])
      break;
  if (h == ETNA_MAX_HANDLES)
    return -ETNA_ENOMEM;
  int bo, ret = etna_bo_create (gpu, (uint32_t) args->size, args->flags, &bo);
  if (ret)
    return ret;
  gpu->bos[bo].file = (int16_t) f;
  file->pages += gpu->bos[bo].npages;
  if (file->pages > file->peak)		/* (0.15) */
    file->peak = file->pages;
  file->handles[h] = (uint16_t) bo;
  args->handle = (uint32_t) h + 1;
  gpu->bos[bo].handle = (uint32_t) h + 1;	/* (0.15) */
  etna_pub_bo (gpu, bo);
  return 0;
}

/* Linux gives the offset to mmap the device at. Here it is the BO's
   address: libdrm's layer returns it from mmap. */
static int
gem_info (struct etna_dev *gpu, int f, struct drm_etnaviv_gem_info *args)
{
  if (args->pad)
    return -ETNA_EINVAL;
  int bo = etna_lookup_bo (gpu, f, args->handle);
  if (!bo)
    return -ETNA_ENOENT;
  args->offset = (uintptr_t) etna_bo_cpu (gpu, bo);
  return 0;
}

/* Linux's etnaviv_gem_cpu_prep: before the CPU writes a buffer, every
   job using it must be done; before it reads, every job that writes
   it. */
static int
gem_cpu_prep (struct etna_dev *gpu, int f, struct drm_etnaviv_gem_cpu_prep *args)
{
  if (args->op & ~(u32) (ETNA_PREP_READ | ETNA_PREP_WRITE | ETNA_PREP_NOSYNC))
    return -ETNA_EINVAL;
  int bo = etna_lookup_bo (gpu, f, args->handle);
  if (!bo)
    return -ETNA_ENOENT;
  struct etna_bo *b = &gpu->bos[bo];
  uint32_t seq = (args->op & ETNA_PREP_WRITE) ? b->last_seq : b->last_write_seq;
  int r = seq ? etna_wait_fence_file (gpu, f, seq, (args->op & ETNA_PREP_NOSYNC) ? 0 : &args->timeout) : 0;
  if (r == 0)
    b->cpu_prep_op = args->op;
  /* (0.09) a cached BO: Linux's dma_sync_sgtable_for_cpu. Only once
     the GPU is done with it, and only when the GPU may have written it
     since the CPU last looked (else the CPU's copy is still right) */
  if (r == 0 && b->cached && b->cpu_stale_seq != b->last_write_seq && !b->no_cpu_reads)
    {
      plat_cache_clean_inval (gpu, etna_bo_cpu (gpu, bo), b->npages * ETNA_PAGE);
      b->cpu_stale_seq = b->last_write_seq;
      gpu->stats.cache_preps++;
    }
  return r;
}

static int
gem_cpu_fini (struct etna_dev *gpu, int f, struct drm_etnaviv_gem_cpu_fini *args)
{
  if (args->flags)
    return -ETNA_EINVAL;
  int bo = etna_lookup_bo (gpu, f, args->handle);
  if (!bo)
    return -ETNA_ENOENT;
  /* (0.09) a cached BO: Linux's dma_sync_sgtable_for_device, the CPU's
     writes to memory before the GPU reads them. (0.11) Not after a
     read-only CPU_PREP: the CPU wrote nothing, so no line is dirty, and
     the next CPU_PREP after a GPU write invalidates anyway (Linux
     invalidates here too, for DMA_FROM_DEVICE; on the ARMX6 that was a
     whole-cache clean of about 3 ms a frame for EGL's read-back) */
  if (gpu->bos[bo].cached && (!(gpu->bos[bo].cpu_prep_op & ETNA_PREP_WRITE) || gpu->bos[bo].no_cpu_writes))
    gpu->stats.cache_skips++;
  else if (gpu->bos[bo].cached)
    {
      plat_cache_clean_inval (gpu, etna_bo_cpu (gpu, bo), gpu->bos[bo].npages * ETNA_PAGE);
      gpu->stats.cache_finis++;
    }
  return 0;
}

static int
wait_fence (struct etna_dev *gpu, int f, struct drm_etnaviv_wait_fence *args)
{
  if (args->flags & ~(u32) ETNA_WAIT_NONBLOCK)
    return -ETNA_EINVAL;
  if (args->pipe >= ETNA_MAX_PIPES)
    return -ETNA_EINVAL;
  if (args->pipe != 0)
    return -ETNA_ENXIO;
  return etna_wait_fence_file (gpu, f, args->fence,
			       (args->flags & ETNA_WAIT_NONBLOCK) ? 0 : &args->timeout);
}

/* Linux's etnaviv_gem_wait_bo: until no job on the GPU uses the buffer */
static int
gem_wait (struct etna_dev *gpu, int f, struct drm_etnaviv_gem_wait *args)
{
  if (args->flags & ~(u32) ETNA_WAIT_NONBLOCK)
    return -ETNA_EINVAL;
  if (args->pipe >= ETNA_MAX_PIPES)
    return -ETNA_EINVAL;
  if (args->pipe != 0)
    return -ETNA_ENXIO;
  int bo = etna_lookup_bo (gpu, f, args->handle);
  if (!bo)
    return -ETNA_ENOENT;
  uint32_t seq = gpu->bos[bo].last_seq;
  if (!seq)
    return 0;
  return etna_wait_fence_file (gpu, f, seq, (args->flags & ETNA_WAIT_NONBLOCK) ? 0 : &args->timeout);
}

/* (0.15) a handle's published entry zeroed */
static void
pub_clear (struct etna_dev *gpu, int f, uint32_t handle)
{
  if (!gpu->pub || !gpu->files[f].pub_on || !handle || handle > ETNA_MAX_HANDLES)
    return;
  volatile uint32_t *e = (volatile uint32_t *) (gpu->pub + ETNA_PUB_HEADER
						 + (uint32_t) f * ETNA_PUB_FILE + (handle - 1) * 8);
  e[0] = 0;
  e[1] = 0;
}

/* (0.15) V3DRender's DRM_IOCTL_RISCOS_FENCES: the area made (or grown to
   take this file's table), this file's table filled, its place given */
static int
fences (struct etna_dev *gpu, int f, struct drm_riscos_fences *a)
{
  uint32_t need = ETNA_PUB_HEADER + ((uint32_t) f + 1) * ETNA_PUB_FILE;
  uint8_t *base = plat_pub_area (need);
  if (!base)
    return -ETNA_ENOMEM;
  unsigned s = plat_irq_off ();
  gpu->pub = base;
  etna_pub_done (gpu);
  plat_irq_restore (s);
  struct etna_file *file = &gpu->files[f];
  if (!file->pub_on)
    {
      memset (base + ETNA_PUB_HEADER + (uint32_t) f * ETNA_PUB_FILE, 0, ETNA_PUB_FILE);
      file->pub_on = 1;
      for (int h = 0; h < ETNA_MAX_HANDLES; h++)
	if (file->handles[h])
	  etna_pub_bo (gpu, file->handles[h]);
    }
  memset (a, 0, sizeof *a);
  a->base = (uintptr_t) base;
  a->done_offset = ETNA_PUB_DONE;
  a->bo_offset = ETNA_PUB_HEADER + (uint32_t) f * ETNA_PUB_FILE;
  a->bo_count = ETNA_MAX_HANDLES;
  a->bo_stride = 8;
  a->version = 1;
  return 0;
}

/* (0.15) an imported BO's memory goes back to the program when its
   handle closes: the GPU's last use of it has to have ended first
   (V3DRender 0.60: up to 2 s; then it's let go all the same) */
static void
import_idle (struct etna_dev *gpu, int bo)
{
  struct etna_bo *b = &gpu->bos[bo];
  if (!b->imported || !b->last_seq || etna_fence_done (gpu, b->last_seq))
    return;
  gpu->stats.import_waits++;
  uint32_t t = plat_time_cs () + 200;
  struct drm_etnaviv_timespec ts = { t / 100, (int64_t) (t % 100) * 10000000 };
  etna_wait_fence (gpu, b->last_seq, &ts);
}

/* (0.15) a BO made for the file a handle: 0 or -errno */
static int
give_handle (struct etna_dev *gpu, int f, int bo, uint32_t *handle)
{
  struct etna_file *file = &gpu->files[f];
  int h;
  for (h = 0; h < ETNA_MAX_HANDLES; h++)
    if (!file->handles[h])
      break;
  if (h == ETNA_MAX_HANDLES)
    return -ETNA_ENOMEM;
  gpu->bos[bo].file = (int16_t) f;
  file->handles[h] = (uint16_t) bo;
  gpu->bos[bo].handle = (uint32_t) h + 1;
  *handle = (uint32_t) h + 1;
  etna_pub_bo (gpu, bo);
  return 0;
}

/* (0.15) Linux's etnaviv_ioctl_gem_userptr: the program's own memory as
   a BO (etna_bo_import). READ and WRITE say how the GPU uses it, which
   changes nothing here. */
static int
gem_userptr (struct etna_dev *gpu, int f, struct drm_etnaviv_gem_userptr *args)
{
  const u32 riscos = ETNA_USERPTR_RISCOS_UNCACHED | ETNA_USERPTR_RISCOS_NO_CPU_WRITES
    | ETNA_USERPTR_RISCOS_NO_CPU_READS;
  if (args->flags & ~(u32) (ETNA_USERPTR_READ | ETNA_USERPTR_WRITE | riscos)
      || !(args->flags & (ETNA_USERPTR_READ | ETNA_USERPTR_WRITE)))
    return -ETNA_EINVAL;
  /* (0.27) RISC3D_Import's meanings (ETNA_IMPORT_* 1, 2, 4) */
  u32 imp = (args->flags & ETNA_USERPTR_RISCOS_UNCACHED ? ETNA_IMPORT_UNCACHED : 0)
    | (args->flags & ETNA_USERPTR_RISCOS_NO_CPU_WRITES ? ETNA_IMPORT_NO_CPU_WRITES : 0)
    | (args->flags & ETNA_USERPTR_RISCOS_NO_CPU_READS ? ETNA_IMPORT_NO_CPU_READS : 0);
  if ((args->user_ptr | args->user_size) & (ETNA_PAGE - 1)
      || (uintptr_t) args->user_ptr != args->user_ptr || (u32) args->user_size != args->user_size)
    return -ETNA_EINVAL;
  int bo, ret = etna_bo_import (gpu, (uintptr_t) args->user_ptr, (u32) args->user_size, imp, &bo);
  if (ret)
    return ret;
  ret = give_handle (gpu, f, bo, &args->handle);
  if (ret)
    etna_bo_put (gpu, bo);
  return ret;
}

int
etna_import_r3d (struct etna_dev *gpu, int f, uintptr_t cpu, uint32_t bytes, uint32_t flags,
		 uint32_t *handle, uint32_t *iova)
{
  if (!etna_file_valid (gpu, f))
    return -ETNA_EINVAL;
  int bo, ret = etna_bo_import (gpu, cpu, bytes, flags, &bo);
  if (ret)
    return ret;
  ret = give_handle (gpu, f, bo, handle);
  if (ret)
    {
      etna_bo_put (gpu, bo);
      return ret;
    }
  *iova = etna_bo_iova (gpu, bo);
  return 0;
}

static int
gem_close (struct etna_dev *gpu, int f, struct drm_gem_close *args)
{
  int bo = etna_lookup_bo (gpu, f, args->handle);
  if (!bo)
    return -ETNA_EINVAL;
  import_idle (gpu, bo);			/* (0.15) */
  gpu->files[f].handles[args->handle - 1] = 0;
  if (!gpu->bos[bo].imported)
    gpu->files[f].pages -= gpu->bos[bo].npages;
  pub_clear (gpu, f, args->handle);		/* (0.15) */
  gpu->bos[bo].handle = 0;
  etna_bo_put (gpu, bo);
  return 0;
}

static void
put_string (char *to, uint32_t *len, const char *s)
{
  uint32_t n = 0, room = *len;
  while (s[n])
    n++;
  for (uint32_t i = 0; to && i < room && i < n; i++)
    to[i] = s[i];
  *len = n;
}

static int
version (struct drm_version *v)
{
  v->version_major = DRIVER_MAJOR;
  v->version_minor = DRIVER_MINOR;
  v->version_patchlevel = 0;
  put_string (v->name, &v->name_len, DRIVER_NAME);
  put_string (v->date, &v->date_len, DRIVER_DATE);
  put_string (v->desc, &v->desc_len, DRIVER_DESC);
  return 0;
}

union etna_args
{
  struct drm_etnaviv_param param;
  struct drm_etnaviv_gem_new gem_new;
  struct drm_etnaviv_gem_info gem_info;
  struct drm_etnaviv_gem_cpu_prep cpu_prep;
  struct drm_etnaviv_gem_cpu_fini cpu_fini;
  struct drm_etnaviv_gem_submit submit;
  struct drm_etnaviv_wait_fence wait_fence;
  struct drm_etnaviv_gem_userptr userptr;
  struct drm_etnaviv_gem_wait gem_wait;
  struct drm_etnaviv_pm_domain pm_domain;
  struct drm_etnaviv_pm_signal pm_signal;
  struct drm_version version;
  struct drm_gem_close gem_close;
  struct drm_get_cap get_cap;
  struct drm_riscos_present present;
  struct drm_riscos_reserve reserve;	/* (0.15) */
  struct drm_riscos_fences fences;
  struct drm_riscos_etna_2d g2d;	/* (0.26) */
};

/* A request, as Linux's drm_ioctl takes it: the number carries the
   structure's size and direction. A shorter (older) structure is taken
   with the rest as zero; the extra of a longer one is ignored. Returns
   0 or a negated Linux errno. */
int
etna_ioctl (struct etna_dev *gpu, int f, uint32_t request, void *arg)
{
  uint32_t nr = _IOC_NR (request), type = _IOC_TYPE (request);
  uint32_t usize = _IOC_SIZE (request), dir = _IOC_DIR (request);

  if (!etna_file_valid (gpu, f))
    return -ETNA_EINVAL;
  if (usize && !arg)
    return -ETNA_EFAULT;
  etna_service (gpu);

  union etna_args a;
  if (usize > sizeof a)
    usize = sizeof a;
  memset (&a, 0, sizeof a);
  if ((dir & _IOC_WRITE) && usize)
    memcpy (&a, arg, usize);

  int ret = -ETNA_ENOTTY;
  if (type == DRM_IOCTL_BASE && nr >= DRM_COMMAND_BASE && nr < DRM_COMMAND_END)
    switch (nr - DRM_COMMAND_BASE)
      {
      case DRM_ETNAVIV_GET_PARAM: ret = get_param (gpu, &a.param); break;
      case DRM_ETNAVIV_GEM_NEW: ret = gem_new (gpu, f, &a.gem_new); break;
      case DRM_ETNAVIV_GEM_INFO: ret = gem_info (gpu, f, &a.gem_info); break;
      case DRM_ETNAVIV_GEM_CPU_PREP: ret = gem_cpu_prep (gpu, f, &a.cpu_prep); break;
      case DRM_ETNAVIV_GEM_CPU_FINI: ret = gem_cpu_fini (gpu, f, &a.cpu_fini); break;
      case DRM_ETNAVIV_GEM_SUBMIT: ret = etna_submit (gpu, f, &a.submit); break;
      case DRM_ETNAVIV_WAIT_FENCE: ret = wait_fence (gpu, f, &a.wait_fence); break;
      case DRM_ETNAVIV_GEM_WAIT: ret = gem_wait (gpu, f, &a.gem_wait); break;
      /* (0.15) memory the program already has, as a BO */
      case DRM_ETNAVIV_GEM_USERPTR: ret = gem_userptr (gpu, f, &a.userptr); break;
      /* the performance monitor: no domains (Linux answers EINVAL past
	 the last one, which ends Mesa's listing) */
      case DRM_ETNAVIV_PM_QUERY_DOM:
      case DRM_ETNAVIV_PM_QUERY_SIG: ret = -ETNA_EINVAL; break;
      default: ret = -ETNA_EINVAL; break;
      }
  else if (type == DRM_IOCTL_BASE)
    switch (nr)
      {
      case 0x00: ret = version (&a.version); break;
      case 0x09: ret = gem_close (gpu, f, &a.gem_close); break;
      case 0x0c: a.get_cap.value = 0; ret = 0; break;	/* no PRIME, no sync objects */
      }
  /* (0.06) V3DRender's present, its number and structure: 56 bytes, or
     the 48 before SCALE; written (with _IOC_READ too, out_sync comes
     back: see etna_present.c) */
  else if (type == DRM_RISCOS_IOCTL_BASE && nr == 0x04)
    ret = (dir & _IOC_WRITE) && (usize == 48 || usize == sizeof (struct drm_riscos_present))
      ? etna_present_ioctl (gpu, f, &a.present) : -ETNA_EINVAL;
  /* (0.15) V3DRender's RESERVE, its number and structure */
  else if (type == DRM_RISCOS_IOCTL_BASE && nr == 0x05)
    ret = dir == (_IOC_READ | _IOC_WRITE) && usize == sizeof (struct drm_riscos_reserve)
      ? etna_reserve (gpu, f, a.reserve.bytes, a.reserve.flags, &a.reserve.ready_kb) : -ETNA_EINVAL;
  /* (0.15) V3DRender's FENCES, its number and structure */
  else if (type == DRM_RISCOS_IOCTL_BASE && nr == 0x06)
    ret = dir == (_IOC_READ | _IOC_WRITE) && usize == sizeof (struct drm_riscos_fences)
      ? fences (gpu, f, &a.fences) : -ETNA_EINVAL;

  /* (0.26) EtnaRender's own: the 2D core (etna_2d.c). Its out[] comes
     back with an error too, to say why */
  else if (type == DRM_RISCOS_IOCTL_BASE && nr == 0x20)
    {
      if (dir != (_IOC_READ | _IOC_WRITE)
	  || (usize != DRM_RISCOS_2D_V1_SIZE && usize != sizeof (struct drm_riscos_etna_2d)))
	ret = -ETNA_EINVAL;		/* (0.26's 140 bytes, or 0.27's 148) */
      else
	{
	  ret = etna_2d_ioctl (gpu, f, &a.g2d, usize);
	  memcpy (arg, &a, usize);
	}
    }

  if (ret == 0 && (dir & _IOC_READ) && usize)
    memcpy (arg, &a, usize);
  return ret;
}

/* ---- start and stop ---- */

int
etna_init (struct etna_dev *gpu)
{
  for (int i = ETNA_MAX_JOBS - 1; i >= 0; i--)
    {
      gpu->jobs[i].next = gpu->free_jobs;
      gpu->free_jobs = &gpu->jobs[i];
    }
  etnaviv_validate_init ();
  gpu->busy_file = -1;
  int ret = etna_bo_init (gpu);
  if (ret)
    return ret;
  return etnaviv_gpu_init (gpu);
}

/* Waits (up to a second) for the GPU to finish, then lets everything go. */
void
etna_fini (struct etna_dev *gpu)
{
  uint32_t t0 = plat_time_cs ();
  while (!etna_idle (gpu) && plat_time_cs () - t0 < 100)
    {
      etna_service (gpu);
      plat_wait ();
    }
  if (!etna_idle (gpu))
    etna_cancel_all (gpu);
  etna_service (gpu);
  unsigned s = plat_irq_off ();
  etna_hw_stop (gpu);
  plat_irq_restore (s);
  for (int f = 0; f < ETNA_MAX_FILES; f++)
    etna_close (gpu, f);
  etna_2d_fini (gpu);			/* (0.26); (0.34) before the screen is unmapped */
  etna_present_fini (gpu);
  etna_bo_fini (gpu);
}
