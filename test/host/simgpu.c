/* simgpu.c: a simulated Vivante GC2000 for the host tests.

   It keeps the core's registers and, unlike a register file, it has a
   front end that reads the command stream as the hardware does: from
   the address written to VIVS_FE_COMMAND_ADDRESS, through the linear
   window (the memory base register) into the command memory, following
   LINKs, waiting at WAIT/LINK pairs, stopping at END. Load states are
   recorded; the ones the driver relies on are acted on:
   - VIVS_GL_EVENT sets the event's bit in the interrupt register;
   - VIVS_GL_FLUSH_MMU, VIVS_GL_FLUSH_CACHE and VIVS_GL_PIPE_SELECT are
     counted;
   - VIVS_GL_SEMAPHORE_TOKEN followed by a STALL passes; a STALL with
     no semaphore sent hangs the front end, as on hardware;
   - VIVS_RS_KICKER carries out a clear by the resolve engine (what the
     kit's EtnaCheck draws), through the MMU's page table, so a wrong
     table entry or address shows up as wrong pixels or as an error.
   Any fetch outside the command memory, any command the hardware
   doesn't have, and any memory access through an unmapped page is
   counted in sim.errors.

   The soft reset in VIVS_HI_CLOCK_CONTROL stops everything, as on
   hardware. Interrupts are "delivered" by calling etna_irq whenever the
   core waits or turns interrupts back on with one pending.

   The identity registers hold a GC2000 revision 5108's values as the
   etnaviv project records them for the i.MX6 Quad; tests change them
   to stand for other cores.

   SPDX-License-Identifier: GPL-2.0-only
   Copyright (c) 2026 Andrew Youll */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "simgpu.h"
#include "../../kit/src/mesa/rs_states.h"

struct simgpu sim;
static struct etna_dev *sim_gpu_dev;

static void
bad (const char *what, uint32_t v)
{
  sim.errors++;
  fprintf (stderr, "simgpu: %s (&%08x)\n", what, v);
}

void
sim_reset_machine (void)
{
  uint8_t *area = sim.area;
  memset (&sim, 0, sizeof sim);
  sim.area = area ? area : malloc ((size_t) SIM_AREA_PAGES * ETNA_PAGE);
  memset (sim.area, 0xA5, (size_t) SIM_AREA_PAGES * ETNA_PAGE);
  sim.now_cs = 1000;
  sim.irqs_on = 1;
  sim.model = 0x2000;
  sim.revision = 0x5108;
  sim.features = 0xe0296cad;
  sim.minor[0] = 0xc9799eff;
  sim.minor[1] = 0x2efbf2d9;
  sim.minor[2] = 0;
  sim.minor[3] = 0;
  /* specs: 8 streams, 64 registers (2^6), 1024 threads (2^10), vertex
     cache 16, 4 shader cores, 2 pixel pipes, vertex output buffer 2^9 */
  sim.specs[0] = 8 | 6 << 4 | 10 << 8 | 16 << 12 | 4 << 20 | 2 << 25 | 9u << 28;
  sim.regs[VIVS_HI_IDLE_STATE / 4] = 0x7fffffff;
}

void
sim_dev (struct etna_dev *gpu)
{
  sim_gpu_dev = gpu;
  gpu->pt = sim.pt;
  gpu->pt_pa = SIM_PT_PA;
  gpu->bad_page = sim.bad_page;
  gpu->bad_page_pa = SIM_BAD_PA;
  gpu->area = sim.area;
  gpu->area_pages = SIM_AREA_PAGES;
  gpu->cmd = sim.cmd;
  gpu->cmd_pa = SIM_CMD_PA;
  gpu->base_rate_core = 528000000;
}

/* scattered pages: each group of 16 pages is contiguous, the groups in
   reverse order, from 256 MB */
