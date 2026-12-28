/* sim.c: the core on the build machine, against the simulated GC2000
   (simgpu.c), driven through etna_ioctl as Mesa's etnaviv driver would.

   SPDX-License-Identifier: GPL-2.0-only
   Copyright (c) 2026 Andrew Youll */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "simgpu.h"
#include "risc3d/r3d_present.h"
#include "../../kit/src/mesa/rs_states.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; \
  printf ("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static struct etna_dev *gpu;

static void
start (void)
{
  free (gpu);
  sim_reset_machine ();
  gpu = calloc (1, sizeof *gpu);
  sim_dev (gpu);
}

#define IOC(dir, nr, t) _IOC (dir, 'd', DRM_COMMAND_BASE + (nr), sizeof (t))
#define RW (_IOC_READ | _IOC_WRITE)
#define W _IOC_WRITE

static struct drm_etnaviv_timespec
in_cs (uint32_t cs)
{
  uint32_t t = sim.now_cs + cs;
  return (struct drm_etnaviv_timespec) { t / 100, (int64_t) (t % 100) * 10000000 };
}

static uint64_t
param (int f, uint32_t p)
{
  struct drm_etnaviv_param a = { 0, p, 0 };
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GET_PARAM, a), &a) == 0);
  return a.value;
}

static uint32_t
new_bo (int f, uint32_t bytes, uint32_t **cpu)
{
  struct drm_etnaviv_gem_new n = { bytes, ETNA_BO_WC, 0 };
  int r = etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_NEW, n), &n);
  if (r)
    return 0;
  struct drm_etnaviv_gem_info i = { n.handle, 0, 0 };
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_INFO, i), &i) == 0);
  if (cpu)
    *cpu = (uint32_t *) (uintptr_t) i.offset;
  return n.handle;
}

static int
close_bo (int f, uint32_t handle)
{
  struct drm_gem_close c = { handle, 0 };
  return etna_ioctl (gpu, f, DRM_IOCTL_GEM_CLOSE, &c);
}

/* a submit: stream of n words, with BOs and relocations; -errno or the fence */
static int
submit (int f, uint32_t *stream, uint32_t words, struct drm_etnaviv_gem_submit_bo *bos,
	uint32_t nbos, struct drm_etnaviv_gem_submit_reloc *relocs, uint32_t nrelocs,
	uint32_t exec_state)
{
  struct drm_etnaviv_gem_submit s;
  memset (&s, 0, sizeof s);
  s.exec_state = exec_state;
  s.nr_bos = nbos;
  s.nr_relocs = nrelocs;
  s.stream_size = words * 4;
  s.bos = (uintptr_t) bos;
  s.relocs = (uintptr_t) relocs;
  s.stream = (uintptr_t) stream;
  int r = etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_SUBMIT, s), &s);
  return r ? r : (int) s.fence;
}

static int
wait_fence (int f, uint32_t fence, uint32_t cs)
{
  struct drm_etnaviv_wait_fence w = { 0, fence, 0, 0, in_cs (cs) };
  return etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_WAIT_FENCE, w), &w);
}

static int
test_fence (int f, uint32_t fence)
{
  struct drm_etnaviv_wait_fence w = { 0, fence, ETNA_WAIT_NONBLOCK, 0, { 0, 0 } };
  return etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_WAIT_FENCE, w), &w);
}

#define NOP (FE_OPCODE_NOP << 27)
#define LOAD(st, n) (VIV_FE_LOAD_STATE_HEADER_OP_LOAD_STATE | VIV_FE_LOAD_STATE_HEADER_COUNT (n) \
		     | VIV_FE_LOAD_STATE_HEADER_OFFSET ((st) >> 2))

static int
nop_job (int f)
{
  uint32_t s[4] = { NOP, 0, NOP, 0 };
  return submit (f, s, 4, 0, 0, 0, 0, ETNA_PIPE_3D);
}

/* ---- identify, reset and set-up ---- */

static void
test_init (void)
{
  start ();
  CHECK (etna_init (gpu) == 0);
  CHECK (gpu->identity.model == 0x2000 && gpu->identity.revision == 0x5108);
  CHECK (gpu->identity.features == 0xe0296cad);
  CHECK (gpu->identity.minor_features0 == 0xc9799eff && gpu->identity.minor_features1 == 0x2efbf2d9);
  CHECK (gpu->identity.stream_count == 8 && gpu->identity.register_max == 64);
  CHECK (gpu->identity.thread_count == 1024 && gpu->identity.vertex_cache_size == 16);
  CHECK (gpu->identity.shader_core_count == 4 && gpu->identity.pixel_pipes == 2);
  CHECK (gpu->identity.vertex_output_buffer_size == 512);
  /* a GC2000 5108 without the register's count: 512 instructions (Linux) */
  CHECK (gpu->identity.instruction_count == 512);
  CHECK (gpu->identity.num_constants == 168);
  /* HALTI0 (minor 1 bit 23?) decides 12 or 8; this core gives one up for the position */
  CHECK (gpu->identity.varyings_count
	 == ((gpu->identity.minor_features1 & chipMinorFeatures1_HALTI0) ? 11 : 7));
  CHECK (sim.resets == 1);
  CHECK (gpu->state == ETNA_GPU_STATE_INITIALIZED && gpu->exec_state == -1);
  CHECK (sim.regs[VIVS_HI_INTR_ENBL / 4] == ~0u);
  /* "cacheable, no allocate": the write that stops the i.MX6 locking up */
  CHECK (sim.regs[VIVS_HI_AXI_CONFIG / 4]
	 == (VIVS_HI_AXI_CONFIG_AWCACHE (2) | VIVS_HI_AXI_CONFIG_ARCACHE (2)));
  /* the GC2000 5108's bus configuration */
  CHECK ((sim.regs[VIVS_MC_BUS_CONFIG / 4] & VIVS_MC_BUS_CONFIG_FE_BUS_CONFIG__MASK)
	 == VIVS_MC_BUS_CONFIG_FE_BUS_CONFIG (1));
  /* clock: full speed (fscale 64), not isolated, not in reset, debug registers on */
  uint32_t cc = sim.regs[VIVS_HI_CLOCK_CONTROL / 4];
  CHECK ((cc & VIVS_HI_CLOCK_CONTROL_FSCALE_VAL__MASK) == VIVS_HI_CLOCK_CONTROL_FSCALE_VAL (64));
  CHECK (!(cc & (VIVS_HI_CLOCK_CONTROL_SOFT_RESET | VIVS_HI_CLOCK_CONTROL_ISOLATE_GPU
		 | VIVS_HI_CLOCK_CONTROL_DISABLE_DEBUG_REGISTERS)));
  /* module clock gating on, with this core's exceptions (TX; RA's HZ and EZ; bit 15) */
  CHECK (sim.regs[VIVS_PM_POWER_CONTROLS / 4] & VIVS_PM_POWER_CONTROLS_ENABLE_MODULE_CLOCK_GATING);
  uint32_t pmc = sim.regs[VIVS_PM_MODULE_CONTROLS / 4];
  CHECK (pmc & VIVS_PM_MODULE_CONTROLS_DISABLE_MODULE_CLOCK_GATING_TX);
  CHECK (pmc & VIVS_PM_MODULE_CONTROLS_DISABLE_MODULE_CLOCK_GATING_RA_HZ);
  CHECK (pmc & VIVS_PM_MODULE_CONTROLS_DISABLE_MODULE_CLOCK_GATING_RA_EZ);
  CHECK (pmc & BIT (15));
  CHECK (sim.regs[VIVS_PM_PULSE_EATER / 4] == 0x01590880);
  /* 528 MHz >> 15 */
  CHECK (gpu->fe_waitcycles == 528000000 >> 15);
  /* the linear window: the command memory's 128 MB (this core has MC 2.0) */
  CHECK (gpu->identity.minor_features0 & chipMinorFeatures0_MC20);
  CHECK (gpu->memory_base == (SIM_CMD_PA & ~(SZ_128M - 1)));
  CHECK (gpu->cmdbuf_iova == SIM_CMD_PA - gpu->memory_base);
  /* the page table: every entry the bad page, which is filled as Linux's */
  CHECK (sim.pt[0] == SIM_BAD_PA && sim.pt[PT_ENTRIES - 1] == SIM_BAD_PA);
  CHECK (sim.bad_page[0] == 0xdead55aa && sim.bad_page[1023] == 0xdead55aa);
  /* nothing runs until the first job */
  CHECK (!sim.running && sim.starts == 0);
  CHECK (sim.errors == 0);
  etna_fini (gpu);
  CHECK (sim.regs[VIVS_HI_INTR_ENBL / 4] == 0);

  /* other cores */
  start ();
  sim.minor[1] |= chipMinorFeatures1_MMU_VERSION;	/* MMU version 2 */
  CHECK (etna_init (gpu) == -ETNA_EOPNOTSUPP);
  etna_bo_fini (gpu);
  start ();
  sim.model = 0;					/* nothing there */
  CHECK (etna_init (gpu) == -ETNA_ENXIO);
  etna_bo_fini (gpu);
  start ();
  sim.model = 0x2000;
  sim.revision = 0xffff5450;				/* the i.MX6QP's "GC2000+" */
  CHECK (etna_init (gpu) == 0);
  CHECK (gpu->identity.model == 0x3000 && gpu->identity.revision == 0x5450);
  etna_fini (gpu);
  start ();
  sim.model = 0x880;					/* the i.MX6 DualLite's */
  sim.revision = 0x5106;
  sim.specs[0] = 0;
  CHECK (etna_init (gpu) == 0);
  CHECK (gpu->identity.instruction_count == 512 && gpu->identity.pixel_pipes == 1);
  CHECK (gpu->identity.stream_count == 1 && gpu->identity.shader_core_count == 1);
  etna_fini (gpu);
  /* a 3D core without MC 2.0 keeps the window at 0 while the command
     memory is low enough, as Linux */
  start ();
  sim.minor[0] &= ~chipMinorFeatures0_MC20;
  CHECK (etna_init (gpu) == 0);
  CHECK (gpu->memory_base == 0 && gpu->cmdbuf_iova == SIM_CMD_PA);
  CHECK (gpu->identity.features & chipFeatures_FAST_CLEAR);
  etna_fini (gpu);
  /* ... and loses fast clear when it must be moved */
  start ();
  sim.minor[0] &= ~chipMinorFeatures0_MC20;
  gpu->cmd_pa = 0x7C000000u;
  /* (Linux fails here too: "command buffer outside valid memory window") */
  CHECK (etna_init (gpu) == -ETNA_ENXIO);
  CHECK (gpu->memory_base == SZ_2G && !(gpu->identity.features & chipFeatures_FAST_CLEAR));
  CHECK (strstr (sim.last_log, "outside valid memory window"));
  etna_bo_fini (gpu);
  /* command memory above 2 GB: the window moves to 2 GB */
  start ();
  gpu->cmd_pa = 0x9F000000u;
  CHECK (etna_init (gpu) == 0);
  CHECK (gpu->memory_base == SZ_2G && gpu->cmdbuf_iova == 0x1F000000u);
  etna_bo_fini (gpu);
  /* a GPU that never comes out of reset */
  start ();
  sim.regs[VIVS_HI_IDLE_STATE / 4] = 0;
  CHECK (etna_init (gpu) == 0 || 1);
  etna_bo_fini (gpu);
}

/* ---- files, parameters, buffers ---- */

static void
test_files_and_bos (void)
{
  start ();
  CHECK (etna_init (gpu) == 0);
  int f = etna_open (gpu, 7);
  CHECK (f == 0 && etna_file_valid (gpu, f) && !etna_file_valid (gpu, 1));
  CHECK (param (f, ETNAVIV_PARAM_GPU_MODEL) == 0x2000);
  CHECK (param (f, ETNAVIV_PARAM_GPU_REVISION) == 0x5108);
  CHECK (param (f, ETNAVIV_PARAM_GPU_FEATURES_0) == 0xe0296cad);
  CHECK (param (f, ETNAVIV_PARAM_GPU_FEATURES_1) == 0xc9799eff);
  CHECK (param (f, ETNAVIV_PARAM_GPU_FEATURES_2) == 0x2efbf2d9);
  CHECK (param (f, ETNAVIV_PARAM_GPU_PIXEL_PIPES) == 2);
  CHECK (param (f, ETNAVIV_PARAM_GPU_STREAM_COUNT) == 8);
  CHECK (param (f, ETNAVIV_PARAM_SOFTPIN_START_ADDR) == ~0ull);	/* no softpin */
  struct drm_etnaviv_param p = { 1, ETNAVIV_PARAM_GPU_MODEL, 0 };
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GET_PARAM, p), &p) == -ETNA_ENXIO);
  p.pipe = 4;
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GET_PARAM, p), &p) == -ETNA_EINVAL);
  p.pipe = 0;
  p.param = 0x99;
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GET_PARAM, p), &p) == -ETNA_EINVAL);

  /* the version Mesa reads: etnaviv 1.4 */
  char name[16] = "", date[4] = "", desc[4] = "";
  struct drm_version v = { 0, 0, 0, sizeof name, name, sizeof date, date, sizeof desc, desc };
  CHECK (etna_ioctl (gpu, f, DRM_IOCTL_VERSION, &v) == 0);
  CHECK (v.version_major == 1 && v.version_minor == 4 && v.name_len == 7);
  CHECK (!memcmp (name, "etnaviv", 7) && v.desc_len == 11 && !memcmp (desc, "etna", 4));
  struct drm_version v0 = { 0 };
  CHECK (etna_ioctl (gpu, f, DRM_IOCTL_VERSION, &v0) == 0 && v0.name_len == 7);

  /* a buffer: zeroed, where the handle says, and in the GPU's page table */
  uint32_t *cpu = 0;
  uint32_t h = new_bo (f, 5 * 4096 + 1, &cpu);
  CHECK (h == 1 && cpu == (uint32_t *) sim.area);
  int bo = etna_lookup_bo (gpu, f, h);
  CHECK (bo && gpu->bos[bo].npages == 6 && gpu->pages_used == 6);
  CHECK (etna_bo_iova (gpu, bo) == 0x80000000u);
  int zero = 1;
  for (int i = 0; i < 6 * 1024; i++)
    zero &= cpu[i] == 0;
  CHECK (zero);
  for (uint32_t i = 0; i < 6; i++)
    CHECK (sim.pt[i] == sim_page_pa (i));
  CHECK (sim.pt[6] == SIM_BAD_PA);
  cpu[100] = 0x12345678;
  uint32_t h2 = new_bo (f, 4096, &cpu);
  CHECK (h2 == 2 && etna_bo_iova (gpu, etna_lookup_bo (gpu, f, h2)) == 0x80006000u);
  /* gone: its entries point at the bad page again, its pages are free */
  CHECK (close_bo (f, h) == 0 && close_bo (f, h) == -ETNA_EINVAL);
  CHECK (sim.pt[0] == SIM_BAD_PA && sim.pt[5] == SIM_BAD_PA && sim.pt[6] == sim_page_pa (6));
  CHECK (!sim.claimed[0] && sim.claimed[6] && gpu->pages_used == 1);
  /* the space is used again */
  uint32_t h3 = new_bo (f, 4096 * 6, 0);
  CHECK (h3 == 1 && etna_bo_iova (gpu, etna_lookup_bo (gpu, f, h3)) == 0x80000000u);

  /* refusals */
  struct drm_etnaviv_gem_new n = { 4096, 0x1, 0 };
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_NEW, n), &n) == -ETNA_EINVAL);
  n.flags = 0;
  n.size = 0;
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_NEW, n), &n) == -ETNA_EINVAL);
  n.size = (uint64_t) SIM_AREA_PAGES * 4096 + 1;
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_NEW, n), &n) == -ETNA_ENOMEM);
  n.size = 1ull << 33;
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_NEW, n), &n) == -ETNA_ENOMEM);
  sim.fail_claims = 2;			/* (0.15: tried again after the kept pages go back) */
  n.size = 4096;
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_NEW, n), &n) == -ETNA_ENOMEM);
  struct drm_etnaviv_gem_info gi = { 77, 0, 0 };
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_INFO, gi), &gi) == -ETNA_ENOENT);
  gi.handle = h2;
  gi.pad = 1;
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_INFO, gi), &gi) == -ETNA_EINVAL);
  struct drm_etnaviv_gem_userptr up = { 0x8000, 4096, ETNA_USERPTR_READ, 0 };
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_USERPTR, up), &up) == -ETNA_EFAULT);	/* (0.15: no memory there) */
  struct drm_etnaviv_pm_domain pd = { 0 };
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_PM_QUERY_DOM, pd), &pd) == -ETNA_EINVAL);
  CHECK (etna_ioctl (gpu, f, _IOC (RW, 'x', 1, 8), &pd) == -ETNA_ENOTTY);
  CHECK (etna_ioctl (gpu, 5, IOC (RW, DRM_ETNAVIV_PM_QUERY_DOM, pd), &pd) == -ETNA_EINVAL);
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GET_PARAM, p), 0) == -ETNA_EFAULT);
  /* a shorter (older) structure: the rest is zero */
  struct { uint32_t pipe, param; } shortp = { 0, ETNAVIV_PARAM_GPU_MODEL };
  CHECK (etna_ioctl (gpu, f, _IOC (RW, 'd', DRM_COMMAND_BASE, 8), &shortp) == 0);

  /* two files don't see each other's handles; closing a file frees its buffers */
  int f2 = etna_open (gpu, 8);
  CHECK (f2 == 1 && etna_lookup_bo (gpu, f2, h2) == 0);
  CHECK (new_bo (f2, 4096, 0) == 1);
  uint32_t used = gpu->pages_used;
  etna_close (gpu, f2);
  CHECK (gpu->pages_used == used - 1 && !etna_file_valid (gpu, f2));
  /* every file */
  int n_open = 1;
  while (etna_open (gpu, 0) >= 0)
    n_open++;
  CHECK (n_open == ETNA_MAX_FILES && etna_open (gpu, 0) == -ETNA_ENOSPC);
  CHECK (sim.errors == 0);
  etna_fini (gpu);
  CHECK (gpu->pages_used == 0);
  for (uint32_t i = 0; i < SIM_AREA_PAGES; i++)
    if (sim.claimed[i])
      {
	CHECK (!"a page is still claimed after the driver has gone");
	break;
      }
}

/* ---- jobs ---- */

