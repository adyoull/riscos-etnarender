/* plat_imx6.c: the i.MX6 under RISC OS: registers, power, clocks,
   memory and waits for the core (etna_plat.h).

   Run on R-Comp's ARMX6 (an i.MX6 Quad) since 13 December 2026, and on
   no other i.MX6. The addresses, the bits and the sequences are Linux's
   (given below); what RISC OS's i.MX6 HAL has done to the same registers
   before this module loads differs, so the module records what it found
   (*EtnaPower) and changes as little as it can.

   The GPU (Linux's arch/arm/boot/dts/nxp/imx/imx6qdl.dtsi, gpu_3d): the
   3D core's registers at &00130000 (16 KB), interrupt SPI 9, clocks
   gpu3d_axi/gpu3d_core/gpu3d_shader, power domain PU.

   Power (Linux's drivers/pmdomain/imx/gpc.c, imx6_pm_domain_power_on,
   and drivers/regulator/anatop-regulator.c): the PU domain (GPU and
   VPU) has its own supply, the LDO "vddpu" in the anatop block
   (PMU_REG_CORE at &020C8140, target in bits 9-13: 0 is off, 1-30 are
   0.725 V upwards in 25 mV steps, 31 is the pass transistor fully on),
   and a power gate in the GPC (&020DC000). Linux, each time it starts:
   turns the supply on, turns on the clocks of everything in the domain
   (so that their resets take), sets PGC_GPU_CTRL's bit 0, asks GPC_CNTR
   for a power-up (bit 1) and waits for the bit to clear, waits 5 us,
   and turns the clocks off again. This does the same, except that the
   3D core's clock stays on and the others go back to how they were.
   The supply's target, if it was off, is the SoC supply's (bits 18-22):
   the two must be within a few tens of mV of each other, and Linux's
   device trees for the i.MX6 keep them equal.

   Clocks (Linux's drivers/clk/imx/clk-imx6q.c): the gates are in the
   CCM (&020C4000): gpu3d_core CCGR1 bits 26-27, gpu2d_core CCGR1 bits
   24-25, openvg_axi CCGR3 bits 30-31, vpu_axi CCGR6 bits 14-15. The 3D
   core's clock is one of four sources (CBCMR bits 4-5) divided by CBCMR
   bits 26-28 plus one. On the Quad and Dual the shaders have a clock of
   their own: four sources (CBCMR bits 8-9), divided by bits 29-31 plus
   one. (On the DualLite and Solo those bits are the 2D core's, and the
   3D core has the one clock.)

   The sources (0.02 on) are set as Linux sets them, "so that the
   maximum specified clock rates for the respective SoC are not
   exceeded" (clk-imx6q.c; Linux's commit d8846023aed1, "clk: imx6:
   initialize GPU clocks", which says that as the chip leaves reset the
   shader clock is fed up to 200 MHz above what the core may have, and
   that setting them right "fixes a severe GPU stability issue"):
     Quad, Dual:      core from mmdc_ch0_axi (528 MHz), shaders from
		      pll2_pfd1 (594 MHz)
     DualLite, Solo:  core from pll2_pfd1 (594 MHz)
   The dividers are left as found, as Linux leaves them. The 2D core's
   clock isn't touched: it isn't this driver's. The KeepClocks option
   leaves the sources as found too.

   A domain already in use (0.03 on): the PU domain also holds the 2D
   core (GC320), and on R-Comp's ARMX6 and mini.m an add-on ("Turbo
   Graphics") drives that core for the desktop's copies and fills. If
   the supply is on and the 2D core's clock is running when this module
   starts, the domain is up and somebody is working in it: no power-up
   is asked for (Linux only asks from off; what the request does to a
   core at work isn't known), and no clock but the 3D core's is
   touched.

   Memory:
   - The BOs: a physical memory pool (PMP) "EtnaRender buffers". A BO's
     pages are claimed from RISC OS one by one, locked so that the OS
     never moves them, and mapped where the BO sits in the area, not
     cached but bufferable (Linux maps etnaviv's write-combined),
     readable and writable by programs.
   - The GPU's page table: 2 MB, physically contiguous, in its own PMP,
     plus the "bad page" that unmapped addresses lead to.
   - The command memory: 256 KB, physically contiguous, its own PMP.
   The last two aren't accessible to programs.

   SPDX-License-Identifier: GPL-2.0-only
   Copyright (c) 2026 Andrew Youll */
#include "cmodule.h"
#include "etna.h"
#include "plat_imx6.h"

#define OS_ReadMonotonicTime	0x42
#define OS_ReadSysInfo		0x58
#define OS_Memory		0x68
#define OS_MMUControl		0x6B

#define GPU3D_BASE	0x00130000u
#define CCM_BASE	0x020C4000u
#define CCM_CBCMR	0x18u
#define CCM_CCGR1	0x6Cu
#define CCM_CCGR3	0x74u
#define CCM_CCGR6	0x80u
#define ANATOP_BASE	0x020C8000u
#define PMU_REG_CORE	0x140u
#define PMU_MISC2	0x170u
#define USB_ANALOG_DIGPROG 0x260u
#define GPC_BASE	0x020DC000u
#define GPC_CNTR	0x000u
#define GPC_PGC_GPU_CTRL 0x260u
#define GPC_PGC_GPU_SR	0x26Cu
#define GPU_VPU_PUP_REQ	(1u << 1)

/* OS_DynamicArea */
#define DA_FLAG_NOT_DRAGGABLE	(1u << 7)
#define DA_FLAG_REQUIRES_PAGES	(1u << 8)
#define DA_FLAG_IS_PMP		(1u << 20)
#define PAGE_AP_USER_RW		0u
#define PAGE_AP_PRIVILEGED	2u
#define PAGE_NOT_CACHEABLE	(1u << 5)	/* bufferable: Normal, non-cacheable */
#define PAGE_CACHED_REQ		(1u << 31)	/* ours: map cacheable (0.09, ETNA_BO_CACHED) */
#define PAGE_LOCK		(1u << 15)
#define DA_CLAIM_ANY		0xFFFFFFFEu	/* -2: the kernel picks */
#define DA_RELEASE		0xFFFFFFFFu	/* -1 */

struct pmp { unsigned area; uint8_t *base; uint32_t pages; };

struct imx6
{
  volatile uint32_t *gpu, *ccm, *anatop, *gpc;	/* permanent mappings */
  struct pmp bo, pt, cmd;
};
static struct imx6 imx6;
struct imx6_power imx6_power_at_load;
int imx6_keep_clocks, imx6_clocks_changed, imx6_domain_in_use;
static uint32_t free_cursor;		/* (0.05) physical address just past the last free run */

ERROR_BLOCK (err_powerup, 0x824007, "The i.MX6's power controller didn't finish powering the GPU up");
ERROR_BLOCK (err_contig, 0x824008, "There isn't enough contiguous memory for the GPU's page table and command memory");
ERROR_BLOCK (err_area, 0x82400B, "RISC OS wouldn't give EtnaRender 16 MB of address space for its buffers");
ERROR_BLOCK (err_reach, 0x824009, "EtnaRender's memory is above 4 GB, out of the GPU's reach");

/* ---- registers ---- */

uint32_t
etna_rd (struct etna_dev *gpu, uint32_t reg)
{
  (void) gpu;
  return imx6.gpu[reg / 4];
}

/* (0.10) as Linux's writel: the barrier first (on ARM, __iowmb: dsb
   and outer_sync), so everything written to memory before is there
   when the GPU acts on the register */
void
etna_wr (struct etna_dev *gpu, uint32_t reg, uint32_t val)
{
  (void) gpu;
  plat_barrier ();
  imx6.gpu[reg / 4] = val;
}

/* ---- which machine ---- */

/* the CPU's main ID register: a Cortex-A9 is implementer &41 (ARM),
   part &C09 */
int
imx6_cpu_is_a9 (void)
{
  uint32_t midr;
  __asm__ volatile ("mrc p15, 0, %0, c0, c0, 0" : "=r" (midr));
  return (midr >> 24) == 0x41 && ((midr >> 4) & 0xFFF) == 0xC09;
}

const char *
imx6_platform_name (void)
{
  regs r = {{ 9, 7 }};
  if (swix_regs (OS_ReadSysInfo, &r))
    return 0;
  return (const char *) r.r[0];
}

static int
has (const char *s, const char *word)
{
  for (; *s; s++)
    {
      int i = 0;
      while (word[i] && (s[i] | 32) == word[i])
	i++;
      if (!word[i])
	return 1;
    }
  return 0;
}