uint32_t
sim_page_pa (uint32_t page)
{
  uint32_t group = (SIM_AREA_PAGES / 16 - 1) - page / 16;
  return 0x10000000u + (group * 16 + page % 16) * ETNA_PAGE;
}

static uint8_t *
phys (uint32_t pa)
{
  if (pa >= 0x10000000u && pa < 0x10000000u + SIM_AREA_PAGES * ETNA_PAGE)
    {
      uint32_t p = (pa - 0x10000000u) / ETNA_PAGE;
      uint32_t group = (SIM_AREA_PAGES / 16 - 1) - p / 16;
      uint32_t page = group * 16 + p % 16;
      if (!sim.claimed[page])
	return 0;
      return sim.area + (size_t) page * ETNA_PAGE + pa % ETNA_PAGE;
    }
  if (pa >= SIM_CMD_PA && pa < SIM_CMD_PA + SUBALLOC_SIZE)
    return (uint8_t *) sim.cmd + (pa - SIM_CMD_PA);
  return 0;
}

/* a GPU address as one of the engines sees it: below &80000000 the
   linear window (all the engines' memory base registers hold the same
   value), from &80000000 the page table whose address the driver gave */
void *
sim_gpu_ptr (uint32_t addr, int write)
{
  (void) write;
  if (addr < GPU_MEM_START)
    return phys (addr + sim.regs[VIVS_MC_MEMORY_BASE_ADDR_PE / 4]);
  if (sim.regs[VIVS_MC_MMU_PE_PAGE_TABLE / 4] != SIM_PT_PA)
    return 0;
  uint32_t pte = sim.pt[(addr - GPU_MEM_START) / ETNA_PAGE];
  if (pte == SIM_BAD_PA)
    return 0;
  return phys (pte + addr % ETNA_PAGE);
}

static uint32_t *
fe_ptr (uint32_t addr)
{
  if (addr >= GPU_MEM_START)
    return 0;				/* MMU v1's FE: linear window only */
  uint32_t pa = addr + sim.regs[VIVS_MC_MEMORY_BASE_ADDR_FE / 4];
  if (pa < SIM_CMD_PA || pa >= SIM_CMD_PA + SUBALLOC_SIZE || (pa & 3))
    return 0;
  return sim.cmd + (pa - SIM_CMD_PA) / 4;
}

/* the resolve engine's clear (Mesa's etna_rs_gen_clear_cmd): linear
   32-bit destination only, one or two pixel pipes */
static void
rs_kick (void)
{
  sim.rs_kicks++;
  uint32_t config = sim.state[VIVS_RS_CONFIG / 4];
  uint32_t stride = sim.state[VIVS_RS_DEST_STRIDE / 4];
  uint32_t window = sim.state[VIVS_RS_WINDOW_SIZE / 4];
  uint32_t clear = sim.state[VIVS_RS_CLEAR_CONTROL / 4];
  uint32_t fill = sim.state[VIVS_RS_FILL_VALUE (0) / 4];
  uint32_t width = window & 0xffff, height = window >> 16;
  int two = (sim.specs[0] >> 25 & 7) > 1;
  if ((clear & 0x30000) != VIVS_RS_CLEAR_CONTROL_MODE_ENABLED1 || (clear & 0xffff) != 0xffff)
    return bad ("RS: not a full clear", clear);
  if (((config >> 8) & 0x1f) != RS_FORMAT_A8R8G8B8 || (config & VIVS_RS_CONFIG_DEST_TILED))
    return bad ("RS: destination not linear A8R8G8B8", config);
  if (width & 15)
    return bad ("RS: width not a multiple of 16 (hardware hangs)", width);
  for (int pipe = 0; pipe < (two ? 2 : 1); pipe++)
    {
      /* (a destination that isn't "multi" has the one address, pipe
	 0's: Mesa sends pipe 1's only with VIVS_RS_DEST_STRIDE_MULTI) */
      int which = (stride & VIVS_RS_DEST_STRIDE_MULTI) ? pipe : 0;
      uint32_t dest = two ? sim.state[VIVS_RS_PIPE_DEST_ADDR (which) / 4]
			  : sim.state[VIVS_RS_DEST_ADDR / 4];
      uint32_t off = two ? sim.state[VIVS_RS_PIPE_OFFSET (pipe) / 4] : 0;
      uint32_t y0 = off >> 16;
      if (pipe == 1 && y0 == 0)
	break;				/* single pipe mode: pipe 1 at (0,0) is unused */
      for (uint32_t y = 0; y < height; y++)
	for (uint32_t x = 0; x < width; x++)
	  {
	    uint32_t *p = sim_gpu_ptr (dest + (y0 + y) * (stride & 0xfffff) + x * 4, 1);
	    if (!p)
	      return bad ("RS: write through an unmapped page", dest);
	    *p = fill;
	  }
    }
}