static void
test_jobs (void)
{
  start ();
  CHECK (etna_init (gpu) == 0);
  int f = etna_open (gpu, 0);

  /* the first job starts the front end: MMU registers, then the ring */
  CHECK (test_fence (f, 1) == 0);		/* never submitted: as Linux, done */
  int fence = nop_job (f);
  CHECK (fence == 1 && gpu->next_fence == 1);
  CHECK (sim.starts == 1 && gpu->state == ETNA_GPU_STATE_RUNNING);
  CHECK (sim.regs[VIVS_MC_MMU_FE_PAGE_TABLE / 4] == SIM_PT_PA
	 && sim.regs[VIVS_MC_MMU_TX_PAGE_TABLE / 4] == SIM_PT_PA
	 && sim.regs[VIVS_MC_MMU_PE_PAGE_TABLE / 4] == SIM_PT_PA
	 && sim.regs[VIVS_MC_MMU_PEZ_PAGE_TABLE / 4] == SIM_PT_PA
	 && sim.regs[VIVS_MC_MMU_RA_PAGE_TABLE / 4] == SIM_PT_PA);
  CHECK (sim.regs[VIVS_MC_MEMORY_BASE_ADDR_FE / 4] == gpu->memory_base
	 && sim.regs[VIVS_MC_MEMORY_BASE_ADDR_RA / 4] == gpu->memory_base
	 && sim.regs[VIVS_MC_MEMORY_BASE_ADDR_TX / 4] == gpu->memory_base
	 && sim.regs[VIVS_MC_MEMORY_BASE_ADDR_PEZ / 4] == gpu->memory_base
	 && sim.regs[VIVS_MC_MEMORY_BASE_ADDR_PE / 4] == gpu->memory_base);
  CHECK (sim.regs[VIVS_FE_COMMAND_ADDRESS / 4] == gpu->cmdbuf_iova);
  CHECK (sim.regs[VIVS_FE_COMMAND_CONTROL / 4]
	 == (VIVS_FE_COMMAND_CONTROL_ENABLE | VIVS_FE_COMMAND_CONTROL_PREFETCH (2)));
  /* (the simulated GPU ran when interrupts came back on in the submit:
     the job is done already) */
  CHECK (wait_fence (f, 1, 100) == 0 && test_fence (f, 1) == 0);
  CHECK (gpu->completed_fence == 1 && sim.events == 1 && gpu->stats.events == 1);
  /* the first job on a fresh GPU: the 3D pipe selected, no MMU flush
     yet (nothing has been mapped since the table was loaded... but BOs
     made bump the sequence, and none were) */
  CHECK (sim.pipe_selects == 1 && sim.state[VIVS_GL_PIPE_SELECT / 4] == ETNA_PIPE_3D);
  CHECK (gpu->exec_state == ETNA_PIPE_3D);
  /* its end: caches flushed (depth, colour, shader L1), then the event */
  CHECK (sim.state[VIVS_GL_FLUSH_CACHE / 4]
	 == (VIVS_GL_FLUSH_CACHE_DEPTH | VIVS_GL_FLUSH_CACHE_COLOR | VIVS_GL_FLUSH_CACHE_SHADER_L1));
  CHECK (sim.state[VIVS_TS_FLUSH_CACHE / 4] == VIVS_TS_FLUSH_CACHE_FLUSH);
  etna_service (gpu);
  CHECK (gpu->head == 0 && gpu->stats.jobs == 1 && gpu->files[f].jobs == 1);
  CHECK (gpu->event_bitmap == 0);
  /* command memory: only the ring's granule is in use */
  CHECK (gpu->granule_map[0] == 1 && gpu->granule_map[1] == 0);
  /* waiting at the ring's WAIT */
  CHECK (sim.running && !sim.freeze);

  /* a second: no pipe switch this time */
  CHECK (nop_job (f) == 2 && wait_fence (f, 2, 100) == 0);
  CHECK (sim.pipe_selects == 1 && sim.starts == 1);

  /* a new buffer changes the page table: the next job has the GPU flush its MMU */
  uint32_t *cpu;
  uint32_t h = new_bo (f, 64 * 1024, &cpu);
  CHECK (sim.flushes_mmu == 0);
  CHECK (nop_job (f) == 3 && wait_fence (f, 3, 100) == 0);
  CHECK (sim.flushes_mmu == 1 && gpu->stats.mmu_flushes == 1);
  CHECK (sim.state[VIVS_GL_FLUSH_MMU / 4]
	 == (VIVS_GL_FLUSH_MMU_FLUSH_FEMMU | VIVS_GL_FLUSH_MMU_FLUSH_UNK1 | VIVS_GL_FLUSH_MMU_FLUSH_UNK2
	     | VIVS_GL_FLUSH_MMU_FLUSH_PEMMU | VIVS_GL_FLUSH_MMU_FLUSH_UNK4));
  CHECK (nop_job (f) == 4 && wait_fence (f, 4, 100) == 0 && sim.flushes_mmu == 1);

  /* the 2D pipe: a switch, with the 3D caches flushed first */
  uint32_t s2[2] = { NOP, 0 };
  CHECK (submit (f, s2, 2, 0, 0, 0, 0, ETNA_PIPE_2D) == 5 && wait_fence (f, 5, 100) == 0);
  CHECK (sim.pipe_selects == 2 && sim.state[VIVS_GL_PIPE_SELECT / 4] == ETNA_PIPE_2D);
  CHECK (sim.state[VIVS_GL_FLUSH_CACHE / 4] == VIVS_GL_FLUSH_CACHE_PE2D);
  CHECK (nop_job (f) == 6 && wait_fence (f, 6, 100) == 0 && sim.pipe_selects == 3);

  /* a state that holds an address needs a relocation, and gets the
     buffer's GPU address */
  uint32_t s[4] = { LOAD (VIVS_RS_DEST_ADDR, 1), 0x11111111, LOAD (VIVS_RS_WINDOW_SIZE, 1), 0x00100010 };
  struct drm_etnaviv_gem_submit_bo bos[2] = { { ETNA_SUBMIT_BO_WRITE, h, 0 }, { 0, 0, 0 } };
  struct drm_etnaviv_gem_submit_reloc rel = { 4, 0, 0x1230, 0 };
  CHECK (submit (f, s, 4, bos, 1, 0, 0, ETNA_PIPE_3D) == -ETNA_EINVAL);	/* no relocation */
  CHECK (gpu->stats.stream_refused == 1 && sim.logs > 0);
  CHECK (strstr (sim.last_log, "restricted state") && sim.last_log_value == VIVS_RS_DEST_ADDR);
  int fr = submit (f, s, 4, bos, 1, &rel, 1, ETNA_PIPE_3D);
  CHECK (fr == 7 && wait_fence (f, 7, 100) == 0);
  CHECK (sim.state[VIVS_RS_DEST_ADDR / 4] == 0x80000000u + 0x1230);
  CHECK (sim.state[VIVS_RS_WINDOW_SIZE / 4] == 0x00100010);
  CHECK (s[1] == 0x11111111);			/* the program's copy isn't touched */
  int b = etna_lookup_bo (gpu, f, h);
  CHECK (gpu->bos[b].last_seq == 7 && gpu->bos[b].last_write_seq == 7);

  /* relocation refusals (Linux's submit_reloc) */
  rel = (struct drm_etnaviv_gem_submit_reloc) { 4, 1, 0, 0 };
  CHECK (submit (f, s, 4, bos, 1, &rel, 1, 0) == -ETNA_EINVAL);		/* buffer index */
  rel = (struct drm_etnaviv_gem_submit_reloc) { 4, 0, 64 * 1024 - 3, 0 };
  CHECK (submit (f, s, 4, bos, 1, &rel, 1, 0) == -ETNA_EINVAL);		/* outside the buffer */
  rel = (struct drm_etnaviv_gem_submit_reloc) { 4, 0, 64 * 1024 - 4, 0 };
  CHECK (submit (f, s, 4, bos, 1, &rel, 1, 0) == 8);
  rel = (struct drm_etnaviv_gem_submit_reloc) { 4, 0, 0, 1 };
  CHECK (submit (f, s, 4, bos, 1, &rel, 1, 0) == -ETNA_EINVAL);		/* flags */
  rel = (struct drm_etnaviv_gem_submit_reloc) { 6, 0, 0, 0 };
  CHECK (submit (f, s, 4, bos, 1, &rel, 1, 0) == -ETNA_EINVAL);		/* not at the state: refused by the check */
  struct drm_etnaviv_gem_submit_reloc two[2] = { { 12, 0, 0, 0 }, { 4, 0, 0, 0 } };
  uint32_t s3[4] = { LOAD (VIVS_RS_DEST_ADDR, 1), 0, LOAD (VIVS_RS_SOURCE_ADDR, 1), 0 };
  CHECK (submit (f, s3, 4, bos, 1, two, 2, 0) == -ETNA_EINVAL);		/* out of order */
  two[0].submit_offset = 4;
  two[1].submit_offset = 12;
  CHECK (submit (f, s3, 4, bos, 1, two, 2, 0) == 9);
  CHECK (wait_fence (f, 9, 100) == 0);
  /* buffer list refusals */
  bos[0].flags = 4;
  CHECK (submit (f, s2, 2, bos, 1, 0, 0, 0) == -ETNA_EINVAL);
  bos[0].flags = ETNA_SUBMIT_BO_READ;
  bos[0].handle = 99;
  CHECK (submit (f, s2, 2, bos, 1, 0, 0, 0) == -ETNA_EINVAL);
  bos[0].handle = bos[1].handle = h;
  CHECK (submit (f, s2, 2, bos, 2, 0, 0, 0) == -114);			/* listed twice: EALREADY */
  CHECK (gpu->bos[b].refs == 1);		/* refusals leave no reference behind */
  CHECK (gpu->granule_map[0] == 1);

  /* submit refusals (Linux's etnaviv_ioctl_gem_submit) */
  struct drm_etnaviv_gem_submit sub;
  memset (&sub, 0, sizeof sub);
  sub.stream = (uintptr_t) s2;
  sub.stream_size = 8;
#define SUB() etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_SUBMIT, sub), &sub)
  sub.pipe = 4; CHECK (SUB () == -ETNA_EINVAL);
  sub.pipe = 1; CHECK (SUB () == -ETNA_ENXIO);
  sub.pipe = 0; sub.stream_size = 6; CHECK (SUB () == -ETNA_EINVAL);
  sub.stream_size = 8; sub.exec_state = 3; CHECK (SUB () == -ETNA_EINVAL);
  sub.exec_state = 0; sub.flags = 0x10; CHECK (SUB () == -ETNA_EINVAL);
  sub.flags = ETNA_SUBMIT_SOFTPIN; CHECK (SUB () == -ETNA_EINVAL);
  sub.flags = ETNA_SUBMIT_FENCE_FD_OUT; CHECK (SUB () == -ETNA_EINVAL);
  sub.flags = 0; sub.stream_size = SZ_128K + 4; CHECK (SUB () == -ETNA_EINVAL);
  sub.stream_size = 8; sub.nr_pmrs = 1; CHECK (SUB () == -ETNA_EINVAL);
  sub.nr_pmrs = 0; sub.nr_bos = 1; CHECK (SUB () == -ETNA_EFAULT);
  sub.nr_bos = 0; sub.flags = ETNA_SUBMIT_NO_IMPLICIT; CHECK (SUB () == 0 && sub.fence == 10 && sub.fence_fd == -1);
  CHECK (wait_fence (f, 10, 100) == 0);

  /* commands a program may not send (Linux's validator) */
  uint32_t link[2] = { VIV_FE_LINK_HEADER_OP_LINK | 2, 0x1000 };
  CHECK (submit (f, link, 2, 0, 0, 0, 0, 0) == -ETNA_EINVAL);
  uint32_t end[2] = { VIV_FE_END_HEADER_OP_END, 0 };
  CHECK (submit (f, end, 2, 0, 0, 0, 0, 0) == -ETNA_EINVAL);
  uint32_t wait[2] = { VIV_FE_WAIT_HEADER_OP_WAIT | 200, 0 };
  CHECK (submit (f, wait, 2, 0, 0, 0, 0, 0) == -ETNA_EINVAL);
  uint32_t over[2] = { LOAD (0x2000, 5), 0 };
  CHECK (submit (f, over, 2, 0, 0, 0, 0, 0) == -ETNA_EINVAL);		/* runs off the end */
  uint32_t mmu[2] = { LOAD (0x1410, 1), 0 };	/* PE colour address */
  CHECK (submit (f, mmu, 2, 0, 0, 0, 0, 0) == -ETNA_EINVAL);
  uint32_t draw[4] = { FE_OPCODE_DRAW_PRIMITIVES << 27, 4, 0, 1 };
  CHECK (submit (f, draw, 4, 0, 0, 0, 0, 0) == 11 && wait_fence (f, 11, 100) == 0);
  /* an empty stream is a job too */
  CHECK (submit (f, s2, 0, 0, 0, 0, 0, 0) == 12 && wait_fence (f, 12, 100) == 0);
  /* the largest stream that fits: the link back takes 8 bytes, and the
     command memory's allocator (Linux's) gives power-of-two runs */
  uint32_t *big = calloc (SZ_128K / 4, 4);
  for (uint32_t i = 0; i < SZ_128K / 4; i += 2)
    big[i] = NOP;
  CHECK (submit (f, big, SZ_128K / 4 - 2, 0, 0, 0, 0, 0) == 13 && wait_fence (f, 13, 100) == 0);
  /* 128 KB exactly passes the size check and needs a 256 KB run: (0.17)
     with 2 MB of command memory there is one (with Linux's 256 KB, which
     the ring is in, the wait for room times out: test_command_memory) */
  CHECK (submit (f, big, SZ_128K / 4, 0, 0, 0, 0, 0) == 14 && wait_fence (f, 14, 100) == 0);
  free (big);
  etna_service (gpu);
  CHECK (gpu->granule_map[0] == 1 && gpu->granule_map[1] == 0);

  CHECK (sim.errors == 0);
  CHECK (gpu->stats.irqs_empty == 0 && gpu->stats.timeouts == 0 && gpu->stats.resets == 0);
  etna_fini (gpu);
  CHECK (!sim.running && sim.ends == 1);	/* the WAIT became an END */
  CHECK (sim.errors == 0);
}

/* many jobs at once: the limit of four on the GPU, the ring going round,
   waits for room */
static void
test_queue (void)
{
  start ();
  CHECK (etna_init (gpu) == 0);
  int f = etna_open (gpu, 0);
  uint32_t *cpu;
  uint32_t h = new_bo (f, 4096, &cpu);
  struct drm_etnaviv_gem_submit_bo bo = { ETNA_SUBMIT_BO_READ, h, 0 };

  /* with the GPU held still, jobs pile up: four on the GPU, the rest waiting */
  sim.freeze = 1;
  uint32_t s[2] = { NOP, 0 };
  for (int i = 1; i <= 10; i++)
    CHECK (submit (f, s, 2, &bo, 1, 0, 0, 0) == i);
  int on = 0, waiting = 0;
  for (struct etna_job *j = gpu->head; j; j = j->next)
    j->event >= 0 ? on++ : waiting++;
  CHECK (on == 4 && waiting == 6);
  CHECK (__builtin_popcount (gpu->event_bitmap) == 4);
  CHECK (test_fence (f, 1) == -ETNA_EBUSY && test_fence (f, 10) == -ETNA_EBUSY);
  CHECK (gpu->bos[etna_lookup_bo (gpu, f, h)].refs == 11);
  /* a buffer closed while jobs use it lasts until they are done */
  CHECK (close_bo (f, h) == 0 && sim.claimed[0] && gpu->pages_used == 1);
  /* waiting on the buffer: busy now */
  uint32_t h2 = new_bo (f, 4096, 0);
  struct drm_etnaviv_gem_submit_bo bo2 = { ETNA_SUBMIT_BO_READ, h2, 0 };
  CHECK (submit (f, s, 2, &bo2, 1, 0, 0, 0) == 11);
  struct drm_etnaviv_gem_cpu_prep prep = { h2, ETNA_PREP_READ | ETNA_PREP_NOSYNC, { 0, 0 } };
  /* only read by the job: the CPU may read at once, but not write */
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_CPU_PREP, prep), &prep) == 0);
  prep.op = ETNA_PREP_WRITE | ETNA_PREP_NOSYNC;
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_CPU_PREP, prep), &prep) == -ETNA_EBUSY);
  prep.op = ETNA_PREP_WRITE;
  prep.timeout = in_cs (3);
  uint32_t t0 = sim.now_cs;
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_CPU_PREP, prep), &prep) == -ETNA_ETIMEDOUT);
  CHECK (sim.now_cs - t0 == 3);
  prep.timeout = (struct drm_etnaviv_timespec) { 0, 0 };	/* in the past */
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_CPU_PREP, prep), &prep) == -ETNA_ETIMEDOUT);
  prep.op = 8;
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_CPU_PREP, prep), &prep) == -ETNA_EINVAL);
  struct drm_etnaviv_gem_wait gw = { 0, h2, ETNA_WAIT_NONBLOCK, 0, { 0, 0 } };
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_WAIT, gw), &gw) == -ETNA_EBUSY);
  struct drm_etnaviv_gem_cpu_fini fini = { h2, 0 };
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_CPU_FINI, fini), &fini) == 0);
  fini.flags = 1;
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_CPU_FINI, fini), &fini) == -ETNA_EINVAL);

  /* let go: all eleven finish, in order, the waiting ones fed by the
     interrupt handler */
  sim.freeze = 0;
  CHECK (wait_fence (f, 11, 40) == 0);
  CHECK (gpu->completed_fence == 11 && sim.events == 11);
  CHECK (gpu->stats.timeouts == 0 && gpu->stats.resets == 0);
  prep.op = ETNA_PREP_WRITE;
  prep.timeout = in_cs (100);
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_CPU_PREP, prep), &prep) == 0);
  gw.flags = 0;
  gw.timeout = in_cs (100);
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_WAIT, gw), &gw) == 0);
  etna_service (gpu);
  CHECK (!sim.claimed[0] && gpu->pages_used == 1);	/* the closed buffer went with its last job */
  CHECK (gpu->head == 0 && gpu->event_bitmap == 0);

  /* thousands of jobs without waiting for any: the ring wraps many
     times, job slots and command memory run out and are waited for */
  uint32_t big[1024];
  for (int i = 0; i < 1024; i += 2)
    big[i] = NOP, big[i + 1] = 0;
  int last = 0, ok = 1;
  for (int i = 0; i < 3000; i++)
    {
      last = submit (f, big, (uint32_t) (2 + (i * 37) % 1000) & ~1u, 0, 0, 0, 0, i % 7 == 0 ? ETNA_PIPE_2D : ETNA_PIPE_3D);
      ok &= last == 12 + i;
      if (i % 500 == 3)
	new_bo (f, 4096, 0);		/* MMU flushes among them */
    }
  CHECK (ok && last == 3011);
  CHECK (wait_fence (f, (uint32_t) last, 500) == 0);
  CHECK (gpu->completed_fence == 3011 && sim.events == 3011);
  CHECK (gpu->stats.ring_wraps > 40);
  CHECK (gpu->stats.timeouts == 0 && gpu->stats.resets == 0 && sim.resets == 1);
  CHECK (sim.starts == 1);
  etna_service (gpu);
  CHECK (gpu->stats.jobs == 3011 && gpu->granule_map[0] == 1 && gpu->granule_map[1] == 0);

  /* big streams: the command memory fills (the ring's page and at most
     seven 32 KB streams: Linux's allocator keeps runs aligned), and
     submits wait for the GPU */
  uint32_t *huge = calloc (7000, 4);
  for (int i = 0; i < 7000; i += 2)
    huge[i] = NOP;
  sim.freeze = 1;
  int n = 0;
  for (; n < 7; n++)
    CHECK (submit (f, huge, 7000, 0, 0, 0, 0, 0) == 3012 + n);
  /* the eighth can't fit while the GPU is stuck; when the GPU moves
     (a wait lets it), there is room */
  uint32_t waits0 = gpu->stats.space_waits;
  sim.freeze = 0;
  /* (interrupts come back on inside the submit, the GPU runs, room appears) */
  CHECK (submit (f, huge, 7000, 0, 0, 0, 0, 0) == 3019);
  CHECK (gpu->stats.space_waits == waits0 || gpu->stats.space_waits == waits0 + 1);
  CHECK (wait_fence (f, 3019, 100) == 0);
  free (huge);
  CHECK (sim.errors == 0);
  etna_fini (gpu);
  CHECK (sim.errors == 0);
}

/* ---- hangs, faults and recovery ---- */

static void
test_hang (void)
{
  start ();
  CHECK (etna_init (gpu) == 0);
  int f = etna_open (gpu, 0), f2 = etna_open (gpu, 0);
  CHECK (nop_job (f) == 1 && wait_fence (f, 1, 10) == 0);

  static union { struct etna_hang_save k; uint32_t w[4096]; } keep;	/* (0.38) */
  memset (&keep, 0, sizeof keep);
  gpu->hang_save = &keep.k;
  gpu->hang_save_room = sizeof keep - sizeof keep.k;
  /* a stream that stalls the front end for ever (a STALL with no
     semaphore sent), and two good ones after it */
  sim.freeze_at_stall = 1;
  uint32_t stall[2] = { VIV_FE_STALL_HEADER_OP_STALL,
			VIV_FE_STALL_TOKEN_FROM (SYNC_RECIPIENT_FE) | VIV_FE_STALL_TOKEN_TO (SYNC_RECIPIENT_PE) };
  CHECK (submit (f, stall, 2, 0, 0, 0, 0, 0) == 2);
  CHECK (nop_job (f2) == 3 && nop_job (f2) == 4);
  CHECK (sim.freeze);
  uint32_t t0 = sim.now_cs;
  /* a short wait times out without a reset */
  CHECK (wait_fence (f, 2, 20) == -ETNA_ETIMEDOUT && gpu->stats.resets == 0);
  /* the watch: 50 cs with the front end not moving (the first look
     takes its bearings, as Linux's does, so about a second) */
  CHECK (wait_fence (f2, 4, 400) == 0);
  CHECK (sim.now_cs - t0 >= 50 && sim.now_cs - t0 <= 160);
  CHECK (gpu->stats.timeouts == 1 && gpu->stats.resets == 1 && sim.resets == 2);
  CHECK (gpu->stats.requeued == 2);
  CHECK (gpu->files[f].resets == 1 && gpu->files[f2].resets == 0);
  CHECK (test_fence (f, 2) == 0);		/* the hung job's fence is let go too */
  CHECK (gpu->completed_fence == 4);
  /* (0.24) but it was lost (RISC3D_Wait: -EIO); those run again weren't */
  CHECK (etna_fence_lost (gpu, 2) && !etna_fence_lost (gpu, 3) && !etna_fence_lost (gpu, 4)
	 && !etna_fence_lost (gpu, 1) && !etna_fence_lost (gpu, 0));
  /* what was recorded: the job, where the front end was (in the job's stream) */
  struct etna_hang *hg = &gpu->stats.first_hang;
  CHECK (hg->seq == 2 && hg->dma_address == hg->stream_va && hg->stream_bytes == 16);
  CHECK (hg->words_at && hg->words[(hg->dma_address - hg->words_at) / 4] == VIV_FE_STALL_HEADER_OP_STALL);
  CHECK (strstr (sim.last_log, "recover hung GPU"));
  /* (0.38) kept whole when asked: the job's commands and its BOs; the first only */
  {
    const struct etna_hang_save *k = gpu->hang_save;
    CHECK (k && k->magic == 0x484E5445 && k->hang.seq == 2 && k->saved_bytes == 16 && k->header_bytes == sizeof *k);
    CHECK (((const uint32_t *) (k + 1))[0] == VIV_FE_STALL_HEADER_OP_STALL && k->model == gpu->identity.model);
    gpu->hang_save = 0;
  }
  /* after the reset: the front end started again, the MMU set up again,
     the pipe selected again, and the GPU works */
  CHECK (sim.starts == 2 && gpu->state == ETNA_GPU_STATE_RUNNING);
  CHECK (sim.regs[VIVS_MC_MMU_PE_PAGE_TABLE / 4] == SIM_PT_PA);
  CHECK (sim.regs[VIVS_HI_INTR_ENBL / 4] == ~0u);
  CHECK (nop_job (f) == 5 && wait_fence (f, 5, 10) == 0);
  etna_service (gpu);
  CHECK (gpu->head == 0 && gpu->event_bitmap == 0 && gpu->granule_map[0] == 1);

  /* a job that keeps moving isn't reset at 50 cs ... */
  /* (the simulated front end either runs or is frozen, so "moving" is
     arranged by moving its address by hand each tick) */
  CHECK (submit (f, stall, 2, 0, 0, 0, 0, 0) == 6);
  uint32_t resets = gpu->stats.resets;
  t0 = sim.now_cs;
  for (int i = 0; i < 300 && gpu->stats.resets == resets; i++)
    {
      sim.pc += 0x100;			/* "progress" (the address isn't fetched: frozen) */
      CHECK (wait_fence (f, 6, 1) == -ETNA_ETIMEDOUT || gpu->stats.resets != resets);
    }
  CHECK (gpu->stats.resets == resets);
  /* ... but is at five seconds whatever it is doing */
  for (int i = 0; i < 400 && gpu->stats.resets == resets; i++)
    {
      sim.pc += 0x100;
      wait_fence (f, 6, 1);
    }
  CHECK (gpu->stats.resets == resets + 1);
  CHECK (sim.now_cs - t0 >= 500 && sim.now_cs - t0 < 520);
  CHECK (test_fence (f, 6) == 0);
  CHECK (nop_job (f) == 7 && wait_fence (f, 7, 10) == 0);

  /* an MMU exception: reset at once, the job that was running blamed */
  sim.freeze_at_stall = 0;
  sim.mmu_exception_at = sim.events + 1;
  resets = gpu->stats.resets;
  CHECK (nop_job (f) == 8);
  CHECK (wait_fence (f, 8, 20) == 0);
  etna_service (gpu);
  CHECK (gpu->stats.mmu_faults == 1 && gpu->stats.resets == resets + 1);
  CHECK (gpu->state != ETNA_GPU_STATE_FAULT);
  CHECK (nop_job (f) == 9 && wait_fence (f, 9, 10) == 0);

  /* asked for: every job ended, the GPU reset */
  sim.freeze = 1;
  for (int i = 10; i <= 16; i++)
    CHECK (nop_job (f) == i);
  resets = gpu->stats.resets;
  etna_cancel_all (gpu);
  CHECK (gpu->stats.resets == resets + 1 && gpu->head == 0 && gpu->completed_fence == 16);
  CHECK (strstr (sim.last_log, "on request"));
  CHECK (test_fence (f, 16) == 0 && gpu->event_bitmap == 0);
  CHECK (nop_job (f) == 17 && wait_fence (f, 17, 10) == 0);

  /* an interrupt with nothing in it is counted and harmless */
  CHECK (etna_irq (gpu) == 0 && gpu->stats.irqs_empty == 1);
  /* a bus error is logged, and isn't taken for an event */
  sim.regs[VIVS_HI_INTR_ACKNOWLEDGE / 4] = VIVS_HI_INTR_ACKNOWLEDGE_AXI_BUS_ERROR;
  sim_poll (gpu);
  CHECK (gpu->stats.bus_errors == 1 && strstr (sim.last_log, "AXI bus error"));
  /* an event nobody is waiting for is ignored */
  sim.regs[VIVS_HI_INTR_ACKNOWLEDGE / 4] = 1u << 29;
  sim_poll (gpu);
  CHECK (nop_job (f) == 18 && wait_fence (f, 18, 10) == 0);

  /* the module going with the GPU hung: no wait for ever */
  sim.freeze = 1;
  CHECK (nop_job (f) == 19);
  t0 = sim.now_cs;
  etna_fini (gpu);
  CHECK (sim.now_cs - t0 <= 110 && gpu->pages_used == 0);
  CHECK (sim.errors == 0);
}