/* The HAL's name for the machine, where the name is one an i.MX6 HAL
   would give. Which name RISC OS's i.MX6 ROM gives isn't known for
   certain, so anything with "mx6" (iMx6, i.MX6, ARMX6), "i.mx" or
   "wandboard" in it is taken; the module's Force option skips this
   test. */
int
imx6_name_matches (const char *name)
{
  return name && (has (name, "mx6") || has (name, "i.mx") || has (name, "wandboard"));
}

/* (0.05) R-Comp's i.MX6 ROM (the ARMX6, RISC OS 5.31, 21 Jul 2024) gives
   no platform name at all: OS_ReadSysInfo 9,7 returns 0. Its i.MX6 video
   driver module, IMXVideo, is the next best sign, and asking for a
   module by name touches no hardware. */
int
imx6_has_imxvideo (void)
{
  regs r = {{ 18, (unsigned) "IMXVideo" }};
  return !swix_regs (OS_Module, &r);
}

static oserror *
map (uint32_t pa, uint32_t bytes, volatile uint32_t **where)
{
  regs r = {{ 13, pa, bytes }};
  oserror *e = swix_regs (OS_Memory, &r);
  if (!e)
    *where = (volatile uint32_t *) r.r[3];
  return e;
}

oserror *
imx6_map (void)
{
  free_cursor = 0;
  oserror *e = map (ANATOP_BASE, 0x1000, &imx6.anatop);
  if (!e)
    e = map (CCM_BASE, 0x1000, &imx6.ccm);
  if (!e)
    e = map (GPC_BASE, 0x1000, &imx6.gpc);
  return e;
}

oserror *
imx6_map_gpu (void)
{
  return map (GPU3D_BASE, 0x4000, &imx6.gpu);
}

uint32_t
imx6_digprog (void)
{
  return imx6.anatop[USB_ANALOG_DIGPROG / 4];
}

/* USB_ANALOG_DIGPROG's bits 16-23: &63 is the i.MX6 Quad and Dual (and
   QuadPlus), &61 the DualLite and Solo (Linux's arch/arm/mach-imx/
   mxc.h, MXC_CPU_IMX6Q and MXC_CPU_IMX6DL) */
int
imx6_is_imx6 (uint32_t digprog)
{
  uint32_t major = (digprog >> 16) & 0xFF;
  return major == 0x63 || major == 0x61;
}

void
imx6_read_power (struct imx6_power *p)
{
  p->digprog = imx6.anatop[USB_ANALOG_DIGPROG / 4];
  p->reg_core = imx6.anatop[PMU_REG_CORE / 4];
  p->gpc_cntr = imx6.gpc[GPC_CNTR / 4];
  p->pgc_gpu_ctrl = imx6.gpc[GPC_PGC_GPU_CTRL / 4];
  p->pgc_gpu_sr = imx6.gpc[GPC_PGC_GPU_SR / 4];
  p->ccgr1 = imx6.ccm[CCM_CCGR1 / 4];
  p->ccgr3 = imx6.ccm[CCM_CCGR3 / 4];
  p->ccgr6 = imx6.ccm[CCM_CCGR6 / 4];
  p->cbcmr = imx6.ccm[CCM_CBCMR / 4];
}

/* ---- waits ---- */

/* A loop, not a timer: RISC OS's clock stands still with interrupts
   off, and the Cortex-A9 has no generic timer. 500 turns a microsecond
   is at least a microsecond on anything up to several GHz (each turn
   loads and stores the counter). */
void
plat_udelay (uint32_t us)
{
  for (volatile uint32_t i = 0; i < us * 500u; i++)
    ;
}

/* ---- power and clocks (Linux's imx6_pm_domain_power_on) ---- */

/* The Quad, Dual and QuadPlus (DIGPROG &63) have the shader clock */
int
imx6_has_shader_clock (uint32_t digprog)
{
  return ((digprog >> 16) & 0xFF) == 0x63;
}

/* Linux's GPU clock sources (above). These selectors aren't the kind
   that switch cleanly under a running clock, so the 3D core's clock is
   gated off for the change; nothing is using the GPU yet. */
static void
imx6_set_clocks (void)
{
  uint32_t cbcmr = imx6.ccm[CCM_CBCMR / 4], want;
  if (imx6_has_shader_clock (imx6.anatop[USB_ANALOG_DIGPROG / 4]))
    want = (cbcmr & ~((3u << 4) | (3u << 8))) | (0u << 4) | (2u << 8);
  else
    want = (cbcmr & ~(3u << 4)) | (2u << 4);
  if (want == cbcmr)
    return;
  uint32_t ccgr1 = imx6.ccm[CCM_CCGR1 / 4];
  imx6.ccm[CCM_CCGR1 / 4] = ccgr1 & ~(3u << 26);
  plat_udelay (10);
  imx6.ccm[CCM_CBCMR / 4] = want;
  plat_udelay (10);
  imx6.ccm[CCM_CCGR1 / 4] = ccgr1;
  imx6_clocks_changed = 1;
}

oserror *
imx6_power_on (int *was_off)
{
  imx6_read_power (&imx6_power_at_load);
  imx6_clocks_changed = 0;
  if (!imx6_keep_clocks)
    imx6_set_clocks ();

  /* the supply (Linux: regulator_enable on "vddpu") */
  uint32_t reg = imx6.anatop[PMU_REG_CORE / 4];
  uint32_t pu = (reg >> 9) & 0x1F, soc = (reg >> 18) & 0x1F;
  *was_off = pu == 0;
  if (pu == 0)
    {
      uint32_t sel = soc ? soc : 0x10;		/* (0x10: 1.1 V) */
      imx6.anatop[PMU_REG_CORE / 4] = (reg & ~(0x1Fu << 9)) | (sel << 9);
      /* Linux's anatop_regmap_set_voltage_time_sel: steps * (64 <<
	 REG1_STEP_TIME) cycles of 24 MHz, + 1 us; the device tree adds
	 380 us (regulator-enable-ramp-delay) */
      uint32_t step = (imx6.anatop[PMU_MISC2 / 4] >> 26) & 3;
      uint32_t steps = sel == 0x1F ? 30 : sel;
      plat_udelay (steps * (64u << step) / 24 + 1 + 380);
    }

  uint32_t ccgr1 = imx6.ccm[CCM_CCGR1 / 4], ccgr3 = imx6.ccm[CCM_CCGR3 / 4];
  uint32_t ccgr6 = imx6.ccm[CCM_CCGR6 / 4];

  /* up already, with the 2D core at work in it: only our clock */
  imx6_domain_in_use = pu != 0 && ((ccgr1 >> 24) & 3) != 0;
  if (imx6_domain_in_use)
    {
      if (((ccgr1 >> 26) & 3) != 3)
	imx6.ccm[CCM_CCGR1 / 4] = ccgr1 | (3u << 26);
      plat_udelay (2);
      return 0;
    }

  /* the clocks of everything in the domain, while it comes out of
     reset (Linux: "Enable reset clocks for all devices in the domain") */
  imx6.ccm[CCM_CCGR1 / 4] = ccgr1 | (3u << 26) | (3u << 24);
  imx6.ccm[CCM_CCGR3 / 4] = ccgr3 | (3u << 30);
  imx6.ccm[CCM_CCGR6 / 4] = ccgr6 | (3u << 14);

  /* Gate off domain when powered down */
  imx6.gpc[GPC_PGC_GPU_CTRL / 4] |= 1;

  /* Request GPC to power up domain */
  imx6.gpc[GPC_CNTR / 4] |= GPU_VPU_PUP_REQ;

  /* Wait for the PGC to handle the request (Linux gives it 50 us and
     carries on; this gives it 10 ms and gives up) */
  oserror *e = 0;
  uint32_t n;
  for (n = 0; imx6.gpc[GPC_CNTR / 4] & GPU_VPU_PUP_REQ; n++)
    {
      if (n >= 10000)
	{
	  e = ERR (err_powerup);
	  break;
	}
      plat_udelay (1);
    }

  /* Wait for reset to propagate through peripherals */
  plat_udelay (10);

  /* the other devices' clocks as they were; the 3D core's stays on */
  imx6.ccm[CCM_CCGR1 / 4] = (ccgr1 & ~(3u << 26)) | (3u << 26);
  imx6.ccm[CCM_CCGR3 / 4] = ccgr3;
  imx6.ccm[CCM_CCGR6 / 4] = ccgr6;
  /* (Linux's etnaviv_gpu_reset_deassert: 128 core clock cycles before
     any activity on the bus; 1 us covers it) */
  plat_udelay (2);
  return e;
}