static void
load_state (uint32_t st, uint32_t value)
{
  sim.state[st] = value;
  switch (st * 4)
    {
    case VIVS_GL_EVENT:
      sim.events++;
      sim.last_event = value & 0x1f;
      if (!(value & VIVS_GL_EVENT_FROM_PE))
	bad ("event not from the PE", value);
      sim.regs[VIVS_HI_INTR_ACKNOWLEDGE / 4] |= 1u << (value & 0x1f);
      if (sim.mmu_exception_at && sim.events == sim.mmu_exception_at)
	sim.regs[VIVS_HI_INTR_ACKNOWLEDGE / 4] |= VIVS_HI_INTR_ACKNOWLEDGE_MMU_EXCEPTION;
      break;
    case VIVS_GL_FLUSH_MMU: sim.flushes_mmu++; break;
    case VIVS_GL_FLUSH_CACHE: sim.flushes_cache++; break;
    case VIVS_GL_PIPE_SELECT: sim.pipe_selects++; break;
    case VIVS_GL_SEMAPHORE_TOKEN: sim.semaphore = 1; break;
    case VIVS_RS_KICKER:
      if (value == 0xbeebbeeb)
	rs_kick ();
      break;
    }
}

/* The front end runs up to budget commands, or until it is waiting
   (a WAIT whose LINK comes straight back to it) or has ended. */
void
sim_step (struct etna_dev *gpu, int budget)
{
  (void) gpu;
  while (sim.running && !sim.freeze && budget-- > 0)
    {
      uint32_t *p = fe_ptr (sim.pc);
      if (!p)
	{
	  bad ("FE fetch outside the command memory", sim.pc);
	  sim.freeze = 1;
	  break;
	}
      uint32_t cmd = p[0], op = cmd >> 27;
      sim.steps++;
      switch (op)
	{
	case FE_OPCODE_LOAD_STATE:
	  {
	    uint32_t n = (cmd >> 16) & 0x3ff, off = cmd & 0xffff;
	    if (n == 0)
	      n = 1024;
	    for (uint32_t i = 0; i < n; i++)
	      {
		uint32_t *q = fe_ptr (sim.pc + 4 + 4 * i);
		if (!q)
		  {
		    bad ("load state runs outside the command memory", sim.pc);
		    break;
		  }
		load_state ((off + i) & 0xffff, *q);
	      }
	    sim.pc += 4 * ((1 + n + 1) & ~1u);
	    break;
	  }
	case FE_OPCODE_END:
	  sim.running = 0;
	  sim.ends++;
	  break;
	case FE_OPCODE_NOP:
	  sim.pc += 8;
	  break;
	case FE_OPCODE_WAIT:
	  {
	    /* waiting: the LINK after it comes back here */
	    uint32_t *l = fe_ptr (sim.pc + 8);
	    sim.waits_seen++;
	    if (l && (l[0] >> 27) == FE_OPCODE_LINK && l[1] == sim.pc)
	      return;
	    sim.pc += 8;
	    break;
	  }
	case FE_OPCODE_LINK:
	  sim.links++;
	  if ((cmd & 0xffff) == 0)
	    bad ("LINK with no prefetch", sim.pc);
	  sim.pc = p[1];
	  break;
	case FE_OPCODE_STALL:
	  if (!sim.semaphore && sim.freeze_at_stall)
	    {
	      sim.freeze = 1;		/* nothing will ever release it */
	      return;
	    }
	  sim.semaphore = 0;
	  sim.pc += 8;
	  break;
	case FE_OPCODE_DRAW_PRIMITIVES:
	case FE_OPCODE_DRAW_INSTANCED:
	  sim.pc += 16;
	  break;
	case FE_OPCODE_DRAW_INDEXED_PRIMITIVES:
	  sim.pc += 24;
	  break;
	default:
	  bad ("FE met a command it doesn't have", cmd);
	  sim.freeze = 1;
	  break;
	}
    }
}