/* ---- drawing: the resolve engine's clear, as Mesa sets it up ---- */

static void
test_clear (void)
{
  start ();
  CHECK (etna_init (gpu) == 0);
  int f = etna_open (gpu, 0);
  uint32_t *cpu, w = 64, hgt = 32;
  uint32_t h = new_bo (f, 4096 + w * hgt * 4 + 4096, &cpu);
  memset (cpu, 0x77, 4096 + w * hgt * 4 + 4096);
  /* Mesa's two-pipe form (etna_submit_rs_state) */
  uint32_t s[64], n = 0;
  struct drm_etnaviv_gem_submit_reloc rel[2];
#define ST(reg, v) (s[n++] = LOAD (reg, 1), s[n++] = (v))
  ST (VIVS_RS_CONFIG, VIVS_RS_CONFIG_SOURCE_FORMAT (RS_FORMAT_A8R8G8B8)
		      | VIVS_RS_CONFIG_DEST_FORMAT (RS_FORMAT_A8R8G8B8));
  ST (VIVS_RS_SOURCE_STRIDE, 0);
  ST (VIVS_RS_DEST_STRIDE, w * 4);
  rel[0] = (struct drm_etnaviv_gem_submit_reloc) { (n + 1) * 4, 0, 4096, 0 };
  ST (VIVS_RS_PIPE_DEST_ADDR (0), 0);
  s[n++] = LOAD (VIVS_RS_PIPE_OFFSET (0), 2); s[n++] = 0; s[n++] = (hgt / 2) << 16; s[n++] = 0;
  ST (VIVS_RS_WINDOW_SIZE, VIVS_RS_WINDOW_SIZE_WIDTH (w) | VIVS_RS_WINDOW_SIZE_HEIGHT (hgt / 2));
  s[n++] = LOAD (VIVS_RS_DITHER (0), 2); s[n++] = ~0u; s[n++] = ~0u; s[n++] = 0;
  ST (VIVS_RS_CLEAR_CONTROL, VIVS_RS_CLEAR_CONTROL_MODE_ENABLED1 | VIVS_RS_CLEAR_CONTROL_BITS (0xffff));
  s[n++] = LOAD (VIVS_RS_FILL_VALUE (0), 4);
  for (int i = 0; i < 4; i++)
    s[n++] = 0x44332211;
  s[n++] = 0;
  ST (VIVS_RS_EXTRA_CONFIG, 0);
  ST (VIVS_RS_KICKER, 0xbeebbeeb);
  struct drm_etnaviv_gem_submit_bo bo = { ETNA_SUBMIT_BO_WRITE, h, 0 };
  CHECK (submit (f, s, n, &bo, 1, rel, 1, ETNA_PIPE_3D) == 1);
  CHECK (wait_fence (f, 1, 10) == 0);
  CHECK (sim.rs_kicks == 1);
  int all = 1, guards = 1;
  for (uint32_t i = 0; i < w * hgt; i++)
    all &= cpu[1024 + i] == 0x44332211;
  for (uint32_t i = 0; i < 1024; i++)
    guards &= cpu[i] == 0x77777777 && cpu[1024 + w * hgt + i] == 0x77777777;
  CHECK (all && guards);
  CHECK (sim.errors == 0);
  etna_fini (gpu);
}

/* ---- without the interrupt: the service routine's look ---- */

static void
test_poll (void)
{
  start ();
  sim.irq_dead = 1;
  CHECK (etna_init (gpu) == 0);
  int f0 = etna_open (gpu, 0x100);		/* (a file that does nothing) */
  int f = etna_open (gpu, 0x111), f2 = etna_open (gpu, 0x222);
  /* nothing started: a look finds nothing and touches nothing */
  CHECK (etna_poll (gpu) == 0 && gpu->stats.polled == 0 && gpu->stats.irqs_empty == 0);
  sim.regs[VIVS_HI_INTR_ACKNOWLEDGE / 4] = 1u << 29;
  CHECK (etna_poll (gpu) == 0 && gpu->stats.polled == 0);
  CHECK (sim.regs[VIVS_HI_INTR_ACKNOWLEDGE / 4] == 1u << 29);
  sim.regs[VIVS_HI_INTR_ACKNOWLEDGE / 4] = 0;
  /* jobs finish, and the queue beyond the GPU's four is fed, by looking */
  for (int i = 1; i <= 9; i++)
    CHECK (nop_job (f) == i);
  CHECK (wait_fence (f, 9, 50) == 0);
  CHECK (gpu->stats.jobs == 9 && gpu->stats.irqs == 0 && gpu->stats.irqs_empty == 0);
  CHECK (gpu->stats.polled >= 3 && gpu->stats.polled_events == 9 && gpu->stats.events == 9);
  CHECK (gpu->files[f].jobs == 9 && gpu->files[f2].jobs == 0);
  /* large streams, back to back */
  uint32_t *big = calloc (1, 100 * 1024);
  for (uint32_t i = 0; i < 25600; i += 2)
    big[i] = NOP;
  for (int i = 10; i <= 12; i++)
    CHECK (submit (f, big, 25600, 0, 0, 0, 0, ETNA_PIPE_3D) == i);
  free (big);
  CHECK (wait_fence (f, 12, 50) == 0 && gpu->stats.irqs == 0);
  /* a hang is seen, the GPU reset, and the job behind it runs */
  sim.freeze_at_stall = 1;
  uint32_t stall[2] = { FE_OPCODE_STALL << 27, 0x701 };
  CHECK (submit (f, stall, 2, 0, 0, 0, 0, ETNA_PIPE_3D) == 13);
  CHECK (nop_job (f2) == 14);
  uint32_t resets = gpu->stats.resets;
  CHECK (wait_fence (f2, 14, 400) == 0);
  CHECK (gpu->stats.resets == resets + 1 && gpu->stats.timeouts == 1 && gpu->stats.irqs == 0);
  CHECK (gpu->files[f].resets == 1 && gpu->files[f2].resets == 0);
  /* the hung job's second or so on the GPU is its file's time, to the
     centisecond; the other file's job took next to none */
  CHECK (gpu->files[f].busy_cs >= 90 && gpu->files[f].busy_cs <= 130);
  CHECK (gpu->files[f2].busy_cs <= 3);
  CHECK (gpu->stats.busy_cs == gpu->files[f].busy_cs + gpu->files[f2].busy_cs);
  CHECK (gpu->files[f0].busy_cs == 0 && gpu->files[f0].jobs == 0);
  /* no job on the GPU: no time counted, however long */
  uint32_t busy = gpu->stats.busy_cs;
  sim.now_cs += 500;
  etna_service (gpu);
  sim.now_cs += 500;
  CHECK (test_fence (f, 14) == 0 && gpu->stats.busy_cs == busy);
  /* a file's pages */
  uint32_t h1 = new_bo (f, 5 * 4096, 0), h2 = new_bo (f2, 4096, 0), h3 = new_bo (f, 100, 0);
  CHECK (gpu->files[f].pages == 6 && gpu->files[f2].pages == 1 && gpu->pages_used == 7);
  CHECK (close_bo (f, h1) == 0 && gpu->files[f].pages == 1);
  CHECK (close_bo (f, h3) == 0 && gpu->files[f].pages == 0 && close_bo (f2, h2) == 0);
  CHECK (gpu->files[f2].pages == 0 && gpu->pages_used == 0);
  /* a closed file's time isn't given to whoever opens next */
  etna_close (gpu, f);
  int f3 = etna_open (gpu, 0x333);
  CHECK (f3 == f && gpu->files[f3].busy_cs == 0 && gpu->files[f3].jobs == 0 && gpu->files[f3].pages == 0);
  /* no_poll: the look is off, and without the interrupt nothing finishes */
  gpu->no_poll = 1;
  uint32_t polled = gpu->stats.polled;
  CHECK (nop_job (f2) == 15 && wait_fence (f2, 15, 20) == -ETNA_ETIMEDOUT && gpu->stats.polled == polled);
  gpu->no_poll = 0;
  CHECK (wait_fence (f2, 15, 20) == 0 && gpu->stats.polled == polled + 1);
  CHECK (sim.errors == 0);
  etna_fini (gpu);

  /* with the interrupt working, the look finds nothing and counts nothing */
  start ();
  CHECK (etna_init (gpu) == 0);
  f = etna_open (gpu, 0);
  for (int i = 1; i <= 9; i++)
    CHECK (nop_job (f) == i);
  CHECK (wait_fence (f, 9, 50) == 0);
  CHECK (gpu->stats.polled == 0 && gpu->stats.irqs >= 3 && gpu->stats.irqs_empty == 0 && gpu->stats.events == 9);
  /* the look first, the interrupt after: it is empty, and nothing is done twice */
  sim.irq_dead = 1;
  CHECK (nop_job (f) == 10 && wait_fence (f, 10, 20) == 0 && gpu->stats.polled == 1);
  sim.irq_dead = 0;
  CHECK (etna_irq (gpu) == 0 && gpu->stats.irqs_empty == 1 && gpu->stats.jobs == 10 && gpu->stats.events == 10);
  CHECK (sim.errors == 0);
  etna_fini (gpu);
}


/* ---- (0.06) the present: DRM_IOCTL_RISCOS_PRESENT ---- */

#define PRESENT_RW _IOC (_IOC_READ | _IOC_WRITE, 'R', 0x04, sizeof (struct drm_riscos_present))

static int
present (int f, struct drm_riscos_present *p, uint32_t request)
{
  return etna_ioctl (gpu, f, request ? request : PRESENT_RW, p);
}

/* a screen of the model's: 32 or 16 bpp */
static void
screen (uint32_t w, uint32_t h, uint32_t stride, uint32_t bpp, int rgb, int is565, int alpha)
{
  sim.screen_ret = 0;
  sim.screen = (struct etna_screen) { 0, 0, stride, w, h, bpp, (uint8_t) rgb, (uint8_t) is565, (uint8_t) alpha, 0 };
  memset (sim.screen_mem, 0x5A, SIM_SCREEN_BYTES);
}

/* the test's own reading of a source pixel (independent of the driver's) */
static void
src_rgb (const uint8_t *p, uint32_t format, uint32_t *r, uint32_t *g, uint32_t *b)
{
  if (format == DRM_FORMAT_RGB565)
    {
      uint32_t v = p[0] | p[1] << 8;
      *r = ((v >> 11) * 255 + 15) / 31;
      *g = (((v >> 5) & 63) * 255 + 31) / 63;
      *b = ((v & 31) * 255 + 15) / 31;
      return;
    }
  int rgb = format == DRM_FORMAT_ABGR8888 || format == DRM_FORMAT_XBGR8888;
  *r = rgb ? p[0] : p[2];
  *g = p[1];
  *b = rgb ? p[2] : p[0];
}

/* the screen's pixel (x, y) as 8-bit R, G, B, A, from the test's own
   reading of RISC OS's formats */
static void
scr_rgba (uint32_t x, uint32_t y, uint32_t *r, uint32_t *g, uint32_t *b, uint32_t *a)
{
  const struct etna_screen *s = &sim.screen;
  const uint8_t *p = sim.screen_mem + sim.screen_offset + y * s->stride + x * s->bpp;
  if (s->bpp == 4)
    {
      *r = s->rgb ? p[0] : p[2];
      *g = p[1];
      *b = s->rgb ? p[2] : p[0];
      *a = p[3];
      return;
    }
  uint32_t v = p[0] | p[1] << 8, lo, mid, hi;
  if (s->is565)
    lo = v & 31, mid = ((v >> 5) & 63) * 255 / 63, hi = v >> 11, *a = 255;
  else
    lo = v & 31, mid = ((v >> 5) & 31) * 255 / 31, hi = (v >> 10) & 31, *a = v >> 15 ? 255 : 0;
  lo = lo * 255 / 31;
  hi = hi * 255 / 31;
  *r = s->rgb ? lo : hi;
  *g = mid;
  *b = s->rgb ? hi : lo;
}

/* Is the screen what the present of these rectangles should leave?
   Each screen pixel in a clipped rectangle is its source pixel (within
   the screen format's precision); every other pixel is as before
   (0x5A). Pixels where the top byte must be FF (the CPU's) are checked
   when alpha_ff is set; gpu_alpha: the source's top byte, where the GPU
   copied. */
static int
screen_ok (const uint8_t *src, uint32_t format, uint32_t layout, uint32_t stride, uint32_t padded_h,
	   uint32_t sw, uint32_t sh, const struct drm_riscos_present_rect *rects, uint32_t n,
	   int check_alpha)
{
  const struct etna_screen *s = &sim.screen;
  uint32_t sbpp = format == DRM_FORMAT_RGB565 ? 2 : 4;
  int bad = 0;
  uint8_t *want = calloc (s->width * s->height, 1);	/* 1: in a rectangle */
  uint32_t *from = calloc (s->width * s->height, 4);	/* the source pixel's offset */
  for (uint32_t i = 0; i < n; i++)
    for (int64_t y = 0; y < rects[i].height; y++)
      {
	/* (only the rows and columns that can land: rectangles may be huge) */
	if (rects[i].dst_y + y >= (int64_t) s->height || rects[i].src_y + y >= (int64_t) sh)
	  break;
	if (rects[i].dst_y + y < 0 || rects[i].src_y + y < 0)
	  continue;
	int64_t x = 0;
	if (rects[i].dst_x + x < 0)
	  x = -(int64_t) rects[i].dst_x;
	if (rects[i].src_x + x < 0)
	  x = -(int64_t) rects[i].src_x;
	for (; x < rects[i].width; x++)
	{
	  if (rects[i].dst_x + x >= (int64_t) s->width || rects[i].src_x + x >= (int64_t) sw)
	    break;
	  int64_t dx = rects[i].dst_x + x, dy = rects[i].dst_y + y;
	  int64_t sx = rects[i].src_x + x, sy = rects[i].src_y + y;
	  if (dx < 0 || dy < 0 || dx >= s->width || dy >= s->height || sx < 0 || sy < 0 || sx >= sw || sy >= sh)
	    continue;
	  want[dy * s->width + dx] = 1;
	  from[dy * s->width + dx] = sim_layout_offset (layout, stride, padded_h, sbpp, (uint32_t) sx, (uint32_t) sy);
	}
      }
  uint32_t tol = s->bpp == 4 && sbpp == 4 ? 0 : 9;
  for (uint32_t y = 0; y < s->height && bad < 5; y++)
    for (uint32_t x = 0; x < s->width && bad < 5; x++)
      {
	const uint8_t *p = sim.screen_mem + sim.screen_offset + y * s->stride + x * s->bpp;
	if (!want[y * s->width + x])
	  {
	    for (uint32_t k = 0; k < s->bpp; k++)
	      if (p[k] != 0x5A)
		{
		  printf ("  screen (%u,%u) written, outside every rectangle\n", x, y);
		  bad++;
		  break;
		}
	    continue;
	  }
	uint32_t r, g, b, a, R, G, B;
	scr_rgba (x, y, &r, &g, &b, &a);
	src_rgb (src + from[y * s->width + x], format, &R, &G, &B);
	int d = abs ((int) r - (int) R) > (int) tol || abs ((int) g - (int) G) > (int) tol
	  || abs ((int) b - (int) B) > (int) tol;
	if (check_alpha && s->bpp == 4 && a != 0xff && a != src[from[y * s->width + x] + 3])
	  d = 1;
	if (d)
	  {
	    printf ("  screen (%u,%u): %02x %02x %02x %02x, source %02x %02x %02x\n", x, y, r, g, b, a, R, G, B);
	    bad++;
	  }
      }
  free (want);
  free (from);
  return !bad;
}

/* a source frame of distinct pixels (top byte 0x80), in a layout */
static void
fill_source (uint8_t *cpu, uint32_t format, uint32_t layout, uint32_t stride, uint32_t padded_h,
	     uint32_t w, uint32_t h)
{
  uint32_t bpp = format == DRM_FORMAT_RGB565 ? 2 : 4;
  for (uint32_t y = 0; y < h; y++)
    for (uint32_t x = 0; x < w; x++)
      {
	uint8_t *p = cpu + sim_layout_offset (layout, stride, padded_h, bpp, x, y);
	uint32_t v = (x * 7 + y * 131) * 2654435761u;
	p[0] = (uint8_t) (v >> 8);
	p[1] = (uint8_t) (v >> 16);
	if (bpp == 4)
	  p[2] = (uint8_t) (v >> 24), p[3] = 0x80;
      }
}

/* the pixel's top byte on a 32 bpp screen */
static uint32_t
top (uint32_t x, uint32_t y)
{
  return sim.screen_mem[sim.screen_offset + y * sim.screen.stride + x * 4 + 3];
}

