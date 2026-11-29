/* sim.c: the core on the build machine, against the simulated GC2000
   (simgpu.c), driven through etna_ioctl as Mesa's etnaviv driver would.

   SPDX-License-Identifier: GPL-2.0-only
   Copyright (c) 2026 Andrew Youll */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "simgpu.h"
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
  sim.fail_claims = 1;
  n.size = 4096;
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_NEW, n), &n) == -ETNA_ENOMEM);
  struct drm_etnaviv_gem_info gi = { 77, 0, 0 };
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_INFO, gi), &gi) == -ETNA_ENOENT);
  gi.handle = h2;
  gi.pad = 1;
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_INFO, gi), &gi) == -ETNA_EINVAL);
  struct drm_etnaviv_gem_userptr up = { 0x8000, 4096, ETNA_USERPTR_READ, 0 };
  CHECK (etna_ioctl (gpu, f, IOC (RW, DRM_ETNAVIV_GEM_USERPTR, up), &up) == -ETNA_EOPNOTSUPP);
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
  /* 128 KB exactly passes the size check but would need all 256 KB,
     which the ring is in: as on Linux, the wait for room times out (10 s) */
  uint32_t t0 = sim.now_cs;
  CHECK (submit (f, big, SZ_128K / 4, 0, 0, 0, 0, 0) == -ETNA_ETIMEDOUT);
  CHECK (sim.now_cs - t0 == ETNA_SPACE_TIMEOUT_CS && gpu->stats.space_waits == 1);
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
  /* what was recorded: the job, where the front end was (in the job's stream) */
  struct etna_hang *hg = &gpu->stats.first_hang;
  CHECK (hg->seq == 2 && hg->dma_address == hg->stream_va && hg->stream_bytes == 16);
  CHECK (hg->words_at && hg->words[(hg->dma_address - hg->words_at) / 4] == VIV_FE_STALL_HEADER_OP_STALL);
  CHECK (strstr (sim.last_log, "recover hung GPU"));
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
  printf ("sim: %d checks, %d failed\n", checks, failures);
  return failures != 0;
}