void
sim_poll (struct etna_dev *gpu)
{
  sim_step (gpu, 4096);
  if (sim.irqs_on && !sim.irq_dead
      && (sim.regs[VIVS_HI_INTR_ACKNOWLEDGE / 4] & sim.regs[VIVS_HI_INTR_ENBL / 4]))
    {
      sim.irqs_on = 0;
      etna_irq (gpu);
      sim.irqs_on = 1;
    }
}

/* ---- etna_plat.h ---- */

uint32_t
etna_rd (struct etna_dev *gpu, uint32_t reg)
{
  (void) gpu;
  uint32_t v;
  switch (reg)
    {
    case VIVS_HI_CHIP_IDENTITY: return 0;		/* not family 1 */
    case VIVS_HI_CHIP_MODEL: return sim.model;
    case VIVS_HI_CHIP_REV: return sim.revision;
    case VIVS_HI_CHIP_DATE: return 0x20120617;
    case VIVS_HI_CHIP_TIME: return 0x11092800;
    case VIVS_HI_CHIP_CUSTOMER_ID: return 0;
    case VIVS_HI_CHIP_PRODUCT_ID: return 0;
    case VIVS_HI_CHIP_ECO_ID: return 0;
    case VIVS_HI_CHIP_FEATURE: return sim.features;
    case VIVS_HI_CHIP_MINOR_FEATURE_0: return sim.minor[0];
    case VIVS_HI_CHIP_MINOR_FEATURE_1: return sim.minor[1];
    case VIVS_HI_CHIP_MINOR_FEATURE_2: return sim.minor[2];
    case VIVS_HI_CHIP_MINOR_FEATURE_3: return sim.minor[3];
    case VIVS_HI_CHIP_MINOR_FEATURE_4: return sim.minor[4];
    case VIVS_HI_CHIP_MINOR_FEATURE_5: return sim.minor[5];
    case VIVS_HI_CHIP_SPECS: return sim.specs[0];
    case VIVS_HI_CHIP_SPECS_2: return sim.specs[1];
    case VIVS_HI_CHIP_SPECS_3: return sim.specs[2];
    case VIVS_HI_CHIP_SPECS_4: return sim.specs[3];
    case VIVS_HI_INTR_ACKNOWLEDGE:
      v = sim.regs[reg / 4];
      sim.regs[reg / 4] = 0;			/* reading clears it */
      return v;
    case VIVS_HI_IDLE_STATE:
      return sim.running ? 0x7fffffff & ~VIVS_HI_IDLE_STATE_FE : 0x7fffffff;
    case VIVS_HI_CLOCK_CONTROL:
      return sim.regs[reg / 4] | VIVS_HI_CLOCK_CONTROL_IDLE_3D | VIVS_HI_CLOCK_CONTROL_IDLE_2D;
    case VIVS_FE_DMA_ADDRESS:
      return sim.pc;
    }
  return sim.regs[reg / 4];
}

