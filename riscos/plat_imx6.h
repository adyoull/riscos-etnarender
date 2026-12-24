/* plat_imx6.h: the i.MX6 platform's own calls, for module.c.
   SPDX-License-Identifier: GPL-2.0-only
   Copyright (c) 2026 Andrew Youll */
#ifndef PLAT_IMX6_H
#define PLAT_IMX6_H
#include <stdint.h>

/* what the i.MX6's registers for the GPU's power and clocks held */
struct imx6_power
{
  uint32_t digprog;		/* USB_ANALOG_DIGPROG: which i.MX6 */
  uint32_t reg_core;		/* PMU_REG_CORE: the LDOs' targets */
  uint32_t gpc_cntr, pgc_gpu_ctrl, pgc_gpu_sr;
  uint32_t ccgr1, ccgr3, ccgr6, cbcmr;
};

int imx6_cpu_is_a9 (void);		/* no hardware touched */
const char *imx6_platform_name (void);	/* OS_ReadSysInfo 9,7; 0 if none */
int imx6_name_matches (const char *name);
int imx6_has_imxvideo (void);		/* R-Comp's i.MX6 video module is loaded */
oserror *imx6_map (void);		/* the SoC's control registers */
uint32_t imx6_digprog (void);
int imx6_is_imx6 (uint32_t digprog);	/* 6Q/6D/6QP (&63) or 6DL/6S (&61) */
void imx6_read_power (struct imx6_power *p);
oserror *imx6_power_on (int *was_off);	/* Linux's PU domain power-on */
oserror *imx6_map_gpu (void);
uint32_t imx6_core_rate (void);		/* the GPU core clock, Hz, from the CCM */
uint32_t imx6_shader_rate (void);	/* its shader clock */
const char *imx6_source_name (uint32_t cbcmr, int shader);
int imx6_has_shader_clock (uint32_t digprog);
oserror *imx6_memory (struct etna_dev *gpu);
void imx6_memory_free (void);
void pmp_handler (void);		/* the veneer (header.s) */
extern int imx6_no_wfi;
extern int imx6_keep_clocks;		/* the KeepClocks option */
extern int imx6_clocks_changed;		/* the sources were changed at start */
extern uint32_t imx6_runs_free, imx6_runs_moved, imx6_free_skips;	/* the contiguous claims */
extern uint32_t imx6_area_clamp;		/* RISC OS's limit on a dynamic area's size, 0 if none */
extern int imx6_domain_in_use;		/* the 2D core was running at start: no power-up asked */
extern uint32_t imx6_area_mb;
extern struct imx6_power imx6_power_at_load;

#define IMX6_LOG 8
struct imx6_log { const char *msg; uint32_t value; };
extern struct imx6_log imx6_log[IMX6_LOG];
extern unsigned imx6_log_next;
extern uint32_t imx6_screen_pa_looks;
/* (0.09) cached BOs: the kernel's ARMops found at load; cleans by range
   and of the whole cache, and their time in centiseconds */
void imx6_cache_init (void);
extern uint32_t imx6_cache_ranges, imx6_cache_wholes, imx6_cache_cs;
extern uint32_t imx6_range_dsbs, imx6_claim_cleans, imx6_claim_clean_pages;	/* (0.19) */
extern int imx6_claim_clean;		/* (0.21) *EtnaRender claimclean on|off */
extern int imx6_no_cached;
uint32_t imx6_cache_threshold (int set, uint32_t bytes);	/* (0.11) */
extern uint32_t imx6_cache_kernel_threshold;
extern uint32_t imx6_barrier_armop;	/* (0.10) barriers by the DSB_ReadWrite ARMop */	/* (0.06) the present found the screen's address again */

void imx6_ticks_init (void);
int imx6_clean_cost_measure (void);	/* (0.24) a present clean's costs, measured: 1, or 0 (the defaults) */
void imx6_pub_free (void);		/* (0.15) the published fences' area goes */

void imx6_modules_changed (void);	/* (0.34) a module has started or gone */
int imx6_other_cores (void);		/* (0.38) MWC is loaded */
extern uint32_t imx6_l1_passes, imx6_l1_alls;
uint32_t imx6_l1_all_ns (void);		/* (0.39) MWC cleans every core's L1 in this; 0: it can't */
#endif