/* The 3D core's and the shaders' clocks from the CCM, taking the
   sources at the rates Linux names them by (clk-imx6q.c's
   gpu3d_core_sels and gpu3d_shader_sels): mmdc_ch0_axi (528 MHz),
   pll3_usb_otg (480), pll2_pfd1_594m, then pll2_pfd2_396m for the core
   and pll3_pfd0_720m for the shaders. For show, and to choose how long
   the idle front end waits between looks. */
static const uint16_t source_mhz[2][4] = { { 528, 480, 594, 396 }, { 528, 480, 594, 720 } };

const char *
imx6_source_name (uint32_t cbcmr, int shader)
{
  /* (a switch, not a table of pointers: the module is position
     independent and nothing relocates its data) */
  switch ((cbcmr >> (shader ? 8 : 4)) & 3)
    {
    case 0: return "mmdc_ch0_axi";
    case 1: return "pll3_usb_otg";
    case 2: return "pll2_pfd1_594m";
    }
  return shader ? "pll3_pfd0_720m" : "pll2_pfd2_396m";
}

static uint32_t
rate (int shader)
{
  uint32_t cbcmr = imx6.ccm[CCM_CBCMR / 4];
  uint32_t div = ((cbcmr >> (shader ? 29 : 26)) & 7) + 1;
  uint32_t n = source_mhz[shader][(cbcmr >> (shader ? 8 : 4)) & 3] * 1000u, q = 0;
  /* (a division written out: the module has no C library to divide
     by a variable with) */
  for (int b = 19; b >= 0; b--)
    if ((n >> b) >= div)
      {
	n -= div << b;
	q |= 1u << b;
      }
  return q * 1000u;
}

uint32_t
imx6_core_rate (void)
{
  return rate (0);
}

uint32_t
imx6_shader_rate (void)
{
  return rate (imx6_has_shader_clock (imx6.anatop[USB_ANALOG_DIGPROG / 4]));
}

/* ---- memory ---- */

static oserror *
pmp_create (struct pmp *a, const char *name, uint32_t pages)
{
  regs r = {{ 0, (unsigned) -1, 0, (unsigned) -1,
	      DA_FLAG_NOT_DRAGGABLE | DA_FLAG_REQUIRES_PAGES | DA_FLAG_IS_PMP,
	      pages * 4096, (unsigned) pmp_handler, (unsigned) -1,
	      (unsigned) name, pages }};
  oserror *e = swix_regs (OS_DynamicArea, &r);
  if (e)
    return e;
  a->area = r.r[1];
  a->base = (uint8_t *) r.r[3];
  /* R5 is the size it really got: RISC OS may clamp the maximum
     (V3DRender 0.30: David Sharp's Doom 3 ran out of an area the
     driver thought was bigger than it was) */
  a->pages = r.r[5] / 4096 < pages ? r.r[5] / 4096 : pages;
  return 0;
}

static void
pmp_remove (struct pmp *a)
{
  if (!a->area)
    return;
  regs r = {{ 1, a->area }};
  swix_regs (OS_DynamicArea, &r);
  a->area = 0;
}

/* entries of 3 words, in batches */
#define BATCH 64

static oserror *
pmp_op (struct pmp *a, int reason, uint32_t *list, uint32_t n)
{
  regs r = {{ (unsigned) reason, a->area, (unsigned) list, n }};
  return swix_regs (OS_DynamicArea, &r);
}

static void
pmp_unmap_release (struct pmp *a, uint32_t first, uint32_t n)
{
  uint32_t list[BATCH * 3];
  for (uint32_t done = 0; done < n;)
    {
      uint32_t k = n - done > BATCH ? BATCH : n - done;
      for (uint32_t i = 0; i < k; i++)
	{
	  list[i * 3] = first + done + i;
	  list[i * 3 + 1] = DA_RELEASE;
	  list[i * 3 + 2] = 0;
	}
      pmp_op (a, 22, list, k);		/* unmap */
      pmp_op (a, 21, list, k);		/* release */
      done += k;
    }
}

static void claim_clean (struct pmp *a, uint32_t first, uint32_t n);

/* Claim pages first..first+n-1 (any physical pages, or from phys_page
   on if it isn't -1) and map them at the same place, not cached.
   (0.19) Write-combined pages are then cleaned and invalidated from the
   caches once (claim_clean), before anything is written to them. */
static oserror *
pmp_claim_map (struct pmp *a, uint32_t first, uint32_t n, uint32_t phys_page, uint32_t ap)
{
  uint32_t list[BATCH * 3];
  for (uint32_t done = 0; done < n;)
    {
      uint32_t k = n - done > BATCH ? BATCH : n - done;
      for (uint32_t i = 0; i < k; i++)
	{
	  list[i * 3] = first + done + i;
	  list[i * 3 + 1] = phys_page == DA_RELEASE ? DA_CLAIM_ANY : phys_page + done + i;
	  list[i * 3 + 2] = PAGE_LOCK;
	}
      oserror *e = pmp_op (a, 21, list, k);
      if (!e)
	{
	  for (uint32_t i = 0; i < k; i++)
	    list[i * 3 + 1] = list[i * 3],
	      list[i * 3 + 2] = (ap & PAGE_CACHED_REQ ? ap & ~PAGE_CACHED_REQ : ap | PAGE_NOT_CACHEABLE)
				| PAGE_LOCK;
	  e = pmp_op (a, 22, list, k);
	}
      if (e)
	{
	  pmp_unmap_release (a, first, done + k);
	  return e;
	}
      done += k;
    }
  if (!(ap & PAGE_CACHED_REQ))
    claim_clean (a, first, n);
  return 0;
}

/* OS_Memory 65: a logical address's physical address (64-bit). 0 if
   there is none or it is beyond 4 GB (MMU version 1's entries and the
   GPU's registers hold 32 bits). */
static uint32_t
pa_of (const void *va)
{
  regs r = {{ 65, (unsigned) va }};
  if (swix_regs (OS_Memory, &r) || r.r[1])
    return 0;
  return r.r[0];
}

uint32_t
plat_virt_pa (uintptr_t va)
{
  return pa_of ((const void *) va);
}

int
plat_pages_claim (struct etna_dev *gpu, uint32_t first, uint32_t n, int cached)
{
  (void) gpu;
  return pmp_claim_map (&imx6.bo, first, n, DA_RELEASE,
			PAGE_AP_USER_RW | (cached ? PAGE_CACHED_REQ : 0)) ? -1 : 0;
}

/* (0.09) Cached BOs: the kernel's ARMops (OS_MMUControl 2), which know
   the Cortex-A9's L1 and the i.MX6's outer PL310 L2 (a clean by
   address in L1 alone would leave the L2's copy): 21
   Cache_CleanInvalidateRange (as ReelHWAccel's frames), and above 3
   Cache_RangeThreshold, 0 Cache_CleanInvalidateAll. Without them (an
   older RISC OS), ETNA_BO_CACHED is mapped write-combined, as WC. */
typedef void armop_range_fn (const void *start, const void *end);
typedef void armop_all_fn (void);
typedef uint32_t armop_threshold_fn (void);
static armop_range_fn *armop_clean_inval_range;
typedef void armop_void_fn (void);
static armop_void_fn *armop_dsb;		/* (0.10) DSB_ReadWrite: see plat_barrier */
uint32_t imx6_barrier_armop;		/* (for *EtnaRender) */
static armop_all_fn *armop_clean_inval_all;
static uint32_t cache_threshold;
static int cache_threshold_given;	/* (0.34) by *EtnaRender cache */
uint32_t imx6_cache_ranges, imx6_cache_wholes, imx6_cache_cs;
uint32_t imx6_range_dsbs;		/* (0.19) DSBs before range operations */
uint32_t imx6_claim_cleans, imx6_claim_clean_pages;	/* (0.19) first-claim cleans */
uint32_t imx6_cache_kernel_threshold;	/* (0.11) the kernel's Cache_RangeThreshold */
int imx6_no_cached;			/* NoCached option */

static void *
armop (unsigned index)
{
  regs r = {{ 2u | index << 8 }};
  if (swix_regs (OS_MMUControl, &r))
    return 0;
  return (void *) r.r[0];
}