void
etna_wr (struct etna_dev *gpu, uint32_t reg, uint32_t val)
{
  (void) gpu;
  if (reg >= 0x4000)
    {
      bad ("register write outside the core", reg);
      return;
    }
  if (reg == VIVS_HI_CLOCK_CONTROL && (val & VIVS_HI_CLOCK_CONTROL_SOFT_RESET))
    {
      /* the soft reset: the front end stops, the core's state is lost */
      if (!(val & VIVS_HI_CLOCK_CONTROL_ISOLATE_GPU))
	bad ("soft reset without isolating the GPU", val);
      sim.resets++;
      sim.running = 0;
      sim.freeze = 0;
      sim.semaphore = 0;
      memset (sim.state, 0, sizeof sim.state);
      uint32_t keep = val;
      memset (sim.regs, 0, sizeof sim.regs);
      sim.regs[reg / 4] = keep;
      return;
    }
  if (reg == VIVS_FE_COMMAND_CONTROL && (val & VIVS_FE_COMMAND_CONTROL_ENABLE))
    {
      if (sim.running)
	bad ("front end started while running", val);
      if (sim.regs[VIVS_MC_MMU_FE_PAGE_TABLE / 4] != SIM_PT_PA)
	bad ("front end started before the MMU was set up", val);
      sim.running = 1;
      sim.starts++;
      sim.pc = sim.regs[VIVS_FE_COMMAND_ADDRESS / 4];
    }
  sim.regs[reg / 4] = val;
}

int
plat_pages_claim (struct etna_dev *gpu, uint32_t first, uint32_t n)
{
  (void) gpu;
  if (sim.fail_claims)
    {
      sim.fail_claims--;
      return -1;
    }
  for (uint32_t p = first; p < first + n; p++)
    {
      if (sim.claimed[p])
	bad ("page claimed twice", p);
      sim.claimed[p] = 1;
    }
  memset (sim.area + (size_t) first * ETNA_PAGE, 0x5A, (size_t) n * ETNA_PAGE);
  return 0;
}

void
plat_pages_release (struct etna_dev *gpu, uint32_t first, uint32_t n)
{
  (void) gpu;
  for (uint32_t p = first; p < first + n; p++)
    {
      if (!sim.claimed[p])
	bad ("page released twice", p);
      sim.claimed[p] = 0;
    }
}

uint32_t
plat_page_pa (struct etna_dev *gpu, uint32_t page)
{
  (void) gpu;
  return sim.claimed[page] ? sim_page_pa (page) : 0;
}

void
plat_udelay (uint32_t us)
{
  sim.delays += (int) us;
}

uint32_t
plat_time_cs (void)
{
  return sim.now_cs;
}

void
plat_barrier (void)
{
}

unsigned
plat_irq_off (void)
{
  unsigned was = (unsigned) sim.irqs_on;
  sim.irqs_on = 0;
  return was;
}

/* interrupts back on: one that was pending is taken now, as on the
   real machine (and the GPU has had time to run) */
void
plat_irq_restore (unsigned state)
{
  sim.irqs_on = (int) state;
  if (state && sim_gpu_dev)
    sim_poll (sim_gpu_dev);
}

void
plat_wait (void)
{
  sim.now_cs++;
  if (sim_gpu_dev)
    sim_poll (sim_gpu_dev);
}

void *
plat_alloc (size_t bytes)
{
  if (!sim.irqs_on)
    bad ("memory claimed with interrupts off", (uint32_t) bytes);
  return calloc (1, bytes ? bytes : 1);
}

void
plat_free (void *p)
{
  if (!sim.irqs_on && p)
    bad ("memory freed with interrupts off", 0);
  free (p);
}

void
plat_log (struct etna_dev *gpu, const char *msg, uint32_t value)
{
  (void) gpu;
  sim.logs++;
  snprintf (sim.last_log, sizeof sim.last_log, "%s", msg);
  sim.last_log_value = value;
}