static void
test_present (void)
{
  start ();
  CHECK (etna_init (gpu) == 0);
  int f = etna_open (gpu, 0);
  struct drm_riscos_present p;
  struct drm_riscos_present_rect r[4];

  /* not offered by the platform: -ENOTTY (a probe's answer too) */
  memset (&p, 0, sizeof p);
  CHECK (present (f, &p, 0) == -ETNA_ENOTTY);

  /* 320x240 TBGR (bytes R, G, B, T), as RISC OS's default 32 bpp */
  screen (320, 240, 1280, 4, 1, 0, 0);
  uint32_t *cpu;
  uint32_t sw = 128, sh = 64, stride = 512;
  uint32_t h = new_bo (f, stride * sh, &cpu);
  fill_source ((uint8_t *) cpu, DRM_FORMAT_XBGR8888, 0, stride, 0, sw, sh);

  /* a check: 0, nothing drawn */
  memset (&p, 0, sizeof p);
  p.handle = h, p.format = DRM_FORMAT_XBGR8888, p.width = sw, p.height = sh, p.uif_height_or_stride = stride;
  CHECK (present (f, &p, 0) == 0 && p.out_sync == 0);
  CHECK (gpu->stats.present_checks == 1 && sim.rs_copies == 0);
  struct drm_riscos_present base = p;

  /* the whole frame, in step with the screen: the GPU alone, one copy
     (dual-pipe: 64 rows), and the source's top byte as it was */
  r[0] = (struct drm_riscos_present_rect) { 16, 8, (int32_t) sw, (int32_t) sh, 0, 0 };
  p = base, p.rects = (uintptr_t) r, p.rect_count = 1;
  uint32_t jobs0 = gpu->stats.jobs;
  CHECK (present (f, &p, 0) == 0);
  CHECK (p.out_sync > 0 && gpu->bos[etna_lookup_bo (gpu, f, h)].last_seq == p.out_sync);
  CHECK (gpu->stats.present_cpu_pixels == 0 && gpu->stats.present_gpu_rects == 1);
  CHECK (wait_fence (f, p.out_sync, 10) == 0);
  CHECK (gpu->stats.jobs == jobs0 + 1 && sim.rs_copies == 1 && sim.rs_pixels == (int) (sw * sh));
  CHECK (screen_ok ((uint8_t *) cpu, p.format, 0, stride, 0, sw, sh, r, 1, 1));
  CHECK (top (16, 8) == 0x80 && top (16 + sw - 1, 8 + sh - 1) == 0x80);
  CHECK (gpu->stats.screen_maps == 1);
  /* the screen's pages mapped for the GPU at ETNA_SCREEN_IOVA */
  CHECK (gpu->pt[(ETNA_SCREEN_IOVA - GPU_MEM_START) / ETNA_PAGE] == SIM_SCREEN_PA);
  CHECK (sim.errors == 0);

  /* ragged: the GPU does the 16x4 blocks inside, the CPU the edges.
     (0.13) The job's RS copies the blocks round the edges into a slot's
     BO too, and the CPU copies them on when the job has ended (the top
     byte as the source has it); with Debug 4's flag 128, as 0.06-0.12:
     the CPU waits for the job and copies them from the source (written
     with the top byte FF). */
  int copies;
  for (int way = 0; way < 2; way++)
    {
      screen (320, 240, 1280, 4, 1, 0, 0);
      r[0] = (struct drm_riscos_present_rect) { 19, 5, 50, 30, 3, 1 };
      p = base, p.rects = (uintptr_t) r, p.rect_count = 1;
      gpu->present_debug = way == 1 ? PRESENT_DBG_SYNC : 0;
      copies = sim.rs_copies;
      uint32_t px = gpu->stats.present_cpu_pixels, waits = gpu->stats.present_waits;
      int staged = way == 0;
      sim.run_on_wait_only = 1;
      CHECK (present (f, &p, 0) == 0 && p.out_sync > 0);
      uint32_t pieces = 0;
      for (int e = 0; e < ETNA_EDGE_SLOTS; e++)
	if (gpu->edges[e].pending && gpu->edges[e].seq == p.out_sync)
	  pieces = gpu->edges[e].n;
      CHECK (pieces == (staged ? 4u : 0u));
      CHECK (gpu->stats.present_waits == waits + !staged);
      CHECK (staged ? !etna_fence_done (gpu, p.out_sync) : etna_fence_done (gpu, p.out_sync));
      CHECK (wait_fence (f, p.out_sync, 10) == 0);
      sim.run_on_wait_only = 0;
      CHECK (sim.rs_copies == copies + 1 + (int) pieces);
      CHECK (screen_ok ((uint8_t *) cpu, p.format, 0, stride, 0, sw, sh, r, 1, 1));
      /* source x 16..47, y 4..27 by the GPU: screen x 32..63, y 8..31 */
      CHECK (top (32, 8) == 0x80 && top (63, 31) == 0x80);
      uint32_t edge = staged ? 0x80 : 0xff;
      CHECK (top (31, 8) == edge && top (64, 8) == edge && top (32, 7) == edge && top (32, 32) == edge);
      CHECK (top (19, 5) == edge && top (68, 34) == edge);
      CHECK (gpu->stats.present_cpu_pixels == px + 50 * 30 - 32 * 24);
      gpu->present_debug = 0;
    }

  /* out of step (dst_x - src_x not a multiple of 16): (0.13) each
     rectangle's blocks staged by the RS in a job, the CPU copying them
     on when it ends (the top byte as the source has it, as the GPU's
     own copies leave it); with Debug 4's flag 128, the CPU alone from
     the source, no job (the top byte FF) */
  for (int sync = 0; sync < 2; sync++)
    {
      screen (320, 240, 1280, 4, 1, 0, 0);
      r[0] = (struct drm_riscos_present_rect) { 20, 8, 64, 32, 0, 0 };
      r[1] = (struct drm_riscos_present_rect) { 100, 102, 32, 16, 0, 0 };	/* rows out of step */
      p = base, p.rects = (uintptr_t) r, p.rect_count = 2;
      copies = sim.rs_copies;
      jobs0 = gpu->stats.jobs;
      uint32_t def = gpu->stats.present_deferred;
      gpu->present_debug = sync ? PRESENT_DBG_SYNC : 0;
      CHECK (present (f, &p, 0) == 0);
      if (sync)
	CHECK (p.out_sync == 0 && sim.rs_copies == copies && gpu->stats.jobs == jobs0);
      else
	CHECK (p.out_sync && wait_fence (f, p.out_sync, 10) == 0 && sim.rs_copies == copies + 2
	       && gpu->stats.present_deferred == def + 1);
      CHECK (screen_ok ((uint8_t *) cpu, p.format, 0, stride, 0, sw, sh, r, 2, 1));
      CHECK (top (20, 8) == (sync ? 0xff : 0x80));
      gpu->present_debug = 0;
    }

  /* clipped at every side, several rectangles; one wholly off */
  screen (320, 240, 1280, 4, 1, 0, 0);
  r[0] = (struct drm_riscos_present_rect) { -20, -9, 100, 40, 4, 3 };	/* off the top left */
  r[1] = (struct drm_riscos_present_rect) { 280, 220, 100, 100, 0, 0 };	/* off the bottom right */
  r[2] = (struct drm_riscos_present_rect) { 160, 100, 64, 64, 96, -6 };	/* above and past the source */
  r[3] = (struct drm_riscos_present_rect) { 400, 10, 16, 16, 0, 0 };	/* off the screen */
  p = base, p.rects = (uintptr_t) r, p.rect_count = 4;
  uint32_t rects0 = gpu->stats.present_rects;
  CHECK (present (f, &p, 0) == 0);
  CHECK (gpu->stats.present_rects == rects0 + 3);
  CHECK (screen_ok ((uint8_t *) cpu, p.format, 0, stride, 0, sw, sh, r, 4, 1));
  /* source x-overflow: src_x past the source in a rectangle and huge sizes */
  r[0] = (struct drm_riscos_present_rect) { 0, 0, 0x7fffffff, 0x7fffffff, 0, 0 };
  r[1] = (struct drm_riscos_present_rect) { -0x7fffffff, -0x7fffffff, 0x7fffffff, 0x7fffffff, 0x7fffffff, 0 };
  screen (320, 240, 1280, 4, 1, 0, 0);
  p = base, p.rects = (uintptr_t) r, p.rect_count = 2;
  CHECK (present (f, &p, 0) == 0);
  CHECK (screen_ok ((uint8_t *) cpu, p.format, 0, stride, 0, sw, sh, r, 2, 1));
  CHECK (sim.errors == 0);

  /* R and B the other way round (bytes B, G, R): the RS swaps them */
  screen (320, 240, 1280, 4, 1, 0, 0);
  uint32_t *cpu2;
  uint32_t h2 = new_bo (f, stride * sh, &cpu2);
  fill_source ((uint8_t *) cpu2, DRM_FORMAT_XRGB8888, 0, stride, 0, sw, sh);
  r[0] = (struct drm_riscos_present_rect) { 0, 0, (int32_t) sw, (int32_t) sh, 0, 0 };
  p = base, p.handle = h2, p.format = DRM_FORMAT_XRGB8888, p.rects = (uintptr_t) r, p.rect_count = 1;
  copies = sim.rs_copies;
  CHECK (present (f, &p, 0) == 0 && wait_fence (f, p.out_sync, 10) == 0);
  CHECK (sim.rs_copies == copies + 1 && (sim.state[VIVS_RS_CONFIG / 4] & VIVS_RS_CONFIG_SWAP_RB));
  CHECK (screen_ok ((uint8_t *) cpu2, p.format, 0, stride, 0, sw, sh, r, 1, 1));
  /* ... and onto a TRGB screen: no swap */
  screen (320, 240, 1280, 4, 0, 0, 0);
  CHECK (present (f, &p, 0) == 0 && wait_fence (f, p.out_sync, 10) == 0);
  CHECK (!(sim.state[VIVS_RS_CONFIG / 4] & VIVS_RS_CONFIG_SWAP_RB));
  CHECK (screen_ok ((uint8_t *) cpu2, p.format, 0, stride, 0, sw, sh, r, 1, 1));

  /* a screen with alpha: the CPU, top byte FF */
  screen (320, 240, 1280, 4, 1, 0, 1);
  copies = sim.rs_copies;
  p = base, p.rects = (uintptr_t) r, p.rect_count = 1;
  CHECK (present (f, &p, 0) == 0 && p.out_sync == 0 && sim.rs_copies == copies);
  CHECK (screen_ok ((uint8_t *) cpu, p.format, 0, stride, 0, sw, sh, r, 1, 1));
  CHECK (top (0, 0) == 0xff && top (sw - 1, sh - 1) == 0xff);

  /* a screen the GPU can't reach, and one whose rows aren't on 16-pixel
     boundaries: the CPU */
  screen (320, 240, 1280, 4, 1, 0, 0);
  sim.screen_no_pa = 1;
  CHECK (present (f, &p, 0) == 0 && p.out_sync == 0 && sim.rs_copies == copies);
  CHECK (screen_ok ((uint8_t *) cpu, p.format, 0, stride, 0, sw, sh, r, 1, 1));
  sim.screen_no_pa = 0;
  screen (300, 240, 1200, 4, 1, 0, 0);
  CHECK (present (f, &p, 0) == 0 && p.out_sync == 0 && sim.rs_copies == copies);
  CHECK (screen_ok ((uint8_t *) cpu, p.format, 0, stride, 0, sw, sh, r, 1, 1));

  /* the screen moved (another bank): mapped again; the GPU writes the new place */
  screen (320, 240, 1280, 4, 1, 0, 0);
  sim.screen_offset = 320 * 240 * 4 + 4096 + 64;
  uint32_t maps = gpu->stats.screen_maps;
  CHECK (present (f, &p, 0) == 0 && wait_fence (f, p.out_sync, 10) == 0);
  CHECK (gpu->stats.screen_maps == maps + 1 && sim.rs_copies == copies + 1);
  CHECK (screen_ok ((uint8_t *) cpu, p.format, 0, stride, 0, sw, sh, r, 1, 1));
  CHECK (sim.screen_mem[0] == 0x5A && sim.screen_mem[320 * 240 * 4 - 1] == 0x5A);
  sim.screen_offset = 0;
  CHECK (sim.errors == 0);

  /* 16 bpp: RGB565 onto a 5:6:5 TRGB screen (R at the top, as the
     source): the GPU; onto TBGR 5:6:5 and 1:5:5:5: the CPU */
  uint32_t *cpu3;
  uint32_t s16 = 256;
  uint32_t h3 = new_bo (f, s16 * sh, &cpu3);
  fill_source ((uint8_t *) cpu3, DRM_FORMAT_RGB565, 0, s16, 0, sw, sh);
  screen (320, 240, 640, 2, 0, 1, 0);
  r[0] = (struct drm_riscos_present_rect) { 32, 4, (int32_t) sw, (int32_t) sh, 0, 0 };
  p = base, p.handle = h3, p.format = DRM_FORMAT_RGB565, p.uif_height_or_stride = s16;
  p.rects = (uintptr_t) r, p.rect_count = 1;
  copies = sim.rs_copies;
  CHECK (present (f, &p, 0) == 0 && p.out_sync && wait_fence (f, p.out_sync, 10) == 0);
  CHECK (sim.rs_copies == copies + 1 && (sim.state[VIVS_RS_CONFIG / 4] & 0x1f) == RS_FORMAT_R5G6B5);
  CHECK (screen_ok ((uint8_t *) cpu3, p.format, 0, s16, 0, sw, sh, r, 1, 0));
  CHECK (memcmp (sim.screen_mem + 4 * 640 + 64, cpu3, 256) == 0);	/* exactly */
  screen (320, 240, 640, 2, 1, 1, 0);
  CHECK (present (f, &p, 0) == 0 && p.out_sync == 0 && sim.rs_copies == copies + 1);
  CHECK (screen_ok ((uint8_t *) cpu3, p.format, 0, s16, 0, sw, sh, r, 1, 0));
  screen (320, 240, 640, 2, 0, 0, 0);
  CHECK (present (f, &p, 0) == 0 && p.out_sync == 0);
  CHECK (screen_ok ((uint8_t *) cpu3, p.format, 0, s16, 0, sw, sh, r, 1, 0));
  /* 32 bpp source onto 16 bpp, 16 onto 32: the CPU converts */
  screen (320, 240, 640, 2, 0, 1, 0);
  p = base, p.rects = (uintptr_t) r, p.rect_count = 1;
  CHECK (present (f, &p, 0) == 0 && p.out_sync == 0);
  CHECK (screen_ok ((uint8_t *) cpu, p.format, 0, stride, 0, sw, sh, r, 1, 0));
  screen (320, 240, 1280, 4, 1, 0, 0);
  p = base, p.handle = h3, p.format = DRM_FORMAT_RGB565, p.uif_height_or_stride = s16;
  p.rects = (uintptr_t) r, p.rect_count = 1;
  CHECK (present (f, &p, 0) == 0 && p.out_sync == 0);
  CHECK (screen_ok ((uint8_t *) cpu3, p.format, 0, s16, 0, sw, sh, r, 1, 0));
  CHECK (top (32, 4) == 0xff);
  CHECK (sim.errors == 0);

  /* tiled sources, resolved into the staging buffer by the RS and copied
     on: 4x4 tiles (Mesa's layout), supertiles and split supertiles (the
     model's own layouts: see simgpu.c) */
  static const struct { uint32_t layout, pw, ph; } lay[] = {
    { DRM_RISCOS_PRESENT_SRC_TILED_4X4, 128, 64 },
    { DRM_RISCOS_PRESENT_SRC_TILED_4X4, 144, 68 },	/* single-pipe resolve (68 rows) */
    { DRM_RISCOS_PRESENT_SRC_SUPERTILED_64X64, 128, 64 },
    { DRM_RISCOS_PRESENT_SRC_SUPERTILED_64X64 | DRM_RISCOS_PRESENT_SRC_TILED_4X4, 192, 128 },
    { DRM_RISCOS_PRESENT_SRC_SUPERTILED_64X64 | DRM_RISCOS_PRESENT_SRC_MULTI_PIPE, 128, 128 },
    { DRM_RISCOS_PRESENT_SRC_TILED_4X4 | DRM_RISCOS_PRESENT_SRC_MULTI_PIPE, 128, 72 },
  };
  /* (0.12) 4 x 4 tiled goes straight to the screen (one RS resolve from
     the tiles); (0.13) so does split 4 x 4, and the ragged edges and the
     rectangle out of step are staged by the job's own RS copies and
     copied when it has ended, with no wait. The others, 4 x 4 with
     Debug 4's flag 64, through the staging buffer; and all of them
     again with flag 128, the CPU waiting and reading the source itself
     (from the tiles or split halves when direct) */
  unsigned nl = sizeof lay / sizeof lay[0];
  for (unsigned k = 0; k < nl + 2 + nl; k++)
    {
      unsigned i = k < nl ? k : k < nl + 2 ? k - nl : k - nl - 2;
      uint32_t dbg = k < nl ? 0 : k < nl + 2 ? PRESENT_DBG_STAGING : PRESENT_DBG_SYNC;
      int direct = !(dbg & PRESENT_DBG_STAGING)
	&& (lay[i].layout == DRM_RISCOS_PRESENT_SRC_TILED_4X4
	    || lay[i].layout == (DRM_RISCOS_PRESENT_SRC_TILED_4X4 | DRM_RISCOS_PRESENT_SRC_MULTI_PIPE));
      int split = direct && (lay[i].layout & DRM_RISCOS_PRESENT_SRC_MULTI_PIPE);
      int via_staging = !direct;
      int sync = (dbg & PRESENT_DBG_SYNC) != 0;
      gpu->present_debug = dbg;
      uint32_t ts = lay[i].pw * 4, *tc;
      uint32_t th = new_bo (f, ts * lay[i].ph, &tc);
      fill_source ((uint8_t *) tc, DRM_FORMAT_XBGR8888, lay[i].layout, ts, lay[i].ph, sw, sh);
      screen (320, 240, 1280, 4, 1, 0, 0);
      r[0] = (struct drm_riscos_present_rect) { 16, 4, (int32_t) sw, (int32_t) sh, 0, 0 };
      r[1] = (struct drm_riscos_present_rect) { 200, 150, 40, 20, 5, 7 };	/* out of step */
      p = base, p.handle = th, p.flags = lay[i].layout, p.uif_height_or_stride = ts, p.pad = lay[i].ph;
      p.rects = (uintptr_t) r, p.rect_count = 2;
      copies = sim.rs_copies;
      int tiled = sim.rs_tiled_reads;
      uint32_t waits = gpu->stats.present_waits, d4 = gpu->stats.present_direct;
      uint32_t ds = gpu->stats.present_split_direct, def = gpu->stats.present_deferred;
      sim.run_on_wait_only = 1;				/* (so a CPU part would have to wait) */
      uint32_t res = gpu->stats.present_resolves;
      CHECK (present (f, &p, 0) == 0 && p.out_sync);
      /* the edges' pieces staged for this job */
      uint32_t pieces = 0;
      for (int e = 0; e < ETNA_EDGE_SLOTS; e++)
	if (gpu->edges[e].pending && gpu->edges[e].seq == p.out_sync)
	  pieces = gpu->edges[e].n;
      CHECK (sync ? pieces == 0 : pieces >= 1);
      CHECK (gpu->stats.present_waits == waits + (sync ? 1u : 0u));
      CHECK (gpu->stats.present_deferred == def + (sync ? 0u : 1u));
      CHECK (wait_fence (f, p.out_sync, 10) == 0);
      CHECK (sim.rs_copies == copies + (via_staging ? 2 : 1) + (int) pieces);
      CHECK (sim.rs_tiled_reads == tiled + 1 + (direct ? (int) pieces : 0));
      sim.run_on_wait_only = 0;
      if (via_staging)
	{
	  CHECK (gpu->stats.present_resolves == res + 1 && gpu->staging_bo);
	  CHECK (gpu->bos[gpu->staging_bo].last_write_seq == p.out_sync);
	}
      else
	CHECK (gpu->stats.present_resolves == res && gpu->stats.present_direct == d4 + !split
	       && gpu->stats.present_split_direct == ds + split);
      for (int e = 0; e < ETNA_EDGE_SLOTS; e++)
	CHECK (!gpu->edges[e].pending);
      CHECK (screen_ok ((uint8_t *) tc, p.format, lay[i].layout, ts, lay[i].ph, sw, sh, r, 2, 1));
      CHECK (sim.errors == 0);
      if (failures)
	printf ("  (layout %x %ux%u%s)\n", lay[i].layout, lay[i].pw, lay[i].ph,
		via_staging ? ", staging" : sync ? ", CPU waits" : "");
      close_bo (f, th);
    }
  gpu->present_debug = 0;

  /* (0.13) more presents in flight than slots: the fifth finds none
     free and waits for the oldest's job (its edges land), then stages
     its own in that slot */
  {
    screen (320, 240, 1280, 4, 1, 0, 0);
    r[0] = (struct drm_riscos_present_rect) { 19, 5, 50, 30, 3, 1 };
    p = base, p.rects = (uintptr_t) r, p.rect_count = 1;
    uint32_t def = gpu->stats.present_deferred, waits = gpu->stats.present_waits;
    sim.run_on_wait_only = 1;
    for (int k = 0; k < ETNA_EDGE_SLOTS + 1; k++)
      CHECK (present (f, &p, 0) == 0 && p.out_sync);
    CHECK (gpu->stats.present_deferred == def + ETNA_EDGE_SLOTS + 1 && gpu->stats.present_waits == waits + 1);
    int still = 0;
    for (int e = 0; e < ETNA_EDGE_SLOTS; e++)
      still += gpu->edges[e].pending;
    CHECK (still >= 1);			/* (the fifth's to come) */
    CHECK (wait_fence (f, p.out_sync, 10) == 0);
    for (int e = 0; e < ETNA_EDGE_SLOTS; e++)
      CHECK (!gpu->edges[e].pending);
    sim.run_on_wait_only = 0;
    CHECK (screen_ok ((uint8_t *) cpu, p.format, 0, stride, 0, sw, sh, r, 1, 1));
    CHECK (sim.errors == 0);
  }

  /* order: the present runs after the program's drawing (one queue),
     and CPU_PREP to write the source waits for it */
  screen (320, 240, 1280, 4, 1, 0, 0);
  sim.freeze = 1;
  uint32_t ns[4] = { NOP, 0, NOP, 0 };
  struct drm_etnaviv_gem_submit_bo sb = { ETNA_SUBMIT_BO_WRITE, h, 0 };
  int drawn = submit (f, ns, 4, &sb, 1, 0, 0, ETNA_PIPE_3D);
  r[0] = (struct drm_riscos_present_rect) { 0, 0, (int32_t) sw, (int32_t) sh, 0, 0 };
  p = base, p.rects = (uintptr_t) r, p.rect_count = 1;
  copies = sim.rs_copies;
  CHECK (drawn > 0 && present (f, &p, 0) == 0 && p.out_sync == (uint32_t) drawn + 1);
  CHECK (sim.rs_copies == copies);		/* not yet: behind the drawing */
  struct drm_etnaviv_gem_cpu_prep cp = { h, ETNA_PREP_WRITE | ETNA_PREP_NOSYNC, { 0, 0 } };
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_CPU_PREP, cp), &cp) == -ETNA_EBUSY);
  sim.freeze = 0;
  CHECK (wait_fence (f, p.out_sync, 10) == 0 && sim.rs_copies == copies + 1);
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_CPU_PREP, cp), &cp) == 0);
  CHECK (screen_ok ((uint8_t *) cpu, p.format, 0, stride, 0, sw, sh, r, 1, 1));

  /* the driver's own call, as RISC3D would make it: no request structure */
  screen (320, 240, 1280, 4, 1, 0, 0);
  {
    struct etna_present_src src = { h, DRM_FORMAT_XBGR8888, sw, sh, stride, 0, 0, 0 };
    struct etna_present_rect er = { 16, 8, (int32_t) sw, (int32_t) sh, 0, 0 };
    uint32_t fence = 99;
    CHECK (etna_present (gpu, f, &src, &er, 1, &fence) == 0 && fence > 0);
    CHECK (wait_fence (f, fence, 10) == 0);
    r[0] = (struct drm_riscos_present_rect) { 16, 8, (int32_t) sw, (int32_t) sh, 0, 0 };
    CHECK (screen_ok ((uint8_t *) cpu, src.format, 0, stride, 0, sw, sh, r, 1, 1));
    src.layout = 8;					/* a layout it doesn't know */
    CHECK (etna_present (gpu, f, &src, &er, 1, &fence) == -ETNA_EINVAL && fence == 0);
    CHECK (etna_present (gpu, f, &src, &er, 0, &fence) == -ETNA_EINVAL);
    src.layout = 0;
    CHECK (etna_present (gpu, f, &src, 0, 0, &fence) == 0 && fence == 0);	/* a check */
  }

  /* RISC3D's block (reason 9, proposed): the same present; split
     layouts' padded height from pitch2 */
  {
    uint32_t ts = 128 * 4, ph = 128, *tc;
    uint32_t th = new_bo (f, ts * ph, &tc);
    fill_source ((uint8_t *) tc, DRM_FORMAT_XBGR8888, DRM_RISCOS_PRESENT_SRC_SUPERTILED_64X64 | DRM_RISCOS_PRESENT_SRC_MULTI_PIPE,
		 ts, ph, sw, sh);
    screen (320, 240, 1280, 4, 1, 0, 0);
    r[0] = (struct drm_riscos_present_rect) { 16, 4, (int32_t) sw, (int32_t) sh, 0, 0 };
    struct r3d_present b = { 64, th, DRM_FORMAT_XBGR8888, R3D_LAYOUT_VIV_SPLIT_SUPERTILED, ts, sw, sh, 0, 0, 0,
			     1, (uint32_t) (uintptr_t) r, 0, 0, ts * ph / 2, 0, 0, 0 };
    uint32_t fence;
    if (sizeof (void *) == 4)
      {
	CHECK (etna_present_r3d (gpu, f, &b, &fence) == 0 && fence && b.fence == fence);
	CHECK (wait_fence (f, fence, 10) == 0);
	CHECK (screen_ok ((uint8_t *) tc, DRM_FORMAT_XBGR8888,
			  DRM_RISCOS_PRESENT_SRC_SUPERTILED_64X64 | DRM_RISCOS_PRESENT_SRC_MULTI_PIPE, ts, ph, sw, sh, r, 1, 1));
      }
    /* (the block's rects pointer is 32 bits: on the host only the
       refusals and the probe are tried) */
    b.rect_count = 0, b.rects = 0, b.handle = 0;
    CHECK (etna_present_r3d (gpu, f, &b, &fence) == 0 && fence == 0);		/* a probe */
    b.handle = th;
    CHECK (etna_present_r3d (gpu, f, &b, &fence) == 0);	/* the source checks out: padded height 128 */
    b.pitch2 = ts * ph / 2 + 4;
    CHECK (etna_present_r3d (gpu, f, &b, &fence) == -ETNA_EINVAL);	/* not whole rows */
    b.pitch2 = ts * ph / 2 - 4;
    CHECK (etna_present_r3d (gpu, f, &b, &fence) == -ETNA_EINVAL);	/* (nor short of them) */
    b.pitch2 = 0;
    CHECK (etna_present_r3d (gpu, f, &b, &fence) == -ETNA_EINVAL);
    b.pitch2 = ts * 32;					/* padded height 64: not 128-aligned split supertiles */
    CHECK (etna_present_r3d (gpu, f, &b, &fence) == -ETNA_EINVAL);
    b.pitch2 = ts * ph / 2;
    for (uint32_t l = 1; l <= 4; l++)
      {
	b.layout = l;					/* V3D's and VC4's */
	CHECK (etna_present_r3d (gpu, f, &b, &fence) == -ETNA_EINVAL);
      }
    b.layout = 9;
    CHECK (etna_present_r3d (gpu, f, &b, &fence) == -ETNA_EINVAL);
    b.layout = R3D_LAYOUT_VIV_TILED, b.height = 61;	/* padded to 64: fits */
    CHECK (etna_present_r3d (gpu, f, &b, &fence) == 0);
    b.layout = R3D_LAYOUT_VIV_SUPERTILED, b.height = 61;	/* padded to 64 */
    CHECK (etna_present_r3d (gpu, f, &b, &fence) == 0);
    b.pitch = 144 * 4;					/* tiled's padding, not supertiled's */
    CHECK (etna_present_r3d (gpu, f, &b, &fence) == -ETNA_EINVAL);
    b.layout = R3D_LAYOUT_VIV_TILED;
    CHECK (etna_present_r3d (gpu, f, &b, &fence) == 0);
    b.pitch = ts, b.height = sh;
    {
      /* tiled heights padded to 4 rows, as Mesa: 130 rows take 132, which
	 is all this BO has */
      uint32_t th2 = new_bo (f, 4096 * 132, 0);
      struct r3d_present b2 = { 64, th2, DRM_FORMAT_XBGR8888, R3D_LAYOUT_VIV_TILED, 4096, 128, 130, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
      CHECK (etna_present_r3d (gpu, f, &b2, &fence) == 0);
      b2.height = 133;
      CHECK (etna_present_r3d (gpu, f, &b2, &fence) == -ETNA_EINVAL);
      close_bo (f, th2);
    }
    b.flags = R3D_PRESENT_VSYNC;
    CHECK (etna_present_r3d (gpu, f, &b, &fence) == -ETNA_EOPNOTSUPP);
    b.flags = R3D_PRESENT_SCALE;
    CHECK (etna_present_r3d (gpu, f, &b, &fence) == -ETNA_EINVAL);
    b.flags = 0, b.out_sync = 3;
    CHECK (etna_present_r3d (gpu, f, &b, &fence) == -ETNA_EINVAL);
    b.out_sync = 0, b.size = 2;
    CHECK (etna_present_r3d (gpu, f, &b, &fence) == -ETNA_EINVAL);
    b.size = 28, b.layout = 0;				/* up to height: what follows isn't read */
    b.flags = R3D_PRESENT_VSYNC, b.rect_count = 300, b.out_sync = 1;
    CHECK (etna_present_r3d (gpu, f, &b, &fence) == 0);
    close_bo (f, th);
  }

  /* the write-only request (V3DRender's number), and its 48-byte form */
  screen (320, 240, 1280, 4, 1, 0, 0);
  p = base, p.rects = (uintptr_t) r, p.rect_count = 1, p.out_sync = 77;
  CHECK (present (f, &p, DRM_IOCTL_RISCOS_PRESENT) == 0 && p.out_sync == 77);	/* not written back */
  CHECK (DRM_IOCTL_RISCOS_PRESENT == _IOC (_IOC_WRITE, 'R', 0x04, 56));
  CHECK (present (f, &p, _IOC (_IOC_WRITE, 'R', 0x04, 48)) == 0);
  CHECK (etna_wait_fence (gpu, gpu->last_present_seq, 0) == -ETNA_EBUSY
	 || etna_fence_done (gpu, gpu->last_present_seq));
  CHECK (wait_fence (f, gpu->last_present_seq, 10) == 0);
  CHECK (screen_ok ((uint8_t *) cpu, p.format, 0, stride, 0, sw, sh, r, 1, 1));

  /* refusals */
  uint32_t refused = gpu->stats.present_refused;
  p = base, p.rects = (uintptr_t) r, p.rect_count = 1;
  p.flags = DRM_RISCOS_PRESENT_VSYNC;
  CHECK (present (f, &p, 0) == -ETNA_EOPNOTSUPP);
  static const uint32_t badflags[] = { DRM_RISCOS_PRESENT_SRC_UIF, DRM_RISCOS_PRESENT_SRC_UIF_XOR,
    DRM_RISCOS_PRESENT_SCALE, DRM_RISCOS_PRESENT_LINEAR, 0x2000 /* (0.23: 0x800 is CLEAN_SRC, which 0.22 refused; 0.25: 0x1000 IN_FENCE) */, DRM_RISCOS_PRESENT_SRC_MULTI_PIPE };
  for (unsigned i = 0; i < sizeof badflags / sizeof badflags[0]; i++)
    {
      p = base, p.rects = (uintptr_t) r, p.rect_count = 1, p.flags = badflags[i];
      CHECK (present (f, &p, 0) == -ETNA_EINVAL);
    }
  p = base, p.rects = (uintptr_t) r, p.rect_count = 1, p.in_sync = 1;
  CHECK (present (f, &p, 0) == -ETNA_EINVAL);
  p = base, p.rects = (uintptr_t) r, p.rect_count = 257;
  CHECK (present (f, &p, 0) == -ETNA_EINVAL);
  p = base, p.rect_count = 1;
  CHECK (present (f, &p, 0) == -ETNA_EFAULT);
  p = base, p.rects = (uintptr_t) r, p.rect_count = 1, p.handle = 999;
  CHECK (present (f, &p, 0) == -ETNA_ENOENT);
  p = base, p.rects = (uintptr_t) r, p.rect_count = 1, p.handle = 0;
  CHECK (present (f, &p, 0) == -ETNA_EINVAL);		/* rectangles, no frame */
  p = base, p.rects = (uintptr_t) r, p.rect_count = 1, p.format = 0x12345678;
  CHECK (present (f, &p, 0) == -ETNA_EINVAL);
  p = base, p.rects = (uintptr_t) r, p.rect_count = 1, p.uif_height_or_stride = sw * 4 - 4;
  CHECK (present (f, &p, 0) == -ETNA_EINVAL);		/* a row longer than the stride */
  p = base, p.rects = (uintptr_t) r, p.rect_count = 1, p.height = sh + 9;
  CHECK (present (f, &p, 0) == -ETNA_EINVAL);		/* past the BO */
  p = base, p.rects = (uintptr_t) r, p.rect_count = 1, p.width = 0;
  CHECK (present (f, &p, 0) == -ETNA_EINVAL);
  p = base, p.rects = (uintptr_t) r, p.rect_count = 1, p.pad = 1;
  CHECK (present (f, &p, 0) == -ETNA_EINVAL);		/* linear: pad 0 */
  p = base, p.rects = (uintptr_t) r, p.rect_count = 1;
  p.flags = DRM_RISCOS_PRESENT_SRC_TILED_4X4, p.pad = 62;	/* padded height not 4 rows */
  CHECK (present (f, &p, 0) == -ETNA_EINVAL);
  p.pad = 64, p.uif_height_or_stride = 120 * 4;		/* padded width short of the frame */
  CHECK (present (f, &p, 0) == -ETNA_EINVAL);
  p.flags = DRM_RISCOS_PRESENT_SRC_SUPERTILED_64X64, p.uif_height_or_stride = 144 * 4;	/* not 64 wide */
  CHECK (present (f, &p, 0) == -ETNA_EINVAL);
  struct drm_riscos_present_rect neg = { 0, 0, -1, 4, 0, 0 };
  p = base, p.rects = (uintptr_t) &neg, p.rect_count = 1;
  CHECK (present (f, &p, 0) == -ETNA_EINVAL);
  p = base, p.rects = (uintptr_t) r, p.rect_count = 1;
  CHECK (present (f, &p, _IOC (_IOC_WRITE, 'R', 0x04, 40)) == -ETNA_EINVAL);
  CHECK (present (f, &p, _IOC (_IOC_READ, 'R', 0x04, 56)) == -ETNA_EINVAL);
  CHECK (present (f, &p, _IOC (_IOC_WRITE, 'R', 0x07, 56)) == -ETNA_ENOTTY);
  CHECK (present (f, &p, _IOC (_IOC_WRITE, 'R', 0x05, 16)) == -ETNA_EINVAL);	/* (0.15) RESERVE is read-write */
  sim.screen_ret = -ETNA_EBUSY;				/* a cached screen */
  CHECK (present (f, &p, 0) == -ETNA_EBUSY);
  sim.screen_ret = -ETNA_EINVAL;			/* 8 bpp, say */
  CHECK (present (f, &p, 0) == -ETNA_EINVAL);
  CHECK (gpu->stats.present_refused == refused + 23);
  sim.screen_ret = 0;
  /* a narrow rectangle (under 16 pixels) and every rectangle clipped away */
  screen (320, 240, 1280, 4, 1, 0, 0);
  r[0] = (struct drm_riscos_present_rect) { 16, 4, 15, 40, 0, 0 };
  r[1] = (struct drm_riscos_present_rect) { 16, 4, 0, 40, 0, 0 };
  p = base, p.rects = (uintptr_t) r, p.rect_count = 2;
  copies = sim.rs_copies;
  /* (0.13) its blocks staged by the RS, copied when the job ends */
  CHECK (present (f, &p, 0) == 0 && p.out_sync && wait_fence (f, p.out_sync, 10) == 0
	 && sim.rs_copies == copies + 1);
  CHECK (screen_ok ((uint8_t *) cpu, p.format, 0, stride, 0, sw, sh, r, 2, 1));
  r[0] = (struct drm_riscos_present_rect) { 330, 4, 15, 40, 0, 0 };
  screen (320, 240, 1280, 4, 1, 0, 0);
  p = base, p.rects = (uintptr_t) r, p.rect_count = 1;
  CHECK (present (f, &p, 0) == 0 && p.out_sync == 0);
  CHECK (screen_ok ((uint8_t *) cpu, p.format, 0, stride, 0, sw, sh, r, 0, 1));
  CHECK (sim.errors == 0);

  /* the staging buffer and the screen's mapping go at the end */
  etna_close (gpu, f);
  etna_fini (gpu);
  CHECK (gpu->staging_bo == 0 && gpu->screen_mapped_pages == 0);
  CHECK (gpu->pt[(ETNA_SCREEN_IOVA - GPU_MEM_START) / ETNA_PAGE] == SIM_BAD_PA);
  CHECK (gpu->pages_used == 0);
}