/* (0.19) Cortex-A9 erratum 764369 (i.MX6 ERR004325): on a multi-core
   A9 a clean or invalidate by address may not reach a line another
   core's snoop is moving, unless a DSB comes before it. The kernel's
   Cache_CleanInvalidateRange doesn't start with one, so every range
   operation here is preceded by the DSB_ReadWrite ARMop (or a plain DSB
   without it). The whole-cache ARMop works by set and way, which the
   erratum doesn't touch. */
static void
range_dsb (void)
{
  if (armop_dsb)
    armop_dsb ();
  else
    __asm__ volatile ("dsb sy" ::: "memory");
  imx6_range_dsbs++;
}

void
imx6_cache_init (void)
{
  armop_dsb = (armop_void_fn *) armop (6);	/* (0.10) DSB_ReadWrite */
  imx6_barrier_armop = armop_dsb != 0;
  armop_clean_inval_range = (armop_range_fn *) armop (21);
  armop_clean_inval_all = (armop_all_fn *) armop (0);
  armop_threshold_fn *threshold = (armop_threshold_fn *) armop (3);
  cache_threshold = threshold ? threshold () : 0;
  imx6_cache_kernel_threshold = cache_threshold;
  if (!cache_threshold || cache_threshold > (16u << 20))
    cache_threshold = 1u << 20;
  imx6_ticks_init ();
  imx6_clean_cost_measure ();		/* (0.24) */
}

/* ---- (0.16) the fine clock: the HAL's counter ----

   HAL_CounterRead (entry 21) counts down from HAL_CounterPeriod - 1
   (entry 20) to 0 once a centisecond, at HAL_CounterRate (entry 19)
   ticks a second; the routines are found once with OS_Hardware 1 and
   called directly. plat_ticks turns the count into one that goes up.
   (0.34) Whole periods between two looks are counted with the
   centisecond clock, which goes up once a period: until then a span
   longer than a period lost all but the last part of one (the 2D
   core's 1080p times: 27 ms was given as 7.8). If the HAL gives
   none of these, or their numbers don't agree, there is no fine clock.
   (0.19) A period trimmed within a tenth of rate/100 is accepted. */

#define HAL_CounterRate 19
#define HAL_CounterPeriod 20
#define HAL_CounterRead 21
unsigned call_hal (unsigned arg, void *routine, unsigned sb);
static void *hal_counter_read;
static unsigned hal_counter_sb, hal_counter_period, hal_ticks_ms;
static uint32_t ticks_last, ticks_base, ticks_cs;

static unsigned
hal_value (unsigned entry)
{
  regs r = {{ 0, 0, 0, 0, 0, 0, 0, 0, 0, entry }};	/* OS_Hardware 0 */
  if (swix_regs (OS_Hardware, &r))
    return 0;
  return r.r[0];
}

void
imx6_ticks_init (void)
{
  regs h = {{ 0, 0, 0, 0, 0, 0, 0, 0, 1, HAL_CounterRead }};	/* OS_Hardware 1 */
  hal_ticks_ms = 0;
  if (swix_regs (OS_Hardware, &h) || !h.r[0])
    return;
  unsigned period = hal_value (HAL_CounterPeriod);
  unsigned rate = hal_value (HAL_CounterRate);
  /* (0.19) the period may be trimmed from rate/100 (the ARMX6's HAL
     slews it: 9,800 at 1 MHz), within a tenth either way; ticks a
     millisecond come from the rate */
  if (period < 100 || period > (1u << 24) || rate < 100000 || rate / 100 > (1u << 24)
      || (uint64_t) period * 1000 < (uint64_t) rate * 9
      || (uint64_t) period * 1000 > (uint64_t) rate * 11)
    return;
  hal_counter_read = (void *) h.r[0];
  hal_counter_sb = h.r[1];
  hal_counter_period = period;
  hal_ticks_ms = rate / 1000;
  ticks_last = call_hal (0, hal_counter_read, hal_counter_sb);
  ticks_cs = plat_time_cs ();
  ticks_base = 0;
}

uint32_t
plat_ticks_per_ms (void)
{
  return hal_ticks_ms;
}

/* The counter's ticks so far, as a count going up: each look adds what
   went by since the last. Interrupts off for the look, as the
   interrupt's own calls may look too. The counter starts a new period
   just before the centisecond clock's interrupt moves that on: between
   the two (interrupts off, a few microseconds) the count seems to go
   back, and a period is added. (After more than one period, in just
   those microseconds, it can be a period short: rare, and only the
   statistics' times are made of these.) */
uint32_t
plat_ticks (void)
{
  if (!hal_ticks_ms)
    return 0;
  unsigned s = plat_irq_off ();
  uint32_t cs = plat_time_cs ();
  uint32_t c = call_hal (0, hal_counter_read, hal_counter_sb);
  uint32_t periods = cs - ticks_cs, gone;
  if (c <= ticks_last)
    gone = periods * hal_counter_period + (ticks_last - c);
  else
    gone = (periods ? periods : 1) * hal_counter_period - (c - ticks_last);
  ticks_last = c;
  ticks_cs = cs;
  ticks_base += gone;
  uint32_t t = ticks_base;
  plat_irq_restore (s);
  return t;
}

/* (0.11) *EtnaRender cache <KB>: from what size the whole cache is
   cleaned instead of the range (0: the kernel's threshold again) */
uint32_t
plat_cache_threshold (void)
{
  return cache_threshold ? cache_threshold : 1u << 20;
}

uint32_t
imx6_cache_threshold (int set, uint32_t bytes)
{
  if (set)
    {
      /* (0.12) 0: as at load, the kernel's clamped (it says 4 GB on the
	 ARMX6, which would mean never the whole cache) */
      cache_threshold_given = bytes != 0;	/* (0.34) */
      cache_threshold = bytes ? bytes : imx6_cache_kernel_threshold;
      if (!cache_threshold || (!bytes && cache_threshold > (16u << 20)))
	cache_threshold = 1u << 20;
    }
  return cache_threshold;
}

int
plat_cache_ok (void)
{
  return !imx6_no_cached && armop_clean_inval_range && armop_clean_inval_all;
}

/* (0.34) A cached buffer's clean: the whole cache from the threshold up,
   or from where that costs less than half what the range does by address
   (measured at load; the other half is for what everyone then has to read
   back in, and for a cache with more to write than was measured). On the
   ARMX6 that is about 490 KB. A threshold given to *EtnaRender cache is
   kept to exactly */
static struct plat_clean_cost clean_cost;

/* (0.38) Are there other cores that may hold a program's lines? MWC runs
   threads there. Its workers and core 0 have ACTLR.SMP and FW on, so an
   operation by address reaches every core's L1; one by set and way
   reaches only this one's. Asked again when a module starts. (MWC gone
   but not noticed: only a little time lost) */
static int mwc_state;			/* 0 not asked, 1 loaded, 2 not */
uint32_t imx6_l1_passes;		/* (for *EtnaRender) */

/* (0.39) MWC's own clean of every core's L1 by set and way, from its
   interface level 17 (MWC_CacheOp 4): some 70 us whatever the size, where
   a 1920 x 1080 frame by address takes 7 ms. By name, as MWC asks: its
   chunk isn't fixed. It gives an error if a worker doesn't answer in
   5 ms: by address then. After three together, by address for 10 s and
   then one more try (0.40; until 0.39, for good: a worker is late now
   and then over a long session), so a stopped worker doesn't cost every
   clean 5 ms */
#define OS_SWINumberFromString 0x39
static unsigned mwc_cacheop;		/* 0: not offered */
static uint32_t mwc_l1_ns, mwc_l1_failed, mwc_l1_again;	/* failures together; not before this time (cs) */
uint32_t imx6_l1_alls;

static int
l1_all_offered (void)
{
  return mwc_cacheop && (mwc_l1_failed < 3 || (int32_t) (plat_time_cs () - mwc_l1_again) >= 0);
}

static int
l1_clean_all_cores (void)
{
  if (!l1_all_offered ())
    return 0;
  regs r = {{ 4, 0, 0 }};
  if (swix_regs (mwc_cacheop, &r))
    {
      if (++mwc_l1_failed >= 3)
	mwc_l1_again = plat_time_cs () + 1000;
      return 0;
    }
  mwc_l1_failed = 0;
  imx6_l1_alls++;
  return 1;
}

