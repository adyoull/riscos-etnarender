/* imx6_sensors.c (0.07): the chip's temperature and the ARM's clock, for
   RISC3D's statistics (reason 6: R3D_STATS_TEMPERATURE, _ARM_CLOCK).

   Temperature: the anatop block's TEMPMON sensor, as Linux's
   imx_thermal.c reads it on the i.MX6Q (its imx6_calibrate_data and
   imx_get_temp): the fuse OCOTP_ANA1 holds the count the sensor gave at
   25 C (bits 31-20), and the reading is linear from there. Nothing here
   waits: the first look starts the sensor measuring once a second (if it
   isn't already measuring), and a reading is given once the sensor says
   it has finished one. A fuse or a reading that makes no sense gives
   none.

   The ARM's clock: as Linux's clk-imx6q.c builds it: pll1_sw (CCSR bit
   2) chooses PLL1 (24 MHz x DIV_SELECT / 2, or 24 MHz when bypassed) or
   the step clock (CCSR bit 8: the 24 MHz oscillator or pll2_pfd2, 528 MHz
   x 18 / its fraction), and CACRR's ARM_PODF divides it.

   The blocks are mapped with OS_Memory 13 at the first look (not at the
   module's start).

   SPDX-License-Identifier: GPL-2.0-only
   Copyright (c) 2026 Andrew Youll */

#include <stdint.h>
#include "cmodule.h"
#include "imx6_sensors.h"

#define OS_Memory		0x68
#define ANATOP_BASE		0x020C8000u
#define CCM_BASE		0x020C4000u
#define OCOTP_BASE		0x021BC000u

#define ANADIG_PLL_ARM		0x000u
#define ANADIG_PLL_SYS		0x030u
#define ANADIG_PFD_528		0x100u
#define TEMPSENSE0		0x180u		/* +4 set, +8 clear */
#define TEMPSENSE1		0x190u
#define TEMPSENSE0_POWER_DOWN	(1u << 0)
#define TEMPSENSE0_MEASURE_TEMP	(1u << 1)
#define TEMPSENSE0_FINISHED	(1u << 2)
#define TEMPSENSE1_MEASURE_FREQ	0xFFFFu
#define CCM_CCSR		0x00Cu
#define CCM_CACRR		0x010u
#define CCM_CCGR2		0x070u
#define CCGR2_OCOTP		(3u << 12)	/* CG6: iim_clk, the fuses' */
#define OCOTP_ANA1		0x4E0u

/* Linux's imx_thermal.c */
#define FACTOR0 10000000u
#define FACTOR1 15423u
#define FACTOR2 4148468u
#define OFFSET 3580661u

static volatile uint32_t *anatop, *ccm, *ocotp;
static int mapped;			/* 1 yes, -1 couldn't */
static uint32_t c1, c2;			/* 0: no calibration */
static int started;

static volatile uint32_t *
map (uint32_t pa)
{
  regs r = {{ 13, pa, 0x1000 }};
  if (swix_regs (OS_Memory, &r))
    return 0;
  return (volatile uint32_t *) r.r[3];
}

/* (no division in the module but by constants) */
static uint32_t
udiv (uint64_t n, uint32_t d)
{
  uint64_t q = 0, r = 0;
  if (!d)
    return 0;
  for (int i = 63; i >= 0; i--)
    {
      r = (r << 1) | ((n >> i) & 1);
      if (r >= d)
	{
	  r -= d;
	  q |= (uint64_t) 1 << i;
	}
    }
  return q > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t) q;
}

static int
up (void)
{
  if (!mapped)
    {
      anatop = map (ANATOP_BASE);
      ccm = map (CCM_BASE);
      ocotp = map (OCOTP_BASE);
      mapped = anatop && ccm && ocotp ? 1 : -1;
      if (mapped > 0)
	{
	  /* imx6_calibrate_data: n1, the count at 25 C */
	  /* (0.36) the fuses' clock on for the read: reading them without
	     it can stop the machine, and only the ARMX6 is known to
	     leave it on */
	  uint32_t gate = ccm[CCM_CCGR2 / 4];
	  if ((gate & CCGR2_OCOTP) != CCGR2_OCOTP)
	    {
	      ccm[CCM_CCGR2 / 4] = gate | CCGR2_OCOTP;
	      (void) ccm[CCM_CCGR2 / 4];
	      __asm__ volatile ("dsb sy" ::: "memory");
	    }
	  uint32_t ana1 = ocotp[OCOTP_ANA1 / 4], n1 = ana1 >> 20;
	  if ((gate & CCGR2_OCOTP) != CCGR2_OCOTP)
	    ccm[CCM_CCGR2 / 4] = gate;
	  if (ana1 && ana1 != 0xFFFFFFFFu && n1 && FACTOR1 * n1 > FACTOR2)
	    {
	      c1 = udiv ((uint64_t) FACTOR0 * 1000u, FACTOR1 * n1 - FACTOR2);
	      c2 = n1 * c1 + 1000u * 25u + OFFSET / 1000u;
	    }
	}
    }
  return mapped > 0;
}

int
imx6_temperature_mc (int32_t *mc)
{
  if (!up () || !c1)
    return 0;
  uint32_t t0 = anatop[TEMPSENSE0 / 4];
  if (!started)
    {
      started = 1;
      /* not measuring: measure once a second (32768 ticks), on our own */
      if (t0 & TEMPSENSE0_POWER_DOWN || !(t0 & TEMPSENSE0_MEASURE_TEMP))
	{
	  anatop[(TEMPSENSE1 + 8) / 4] = TEMPSENSE1_MEASURE_FREQ;
	  anatop[(TEMPSENSE1 + 4) / 4] = 0x8000u;
	  anatop[(TEMPSENSE0 + 8) / 4] = TEMPSENSE0_POWER_DOWN;
	  anatop[(TEMPSENSE0 + 4) / 4] = TEMPSENSE0_MEASURE_TEMP;
	  return 0;
	}
    }
  if (t0 & TEMPSENSE0_POWER_DOWN || !(t0 & TEMPSENSE0_FINISHED))
    return 0;
  uint32_t n = (t0 >> 8) & 0xFFFu;
  int32_t t = (int32_t) (c2 - n * c1);		/* imx_get_temp */
  if (t < -40000 || t > 125000)
    return 0;
  *mc = t;
  return 1;
}

uint32_t
imx6_arm_mhz (void)
{
  if (!up ())
    return 0;
  uint32_t ccsr = ccm[CCM_CCSR / 4], podf = (ccm[CCM_CACRR / 4] & 7u) + 1, khz;
  if (!(ccsr & (1u << 2)))
    {
      uint32_t pll = anatop[ANADIG_PLL_ARM / 4];
      if (pll & (1u << 12) && !(pll & (1u << 16)))
	return 0;				/* powered down, not bypassed */
      khz = pll & (1u << 16) ? 24000u : 12000u * (pll & 0x7Fu);
    }
  else if (!(ccsr & (1u << 8)))
    khz = 24000u;
  else
    {
      uint32_t frac = (anatop[ANADIG_PFD_528 / 4] >> 16) & 0x3Fu;
      uint32_t pll2 = anatop[ANADIG_PLL_SYS / 4] & 1u ? 528000u : 480000u;
      if (frac < 12)
	return 0;
      khz = udiv ((uint64_t) pll2 * 18u, frac);
    }
  uint32_t mhz = udiv (khz, podf * 1000u);
  return mhz >= 24 && mhz <= 2000 ? mhz : 0;
}