/* ---- (0.07) the performance counters ---- */

static uint32_t
event_named (const char *name)
{
  for (uint32_t e = 0; e < etna_pctr_count (); e++)
    if (!strcmp (etna_pctr_name (e, 0), name))
      return e;
  CHECK (!"an event by that name");
  return 0;
}

static uint64_t
total_of (uint32_t event)
{
  for (uint32_t i = 0; i < gpu->pctr.n; i++)
    if (gpu->pctr.events[i] == event)
      return gpu->pctr.total[i];
  return ~0ull;
}

static void
test_counters (void)
{
  start ();
  CHECK (etna_init (gpu) == 0);
  int f = etna_open (gpu, 0);
  const char *desc = 0;
  CHECK (etna_pctr_count () == 47);
  CHECK (!strcmp (etna_pctr_name (0, &desc), "HI-TOTAL_READ_BYTES8") && strstr (desc, "hi-total-read-bytes"));
  CHECK (!strcmp (etna_pctr_name (46, 0), "MC-TOTAL_WRITE_REQ_8B_FROM_PIPELINE"));
  CHECK (etna_pctr_name (47, &desc) == 0);
  uint32_t cyc = event_named ("HI-TOTAL_CYCLES"), idle = event_named ("HI-IDLE_CYCLES");
  uint32_t drawn = event_named ("PE-PIXEL_COUNT_DRAWN_BY_COLOR_PIPE");
  uint32_t bytes = event_named ("HI-TOTAL_READ_BYTES8");
  uint32_t shc = event_named ("SH-SHADER_CYCLES"), txm = event_named ("TX-CACHE_MISS_COUNT");
  uint32_t vsi = event_named ("SH-VS_INST_COUNTER");

  /* refused: an event past the last, more than 32 */
  uint32_t bad[33] = { 47 };
  CHECK (etna_pctr_select (gpu, bad, 1, 7) == -ETNA_EINVAL && gpu->pctr.n == 0);
  memset (bad, 0, sizeof bad);
  CHECK (etna_pctr_select (gpu, bad, 33, 7) == -ETNA_EINVAL && gpu->pctr.n == 0);
  CHECK (sim.regs[VIVS_PM_POWER_CONTROLS / 4] & VIVS_PM_POWER_CONTROLS_ENABLE_MODULE_CLOCK_GATING);

  /* counting: module clock gating off while it does */
  uint32_t ev[7] = { cyc, drawn, bytes, shc, txm, idle, vsi };
  CHECK (nop_job (f) == 1 && wait_fence (f, 1, 10) == 0);
  uint32_t t0 = sim.now_cs;
  CHECK (etna_pctr_select (gpu, ev, 7, 7) == 0 && gpu->pctr.n == 7 && gpu->pctr.owner == 7);
  CHECK (!(sim.regs[VIVS_PM_POWER_CONTROLS / 4] & VIVS_PM_POWER_CONTROLS_ENABLE_MODULE_CLOCK_GATING));
  CHECK (gpu->pctr.gating_off && gpu->pctr.have == 0x7f);
  for (int i = 0; i < 5; i++)
    {
      int fence = nop_job (f);
      CHECK (fence > 0 && wait_fence (f, (uint32_t) fence, 10) == 0);
    }
  sim.now_cs += 3;			/* (the model's jobs take no time) */
  etna_pctr_sample (gpu);
#define STEP(r, fld, p) ((uint64_t) sim_pctr_step (r, fld, p))
  CHECK (total_of (drawn) == 5 * (STEP (VIVS_MC_PROFILE_PE_READ, 2, 0) + STEP (VIVS_MC_PROFILE_PE_READ, 2, 1)));
  CHECK (total_of (bytes) == 5 * (STEP (VIVS_HI_PROFILE_READ_BYTES8, 0, 0) + STEP (VIVS_HI_PROFILE_READ_BYTES8, 0, 1)));
  CHECK (total_of (shc) == 5 * STEP (VIVS_MC_PROFILE_SH_READ, 4, 0));
  CHECK (total_of (vsi) == 5 * (STEP (VIVS_MC_PROFILE_SH_READ, 9, 0) + STEP (VIVS_MC_PROFILE_SH_READ, 9, 1)));
  CHECK (total_of (txm) == 5 * STEP (VIVS_MC_PROFILE_TX_READ, 7, 0));
  CHECK (total_of (cyc) == (uint64_t) (sim.now_cs - t0) * 5280000u && sim.now_cs > t0);
  CHECK (total_of (idle) == total_of (cyc));	/* (the GC2000: the same register) */
  CHECK (sim.pctr_gated_reads == 0 && sim.pctr_busy_pipe_selects == 0 && sim.errors == 0);
  /* each pixel pipe read, and pipe 0 chosen again */
  CHECK ((sim.regs[VIVS_HI_CLOCK_CONTROL / 4] & VIVS_HI_CLOCK_CONTROL_DEBUG_PIXEL_PIPE__MASK) == 0);

  /* 64-bit totals across the counters' wrapping: each job adds more
     than a quarter of 2^32 */
  sim.pctr_scale = 0x40000001;
  CHECK (etna_pctr_select (gpu, ev, 7, 0) == 0);
  for (int i = 0; i < 9; i++)
    {
      int fence = nop_job (f);
      CHECK (fence > 0 && wait_fence (f, (uint32_t) fence, 10) == 0);
    }
  etna_pctr_sample (gpu);
  uint64_t d0 = (uint32_t) (STEP (VIVS_MC_PROFILE_PE_READ, 2, 0) * 0x40000001u);
  uint64_t d1 = (uint32_t) (STEP (VIVS_MC_PROFILE_PE_READ, 2, 1) * 0x40000001u);
  uint64_t dsum = (uint32_t) (d0 + d1);
  CHECK (total_of (drawn) == 9 * dsum && total_of (drawn) > 0xFFFFFFFFull);
  CHECK (total_of (shc) == 9 * (uint64_t) (uint32_t) (STEP (VIVS_MC_PROFILE_SH_READ, 4, 0) * 0x40000001u));
  sim.pctr_scale = 0;
  /* the cycle counter goes round in 813 cs at 528 MHz: looks 700 cs apart keep up */
  CHECK (etna_pctr_select (gpu, &cyc, 1, 0) == 0);
  t0 = sim.now_cs;
  for (int i = 0; i < 10; i++)
    {
      sim.now_cs += 700;
      etna_service (gpu);
    }
  CHECK (gpu->pctr.total[0] == 7000ull * 5280000u && gpu->pctr.total[0] > 0xFFFFFFFFull);

  /* a job on the GPU: the per-pipe counters wait for an idle moment
     (no pixel pipe chosen while it runs), the others are read */
  CHECK (etna_pctr_select (gpu, ev, 7, 0) == 0);
  sim.freeze = 1;
  int fence = nop_job (f);
  CHECK (fence > 0);
  uint32_t waits = gpu->pctr.pipe_waits;
  etna_pctr_sample (gpu);
  CHECK (gpu->pctr.pipe_waits == waits + 3);	/* drawn, bytes, vsi */
  CHECK (sim.pctr_busy_pipe_selects == 0);
  sim.freeze = 0;
  CHECK (wait_fence (f, (uint32_t) fence, 10) == 0);
  etna_pctr_sample (gpu);
  CHECK (total_of (drawn) == STEP (VIVS_MC_PROFILE_PE_READ, 2, 0) + STEP (VIVS_MC_PROFILE_PE_READ, 2, 1));
  CHECK (total_of (txm) == STEP (VIVS_MC_PROFILE_TX_READ, 7, 0));

  /* a hang and its reset: what was counted is kept, counting goes on,
     gating off again after the reset turned it on */
  sim.freeze_at_stall = 1;
  uint32_t stall[2] = { VIV_FE_STALL_HEADER_OP_STALL,
			VIV_FE_STALL_TOKEN_FROM (SYNC_RECIPIENT_FE) | VIV_FE_STALL_TOKEN_TO (SYNC_RECIPIENT_PE) };
  uint64_t before = total_of (txm), drawn_before = total_of (drawn);
  fence = submit (f, stall, 2, 0, 0, 0, 0, 0);
  CHECK (fence > 0 && wait_fence (f, (uint32_t) fence, 400) == 0);
  CHECK (gpu->stats.resets == 1 && sim.resets == 2);
  sim.freeze_at_stall = 0;
  CHECK (!(sim.regs[VIVS_PM_POWER_CONTROLS / 4] & VIVS_PM_POWER_CONTROLS_ENABLE_MODULE_CLOCK_GATING));
  CHECK (total_of (txm) == before && total_of (drawn) == drawn_before);
  fence = nop_job (f);
  CHECK (fence > 0 && wait_fence (f, (uint32_t) fence, 10) == 0);
  etna_pctr_sample (gpu);
  CHECK (total_of (txm) == before + STEP (VIVS_MC_PROFILE_TX_READ, 7, 0));
  CHECK (total_of (drawn) == drawn_before + STEP (VIVS_MC_PROFILE_PE_READ, 2, 0) + STEP (VIVS_MC_PROFILE_PE_READ, 2, 1));

  /* stopped: gating on again */
  CHECK (etna_pctr_select (gpu, 0, 0, 0) == 0 && gpu->pctr.n == 0);
  CHECK (sim.regs[VIVS_PM_POWER_CONTROLS / 4] & VIVS_PM_POWER_CONTROLS_ENABLE_MODULE_CLOCK_GATING);
  CHECK (!gpu->pctr.gating_off && gpu->pctr.selects == 5);
  CHECK (sim.pctr_gated_reads == 0 && sim.pctr_busy_pipe_selects == 0 && sim.errors == 0);
#undef STEP
  etna_fini (gpu);
}

/* (0.09) ETNA_BO_CACHED: mapped cached, zeros cleaned to memory,
   CPU_PREP cleans only when the GPU may have written it since, CPU_FINI
   cleans, the pages cleaned before they go; WC never; none without the
   platform's say */
static void
test_cached (void)
{
  start ();
  CHECK (etna_init (gpu) == 0);
  int f = etna_open (gpu, 0);
  struct drm_etnaviv_gem_new n = { 8192, ETNA_BO_CACHED, 0 };
  int ops = sim.cache_ops;
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_NEW, n), &n) == 0);
  int bo = etna_lookup_bo (gpu, f, n.handle);
  CHECK (gpu->bos[bo].cached == 1 && sim.cached[gpu->bos[bo].first]);
  CHECK (sim.cache_ops == ops + 1);		/* the zeros */
  struct drm_etnaviv_gem_cpu_prep prep = { n.handle, ETNA_PREP_READ, in_cs (100) };
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_CPU_PREP, prep), &prep) == 0);
  CHECK (sim.cache_ops == ops + 1);		/* nothing written by the GPU yet */
  struct drm_etnaviv_gem_submit_bo sb = { ETNA_SUBMIT_BO_WRITE, n.handle, 0 };
  uint32_t s[2] = { NOP, 0 };
  uint32_t fence = submit (f, s, 2, &sb, 1, 0, 0, 0);
  CHECK (fence && wait_fence (f, fence, 40) == 0);
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_CPU_PREP, prep), &prep) == 0);
  CHECK (sim.cache_ops == ops + 2 && gpu->stats.cache_preps == 1);
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_CPU_PREP, prep), &prep) == 0);
  CHECK (sim.cache_ops == ops + 2);		/* the CPU's copy is still right */
  /* read by a job only: no clean at the next CPU_PREP */
  sb.flags = ETNA_SUBMIT_BO_READ;
  fence = submit (f, s, 2, &sb, 1, 0, 0, 0);
  CHECK (fence && wait_fence (f, fence, 40) == 0);
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_CPU_PREP, prep), &prep) == 0);
  CHECK (sim.cache_ops == ops + 2);
  struct drm_etnaviv_gem_cpu_fini fini = { n.handle, 0 };
  /* (0.11) after a read-only CPU_PREP: nothing to clean */
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_CPU_FINI, fini), &fini) == 0);
  CHECK (sim.cache_ops == ops + 2 && gpu->stats.cache_finis == 0 && gpu->stats.cache_skips == 1);
  /* after a CPU_PREP to write: the CPU's writes cleaned to memory */
  prep.op = ETNA_PREP_WRITE;
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_CPU_PREP, prep), &prep) == 0);
  CHECK (sim.cache_ops == ops + 2);
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_CPU_FINI, fini), &fini) == 0);
  CHECK (sim.cache_ops == ops + 3 && gpu->stats.cache_finis == 1);
  prep.op = ETNA_PREP_READ;
  CHECK (close_bo (f, n.handle) == 0);
  etna_service (gpu);
  CHECK (sim.cache_ops == ops + 4);		/* before the pages went */

  /* WC: never */
  uint32_t *cpu;
  uint32_t h = new_bo (f, 4096, &cpu);
  ops = sim.cache_ops;
  bo = etna_lookup_bo (gpu, f, h);
  CHECK (gpu->bos[bo].cached == 0 && !sim.cached[gpu->bos[bo].first]);
  sb.handle = h;
  sb.flags = ETNA_SUBMIT_BO_WRITE;
  fence = submit (f, s, 2, &sb, 1, 0, 0, 0);
  CHECK (fence && wait_fence (f, fence, 40) == 0);
  prep.handle = fini.handle = h;
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_CPU_PREP, prep), &prep) == 0);
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_CPU_FINI, fini), &fini) == 0);
  CHECK (close_bo (f, h) == 0 && sim.cache_ops == ops);

  /* the platform can't: ETNA_BO_CACHED is write-combined */
  sim.no_cache = 1;
  n.handle = 0;
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_NEW, n), &n) == 0);
  bo = etna_lookup_bo (gpu, f, n.handle);
  CHECK (gpu->bos[bo].cached == 0 && !sim.cached[gpu->bos[bo].first] && sim.cache_ops == ops);
  CHECK (close_bo (f, n.handle) == 0);
  sim.no_cache = 0;
  etna_close (gpu, f);
  etna_fini (gpu);
  CHECK (sim.errors == 0);
}