static void
mwc_look (void)
{
  regs r = {{ 18, (unsigned) "MWC" }};
  mwc_state = swix_regs (OS_Module, &r) ? 2 : 1;
  mwc_cacheop = 0;
  mwc_l1_failed = 0;
  mwc_l1_ns = 100000;
  if (mwc_state != 1)
    return;
  regs n = {{ 0, (unsigned) "MWC_Info" }}, c = {{ 0, (unsigned) "MWC_CacheOp" }};
  if (swix_regs (OS_SWINumberFromString, &n) || swix_regs (OS_SWINumberFromString, &c))
    return;
  regs i = {{ 0 }};
  if (swix_regs (n.r[0] & ~0x20000u, &i) || i.r[8] < 17)
    return;
  mwc_cacheop = c.r[0] & ~0x20000u;
  /* what it takes here: the least of three */
  uint32_t least = ~0u, alls = imx6_l1_alls;
  for (int t = 0; t < 3; t++)
    {
      uint32_t t0 = plat_ticks ();
      if (l1_clean_all_cores ())
	{
	  uint32_t d = plat_ticks () - t0;
	  least = d < least ? d : least;
	}
    }
  imx6_l1_alls = alls;
  if (hal_ticks_ms && least && least != ~0u)
    mwc_l1_ns = (uint32_t) ((uint64_t) least * 1000000u / hal_ticks_ms);
}

int
imx6_other_cores (void)
{
  if (!mwc_state)
    mwc_look ();
  return mwc_state == 1;
}

/* the ns an every-core clean takes; 0: not offered */
uint32_t
imx6_l1_all_ns (void)
{
  return imx6_other_cores () && l1_all_offered () ? mwc_l1_ns : 0;
}

/* the lines of p .. p + bytes out of every core's L1, into the L2 */
static void
l1_clean_inval (const void *p, uint32_t bytes)
{
  uintptr_t a = (uintptr_t) p & ~(uintptr_t) 31, e = (uintptr_t) p + bytes;
  range_dsb ();				/* (764369) */
  for (; a < e; a += 32)
    __asm__ volatile ("mcr p15, 0, %0, c7, c14, 1" :: "r" (a) : "memory");	/* DCCIMVAC */
  __asm__ volatile ("dsb sy" ::: "memory");
  imx6_l1_passes++;
}

/* The CPU's writes go down before the L2 is cleaned to memory. The
   GPU's come up after the L2 has let go of its old lines, or an L1 could
   fetch one back in between */
static void
clean_whole (const void *p, uint32_t bytes, int for_cpu)
{
  int cores = bytes && imx6_other_cores ();
  if (cores && !for_cpu && !l1_clean_all_cores ())
    l1_clean_inval (p, bytes);
  armop_clean_inval_all ();
  if (cores && for_cpu && !l1_clean_all_cores ())
    l1_clean_inval (p, bytes);
  imx6_cache_wholes++;
}

uint32_t
plat_clean_whole_ns (uint32_t bytes)
{
  uint32_t all = imx6_l1_all_ns ();	/* (0.39) */
  if (all)
    return clean_cost.whole_ns + all;
  return clean_cost.whole_ns
    + (imx6_other_cores () ? (uint32_t) (((uint64_t) bytes * clean_cost.l1_kb_ns) >> 10) : 0);
}

static int
whole_is_best (uint32_t bytes)
{
  if (bytes >= cache_threshold)
    return 1;
  if (cache_threshold_given || !clean_cost.measured)
    return 0;
  uint64_t ns = clean_cost.range_ns + (((uint64_t) bytes * clean_cost.kb_ns) >> 10);
  return ns >= 2 * (uint64_t) plat_clean_whole_ns (bytes);
}

static void
clean_inval (const void *p, uint32_t bytes, int for_cpu)
{
  if (!plat_cache_ok () || !bytes)
    return;
  uint32_t t0 = plat_time_cs ();
  if (whole_is_best (bytes))
    clean_whole (p, bytes, for_cpu);
  else
    {
      range_dsb ();
      armop_clean_inval_range (p, (const char *) p + bytes);
      imx6_cache_ranges++;
    }
  imx6_cache_cs += plat_time_cs () - t0;
}

void
plat_cache_clean_inval (struct etna_dev *gpu, const void *p, uint32_t bytes)
{
  (void) gpu;
  clean_inval (p, bytes, 0);
}

void
plat_cache_for_cpu (struct etna_dev *gpu, const void *p, uint32_t bytes)
{
  (void) gpu;
  clean_inval (p, bytes, 1);
}

/* ---- (0.24) a present's clean, planned by cost ---- */

void
plat_cache_range_dsb (void)
{
  if (plat_cache_ok ())
    range_dsb ();
}

/* by address, after plat_cache_range_dsb (one for a run of these, with
   no stores between): never the whole cache */
void
plat_cache_clean_inval_range (struct etna_dev *gpu, const void *p, uint32_t bytes)
{
  (void) gpu;
  if (!plat_cache_ok () || !bytes)
    return;
  armop_clean_inval_range (p, (const char *) p + bytes);
  imx6_cache_ranges++;
}

void
plat_cache_clean_inval_whole (struct etna_dev *gpu, const void *p, uint32_t bytes, int for_cpu)
{
  (void) gpu;
  if (plat_cache_ok ())
    clean_whole (p, bytes, for_cpu);
}

/* The defaults, where nothing was measured: from Strada's ARMX6 run of
   0.23 (174 ranges and 430 KB in 6.3 ms; the whole cache 2.7 ms) */
static struct plat_clean_cost clean_cost = { 20000, 6500, 2700000, 0, 1000 };

const struct plat_clean_cost *
plat_clean_cost (void)
{
  return &clean_cost;
}

static uint32_t
ticks_ns (uint32_t ticks)
{
  return (uint32_t) ((uint64_t) ticks * 1000000u / hal_ticks_ms);
}

/* Measured (at load, and *EtnaRender cleancost): 64 KB the CPU has just
   written cleaned as one range, the same as 64 ranges of 1 KB, and the
   whole cache; the least of five tries each. A range's start is what
   the 64 cost more than the one; a KB is the rest of the one range's
   time over 64. 0 if there's no fine clock or no ARMops (the defaults
   stay). */
#define CC_BYTES (64u << 10)
int
imx6_clean_cost_measure (void)
{
  if (!hal_ticks_ms || !plat_cache_ok ())
    return 0;
  uint8_t *buf = rma_claim (CC_BYTES + 32);
  if (!buf)
    return 0;
  uint8_t *b = (uint8_t *) (((uintptr_t) buf + 31) & ~(uintptr_t) 31);
  uint32_t one = ~0u, many = ~0u, whole = ~0u, l1 = ~0u;
  for (int t = 0; t < 5; t++)
    {
      memset (b, t, CC_BYTES);
      uint32_t t0 = plat_ticks ();
      range_dsb ();
      armop_clean_inval_range (b, b + CC_BYTES);
      uint32_t d = plat_ticks () - t0;
      one = d < one ? d : one;
      memset (b, t + 1, CC_BYTES);
      t0 = plat_ticks ();
      range_dsb ();
      for (uint32_t i = 0; i < CC_BYTES; i += 1024)
	armop_clean_inval_range (b + i, b + i + 1024);
      d = plat_ticks () - t0;
      many = d < many ? d : many;
      memset (b, t + 3, CC_BYTES);
      t0 = plat_ticks ();
      l1_clean_inval (b, CC_BYTES);	/* (0.38) */
      d = plat_ticks () - t0;
      l1 = d < l1 ? d : l1;
      memset (b, t + 2, CC_BYTES);
      t0 = plat_ticks ();
      armop_clean_inval_all ();
      d = plat_ticks () - t0;
      whole = d < whole ? d : whole;
    }
  rma_free (buf);
  uint32_t one_ns = ticks_ns (one), many_ns = ticks_ns (many), whole_ns = ticks_ns (whole);
  uint32_t range_ns = many_ns > one_ns ? (many_ns - one_ns) / 63 : 0;
  uint32_t kb_ns = one_ns > range_ns ? (one_ns - range_ns) / 64 : 0;
  /* a clock too coarse to tell (or a whole clean that took nothing):
     keep the defaults */
  if (!whole_ns || (!range_ns && !kb_ns))
    return 0;
  clean_cost.range_ns = range_ns ? range_ns : 1;
  clean_cost.kb_ns = kb_ns ? kb_ns : 1;
  clean_cost.whole_ns = whole_ns;
  clean_cost.l1_kb_ns = ticks_ns (l1) / 64;
  clean_cost.measured = 1;
  return 1;
}

void
plat_cache_clean_inval_irq (struct etna_dev *gpu, const void *p, uint32_t bytes)
{
  (void) gpu;
  if (!plat_cache_ok () || !bytes)
    return;
  if (whole_is_best (bytes))
    clean_whole (p, bytes, 0);
  else
    {
      range_dsb ();
      armop_clean_inval_range (p, (const char *) p + bytes);
      imx6_cache_ranges++;
    }
}