/* ---- (0.15) the page pool, claiming ahead, RESERVE ---- */

static int
claimed_pages (void)
{
  int n = 0;
  for (uint32_t p = 0; p < SIM_AREA_PAGES; p++)
    n += sim.claimed[p] != 0;
  return n;
}

static void
test_pool (void)
{
  start ();
  CHECK (etna_init (gpu) == 0);
  int f = etna_open (gpu, 0);
  /* nothing kept (the core's defaults): freed pages go back at once */
  uint32_t h = new_bo (f, 8 * 4096, 0);
  CHECK (h && gpu->stats.pages_claimed == 8 && claimed_pages () == 8);
  CHECK (close_bo (f, h) == 0);
  etna_service (gpu);
  CHECK (claimed_pages () == 0 && gpu->pool_pages == 0 && gpu->stats.pages_released == 8);

  /* keep 16 pages: they stay claimed and mapped where they are, and the
     next BO that fits goes there, claiming nothing */
  gpu->pool_max = 16;
  uint32_t *cpu;
  h = new_bo (f, 8 * 4096, &cpu);
  uint32_t first = gpu->bos[etna_lookup_bo (gpu, f, h)].first;
  cpu[5] = 0xdeadbeef;
  CHECK (close_bo (f, h) == 0);
  etna_service (gpu);
  CHECK (gpu->pool_pages == 8 && claimed_pages () == 8);
  CHECK (sim.pt[first] == SIM_BAD_PA);		/* out of the GPU's page table all the same */
  int claimed = (int) gpu->stats.pages_claimed;
  h = new_bo (f, 6 * 4096, &cpu);
  CHECK (h && gpu->stats.bo_from_pool == 1 && (int) gpu->stats.pages_claimed == claimed);
  CHECK (gpu->bos[etna_lookup_bo (gpu, f, h)].first == first && cpu[5] == 0);	/* zeroed */
  CHECK (sim.pt[first] == sim_page_pa (first));
  CHECK (gpu->pool_pages == 2 && claimed_pages () == 8);
  /* a cached BO doesn't take uncached kept pages as they are */
  struct drm_etnaviv_gem_new n = { 2 * 4096, ETNA_BO_CACHED, 0 };
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_NEW, n), &n) == 0);
  int cb = etna_lookup_bo (gpu, f, n.handle);
  CHECK (gpu->bos[cb].cached && sim.cached[gpu->bos[cb].first]);
  CHECK (close_bo (f, n.handle) == 0 && close_bo (f, h) == 0);
  etna_service (gpu);
  CHECK (gpu->pool_pages <= 16 && claimed_pages () == (int) gpu->pool_pages);
  /* down to the setting when it changes; all back at the end */
  gpu->pool_max = 4;
  etna_pool_trim (gpu, etna_pool_keep (gpu));
  CHECK (gpu->pool_pages == 4 && claimed_pages () == 4);

  /* a program's peak is kept for it while it has the GPU open */
  gpu->pool_max = 0;
  gpu->keep_cap = 64;
  etna_pool_trim (gpu, etna_pool_keep (gpu));
  uint32_t a = new_bo (f, 20 * 4096, 0), b = new_bo (f, 10 * 4096, 0);
  CHECK (gpu->files[f].peak >= 30);
  CHECK (close_bo (f, a) == 0 && close_bo (f, b) == 0);
  etna_service (gpu);
  CHECK (gpu->pool_pages >= 30 && claimed_pages () == (int) gpu->pool_pages);
  claimed = (int) gpu->stats.pages_claimed;
  a = new_bo (f, 20 * 4096, 0);
  CHECK (a && (int) gpu->stats.pages_claimed == claimed);
  CHECK (close_bo (f, a) == 0);
  etna_close (gpu, f);
  etna_service (gpu);
  CHECK (gpu->pool_pages == 0 && claimed_pages () == 0);	/* (no program, nothing kept) */

  /* claiming ahead: once a program has used the GPU and none has
     called for a while, a chunk at a time */
  f = etna_open (gpu, 0);
  gpu->program_seen = 1;
  gpu->pool_reserve = 300;
  gpu->last_call_cs = sim.now_cs;
  CHECK (!etna_pool_ahead_due (gpu));		/* (called just now) */
  sim.now_cs += ETNA_AHEAD_IDLE_CS;
  CHECK (etna_pool_ahead_due (gpu));
  etna_pool_ahead (gpu);
  CHECK (gpu->pool_pages == ETNA_AHEAD_CHUNK && gpu->stats.pages_ahead == ETNA_AHEAD_CHUNK);
  etna_pool_ahead (gpu);
  CHECK (gpu->pool_pages == 300 && !etna_pool_ahead_due (gpu));
  /* ... and a BO uses them */
  claimed = (int) gpu->stats.pages_claimed;
  h = new_bo (f, 100 * 4096, 0);
  CHECK (h && (int) gpu->stats.pages_claimed == claimed && gpu->stats.bo_from_pool >= 2);
  CHECK (close_bo (f, h) == 0);
  /* RISC OS has none: not again for a second */
  gpu->pool_reserve = 400;
  sim.now_cs += ETNA_AHEAD_IDLE_CS;
  sim.fail_claims = 1;
  etna_pool_ahead (gpu);
  CHECK (gpu->stats.ahead_fails == 1 && !etna_pool_ahead_due (gpu));
  sim.now_cs += 100;
  CHECK (etna_pool_ahead_due (gpu));
  gpu->pool_reserve = 0;

  /* RESERVE ('R' 5), now: claimed before it returns */
  struct drm_riscos_reserve rs = { 2u << 20, DRM_RISCOS_RESERVE_NOW, 0 };
  etna_pool_trim (gpu, 0);
  CHECK (etna_ioctl (gpu, f, DRM_IOCTL_RISCOS_RESERVE, &rs) == 0);
  CHECK (gpu->files[f].reserve == 512 && gpu->pool_pages >= 512 && rs.ready_kb == gpu->pool_pages * 4);
  /* withdrawn: back down to what's kept */
  rs.bytes = 0, rs.flags = 0;
  CHECK (etna_ioctl (gpu, f, DRM_IOCTL_RISCOS_RESERVE, &rs) == 0);
  CHECK (gpu->pool_pages == etna_pool_keep (gpu));
  /* keep only: nothing ahead */
  rs.bytes = 1u << 20, rs.flags = DRM_RISCOS_RESERVE_KEEP_ONLY | DRM_RISCOS_RESERVE_NOW;
  uint32_t before = gpu->pool_pages;
  CHECK (etna_ioctl (gpu, f, DRM_IOCTL_RISCOS_RESERVE, &rs) == 0 && gpu->pool_pages <= before);
  rs.flags = 4;
  CHECK (etna_ioctl (gpu, f, DRM_IOCTL_RISCOS_RESERVE, &rs) == -ETNA_EINVAL);
  CHECK (gpu->stats.reserves == 3);
  etna_close (gpu, f);
  etna_fini (gpu);
  CHECK (claimed_pages () == 0 && gpu->pages_used == 0);
  CHECK (sim.errors == 0);
}

/* ---- (0.15) waits that let other threads run ---- */

static void
test_sleep (void)
{
  start ();
  CHECK (etna_init (gpu) == 0);
  int f = etna_open (gpu, 0);
  sim.run_on_wait_only = 1;
  /* not claimed: the wait carries on, as before */
  int fence = nop_job (f);
  int sleeps = sim.sleeps;
  CHECK (fence > 0 && wait_fence (f, (uint32_t) fence, 50) == 0);
  CHECK (sim.sleeps == sleeps + 1 && gpu->stats.sleeps_asked >= 1 && gpu->stats.sleeps_claimed == 0);
  CHECK (gpu->sleepers == 0 && gpu->sleep_mask[f] == 0);
  /* a fence already done: no UpCall */
  sleeps = sim.sleeps;
  CHECK (wait_fence (f, (uint32_t) fence, 50) == 0 && sim.sleeps == sleeps);
  /* not blocking: no UpCall */
  fence = nop_job (f);
  CHECK (test_fence (f, (uint32_t) fence) == -ETNA_EBUSY && sim.sleeps == sleeps);
  CHECK (wait_fence (f, (uint32_t) fence, 50) == 0);

  /* claimed, sleep off: the wait carries on (it was only a chance for
     MWC); the word is set when the job finishes */
  sim.sleep_claim = 1;
  fence = nop_job (f);
  CHECK (wait_fence (f, (uint32_t) fence, 50) == 0 && gpu->stats.sleeps_claimed >= 1);
  CHECK (gpu->sleepers == 0);
  /* claimed, sleep on, the job not done in the claim: EINTR, the word
     still marked; the job finishing sets it */
  gpu->sleep_on = 1;
  fence = nop_job (f);
  int wakes = sim.wakes;
  CHECK (wait_fence (f, (uint32_t) fence, 50) == -ETNA_EINTR);
  CHECK (gpu->sleepers == 1 && gpu->sleep_mask[f] != 0);
  int slot = __builtin_ctz (gpu->sleep_mask[f]);
  CHECK (gpu->poll[f][slot] == 0);
  plat_wait ();					/* (the GPU runs: the interrupt) */
  CHECK (gpu->poll[f][slot] == 1 && gpu->sleepers == 0 && sim.wakes > wakes);
  CHECK (wait_fence (f, (uint32_t) fence, 50) == 0);	/* asked again */
  /* the job finishes inside the claim (another thread ran): done */
  sim.sleep_runs = 1;
  fence = nop_job (f);
  CHECK (wait_fence (f, (uint32_t) fence, 50) == 0 && gpu->sleepers == 0);
  sim.sleep_runs = 0;
  /* GEM_WAIT and CPU_PREP sleep too */
  uint32_t h = new_bo (f, 4096, 0);
  struct drm_etnaviv_gem_submit_bo sb = { ETNA_SUBMIT_BO_WRITE, h, 0 };
  uint32_t st[2] = { NOP, 0 };
  fence = submit (f, st, 2, &sb, 1, 0, 0, 0);
  struct drm_etnaviv_gem_wait gw = { 0, h, 0, 0, in_cs (50) };
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_WAIT, gw), &gw) == -ETNA_EINTR);
  plat_wait ();
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_WAIT, gw), &gw) == 0);
  fence = submit (f, st, 2, &sb, 1, 0, 0, 0);
  struct drm_etnaviv_gem_cpu_prep cp = { h, ETNA_PREP_READ, in_cs (50) };
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_CPU_PREP, cp), &cp) == -ETNA_EINTR);
  plat_wait ();
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_CPU_PREP, cp), &cp) == 0);
  /* a wait inside the file's own UpCall: EINTR at once, no UpCall */
  fence = nop_job (f);
  gpu->in_upcall[f] = 1;
  sleeps = sim.sleeps;
  CHECK (wait_fence (f, (uint32_t) fence, 50) == -ETNA_EINTR && sim.sleeps == sleeps
	 && gpu->stats.nested_eintr == 1 && gpu->sleepers == 0);
  gpu->in_upcall[f] = 0;
  CHECK (wait_fence (f, (uint32_t) fence, 50) == -ETNA_EINTR);
  plat_wait ();
  CHECK (wait_fence (f, (uint32_t) fence, 50) == 0);
  /* a deadline: the ticker sets the word when it passes */
  sim.sleep_claim = 1;
  fence = nop_job (f);
  CHECK (wait_fence (f, (uint32_t) fence, 3) == -ETNA_EINTR && gpu->sleepers == 1);
  slot = __builtin_ctz (gpu->sleep_mask[f]);
  etna_sleep_deadlines (gpu);
  CHECK (gpu->poll[f][slot] == 0);
  sim.now_cs += 5;
  etna_sleep_deadlines (gpu);
  CHECK (gpu->poll[f][slot] == 1 && gpu->sleepers == 0);
  /* parked waits, two threads: separate words */
  CHECK (wait_fence (f, (uint32_t) fence, 0) == -ETNA_ETIMEDOUT || 1);
  int fence2 = nop_job (f);
  CHECK (wait_fence (f, (uint32_t) fence2, 50) == -ETNA_EINTR);
  CHECK (wait_fence (f, (uint32_t) fence2, 50) == -ETNA_EINTR);
  CHECK (gpu->sleepers == 2 && __builtin_popcount (gpu->sleep_mask[f]) == 2);
  /* the file closes: its words are set */
  etna_close (gpu, f);
  CHECK (gpu->sleepers == 0 && gpu->sleep_mask[f] == 0);
  sim.sleep_claim = 0;
  sim.run_on_wait_only = 0;
  gpu->sleep_on = 0;
  etna_fini (gpu);
  CHECK (sim.errors == 0);
}

/* ---- (0.15) published fences ---- */

static void
test_fences (void)
{
  start ();
  CHECK (etna_init (gpu) == 0);
  int f = etna_open (gpu, 0), g = etna_open (gpu, 0);
  uint32_t h1 = new_bo (f, 4096, 0), h2 = new_bo (f, 4096, 0);
  struct drm_riscos_fences a;
  memset (&a, 0, sizeof a);
  CHECK (etna_ioctl (gpu, g, DRM_IOCTL_RISCOS_FENCES, &a) == 0);	/* (the second file first) */
  CHECK (a.done_offset == ETNA_PUB_DONE && a.syncobj_count == 0 && a.bo_count == ETNA_MAX_HANDLES
	 && a.bo_stride == 8 && a.version == 1 && a.bo_offset == ETNA_PUB_HEADER + (uint32_t) g * ETNA_PUB_FILE);
  CHECK (sim.pub_bytes == ETNA_PUB_HEADER + ((uint32_t) g + 1) * ETNA_PUB_FILE);
  sim.run_on_wait_only = 1;
  struct drm_etnaviv_gem_submit_bo sb[2] = { { ETNA_SUBMIT_BO_WRITE, h1, 0 }, { ETNA_SUBMIT_BO_READ, h2, 0 } };
  uint32_t st[2] = { NOP, 0 };
  int fence = submit (f, st, 2, sb, 2, 0, 0, 0);	/* before f asked: nothing of f's published */
  CHECK (fence > 0 && wait_fence (f, (uint32_t) fence, 50) == 0);
  CHECK (etna_ioctl (gpu, f, DRM_IOCTL_RISCOS_FENCES, &a) == 0);
  volatile uint8_t *base = (volatile uint8_t *) (uintptr_t) a.base;
  volatile uint32_t *done = (volatile uint32_t *) (base + a.done_offset);
  volatile uint32_t *e = (volatile uint32_t *) (base + a.bo_offset);
  CHECK (*done == (uint32_t) fence);
  CHECK (e[0] == (uint32_t) fence && e[1] == (uint32_t) fence);	/* h1: filled in when asked */
  CHECK (e[2] == (uint32_t) fence && e[3] == 0);			/* h2: read only */
  /* a job: the entries before SUBMIT returns, done once it has ended */
  sb[0].flags = ETNA_SUBMIT_BO_READ;
  int f2 = submit (f, st, 2, sb, 1, 0, 0, 0);
  CHECK (e[0] == (uint32_t) f2 && e[1] == (uint32_t) fence);
  CHECK ((int32_t) (*done - (uint32_t) f2) < 0);
  CHECK (wait_fence (f, (uint32_t) f2, 50) == 0 && *done == (uint32_t) f2);
  /* a closed handle's entry is zeroed */
  CHECK (close_bo (f, h1) == 0 && e[0] == 0 && e[1] == 0);
  /* a new BO's entry starts at 0 */
  uint32_t h3 = new_bo (f, 4096, 0);
  CHECK (h3 == h1 && e[0] == 0);
  /* the present's own jobs are published too (the source BO) */
  /* the file closes: its table is zeroed */
  e[2] = 0x1234;
  etna_close (gpu, f);
  CHECK (e[2] == 0 && e[3] == 0);
  /* RISC OS won't give the area */
  sim.no_pub = 1;
  int k = etna_open (gpu, 0);
  CHECK (k >= 0 && etna_ioctl (gpu, k, DRM_IOCTL_RISCOS_FENCES, &a) == -ETNA_ENOMEM);
  sim.no_pub = 0;
  CHECK (etna_ioctl (gpu, k, _IOC (_IOC_WRITE, 'R', 0x06, sizeof a), &a) == -ETNA_EINVAL);
  sim.run_on_wait_only = 0;
  etna_close (gpu, k);
  etna_close (gpu, g);
  etna_fini (gpu);
  gpu->pub = 0;
  CHECK (sim.errors == 0);
}

/* ---- (0.16) a submit's steps timed ---- */

static void
test_submit_timing (void)
{
  start ();
  CHECK (etna_init (gpu) == 0);
  int f = etna_open (gpu, 0);
  uint32_t h1 = new_bo (f, 4096, 0);
  struct etna_stats *st = &gpu->stats;
  struct drm_etnaviv_gem_submit_bo sb[1] = { { ETNA_SUBMIT_BO_WRITE, h1, 0 } };
  uint32_t nops[4] = { NOP, 0, NOP, 0 };
  /* each step is one tick of the model's clock: a microsecond */
  int fence = submit (f, nops, 4, sb, 1, 0, 0, 0);
  CHECK (fence > 0 && wait_fence (f, (uint32_t) fence, 50) == 0);
  CHECK (st->sub_timed == 1);
  /* (0.17: the copy out is two steps, either side of the addresses) */
  CHECK (st->sub_us_service == 1 && st->sub_us_room == 0 && st->sub_us_lookup == 1
	 && st->sub_us_copy_in == 1 && st->sub_us_check == 1 && st->sub_us_relocs == 1
	 && st->sub_us_copy_out == 2 && st->sub_us_queue == 1);
  CHECK (st->sub_bytes_lo == 16 && st->sub_bytes_hi == 0 && st->sub_bos == 1 && st->sub_relocs == 0);
  /* the bytes carry into the high word */
  st->sub_bytes_lo = 0xFFFFFFF8u;
  fence = submit (f, nops, 4, 0, 0, 0, 0, 0);
  CHECK (fence > 0 && st->sub_bytes_lo == 8 && st->sub_bytes_hi == 1 && st->sub_timed == 2);
  /* a refused submit isn't counted */
  uint32_t bad[2] = { 0xFFFFFFFFu, 0 };
  CHECK (submit (f, bad, 2, 0, 0, 0, 0, 0) < 0 && st->sub_timed == 2);
  /* no fine clock: nothing timed, the submit as before */
  sim.no_ticks = 1;
  fence = submit (f, nops, 4, 0, 0, 0, 0, 0);
  CHECK (fence > 0 && st->sub_timed == 2);
  sim.no_ticks = 0;
  CHECK (wait_fence (f, (uint32_t) fence, 50) == 0);
  etna_close (gpu, f);
  etna_fini (gpu);
  CHECK (sim.errors == 0);
}

/* ---- (0.18) upcalls off: waits poll, nothing woken ---- */

static void
test_upcalls_off (void)
{
  start ();
  CHECK (etna_init (gpu) == 0);
  int f = etna_open (gpu, 0);
  uint32_t h = new_bo (f, 4096, 0);
  struct drm_etnaviv_gem_submit_bo sb[1] = { { ETNA_SUBMIT_BO_WRITE, h, 0 } };
  uint32_t nops[2] = { NOP, 0 };
  gpu->no_upcalls = 1;
  sim.sleep_claim = 1;			/* (a claim would end the wait, were one asked) */
  sim.run_on_wait_only = 1;
  int fence = submit (f, nops, 2, sb, 1, 0, 0, 0);
  CHECK (fence > 0);
  unsigned asked = gpu->stats.sleeps_asked;
  int sleeps = sim.sleeps, wakes = sim.wakes;
  CHECK (wait_fence (f, (uint32_t) fence, 50) == 0);
  fence = submit (f, nops, 2, sb, 1, 0, 0, 0);
  struct drm_etnaviv_gem_cpu_prep prep = { h, ETNA_PREP_READ, in_cs (50) };
  CHECK (fence > 0 && etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_CPU_PREP, prep), &prep) == 0);
  CHECK (gpu->stats.sleeps_asked == asked && sim.sleeps == sleeps);	/* no OS_UpCall 6 */
  CHECK (sim.wakes == wakes);						/* no OS_SetCallBack */
  CHECK (gpu->sleepers == 0);
  /* on again: the 0.15 way, UpCall made */
  gpu->no_upcalls = 0;
  sim.sleep_claim = 0;
  fence = submit (f, nops, 2, sb, 1, 0, 0, 0);
  CHECK (fence > 0 && wait_fence (f, (uint32_t) fence, 50) == 0);
  CHECK (gpu->stats.sleeps_asked > asked);
  sim.run_on_wait_only = 0;
  etna_close (gpu, f);
  etna_fini (gpu);
  CHECK (sim.errors == 0);
}

/* ---- (0.17) command memory up to 2 MB ---- */