/* (0.19) Pages just claimed from RISC OS for a write-combined mapping:
   cleaned and invalidated from L1 and the PL310 L2 once, before the CPU
   or the GPU writes them. On the ARMX6 the PL310's shared-attribute
   override (AUX_CTRL bit 22) is clear, so a non-cacheable read can hit
   a line the L2 still holds; and a dirty line left by the pages'
   previous owner, written back later, would overwrite what went to
   memory since. RISC OS should have cleaned them when it unmapped them;
   this makes sure, at a claim from RISC OS only (pages kept and reused
   stay ours, mapped one way, and aren't cleaned again).
   (0.21) Always by address, in pieces of at most 256 KB, each after a
   DSB: never the whole cache. 0.19 and 0.20 cleaned the whole cache for
   claims of 1 MB or more (L1 by set and way, the PL310 by way) about
   ten times a minute in 0 A.D., the one system-wide operation they
   added; by address touches only these pages' lines.
   *EtnaRender claimclean off leaves it out (0.17's way). */
#define CLAIM_CLEAN_PIECE (256u << 10)
int imx6_claim_clean = 1;		/* (0.21) *EtnaRender claimclean on|off */

static void
claim_clean (struct pmp *a, uint32_t first, uint32_t n)
{
  if (!n || !imx6_claim_clean || !armop_clean_inval_range)
    return;
  const char *p = (const char *) a->base + (first << 12), *end = p + (n << 12);
  while (p < end)
    {
      const char *q = (uint32_t) (end - p) > CLAIM_CLEAN_PIECE ? p + CLAIM_CLEAN_PIECE : end;
      range_dsb ();
      armop_clean_inval_range (p, q);
      p = q;
    }
  imx6_claim_cleans++;
  imx6_claim_clean_pages += n;
}

void
plat_pages_release (struct etna_dev *gpu, uint32_t first, uint32_t n)
{
  (void) gpu;
  pmp_unmap_release (&imx6.bo, first, n);
}

uint32_t
plat_page_pa (struct etna_dev *gpu, uint32_t page)
{
  (void) gpu;
  return pa_of (imx6.bo.base + page * 4096);
}

/* (0.04) Free pages first (V3DRender 0.35, 0.50; ReelHWAccel r26).

   OS_Memory 12 recommends a run of pages without regard to whether
   they are in use, and claiming a page that is in use makes RISC OS
   move its contents and remap it under whoever had it. That has hurt
   three times in this project: imported pages moved under the GPU, a
   CM4 that wouldn't start, and, the one that matters here, a GCC-built
   program whose own first page was taken, which ARMEABISupport then
   lost track of (its "EMT trap" at some later program's start). These
   claims are made inside the first program's open of the GPU, and that
   program is a GCC-built one.

   So a run that is all free is looked for first. A page is free if it
   is in the free pool: OS_DynamicArea 25 (PMP_GetPages), by physical
   page, on the free pool's area 6, answers PMP index -1 for a page
   that isn't the pool's. After a run with a page in use, the question
   is asked again from past that page (RISC OS 5.29 on). Where these
   calls aren't there, or no free run turns up in 64 tries, the first
   recommendation is used, as before.

   (0.05) On the ARMX6 the first recommendation is low in memory, where
   nearly every page is in use, and 0.04 asked again from one page past
   each page in use: 64 tries moved it a few hundred KB, and no free run
   was found (both runs took pages in use). Now each try skips further
   past the page in use than the last, 64 KB doubling to 64 MB, so the
   search gets out of a busy region in a few tries; and a free run, once
   found, is where the next claim's search starts (V3DRender 0.51: from
   the last free run). */
#define FREE_POOL_AREA	6
#define FREE_TRIES	64
#define NO_PAGE		0xFFFFFFFFu
#define SKIP_FIRST	0x10000u		/* 64 KB */
#define SKIP_MOST	0x4000000u		/* 64 MB */


uint32_t imx6_runs_free, imx6_runs_moved, imx6_free_skips;

static int
run_free (uint32_t page, uint32_t n, uint32_t *bad)
{
  static int32_t e[BATCH * 4];
  for (uint32_t i = 0; i < n; i += BATCH)
    {
      uint32_t k = n - i < BATCH ? n - i : BATCH;
      for (uint32_t j = 0; j < k; j++)
	{
	  e[j * 4] = -1;
	  e[j * 4 + 1] = (int32_t) (page + i + j);
	  e[j * 4 + 2] = -1;
	  e[j * 4 + 3] = 0;
	}
      regs r = {{ 25, FREE_POOL_AREA, (unsigned) e, k }};
      if (swix_regs (OS_DynamicArea, &r))
	{
	  *bad = NO_PAGE;
	  return 0;
	}
      for (uint32_t j = 0; j < k; j++)
	if (e[j * 4] == -1)
	  {
	    *bad = page + i + j;
	    return 0;
	  }
    }
  return 1;
}

/* a page's physical address (OS_Memory 64), 0 if RISC OS won't say or
   it is beyond 4 GB */
static uint32_t
page_pa (uint32_t page)
{
  uint32_t b[5] = { page, 0, 0, 0, 0 };
  regs r = {{ 64u | 1u << 8 | 1u << 13, (unsigned) b, 1 }};
  if (swix_regs (OS_Memory, &r) || b[4])
    return 0;
  return b[3];
}

static uint32_t find_run_of (uint32_t n, int free_only);
#define find_run(n) find_run_of ((n), 0)
static oserror *contiguous_at (struct pmp *a, const char *name, uint32_t pages, uint32_t extra,
			       uint32_t first);

/* a run of n contiguous pages: its first page's number, or NO_PAGE.
   (0.17) free_only: NO_PAGE too if no run of free pages was found,
   instead of the first run offered (whose pages in use RISC OS moves) */
static uint32_t
find_run_of (uint32_t n, int free_only)
{
  regs r = {{ 12, n << 12, 12, 0 }};
  if (swix_regs (OS_Memory, &r) || r.r[3] == NO_PAGE)
    return NO_PAGE;
  uint32_t first = r.r[3], bad, got = NO_PAGE;
  if (run_free (first, n, &bad))
    got = first;
  uint32_t from = free_cursor, skip = SKIP_FIRST;
  for (int tries = 0; got == NO_PAGE && tries < FREE_TRIES && bad != NO_PAGE; tries++)
    {
      if (!from)
	{
	  uint32_t pa = page_pa (bad);
	  if (!pa || pa > 0xFFFFFFFFu - 4096 - skip)
	    break;
	  from = pa + 4096 + skip;
	  skip = skip < SKIP_MOST ? skip * 2 : SKIP_MOST;
	}
      /* (the same question from an address up, and below 4 GB: all the
	 GPU's page table entries and registers can hold) */
      regs q = {{ 12u | 1u << 9, n << 12, 12, 0, from, 0, 0xFFFFFFFFu, 0 }};
      from = 0;
      if (swix_regs (OS_Memory, &q) || q.r[3] == NO_PAGE)
	break;
      imx6_free_skips++;
      if (run_free (q.r[3], n, &bad))
	got = q.r[3];
    }
  if (got == NO_PAGE)
    {
      if (free_only)
	return NO_PAGE;
      imx6_runs_moved++;
      return first;
    }
  imx6_runs_free++;
  uint32_t pa = page_pa (got);
  free_cursor = pa ? pa + (n << 12) : 0;
  return got;
}

/* a PMP of pages + extra pages, the first "pages" of them physically
   contiguous (a run found as above, then checked) */
static oserror *
contiguous (struct pmp *a, const char *name, uint32_t pages, uint32_t extra)
{
  return contiguous_at (a, name, pages, extra, find_run (pages));
}

/* (0.17) the same, with the run already found (first: its first page) */
static oserror *
contiguous_at (struct pmp *a, const char *name, uint32_t pages, uint32_t extra, uint32_t first)
{
  if (first == NO_PAGE)
    return ERR (err_contig);
  oserror *e = pmp_create (a, name, pages + extra);
  if (e)
    return e;
  regs r = {{ 0 }};
  r.r[3] = first;
  e = pmp_claim_map (a, 0, pages, r.r[3], PAGE_AP_PRIVILEGED);
  if (!e && extra)
    e = pmp_claim_map (a, pages, extra, DA_RELEASE, PAGE_AP_PRIVILEGED);
  if (e)
    return e;
  uint32_t pa = pa_of (a->base);
  if (!pa || (extra && !pa_of (a->base + pages * 4096)))
    return ERR (err_reach);
  for (uint32_t i = 1; i < pages; i++)
    if (pa_of (a->base + i * 4096) != pa + i * 4096)
      return ERR (err_contig);
  return 0;
}