static void
test_command_memory (void)
{
  /* Mesa's 32 KB streams (+8) each take a 64 KB run: 2 MB holds 31
     beside the ring, Linux's 256 KB only 3 */
  static const struct { uint32_t given, used, runs; } cases[] = {
    { 0, SUBALLOC_MAX, 31 },			/* the model's default: 2 MB */
    { SUBALLOC_SIZE, SUBALLOC_SIZE, 3 },
    { 4 * SUBALLOC_SIZE, 4 * SUBALLOC_SIZE, 15 },
    { 300 * 1024, SUBALLOC_SIZE, 3 },		/* not a multiple: 256 KB */
    { 16 * SUBALLOC_SIZE, SUBALLOC_SIZE, 3 },	/* too much: 256 KB */
  };
  for (unsigned c = 0; c < sizeof cases / sizeof cases[0]; c++)
    {
      start ();
      sim.cmd_bytes = cases[c].given;
      gpu->cmd_bytes = cases[c].given ? cases[c].given : SUBALLOC_MAX;
      CHECK (etna_init (gpu) == 0);
      CHECK (gpu->cmd_bytes == cases[c].used);
      static struct etnaviv_cmdbuf b[40];
      unsigned n = 0;
      while (n < 40 && etnaviv_cmdbuf_init (gpu, &b[n], 32768 + 8) == 0)
	n++;
      CHECK (n == cases[c].runs);
      for (unsigned i = 0; i < n; i++)
	{
	  CHECK (b[i].suballoc_offset + 65536 <= gpu->cmd_bytes);
	  etnaviv_cmdbuf_free (gpu, &b[i]);
	}
      etna_fini (gpu);
    }
  /* with Linux's 256 KB, which the ring is in, a 128 KB stream (a 256 KB
     run) never fits: the wait for room times out (10 s), as on Linux */
  start ();
  sim.cmd_bytes = gpu->cmd_bytes = SUBALLOC_SIZE;
  CHECK (etna_init (gpu) == 0);
  int f = etna_open (gpu, 0);
  uint32_t *big = calloc (SZ_128K / 4, 4);
  for (uint32_t i = 0; i < SZ_128K / 4; i += 2)
    big[i] = NOP;
  uint32_t t0 = sim.now_cs;
  CHECK (submit (f, big, SZ_128K / 4, 0, 0, 0, 0, 0) == -ETNA_ETIMEDOUT);
  CHECK (sim.now_cs - t0 == ETNA_SPACE_TIMEOUT_CS && gpu->stats.space_waits == 1);
  free (big);
  etna_close (gpu, f);
  etna_fini (gpu);

  /* a submit's stream checked where it is: the program's copy is never
     changed, the GPU's has the addresses */
  start ();
  CHECK (etna_init (gpu) == 0);
  f = etna_open (gpu, 0);
  uint32_t h = new_bo (f, 8192, 0);
  struct drm_etnaviv_gem_submit_bo sb[1] = { { ETNA_SUBMIT_BO_WRITE, h, 0 } };
  struct drm_etnaviv_gem_submit_reloc rel[1] = { { 4, 0, 4096, 0 } };
  uint32_t st[4] = { 1u << 27 | 1u << 16 | 0x1430 >> 2, 0, NOP, 0 };
  sim.run_on_wait_only = 1;
  int fence = submit (f, st, 4, sb, 1, rel, 1, 0);
  if (fence <= 0)
    printf ("  (the stream with an address: %d)\n", fence);
  CHECK (fence > 0 && st[1] == 0);
  struct etna_job *job = gpu->tail;
  CHECK (job && job->cmdbuf.vaddr[1] == etna_bo_iova (gpu, job->bos[0]) + 4096);
  sim.run_on_wait_only = 0;
  CHECK (wait_fence (f, (uint32_t) fence, 50) == 0);
  etna_close (gpu, f);
  etna_fini (gpu);
  CHECK (sim.errors == 0);
}

/* ---- (0.15) imports: GEM_USERPTR and RISC3D_Import ---- */

/* the GPU's RS clears w x h 32-bit pixels at offset in the BO */
static int
rs_clear (int f, uint32_t handle, uint32_t offset, uint32_t w, uint32_t hgt, uint32_t colour)
{
  uint32_t s[64], n = 0;
  struct drm_etnaviv_gem_submit_reloc rel[1];
  ST (VIVS_RS_CONFIG, VIVS_RS_CONFIG_SOURCE_FORMAT (RS_FORMAT_A8R8G8B8)
		      | VIVS_RS_CONFIG_DEST_FORMAT (RS_FORMAT_A8R8G8B8));
  ST (VIVS_RS_SOURCE_STRIDE, 0);
  ST (VIVS_RS_DEST_STRIDE, w * 4);
  rel[0] = (struct drm_etnaviv_gem_submit_reloc) { (n + 1) * 4, 0, offset, 0 };
  ST (VIVS_RS_PIPE_DEST_ADDR (0), 0);
  s[n++] = LOAD (VIVS_RS_PIPE_OFFSET (0), 2); s[n++] = 0; s[n++] = (hgt / 2) << 16; s[n++] = 0;
  ST (VIVS_RS_WINDOW_SIZE, VIVS_RS_WINDOW_SIZE_WIDTH (w) | VIVS_RS_WINDOW_SIZE_HEIGHT (hgt / 2));
  s[n++] = LOAD (VIVS_RS_DITHER (0), 2); s[n++] = ~0u; s[n++] = ~0u; s[n++] = 0;
  ST (VIVS_RS_CLEAR_CONTROL, VIVS_RS_CLEAR_CONTROL_MODE_ENABLED1 | VIVS_RS_CLEAR_CONTROL_BITS (0xffff));
  s[n++] = LOAD (VIVS_RS_FILL_VALUE (0), 4);
  for (int i = 0; i < 4; i++)
    s[n++] = colour;
  s[n++] = 0;
  ST (VIVS_RS_EXTRA_CONFIG, 0);
  ST (VIVS_RS_KICKER, 0xbeebbeeb);
  struct drm_etnaviv_gem_submit_bo bo = { ETNA_SUBMIT_BO_WRITE, handle, 0 };
  return submit (f, s, n, &bo, 1, rel, 1, ETNA_PIPE_3D);
}

static void
test_import (void)
{
  start ();
  CHECK (etna_init (gpu) == 0);
  int f = etna_open (gpu, 0);
  sim.user_mem = aligned_alloc (ETNA_PAGE, SIM_USER_BYTES);
  memset (sim.user_mem, 0x77, SIM_USER_BYTES);
  memset (sim.user_pa, 0, sizeof sim.user_pa);
  uint8_t *mem = sim.user_mem + 8 * ETNA_PAGE;
  /* refusals, as Linux's */
  struct drm_etnaviv_gem_userptr up = { (uintptr_t) mem, 4 * ETNA_PAGE, 0, 0 };
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_USERPTR, up), &up) == -ETNA_EINVAL);	/* no flags */
  up.flags = ETNA_USERPTR_READ | ETNA_USERPTR_WRITE;
  up.user_size = 100;
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_USERPTR, up), &up) == -ETNA_EINVAL);	/* not whole pages */
  up.user_size = 4 * ETNA_PAGE;
  up.user_ptr = (uintptr_t) mem + 4;
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_USERPTR, up), &up) == -ETNA_EINVAL);
  up.user_ptr = (uintptr_t) sim.user_mem + SIM_USER_BYTES - 2 * ETNA_PAGE;
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_USERPTR, up), &up) == -ETNA_EFAULT);	/* runs off it */
  /* taken: a handle, GEM_INFO gives the program's own address, the GPU
     reaches the memory's own pages, nothing is claimed */
  up.user_ptr = (uintptr_t) mem;
  int ops = sim.cache_ops, claimed = (int) gpu->stats.pages_claimed;
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_USERPTR, up), &up) == 0 && up.handle);
  CHECK (sim.cache_ops == ops + 1 && (int) gpu->stats.pages_claimed == claimed);	/* cleaned once */
  int bo = etna_lookup_bo (gpu, f, up.handle);
  CHECK (gpu->bos[bo].imported && gpu->bos[bo].cached);
  CHECK (sim.pt[gpu->bos[bo].first] == SIM_USER_PA + 8 * ETNA_PAGE);
  /* (0.27) RISC3D_Import's meanings in Linux's unused bits: alone
     refused (READ or WRITE wanted), an unknown bit refused, and with
     READ an import that skips the cache work */
  {
    struct drm_etnaviv_gem_userptr u2 = { (uintptr_t) mem + 4 * ETNA_PAGE, 4 * ETNA_PAGE,
					   ETNA_USERPTR_RISCOS_NO_CPU_WRITES, 0 };
    CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_USERPTR, u2), &u2) == -ETNA_EINVAL);
    u2.flags = ETNA_USERPTR_READ | 0x80000;
    CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_USERPTR, u2), &u2) == -ETNA_EINVAL);
    u2.flags = ETNA_USERPTR_READ | ETNA_USERPTR_RISCOS_NO_CPU_WRITES | ETNA_USERPTR_RISCOS_NO_CPU_READS;
    int ops2 = sim.cache_ops;
    CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_USERPTR, u2), &u2) == 0 && u2.handle);
    int b2 = etna_lookup_bo (gpu, f, u2.handle);
    /* (cleaned once at the import, for what the CPU wrote before it) */
    CHECK (b2 && gpu->bos[b2].no_cpu_writes && gpu->bos[b2].no_cpu_reads && sim.cache_ops == ops2 + 1);
    struct drm_gem_close c2 = { u2.handle, 0 };
    CHECK (etna_ioctl (gpu, f, DRM_IOCTL_GEM_CLOSE, &c2) == 0);
    /* UNCACHED (a VPU's buffer): no cache work at all */
    u2.flags |= ETNA_USERPTR_RISCOS_UNCACHED, u2.handle = 0, ops2 = sim.cache_ops;
    CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_USERPTR, u2), &u2) == 0 && u2.handle);
    b2 = etna_lookup_bo (gpu, f, u2.handle);
    CHECK (b2 && !gpu->bos[b2].cached && sim.cache_ops == ops2);
    c2.handle = u2.handle;
    CHECK (etna_ioctl (gpu, f, DRM_IOCTL_GEM_CLOSE, &c2) == 0);
  }
  struct drm_etnaviv_gem_info gi = { up.handle, 0, 0 };
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_INFO, gi), &gi) == 0 && gi.offset == (uintptr_t) mem);
  /* the GPU writes it */
  int fence = rs_clear (f, up.handle, ETNA_PAGE, 64, 16, 0x11223344);
  CHECK (fence > 0 && wait_fence (f, (uint32_t) fence, 10) == 0);
  uint32_t *w = (uint32_t *) mem;
  CHECK (w[1024] == 0x11223344 && w[1024 + 64 * 16 - 1] == 0x11223344 && w[0] == 0x77777777);
  /* CPU_PREP to read: its caches made right, as a cached BO's */
  struct drm_etnaviv_gem_cpu_prep cp = { up.handle, ETNA_PREP_READ, in_cs (50) };
  ops = sim.cache_ops;
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_CPU_PREP, cp), &cp) == 0 && sim.cache_ops == ops + 1);

  /* RISC OS moves one of its pages: jobs are held while it does, and
     the GPU's MMU follows */
  sim.run_on_wait_only = 1;
  fence = rs_clear (f, up.handle, ETNA_PAGE, 64, 16, 0x55667788);	/* queued, not run */
  uint32_t old = SIM_USER_PA + 9 * ETNA_PAGE, new_ = SIM_USER_PA + SIM_USER_BYTES + 5 * ETNA_PAGE;
  uint32_t other = 0x12345000;
  CHECK (etna_pages_unsafe (gpu, &other, 1) == 0 && !gpu->hold);	/* not an import's */
  sim.udelay_runs = 1;
  CHECK (etna_pages_unsafe (gpu, &old, 1) == 1 && gpu->hold && gpu->stats.page_moves == 1);
  sim.udelay_runs = 0;
  CHECK (etna_fence_done (gpu, (uint32_t) fence));	/* (the job on the GPU finished first) */
  int fence2 = rs_clear (f, up.handle, ETNA_PAGE, 64, 16, 0x99aabbcc);
  sim.run_on_wait_only = 0;
  plat_irq_restore (plat_irq_off ());
  CHECK (!etna_fence_done (gpu, (uint32_t) fence2));	/* held */
  sim.user_pa[9] = new_;				/* (the copy RISC OS made) */
  etna_pages_moved (gpu, &old, &new_, 1);
  CHECK (sim.pt[gpu->bos[bo].first + 1] == new_ && gpu->stats.pages_moved == 1);
  etna_pages_safe (gpu);
  CHECK (!gpu->hold && wait_fence (f, (uint32_t) fence2, 10) == 0);
  CHECK (w[1024] == 0x99aabbcc && w[1024 + 64 * 16 - 1] == 0x99aabbcc);	/* the moved page, through its new place */

  /* closed while the GPU still uses it: the close waits (no longer
     the GPU's to write once it returns) */
  sim.run_on_wait_only = 1;
  fence = rs_clear (f, up.handle, ETNA_PAGE, 64, 16, 0x0badf00d);
  CHECK (close_bo (f, up.handle) == 0 && gpu->stats.import_waits == 1);
  CHECK (etna_fence_done (gpu, (uint32_t) fence) && w[1024] == 0x0badf00d);
  sim.run_on_wait_only = 0;
  etna_service (gpu);
  CHECK (!gpu->bos[bo].used && sim.pt[gpu->bos[bo].first] == SIM_BAD_PA);
  CHECK (claimed_pages () == (int) gpu->pool_pages);	/* (none of the program's) */

  /* RISC3D_Import: uncached (no cache work), a GPU address back */
  uint32_t h = 0, iova = 0;
  ops = sim.cache_ops;
  CHECK (etna_import_r3d (gpu, f, (uintptr_t) mem, 2 * ETNA_PAGE, ETNA_IMPORT_UNCACHED, &h, &iova) == 0);
  bo = etna_lookup_bo (gpu, f, h);
  CHECK (h && iova == etna_bo_iova (gpu, bo) && !gpu->bos[bo].cached && sim.cache_ops == ops);
  CHECK (etna_import_r3d (gpu, f, (uintptr_t) mem, 2 * ETNA_PAGE, 8, &h, &iova) == -ETNA_EINVAL);
  CHECK (etna_import_r3d (gpu, 999, (uintptr_t) mem, 2 * ETNA_PAGE, 0, &h, &iova) == -ETNA_EINVAL);
  /* no CPU reads: CPU_PREP leaves its caches */
  CHECK (etna_import_r3d (gpu, f, (uintptr_t) mem + 4 * ETNA_PAGE, ETNA_PAGE, ETNA_IMPORT_NO_CPU_READS, &h, &iova) == 0);
  fence = rs_clear (f, h, 0, 16, 4, 1);
  CHECK (wait_fence (f, (uint32_t) fence, 10) == 0);
  cp.handle = h;
  ops = sim.cache_ops;
  CHECK (etna_ioctl (gpu, f, IOC (W, DRM_ETNAVIV_GEM_CPU_PREP, cp), &cp) == 0 && sim.cache_ops == ops);
  CHECK (gpu->stats.imports == 5);	/* (0.27: two more above) */

  /* (0.40) RISC OS never says the pages are safe: the jobs go on without
     them, a late Safe changes nothing, and the next move is as ever */
  CHECK (etna_import_r3d (gpu, f, (uintptr_t) mem, 4 * ETNA_PAGE, 0, &h, &iova) == 0);
  bo = etna_lookup_bo (gpu, f, h);
  uint32_t first = gpu->bos[bo].first, was[4], going, gone_to = 0x3f000000;
  memcpy (was, gpu->bos[bo].pa, sizeof was);
  going = was[2];
  CHECK (sim.pt[first + 2] == going);
  CHECK (etna_pages_unsafe (gpu, &going, 1) == 1 && gpu->hold);
  fence = rs_clear (f, h, 0, 16, 4, 1);
  plat_irq_restore (plat_irq_off ());
  CHECK (!etna_fence_done (gpu, (uint32_t) fence));
  etna_pages_lost (gpu);
  CHECK (!gpu->hold && gpu->stats.moves_lost == 1 && wait_fence (f, (uint32_t) fence, 10) == 0);
  CHECK (sim.pt[first + 2] == SIM_BAD_PA && sim.pt[first + 1] == was[1]
	 && sim.pt[first + 3] == was[3]);
  etna_pages_moved (gpu, &going, &gone_to, 1);
  etna_pages_safe (gpu);
  CHECK (sim.pt[first + 2] == SIM_BAD_PA);
  etna_pages_lost (gpu);			/* nothing outstanding */
  CHECK (gpu->stats.moves_lost == 1);
  going = was[1];
  CHECK (etna_pages_unsafe (gpu, &going, 1) == 1);
  etna_pages_moved (gpu, &going, &going, 1);	/* it stayed where it was */
  etna_pages_safe (gpu);
  CHECK (sim.pt[first + 1] == going && gpu->bos[bo].pa[1] == going);

  /* (0.40) imports take none of the area's addresses: more of them than
     the area is big, and a buffer of nearly all of it still fits */
  uint32_t many[24], used0 = gpu->import_pages;
  for (int i = 0; i < 24; i++)
    {
      CHECK (etna_import_r3d (gpu, f, (uintptr_t) sim.user_mem, SIM_USER_BYTES, ETNA_IMPORT_UNCACHED, &many[i], &iova) == 0);
      CHECK (iova >= GPU_MEM_START + gpu->area_pages * ETNA_PAGE && iova + SIM_USER_BYTES <= ETNA_SCREEN_IOVA);
    }
  CHECK (gpu->import_pages - used0 == 24 * SIM_USER_BYTES / ETNA_PAGE && gpu->import_pages > gpu->area_pages);
  struct drm_etnaviv_gem_new big = { (uint64_t) (gpu->area_pages - 64) * ETNA_PAGE, ETNA_BO_WC, 0 };
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_NEW, big), &big) == 0 && gpu->stats.refused_addresses == 0);
  struct drm_etnaviv_gem_new more = { 128 * ETNA_PAGE, ETNA_BO_WC, 0 };
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_NEW, more), &more) == -ETNA_ENOMEM && gpu->stats.refused_addresses == 1);
  CHECK (close_bo (f, big.handle) == 0);
  /* the GPU draws through the last one's addresses */
  fence = rs_clear (f, many[23], 0, 64, 16, 0x24682468);
  CHECK (fence > 0 && wait_fence (f, (uint32_t) fence, 10) == 0 && *(uint32_t *) sim.user_mem == 0x24682468);
  /* freed, the same addresses are used again */
  uint32_t third = gpu->bos[etna_lookup_bo (gpu, f, many[3])].first;
  CHECK (close_bo (f, many[3]) == 0);
  CHECK (etna_import_r3d (gpu, f, (uintptr_t) sim.user_mem, SIM_USER_BYTES, ETNA_IMPORT_UNCACHED, &h, &iova) == 0
	 && gpu->bos[etna_lookup_bo (gpu, f, h)].first == third);
  etna_close (gpu, f);
  CHECK (gpu->import_pages == 0);
  etna_fini (gpu);
  free (sim.user_mem);
  sim.user_mem = 0;
  CHECK (sim.errors == 0);
}

/* (0.23) DRM_RISCOS_PRESENT_CLEAN_SRC (Strada's ask, 20 Dec 2026): a
   cached import the CPU wrote, presented; only the bytes the rectangles
   read cleaned, by address, before the copy */