/* The BO area: imx6_area_mb (the Size load option or EtnaRender$Size,
   256 MB if neither), halved down to 16 MB while the address space
   can't take it. Only address space: pages are claimed for BOs as they
   are made. Then the page table with the bad page, and the command
   memory. */
oserror *
imx6_memory (struct etna_dev *gpu)
{
  oserror *e = 0;
  /* RISC OS's limit on a dynamic area's size (OS_DynamicArea 8; 5.30
     limits areas to 128 MB unless it has been raised) is lifted while
     ours is made, and put back as it was (V3DRender 0.30) */
  regs c = {{ 8, 0, 0xFFFFFFFF, 0 }};
  int lifted = !swix_regs (OS_DynamicArea, &c);
  for (uint32_t mb = imx6_area_mb; mb >= 16; mb /= 2)
    if (!(e = pmp_create (&imx6.bo, "EtnaRender buffers", mb * 256)))
      break;
  if (lifted)
    {
      regs back = {{ 8, 0, c.r[2], 0 }};
      swix_regs (OS_DynamicArea, &back);
    }
  imx6_area_clamp = lifted ? c.r[2] : 0;
  if (e)
    return e;
  if (imx6.bo.pages < 16 * 256)
    return ERR (err_area);
  e = contiguous (&imx6.pt, "EtnaRender page table", PT_SIZE / 4096, 1);
  /* (0.17) the command memory: 2 MB if RISC OS has a run of pages that
     long, else 1 MB, else Linux's 256 KB. Mesa's streams (up to 32 KB
     and more) each take a 64 KB run of it, so 256 KB held 3 jobs at a
     time with the ring; 0 A.D. waited for room in half its submits. */
  uint32_t cmd_bytes = SUBALLOC_MAX, first = NO_PAGE;
  if (!e)
    for (;;)
      {
	/* (more than 256 KB only from free pages: rather Linux's size
	   than pages RISC OS must move from under their owners) */
	first = find_run_of (cmd_bytes / 4096, cmd_bytes > SUBALLOC_SIZE);
	if (first != NO_PAGE || cmd_bytes == SUBALLOC_SIZE)
	  break;
	cmd_bytes /= 2;
      }
  if (!e)
    e = contiguous_at (&imx6.cmd, "EtnaRender commands", cmd_bytes / 4096, 0, first);
  if (e)
    return e;
  memset (imx6.cmd.base, 0, cmd_bytes);
  gpu->cmd_bytes = cmd_bytes;
  gpu->pt = (uint32_t *) imx6.pt.base;
  gpu->pt_pa = pa_of (imx6.pt.base);
  gpu->bad_page = (uint32_t *) (imx6.pt.base + PT_SIZE);
  gpu->bad_page_pa = pa_of (imx6.pt.base + PT_SIZE);
  gpu->cmd = (uint32_t *) imx6.cmd.base;
  gpu->cmd_pa = pa_of (imx6.cmd.base);
  gpu->area = imx6.bo.base;
  gpu->area_pages = imx6.bo.pages;
  return 0;
}

void
imx6_memory_free (void)
{
  if (imx6.pt.area)
    pmp_unmap_release (&imx6.pt, 0, imx6.pt.pages);
  if (imx6.cmd.area)
    pmp_unmap_release (&imx6.cmd, 0, imx6.cmd.pages);
  pmp_remove (&imx6.pt);
  pmp_remove (&imx6.cmd);
  pmp_remove (&imx6.bo);
  imx6.pt.pages = imx6.cmd.pages = imx6.bo.pages = 0;
}

/* ---- the rest of etna_plat.h ---- */

uint32_t
plat_time_cs (void)
{
  regs r = {{ 0 }};
  swix_regs (OS_ReadMonotonicTime, &r);
  return r.r[0];
}

/* (0.10) Linux's mb(): on a Cortex-A9 with a PL310, dsb and
   outer_sync (the PL310's Cache Sync). The PL310 keeps writes to
   Normal non-cacheable memory (the ring, the job streams, Mesa's
   write-combined buffers) in its store buffer, and may reorder them
   there; a DSB alone doesn't drain it, so the GPU could read a stale
   word of a stream it had just been told to run. RISC OS's
   DSB_ReadWrite ARMop drains it (the PRM: "the memory barrier ARMops
   must be used rather than a direct ARMv7 sync instruction"). Kept
   for a RISC OS without OS_MMUControl 2: the instruction. */
void
plat_barrier (void)
{
  if (armop_dsb)
    armop_dsb ();
  else
    __asm__ volatile ("dsb sy" ::: "memory");
}

unsigned
plat_irq_off (void)
{
  unsigned cpsr;
  __asm__ volatile ("mrs %0, cpsr\n\tcpsid i" : "=r" (cpsr) :: "memory");
  return cpsr;
}

void
plat_irq_restore (unsigned cpsr)
{
  if (!(cpsr & 0x80))
    __asm__ volatile ("cpsie i" ::: "memory");
}

/* Waits for an interrupt (the GPU's, or the 100 Hz timer's), and lets it
   be taken. */
int imx6_no_wfi;
uint32_t imx6_area_mb = 256;
uint32_t imx6_area_clamp;

void
plat_wait (void)
{
  /* (0.34) WFI with interrupts off ends when one is pending, which is
     then taken as they come on: one that came just before the WFI isn't
     missed, and a caller that looked with them off can't lose one either */
  unsigned s = plat_irq_off ();
  if (!imx6_no_wfi)
    __asm__ volatile ("dsb sy\n\twfi" ::: "memory");
  __asm__ volatile ("cpsie i\n\tisb" ::: "memory");
  if (s & 0x80)
    __asm__ volatile ("cpsid i" ::: "memory");
}

/* (0.15) UpCall_Sleep, r1 the poll word; r2 "V3DR" (&52443356), the
   mark V3DRender made for a RISC3D driver's GPU wait (MWC serves
   forwarded SWIs inside it; UnixLib claims only these for its threads);
   r3 1 if a claim ends the request with EINTR (sleep on), 0 if the wait
   just carries on. Claimed: r0 = 0. */
#define OS_UpCall	0x33
#define OS_SetCallBack	0x1B
int
plat_sleep (volatile uint32_t *word, int ends)
{
  regs r = {{ 6, (unsigned) word, 0x52443356u, (unsigned) ends }};
  if (swix_regs (OS_UpCall, &r))
    return 0;
  return r.r[0] == 0;
}

/* (0.15) the published fences' area: an ordinary dynamic area, not
   draggable, user mode may only read it (access 1), up to a header page
   and a table for every file */
static int pub_area;
static uint8_t *pub_base;
static uint32_t pub_size;
#define PUB_MAX (ETNA_PUB_HEADER + ETNA_MAX_FILES * ETNA_PUB_FILE)

void *
plat_pub_area (uint32_t bytes)
{
  bytes = (bytes + 4095) & ~4095u;
  if (bytes > PUB_MAX)
    return 0;
  if (!pub_area)
    {
      regs r = {{ 0, (unsigned) -1, bytes, (unsigned) -1, DA_FLAG_NOT_DRAGGABLE | 1,
		  PUB_MAX, 0, 0, (unsigned) "EtnaRender fences" }};
      if (swix_regs (OS_DynamicArea, &r))
	return 0;
      pub_area = (int) r.r[1];
      pub_base = (uint8_t *) r.r[3];
      pub_size = bytes;
      memset (pub_base, 0, bytes);
      return pub_base;
    }
  if (bytes > pub_size)
    {
      regs r = {{ (unsigned) pub_area, bytes - pub_size }};
      if (swix_regs (0x2A, &r))		/* OS_ChangeDynamicArea */
	return 0;
      memset (pub_base + pub_size, 0, bytes - pub_size);
      pub_size = bytes;
    }
  return pub_base;
}

void
imx6_pub_free (void)
{
  if (!pub_area)
    return;
  regs r = {{ 1, (unsigned) pub_area }};
  swix_regs (OS_DynamicArea, &r);
  pub_area = 0;
  pub_base = 0;
  pub_size = 0;
}

/* (from the interrupt and the ticker too: both run in SVC mode with
   SVC's r14 kept) */
void
plat_wake (void)
{
  regs r = {{ 0 }};
  swix_regs (OS_SetCallBack, &r);
}

void *
plat_alloc (size_t bytes)
{
  void *p = rma_claim (bytes);
  if (p)
    memset (p, 0, bytes);
  return p;
}

void
plat_free (void *p)
{
  rma_free (p);
}

/* the last few messages, for *EtnaRender (safe with interrupts off) */
struct imx6_log imx6_log[IMX6_LOG];
unsigned imx6_log_next;

void
plat_log (struct etna_dev *gpu, const char *msg, uint32_t value)
{
  (void) gpu;
  struct imx6_log *l = &imx6_log[imx6_log_next++ % IMX6_LOG];
  l->msg = msg;
  l->value = value;
}

/* ---- (0.06) the screen, for DRM_IOCTL_RISCOS_PRESENT ---- */

#define OS_ReadVduVariables	0x31
#define MODEFLAGS_NONGRAPHICS	(1u << 0)
#define MODEFLAGS_TELETEXT	(1u << 2)
#define MODEFLAGS_565		(1u << 7)	/* 16 bpp: 5:6:5 (else 1:5:5:5) */
#define MODEFLAGS_FORMAT	(3u << 12)	/* the data format: 0 RGB */
#define MODEFLAGS_RGB		(1u << 14)	/* R in the high bits (TRGB) */
#define MODEFLAGS_ALPHA		(1u << 15)	/* the top byte (bit) is alpha */
#define DA_FLAG_NOT_CACHEABLE	(1u << 5)

/* the screen's physical address, found again only when it moves */
static const uint8_t *screen_at;
static uint32_t screen_bytes, screen_pa;
uint32_t imx6_screen_pa_looks;		/* how often (for *EtnaRender) */

/* As V3DRender reads it, on each present: the mode now (VDU variables),
   where the VDU writes now (ScreenStart, so the bank OS_Byte 112 chose),
   whether the CPU caches the screen (dynamic area 2's flags), and the
   physical address, if the screen is one physically contiguous run (else
   0: the CPU copies everything). */
int
plat_present_screen (struct etna_dev *gpu, struct etna_screen *scr)
{
  (void) gpu;
  int in[8];
  unsigned out[8];
  in[0] = 0;				/* ModeFlags */
  in[1] = 3;				/* NColour */
  in[2] = 6;				/* LineLength */
  in[3] = 9;				/* Log2BPP */
  in[4] = 11;				/* XWindLimit */
  in[5] = 12;				/* YWindLimit */
  in[6] = 148;				/* ScreenStart */
  in[7] = -1;
  regs r = {{ (unsigned) in, (unsigned) out }};
  if (swix_regs (OS_ReadVduVariables, &r))
    return -ETNA_EINVAL;
  uint32_t flags = out[0], ncolour = out[1];
  if (flags & (MODEFLAGS_NONGRAPHICS | MODEFLAGS_TELETEXT | MODEFLAGS_FORMAT))
    return -ETNA_EINVAL;
  if (out[3] == 5)
    scr->bpp = 4;
  else if (out[3] == 4 && ncolour != 4095)
    {
      scr->bpp = 2;
      scr->is565 = (flags & MODEFLAGS_565) != 0;
    }
  else
    return -ETNA_EINVAL;		/* 4K colours, 8 bpp and below, 24 bpp packed */
  scr->rgb = !(flags & MODEFLAGS_RGB);
  scr->alpha = (flags & MODEFLAGS_ALPHA) != 0;
  scr->width = out[4] + 1;
  scr->height = out[5] + 1;
  scr->stride = out[2];
  scr->cpu = (uint8_t *) out[6];
  if (!scr->cpu || scr->width > 16384 || scr->height > 16384)
    return -ETNA_EINVAL;

  /* the GPU's writes would be lost behind the CPU's cache */
  regs d = {{ 2, 2 }};
  if (!swix_regs (OS_DynamicArea, &d) && !(d.r[4] & DA_FLAG_NOT_CACHEABLE))
    return -ETNA_EBUSY;

  uint32_t bytes = scr->stride * scr->height;
  if (scr->cpu != screen_at || bytes != screen_bytes)
    {
      imx6_screen_pa_looks++;
      uint32_t pa = pa_of (scr->cpu);
      uintptr_t first = (uintptr_t) scr->cpu & ~(uintptr_t) (ETNA_PAGE - 1);
      for (uintptr_t va = first + ETNA_PAGE; pa && va < (uintptr_t) scr->cpu + bytes; va += ETNA_PAGE)
	if (pa_of ((const void *) va) != (pa & ~(ETNA_PAGE - 1)) + (va - first))
	  pa = 0;			/* not one run: the CPU copies */
      screen_at = scr->cpu;
      screen_bytes = bytes;
      screen_pa = pa;
    }
  scr->pa = screen_pa;
  return 0;
}

/* ---- (0.26) the 2D core (the GC320) ---- */

#define GPU2D_BASE	0x00134000u
#define GIC_DIST_BASE	0x00A01000u	/* the Cortex-A9 MPCore's interrupt distributor */
#define GICD_ISPENDR1	0x204u		/* pending, interrupts 32-63 */
#define GPU2D_IRQ	42u		/* SPI 10 (Linux's imx6qdl.dtsi) */
#define HAL_IRQDISABLE	2u

static volatile uint32_t *gpu2d, *gicd;
static int g2d_clock_ours, g2d_irq_masked;

uint32_t
etna2d_rd (uint32_t reg)
{
  return gpu2d[reg / 4];
}

void
etna2d_wr (uint32_t reg, uint32_t val)
{
  plat_barrier ();
  gpu2d[reg / 4] = val;
}

/* Another driver of the GC320: R-Comp's acceleration module (IMXGC320,
   named in Geminus's manual), Geminus itself (which loads its own GC320
   driver from !GemConfig's Drivers when it finds one), or Turbo Graphics.
   (0.33) IMXGC320 and Geminus added: the earlier names were guesses */
static int no_other_2d;			/* (0.34) looked, and there was none; asked again when a module starts */
void
imx6_modules_changed (void)
{
  mwc_state = 0;			/* (0.38) */
  no_other_2d = 0;
}

static int
turbo_graphics_loaded (void)
{
  if (no_other_2d)
    return 0;
  static const char names[][16] = { "IMXGC320", "Geminus", "TurboGraphics", "TurboGfx", "Turbo", "RCompTurbo",
				    "GC320" };
  for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++)
    {
      regs r = {{ 18, (unsigned) names[i] }};
      if (!swix_regs (OS_Module, &r))
	return 1;
    }
  no_other_2d = 1;
  return 0;
}

int
plat_2d_up (uint32_t *clock)
{
  if (turbo_graphics_loaded ())
    return 2;
  if (!imx6.ccm || !imx6.anatop)
    return 3;
  /* the PU domain powered (ERR004341: never touch a power-gated GPU2D) */
  if (((imx6.anatop[PMU_REG_CORE / 4] >> 9) & 0x1F) == 0)
    return 3;
  if (!gpu2d && map (GPU2D_BASE, 0x4000, &gpu2d))
    return 3;
  if (!gicd)
    map (GIC_DIST_BASE, 0x1000, &gicd);
  /* its clock (CCGR1 CG12): on, or turned on here and off again after */
  uint32_t ccgr1 = imx6.ccm[CCM_CCGR1 / 4];
  if (((ccgr1 >> 24) & 3) == 0)
    {
      imx6.ccm[CCM_CCGR1 / 4] = ccgr1 | (3u << 24);
      plat_udelay (2);
      g2d_clock_ours = 1;
    }
  *clock = g2d_clock_ours ? 2 : 1;
  /* its interrupt masked until it's claimed (plat_2d_irq_claim) */
  if (!g2d_irq_masked)
    {
      regs r = {{ GPU2D_IRQ, 0, 0, 0, 0, 0, 0, 0, 0, HAL_IRQDISABLE }};	/* OS_Hardware 0 */
      swix_regs (OS_Hardware, &r);
      g2d_irq_masked = 1;
    }
  return 0;
}

void
plat_2d_down (void)
{
  if (g2d_clock_ours && imx6.ccm)
    {
      imx6.ccm[CCM_CCGR1 / 4] &= ~(3u << 24);
      g2d_clock_ours = 0;
    }
}

int
plat_2d_irq_asserted (void)
{
  if (!gicd)
    return -1;
  return (gicd[GICD_ISPENDR1 / 4] >> (GPU2D_IRQ - 32)) & 1;
}