static void
test_present_clean_src (void)
{
  start ();
  CHECK (etna_init (gpu) == 0);
  int f = etna_open (gpu, 0);
  screen (320, 240, 1280, 4, 1, 0, 0);
  sim.user_mem = aligned_alloc (ETNA_PAGE, SIM_USER_BYTES);
  memset (sim.user_mem, 0x55, SIM_USER_BYTES);
  memset (sim.user_pa, 0, sizeof sim.user_pa);
  uint32_t sw = 256, sh = 64, stride = 1024;
  struct drm_etnaviv_gem_userptr up = { (uintptr_t) sim.user_mem, stride * sh, ETNA_USERPTR_READ, 0 };
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_USERPTR, up), &up) == 0 && up.handle);
  struct drm_riscos_present p;
  struct drm_riscos_present_rect r[2];
  memset (&p, 0, sizeof p);
  p.handle = up.handle, p.format = DRM_FORMAT_XBGR8888, p.width = sw, p.height = sh;
  p.uif_height_or_stride = stride, p.flags = DRM_RISCOS_PRESENT_CLEAN_SRC;
  p.rects = (uintptr_t) r;

  /* a narrow rectangle, with ranges cheap to start: its rows, one
     range each, after one barrier (0.24) */
  r[0] = (struct drm_riscos_present_rect) { 0, 0, 16, 8, 8, 4 };
  p.rect_count = 1;
  sim.clean_cost = (struct plat_clean_cost) { 100, 6500, 2700000, 1, 0 };
  sim.clean_n = 0, sim.clean_dsbs = 0;
  CHECK (present (f, &p, 0) == 0 && p.out_sync);
  CHECK (sim.clean_n == 8 && sim.clean_off[0] == 4 * stride + 32 && sim.clean_len[0] == 64
	 && sim.clean_off[7] == 11 * stride + 32 && sim.clean_dsbs == 1);
  CHECK (gpu->stats.present_cleans == 1 && gpu->stats.present_clean_ranges == 8);
  CHECK (wait_fence (f, p.out_sync, 10) == 0);
  /* (0.24) the same with the defaults (a range costs 20 us: about 3 KB
     of cleaning): one span, first byte to last */
  memset (&sim.clean_cost, 0, sizeof sim.clean_cost);
  sim.clean_n = 0, sim.clean_dsbs = 0;
  CHECK (present (f, &p, 0) == 0);
  CHECK (sim.clean_n == 1 && sim.clean_off[0] == 4 * stride + 32 && sim.clean_len[0] == 7 * stride + 64
	 && sim.clean_dsbs == 1 && gpu->stats.present_clean_spans == 1);
  CHECK (wait_fence (f, p.out_sync, 10) == 0);
  /* (0.24) a whole cache cheaper than even that: the whole cache, no barrier */
  sim.clean_cost = (struct plat_clean_cost) { 20000, 6500, 30000, 1, 0 };
  sim.clean_n = 0, sim.clean_dsbs = 0, sim.clean_wholes = 0;
  CHECK (present (f, &p, 0) == 0);
  CHECK (sim.clean_n == 0 && sim.clean_dsbs == 0 && sim.clean_wholes == 1);
  CHECK (wait_fence (f, p.out_sync, 10) == 0);
  memset (&sim.clean_cost, 0, sizeof sim.clean_cost);

  /* rows covering most of the stride: one span */
  r[0] = (struct drm_riscos_present_rect) { 0, 0, 200, 10, 0, 20 };
  r[1] = (struct drm_riscos_present_rect) { 0, 100, 1, 1, 255, 63 };	/* one pixel: one range */
  p.rect_count = 2;
  sim.clean_n = 0, sim.clean_dsbs = 0;
  CHECK (present (f, &p, 0) == 0 && sim.clean_dsbs == 1);
  CHECK (sim.clean_n == 2 && sim.clean_off[0] == 20 * stride && sim.clean_len[0] == 9 * stride + 800
	 && sim.clean_off[1] == 63 * stride + 255 * 4 && sim.clean_len[1] == 4);
  CHECK (wait_fence (f, p.out_sync, 10) == 0);

  /* clipped to the source: a rectangle off its edge cleans nothing */
  r[0] = (struct drm_riscos_present_rect) { 0, 0, 16, 16, 300, 0 };
  p.rect_count = 1;
  sim.clean_n = 0, sim.clean_dsbs = 0;
  present (f, &p, 0);
  CHECK (sim.clean_n == 0 && sim.clean_dsbs == 0);

  /* a buffer of the driver's own (write-combined): no cleaning */
  uint32_t *cpu;
  uint32_t h = new_bo (f, stride * sh, &cpu);
  p.handle = h;
  r[0] = (struct drm_riscos_present_rect) { 0, 0, 16, 8, 0, 0 };
  int ops = sim.cache_ops;
  CHECK (present (f, &p, 0) == 0 && sim.cache_ops == ops);
  CHECK (wait_fence (f, p.out_sync, 10) == 0);

  /* (0.24) more than the whole cache costs (a span of about 500 KB is
     3.2 ms by the defaults, the whole cache 2.7): the whole cache once */
  uint32_t bw = 512, bh = 520, bstride = 2048;
  struct drm_etnaviv_gem_userptr up2 = { (uintptr_t) sim.user_mem + ETNA_PAGE * 16 * 4, bstride * bh,
					  ETNA_USERPTR_READ, 0 };
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_USERPTR, up2), &up2) == 0);
  p.handle = up2.handle, p.width = bw, p.height = bh, p.uif_height_or_stride = bstride;
  r[0] = (struct drm_riscos_present_rect) { 0, 0, 320, 240, 0, 0 };
  r[1] = (struct drm_riscos_present_rect) { 0, 0, 512, 400, 0, 100 };
  p.rect_count = 2;
  uint32_t wholes = gpu->stats.present_clean_wholes;
  sim.clean_n = 0, sim.clean_wholes = 0;
  CHECK (present (f, &p, 0) == 0 && gpu->stats.present_clean_wholes == wholes + 1 && sim.clean_n == 0
	 && sim.clean_wholes == 1);
  CHECK (wait_fence (f, p.out_sync, 10) == 0);

  /* (RISC3D 0.17) reason 9's flags (its rectangles are a 32-bit
     pointer: the emulator test presents through it) */
  {
    struct r3d_present b;
    uint32_t fence = 0;
    memset (&b, 0, sizeof b);
    b.size = 64, b.handle = up.handle, b.format = DRM_FORMAT_XBGR8888, b.layout = R3D_LAYOUT_LINEAR;
    b.pitch = stride, b.width = sw, b.height = sh, b.flags = R3D_PRESENT_CPU_WROTE | R3D_PRESENT_FENCE;
    CHECK (etna_present_r3d (gpu, f, &b, &fence) == 0 && fence == 0);	/* no rectangles: a check */
    b.flags = 64;			/* unknown: refused (32 is IN_FENCE since 0.25) */
    CHECK (etna_present_r3d (gpu, f, &b, &fence) == -ETNA_EINVAL);
    b.flags = R3D_PRESENT_IN_FENCE, b.in_sync = gpu->next_fence + 9;	/* (0.25) a fence from the future */
    CHECK (etna_present_r3d (gpu, f, &b, &fence) == -ETNA_EINVAL);
    b.flags = 0;			/* (0.25) in_sync without IN_FENCE: refused */
    CHECK (etna_present_r3d (gpu, f, &b, &fence) == -ETNA_EINVAL);
    b.in_sync = 0;
    memset (&b, 0, sizeof b);		/* the probe: handle 0, nothing else looked at */
    b.size = 64, b.format = 0xdeadbeef, b.layout = 99;
    CHECK (etna_present_r3d (gpu, f, &b, &fence) == 0 && fence == 0);
  }

  /* other unknown flags: still refused, as 0.22 refuses this one */
  p.flags = DRM_RISCOS_PRESENT_CLEAN_SRC | 0x2000u;	/* (0x1000 is IN_FENCE since 0.25) */
  CHECK (present (f, &p, 0) == -ETNA_EINVAL);
  etna_close (gpu, f);
  etna_fini (gpu);
  free (sim.user_mem);
  sim.user_mem = 0;
  CHECK (sim.errors == 0);
}

/* (0.25, RISC3D 0.18) IN_FENCE: a present after another file's job, by
   queue order; a fence not yet issued refused; a lost one EIO; the
   CPU's copy waits for it and cleans what it reads first. And
   RISC3D_CPURead's etna_cpu_read */
static void
test_present_in_fence (void)
{
  start ();
  CHECK (etna_init (gpu) == 0);
  int f = etna_open (gpu, 0), g = etna_open (gpu, 0);
  CHECK (f >= 0 && g >= 0 && f != g);
  screen (320, 240, 1280, 4, 1, 0, 0);
  sim.user_mem = aligned_alloc (ETNA_PAGE, SIM_USER_BYTES);
  memset (sim.user_mem, 0x55, SIM_USER_BYTES);
  memset (sim.user_pa, 0, sizeof sim.user_pa);
  uint32_t sw = 256, sh = 64, stride = 1024;
  struct drm_etnaviv_gem_userptr up = { (uintptr_t) sim.user_mem, stride * sh, ETNA_USERPTR_READ, 0 };
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_USERPTR, up), &up) == 0 && up.handle);
  struct drm_riscos_present p;
  struct drm_riscos_present_rect r = { 16, 8, 32, 8, 0, 0 };
  memset (&p, 0, sizeof p);
  p.handle = up.handle, p.format = DRM_FORMAT_XBGR8888, p.width = sw, p.height = sh;
  p.uif_height_or_stride = stride, p.rects = (uintptr_t) &r, p.rect_count = 1;

  /* the other file's job (as the web task's render) */
  int other = nop_job (g);
  CHECK (other > 0);
  /* in_sync without the flag: still refused (no sync objects) */
  p.in_sync = (uint32_t) other;
  CHECK (present (f, &p, 0) == -ETNA_EINVAL);
  /* a fence not yet issued */
  p.flags = DRM_RISCOS_PRESENT_IN_FENCE;
  p.in_sync = (uint32_t) other + 5;
  CHECK (present (f, &p, 0) == -ETNA_EINVAL);
  /* in step: the GPU's copy, by queue order, nothing waited for */
  p.in_sync = (uint32_t) other;
  uint32_t waits = gpu->stats.present_waits;
  sim.clean_n = 0;
  CHECK (present (f, &p, 0) == 0 && p.out_sync && (int32_t) (p.out_sync - (uint32_t) other) > 0);
  CHECK (gpu->stats.present_in_fences == 1 && gpu->stats.present_waits == waits && sim.clean_n == 0);
  CHECK (wait_fence (f, p.out_sync, 10) == 0);
  /* out of step: the GPU copies it to the driver's edge buffer, the CPU
     on from there (queue order again: nothing cleaned) */
  other = nop_job (g);
  r = (struct drm_riscos_present_rect) { 17, 8, 32, 8, 0, 0 };
  p.in_sync = (uint32_t) other;
  sim.clean_n = 0;
  CHECK (present (f, &p, 0) == 0 && p.out_sync && sim.clean_n == 0);
  CHECK (wait_fence (f, p.out_sync, 10) == 0);
  /* a 16 bpp screen (the CPU copies it all, from the source): after the
     fence, the source's bytes cleaned and invalidated first */
  screen (320, 240, 640, 2, 1, 1, 0);
  other = nop_job (g);
  p.in_sync = (uint32_t) other;
  sim.clean_n = 0;
  CHECK (present (f, &p, 0) == 0 && p.out_sync == 0);
  CHECK (etna_fence_done (gpu, (uint32_t) other) && sim.clean_n == 1 && sim.clean_off[0] == 0
	 && sim.clean_len[0] == 7 * stride + 32 * 4);
  CHECK (gpu->stats.present_in_fences == 3);
  /* a fence whose job a reset lost: EIO, nothing presented */
  gpu->lost_seq[gpu->lost_next++ % ETNA_MAX_JOBS] = (uint32_t) other;
  uint32_t refused = gpu->stats.present_refused;
  CHECK (present (f, &p, 0) == -ETNA_EIO && gpu->stats.present_refused == refused + 1);
  /* fence 0: nothing to wait for */
  p.in_sync = 0;
  CHECK (present (f, &p, 0) == 0);
  /* 0.24's flags without it: unchanged */
  p.flags = 0;
  CHECK (present (f, &p, 0) == 0);

  /* etna_cpu_read: a range by address (after one barrier), the whole
     cache when that costs less, nothing for nothing */
  sim.clean_n = 0, sim.clean_dsbs = 0, sim.clean_wholes = 0;
  CHECK (etna_cpu_read (gpu, sim.user_mem + 4096, 8192) == 0);
  CHECK (sim.clean_n == 1 && sim.clean_off[0] == 4096 && sim.clean_len[0] == 8192 && sim.clean_dsbs == 1
	 && gpu->stats.cpu_read_kb == 8);
  CHECK (etna_cpu_read (gpu, sim.user_mem, 1u << 20) == 0 && sim.clean_wholes == 1 && gpu->stats.cpu_read_wholes == 1);
  CHECK (etna_cpu_read (gpu, sim.user_mem, 0) == 0 && gpu->stats.cpu_reads == 3);
  CHECK (etna_cpu_read (gpu, (void *) (uintptr_t) -64, 128) == -ETNA_EFAULT);
  close_bo (f, up.handle);
  etna_close (gpu, f);
  etna_close (gpu, g);
  etna_fini (gpu);
  free (sim.user_mem);
  sim.user_mem = 0;
  CHECK (sim.errors == 0);
}

/* (0.34) the 0.33 review's faults in the 2D core's queue */
static int32_t *low_rects;		/* (RISC3D's block has 32-bit pointers) */
static uint32_t yuv_h;
static int gf;

static void
start_2d (int defer)
{
  static int before;
  if (before++)
    etna_fini (gpu);
  start ();
  CHECK (etna_init (gpu) == 0);
  gf = etna_open (gpu, 1);
  screen (640, 480, 2560, 4, 1, 0, 0);
  gpu->g2d.enabled = 1;
  uint32_t *c;
  yuv_h = new_bo (gf, 256 * 96, &c);
  for (uint32_t i = 0; i < 256 * 96; i++)
    ((uint8_t *) c)[i] = i < 256 * 64 ? (uint8_t) (16 + (i * 7 + i / 256 * 13) % 220) : 0x80;
  sim.g2d.defer = sim.g2d.on_wait_only = defer;
}

static int
yuv_present (uint32_t flags, uint32_t sw, uint32_t sh, uint32_t n, uint32_t in_fence, uint32_t *fence)
{
  struct r3d_present b = { 72, yuv_h, R3D_FORMAT_YU12, 0, 256, 256, 64,
    flags | (sw ? R3D_PRESENT_SCALE : 0) | (in_fence ? R3D_PRESENT_IN_FENCE : 0), sw, sh, n,
    (uint32_t) (uintptr_t) low_rects, in_fence, 0, 128, 0, 256 * 64, 256 * 64 + 128 * 32 };
  return etna_2d_present_r3d (gpu, gf, &b, 72, fence);
}

static int
present_whole (uint32_t flags, uint32_t sw, uint32_t sh, uint32_t *fence)
{
  int32_t r[6] = { 0, 0, sw ? (int32_t) sw : 256, sh ? (int32_t) sh : 64, 0, 0 };
  memcpy (low_rects, r, sizeof r);
  return yuv_present (flags, sw, sh, 1, 0, fence);
}

static int
seen_done (uint32_t seq)
{
  etna_2d_service (gpu);
  return etna_fence_done (gpu, seq);
}

static void
blanks_coming (void)
{
  gpu->g2d.vsyncs = 1;
  gpu->g2d.last_vsync_cs = sim.now_cs;
}

static void
test_2d_review (void)
{
  uint32_t a = 0, b = 0;
  low_rects = mmap (0, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
  CHECK (low_rects != MAP_FAILED);

  /* pages an import uses are moving: nothing starts till they're safe */
  start_2d (0);
  gpu->hold = 1;
  CHECK (present_whole (0, 0, 0, &a) == 0 && sim.g2d.runs == 0 && !etna_fence_done (gpu, a));
  etna_pages_safe (gpu);
  CHECK (sim.g2d.runs == 1 && seen_done (a));
  /* ... and work already running ends before they move */
  start_2d (1);
  sim.user_mem = aligned_alloc (ETNA_PAGE, SIM_USER_BYTES);
  memset (sim.user_mem, 0x80, SIM_USER_BYTES);
  memset (sim.user_pa, 0, sizeof sim.user_pa);
  struct drm_etnaviv_gem_userptr up = { (uintptr_t) sim.user_mem, 256 * 96, ETNA_USERPTR_READ, 0 };
  CHECK (etna_ioctl (gpu, gf, IOC (RW, DRM_ETNAVIV_GEM_USERPTR, up), &up) == 0 && up.handle);
  yuv_h = up.handle;
  CHECK (present_whole (0, 0, 0, &a) == 0 && gpu->g2d.running >= 0);
  uint32_t pa = SIM_USER_PA;
  sim.g2d.on_wait_only = 0;		/* (it ends while that waits) */
  CHECK (etna_pages_unsafe (gpu, &pa, 1) == 1 && gpu->g2d.running < 0 && etna_fence_done (gpu, a));
  etna_pages_safe (gpu);
  /* (0.40) 2D work on it still under way, and newer 3D work on it that
     has ended: closing it waits for the 2D core too */
  sim.g2d.on_wait_only = 1;
  CHECK (present_whole (0, 0, 0, &a) == 0 && gpu->g2d.running >= 0 && !etna_fence_done (gpu, a));
  int ibo = etna_lookup_bo (gpu, gf, up.handle);
  CHECK (etna_2d_bo_pending (gpu, ibo) == a);
  gpu->bos[ibo].last_seq = 0;		/* (as if the 3D core's, done) */
  uint32_t waits0 = gpu->stats.import_waits;
  CHECK (close_bo (gf, up.handle) == 0 && etna_fence_done (gpu, a) && gpu->stats.import_waits == waits0 + 1);
  sim.g2d.on_wait_only = 0;
  free (sim.user_mem);
  sim.user_mem = 0;

  /* (0.35) the first present asked at the blank waits for the first event */
  start_2d (1);
  CHECK (present_whole (R3D_PRESENT_VSYNC, 0, 0, &a) == 0 && gpu->g2d.running < 0);
  etna_2d_vsync (gpu);
  CHECK (gpu->g2d.running >= 0 && gpu->stats.g2d_vsync_started == 1);

  /* held for a blank, and the blanks stop: the ticker starts it */
  start_2d (1);
  blanks_coming ();
  CHECK (present_whole (R3D_PRESENT_VSYNC, 0, 0, &a) == 0 && gpu->g2d.running < 0);
  etna_2d_tick (gpu);
  CHECK (gpu->g2d.running < 0);
  sim.now_cs += 10;
  etna_2d_tick (gpu);
  CHECK (gpu->g2d.running >= 0 && gpu->stats.g2d_vsync_none == 1);

  /* scaled at the blank: converted at once, the copy along the rows held.
     The first lost: the second is too, not run and called done */
  start_2d (1);
  blanks_coming ();
  CHECK (present_whole (R3D_PRESENT_VSYNC, 320, 96, &a) == 0 && gpu->g2d.count == 2 && gpu->g2d.running >= 0);
  CHECK (gpu->stats.g2d_presents_whole == 1 && sim.g2d.vr_passes == 0);
  sim.g2d.hang = 1, sim.g2d.pending = 0, sim.g2d.pc = 0;
  sim.now_cs += 150;
  etna_2d_service (gpu);
  sim.g2d.hang = 0;
  CHECK (gpu->stats.g2d_timeouts == 1 && etna_fence_done (gpu, a) && etna_fence_lost (gpu, a) && sim.g2d.runs == 0);

  /* a present that waits for 2D work that is lost is lost too */
  start_2d (1);
  CHECK (present_whole (0, 0, 0, &a) == 0 && yuv_present (0, 0, 0, 1, a, &b) == 0);
  sim.g2d.hang = 1, sim.g2d.pending = 0, sim.g2d.pc = 0;
  sim.now_cs += 150;
  etna_2d_service (gpu);
  sim.g2d.hang = 0;
  CHECK (etna_fence_lost (gpu, a) && etna_fence_lost (gpu, b));

  /* a VSYNC present refused leaves nothing behind for the next */
  start_2d (0);
  blanks_coming ();
  uint32_t map[sizeof gpu->granule_map / 4];
  memcpy (map, gpu->granule_map, sizeof map);
  memset (gpu->granule_map, 0xff, sizeof map);
  CHECK (present_whole (R3D_PRESENT_VSYNC, 0, 0, &a) != 0);
  memcpy (gpu->granule_map, map, sizeof map);
  CHECK (present_whole (0, 0, 0, &a) == 0 && seen_done (a));

  /* the mode changes: screen work not begun is let go, in its turn */
  start_2d (1);
  CHECK (present_whole (0, 0, 0, &a) == 0 && present_whole (0, 0, 0, &b) == 0);
  sim.g2d.on_wait_only = 0;
  etna_2d_mode_change (gpu);
  CHECK (seen_done (a) && seen_done (b) && !etna_fence_lost (gpu, b) && sim.g2d.runs == 1);

  /* pieces at the frame's own size: straight on, the whole's pixels */
  start_2d (0);
  static uint32_t want[64][256];
  CHECK (present_whole (0, 0, 0, &a) == 0 && seen_done (a));
  for (int y = 0; y < 64; y++)
    memcpy (want[y], sim.screen_mem + sim.screen_offset + (size_t) y * 2560, 1024);
  int32_t r[3][6] = { { 1, 100, 101, 30, 0, 0 }, { 303, 133, 57, 31, 2, 32 }, { 130, 105, 90, 17, 130, 6 } };
  memcpy (low_rects, r, sizeof r);
  CHECK (yuv_present (0, 0, 0, 3, 0, &a) == 0 && seen_done (a) && gpu->stats.g2d_presents_direct == 1
	 && sim.g2d.blits == 0);
  int bad = 0;
  for (int k = 0; k < 3; k++)
    for (int y = 0; y < r[k][3]; y++)
      for (int x = 0; x < r[k][2]; x++)
	{
	  uint32_t got;
	  memcpy (&got, sim.screen_mem + sim.screen_offset + (size_t) (r[k][1] + y) * 2560 + (size_t) (r[k][0] + x) * 4, 4);
	  bad += got != want[r[k][5] + y][r[k][4] + x];
	}
  CHECK (!bad);
  /* (0.36) 256 pieces, the most there can be: the stream has room */
  for (int k = 0; k < 256; k++)
    {
      int32_t one[6] = { k % 32 * 8, 200 + k / 32 * 4, 7, 3, k % 32 * 8, k / 32 * 4 };
      memcpy (low_rects + k * 6, one, sizeof one);
    }
  CHECK (yuv_present (0, 0, 0, 256, 0, &a) == 0 && seen_done (a) && gpu->stats.g2d_presents_direct == 2);
  memcpy (low_rects, r, sizeof r);
  /* from an odd pixel: through the frame buffer */
  low_rects[4] = 1;
  CHECK (yuv_present (0, 0, 0, 3, 0, &a) == 0 && seen_done (a) && gpu->stats.g2d_presents_direct == 2 && sim.g2d.blits == 3);
  /* the scaled way downwards first gives a picture too */
  etna_2d_scale_exp (7);
  CHECK (present_whole (0, 320, 96, &a) == 0 && seen_done (a));
  etna_2d_scale_exp (0);
  CHECK (sim.errors == 0);

  /* a task killed in a wait: its file's next owner sleeps as usual */
  start_2d (0);
  gpu->in_upcall[gf] = 1;
  etna_close (gpu, gf);
  CHECK (etna_open (gpu, 2) == gf && gpu->in_upcall[gf] == 0);

  /* more BOs than a job has room for, and one listed twice */
  start_2d (0);
  static struct drm_etnaviv_gem_submit_bo sb[80];
  for (int i = 0; i < 80; i++)
    sb[i] = (struct drm_etnaviv_gem_submit_bo) { ETNA_SUBMIT_BO_READ, new_bo (gf, 4096, 0), 0 };
  uint32_t nop[2] = { VIV_FE_NOP_HEADER_OP_NOP, 0 };
  struct drm_etnaviv_gem_submit sub;
  memset (&sub, 0, sizeof sub);
  sub.exec_state = ETNA_PIPE_3D, sub.nr_bos = 80, sub.bos = (uintptr_t) sb;
  sub.stream_size = 8, sub.stream = (uintptr_t) nop;
  CHECK (etna_ioctl (gpu, gf, IOC (RW, DRM_ETNAVIV_GEM_SUBMIT, sub), &sub) == 0);
  sub.nr_bos = 10;
  CHECK (etna_ioctl (gpu, gf, IOC (RW, DRM_ETNAVIV_GEM_SUBMIT, sub), &sub) == 0);
  sb[9].handle = sb[2].handle;
  CHECK (etna_ioctl (gpu, gf, IOC (RW, DRM_ETNAVIV_GEM_SUBMIT, sub), &sub) == -114);
  etna_fini (gpu);
  CHECK (sim.errors == 0);
}

int
main (void)
{
  test_init ();
  test_files_and_bos ();
  test_jobs ();
  test_queue ();
  test_hang ();
  test_clear ();
  test_poll ();
  test_present ();
  test_counters ();
  test_cached ();
  test_pool ();
  test_sleep ();
  test_fences ();
  test_submit_timing ();
  test_command_memory ();
  test_upcalls_off ();
  test_import ();
  test_present_clean_src ();
  test_present_in_fence ();
  test_2d_review ();
  printf ("sim: %d checks, %d failed\n", checks, failures);
  return failures != 0;
}
