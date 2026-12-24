/* etna_hw.c: the GPU core itself.

   The first part of this file is Linux's etnaviv_gpu.c (identify, clock,
   reset, clock gating, pulse eater, hardware set-up, the front end's
   start), function for function with Linux's names and text; what is
   changed is marked or noted in NOTICE: no HWDB, clocks and security
   mode; logging; the reset loop counted instead of timed. The second
   part is etnaviv_gpu_init, the interrupt handler, the hang check
   (etnaviv_sched.c's etnaviv_sched_timedout_job) and recovery
   (etnaviv_gpu_recover_hang), rewritten for this core's jobs.

   SPDX-License-Identifier: GPL-2.0-only
   Copyright (C) 2015-2018 Etnaviv Project
   Copyright (c) 2026 Andrew Youll */
#include "etna.h"

#define ETNA_RESET_TRIES 10000

/* ---- registers (Linux's etnaviv_gpu.h) ---- */

void
gpu_write (struct etna_dev *gpu, u32 reg, u32 data)
{
  etna_wr (gpu, reg, data);
}

u32
gpu_read (struct etna_dev *gpu, u32 reg)
{
  /* On some variants, such as the GC7000r6009, some FE registers
     need two reads to be consistent. Do that extra read here and
     throw away the result. */
  if (reg >= VIVS_FE_DMA_STATUS && reg <= VIVS_FE_AUTO_FLUSH)
    etna_rd (gpu, reg);
  return etna_rd (gpu, reg);
}

static u32
gpu_fix_power_address (struct etna_dev *gpu, u32 reg)
{
  /* Power registers in GC300 < 2.0 are offset by 0x100 */
  if (gpu->identity.model == chipModel_GC300 && gpu->identity.revision < 0x2000)
    reg += 0x100;
  return reg;
}

void
gpu_write_power (struct etna_dev *gpu, u32 reg, u32 data)
{
  etna_wr (gpu, gpu_fix_power_address (gpu, reg), data);
}

u32
gpu_read_power (struct etna_dev *gpu, u32 reg)
{
  return etna_rd (gpu, gpu_fix_power_address (gpu, reg));
}

void
gpu_write_power_sync (struct etna_dev *gpu, u32 reg, u32 data)
{
  gpu_write_power (gpu, reg, data);
  gpu_read_power (gpu, reg);
}

/* ---- from Linux's etnaviv_gpu.c ---- */

int etnaviv_gpu_get_param(struct etna_dev *gpu, u32 param, u64 *value)
{
	switch (param) {
	case ETNAVIV_PARAM_GPU_MODEL:
		*value = gpu->identity.model;
		break;

	case ETNAVIV_PARAM_GPU_REVISION:
		*value = gpu->identity.revision;
		break;

	case ETNAVIV_PARAM_GPU_FEATURES_0:
		*value = gpu->identity.features;
		break;

	case ETNAVIV_PARAM_GPU_FEATURES_1:
		*value = gpu->identity.minor_features0;
		break;

	case ETNAVIV_PARAM_GPU_FEATURES_2:
		*value = gpu->identity.minor_features1;
		break;

	case ETNAVIV_PARAM_GPU_FEATURES_3:
		*value = gpu->identity.minor_features2;
		break;

	case ETNAVIV_PARAM_GPU_FEATURES_4:
		*value = gpu->identity.minor_features3;
		break;

	case ETNAVIV_PARAM_GPU_FEATURES_5:
		*value = gpu->identity.minor_features4;
		break;

	case ETNAVIV_PARAM_GPU_FEATURES_6:
		*value = gpu->identity.minor_features5;
		break;

	case ETNAVIV_PARAM_GPU_FEATURES_7:
		*value = gpu->identity.minor_features6;
		break;

	case ETNAVIV_PARAM_GPU_FEATURES_8:
		*value = gpu->identity.minor_features7;
		break;

	case ETNAVIV_PARAM_GPU_FEATURES_9:
		*value = gpu->identity.minor_features8;
		break;

	case ETNAVIV_PARAM_GPU_FEATURES_10:
		*value = gpu->identity.minor_features9;
		break;

	case ETNAVIV_PARAM_GPU_FEATURES_11:
		*value = gpu->identity.minor_features10;
		break;

	case ETNAVIV_PARAM_GPU_FEATURES_12:
		*value = gpu->identity.minor_features11;
		break;

	case ETNAVIV_PARAM_GPU_STREAM_COUNT:
		*value = gpu->identity.stream_count;
		break;

	case ETNAVIV_PARAM_GPU_REGISTER_MAX:
		*value = gpu->identity.register_max;
		break;

	case ETNAVIV_PARAM_GPU_THREAD_COUNT:
		*value = gpu->identity.thread_count;
		break;

	case ETNAVIV_PARAM_GPU_VERTEX_CACHE_SIZE:
		*value = gpu->identity.vertex_cache_size;
		break;

	case ETNAVIV_PARAM_GPU_SHADER_CORE_COUNT:
		*value = gpu->identity.shader_core_count;
		break;

	case ETNAVIV_PARAM_GPU_PIXEL_PIPES:
		*value = gpu->identity.pixel_pipes;
		break;

	case ETNAVIV_PARAM_GPU_VERTEX_OUTPUT_BUFFER_SIZE:
		*value = gpu->identity.vertex_output_buffer_size;
		break;

	case ETNAVIV_PARAM_GPU_BUFFER_SIZE:
		*value = gpu->identity.buffer_size;
		break;

	case ETNAVIV_PARAM_GPU_INSTRUCTION_COUNT:
		*value = gpu->identity.instruction_count;
		break;

	case ETNAVIV_PARAM_GPU_NUM_CONSTANTS:
		*value = gpu->identity.num_constants;
		break;

	case ETNAVIV_PARAM_GPU_NUM_VARYINGS:
		*value = gpu->identity.varyings_count;
		break;

	case ETNAVIV_PARAM_SOFTPIN_START_ADDR:
		/* (MMU version 1 only here: no softpin) */
		*value = ~0ULL;
		break;

	case ETNAVIV_PARAM_GPU_PRODUCT_ID:
		*value = gpu->identity.product_id;
		break;

	case ETNAVIV_PARAM_GPU_CUSTOMER_ID:
		*value = gpu->identity.customer_id;
		break;

	case ETNAVIV_PARAM_GPU_ECO_ID:
		*value = gpu->identity.eco_id;
		break;

	default:
		return -ETNA_EINVAL;
	}

	return 0;
}

static inline int etnaviv_is_model_rev(struct etna_dev *gpu, u32 model, u32 revision)
{
	return gpu->identity.model == model &&
	       gpu->identity.revision == revision;
}

#define etnaviv_field(val, field) \
	(((val) & field##__MASK) >> field##__SHIFT)

static void etnaviv_hw_specs(struct etna_dev *gpu)
{
	if (gpu->identity.minor_features0 &
	    chipMinorFeatures0_MORE_MINOR_FEATURES) {
		u32 specs[4];
		unsigned int streams;

		specs[0] = gpu_read(gpu, VIVS_HI_CHIP_SPECS);
		specs[1] = gpu_read(gpu, VIVS_HI_CHIP_SPECS_2);
		specs[2] = gpu_read(gpu, VIVS_HI_CHIP_SPECS_3);
		specs[3] = gpu_read(gpu, VIVS_HI_CHIP_SPECS_4);

		gpu->identity.stream_count = etnaviv_field(specs[0],
					VIVS_HI_CHIP_SPECS_STREAM_COUNT);
		gpu->identity.register_max = etnaviv_field(specs[0],
					VIVS_HI_CHIP_SPECS_REGISTER_MAX);
		gpu->identity.thread_count = etnaviv_field(specs[0],
					VIVS_HI_CHIP_SPECS_THREAD_COUNT);
		gpu->identity.vertex_cache_size = etnaviv_field(specs[0],
					VIVS_HI_CHIP_SPECS_VERTEX_CACHE_SIZE);
		gpu->identity.shader_core_count = etnaviv_field(specs[0],
					VIVS_HI_CHIP_SPECS_SHADER_CORE_COUNT);
		gpu->identity.pixel_pipes = etnaviv_field(specs[0],
					VIVS_HI_CHIP_SPECS_PIXEL_PIPES);
		gpu->identity.vertex_output_buffer_size =
			etnaviv_field(specs[0],
				VIVS_HI_CHIP_SPECS_VERTEX_OUTPUT_BUFFER_SIZE);

		gpu->identity.buffer_size = etnaviv_field(specs[1],
					VIVS_HI_CHIP_SPECS_2_BUFFER_SIZE);
		gpu->identity.instruction_count = etnaviv_field(specs[1],
					VIVS_HI_CHIP_SPECS_2_INSTRUCTION_COUNT);
		gpu->identity.num_constants = etnaviv_field(specs[1],
					VIVS_HI_CHIP_SPECS_2_NUM_CONSTANTS);

		gpu->identity.varyings_count = etnaviv_field(specs[2],
					VIVS_HI_CHIP_SPECS_3_VARYINGS_COUNT);

		/* This overrides the value from older register if non-zero */
		streams = etnaviv_field(specs[3],
					VIVS_HI_CHIP_SPECS_4_STREAM_COUNT);
		if (streams)
			gpu->identity.stream_count = streams;
	}

	/* Fill in the stream count if not specified */
	if (gpu->identity.stream_count == 0) {
		if (gpu->identity.model >= 0x1000)
			gpu->identity.stream_count = 4;
		else
			gpu->identity.stream_count = 1;
	}

	/* Convert the register max value */
	if (gpu->identity.register_max)
		gpu->identity.register_max = 1 << gpu->identity.register_max;
	else if (gpu->identity.model == chipModel_GC400)
		gpu->identity.register_max = 32;
	else
		gpu->identity.register_max = 64;

	/* Convert thread count */
	if (gpu->identity.thread_count)
		gpu->identity.thread_count = 1 << gpu->identity.thread_count;
	else if (gpu->identity.model == chipModel_GC400)
		gpu->identity.thread_count = 64;
	else if (gpu->identity.model == chipModel_GC500 ||
		 gpu->identity.model == chipModel_GC530)
		gpu->identity.thread_count = 128;
	else
		gpu->identity.thread_count = 256;

	if (gpu->identity.vertex_cache_size == 0)
		gpu->identity.vertex_cache_size = 8;

	if (gpu->identity.shader_core_count == 0) {
		if (gpu->identity.model >= 0x1000)
			gpu->identity.shader_core_count = 2;
		else
			gpu->identity.shader_core_count = 1;
	}

	if (gpu->identity.pixel_pipes == 0)
		gpu->identity.pixel_pipes = 1;

	/* Convert virtex buffer size */
	if (gpu->identity.vertex_output_buffer_size) {
		gpu->identity.vertex_output_buffer_size =
			1 << gpu->identity.vertex_output_buffer_size;
	} else if (gpu->identity.model == chipModel_GC400) {
		if (gpu->identity.revision < 0x4000)
			gpu->identity.vertex_output_buffer_size = 512;
		else if (gpu->identity.revision < 0x4200)
			gpu->identity.vertex_output_buffer_size = 256;
		else
			gpu->identity.vertex_output_buffer_size = 128;
	} else {
		gpu->identity.vertex_output_buffer_size = 512;
	}

	switch (gpu->identity.instruction_count) {
	case 0:
		if (etnaviv_is_model_rev(gpu, 0x2000, 0x5108) ||
		    gpu->identity.model == chipModel_GC880)
			gpu->identity.instruction_count = 512;
		else
			gpu->identity.instruction_count = 256;
		break;

	case 1:
		gpu->identity.instruction_count = 1024;
		break;

	case 2:
		gpu->identity.instruction_count = 2048;
		break;

	default:
		gpu->identity.instruction_count = 256;
		break;
	}

	if (gpu->identity.num_constants == 0)
		gpu->identity.num_constants = 168;

	if (gpu->identity.varyings_count == 0) {
		if (gpu->identity.minor_features1 & chipMinorFeatures1_HALTI0)
			gpu->identity.varyings_count = 12;
		else
			gpu->identity.varyings_count = 8;
	}

	/*
	 * For some cores, two varyings are consumed for position, so the
	 * maximum varying count needs to be reduced by one.
	 */
	if (etnaviv_is_model_rev(gpu, 0x5000, 0x5434) ||
	    etnaviv_is_model_rev(gpu, 0x4000, 0x5222) ||
	    etnaviv_is_model_rev(gpu, 0x4000, 0x5245) ||
	    etnaviv_is_model_rev(gpu, 0x4000, 0x5208) ||
	    etnaviv_is_model_rev(gpu, 0x3000, 0x5435) ||
	    etnaviv_is_model_rev(gpu, 0x2200, 0x5244) ||
	    etnaviv_is_model_rev(gpu, 0x2100, 0x5108) ||
	    etnaviv_is_model_rev(gpu, 0x2000, 0x5108) ||
	    etnaviv_is_model_rev(gpu, 0x1500, 0x5246) ||
	    etnaviv_is_model_rev(gpu, 0x880, 0x5107) ||
	    etnaviv_is_model_rev(gpu, 0x880, 0x5106))
		gpu->identity.varyings_count -= 1;
}

static void etnaviv_hw_identify(struct etna_dev *gpu)
{
	u32 chipIdentity;

	chipIdentity = gpu_read(gpu, VIVS_HI_CHIP_IDENTITY);

	/* Special case for older graphic cores. */
	if (etnaviv_field(chipIdentity, VIVS_HI_CHIP_IDENTITY_FAMILY) == 0x01) {
		gpu->identity.model    = chipModel_GC500;
		gpu->identity.revision = etnaviv_field(chipIdentity,
					 VIVS_HI_CHIP_IDENTITY_REVISION);
	} else {
		u32 chipDate = gpu_read(gpu, VIVS_HI_CHIP_DATE);

		gpu->identity.model = gpu_read(gpu, VIVS_HI_CHIP_MODEL);
		gpu->identity.revision = gpu_read(gpu, VIVS_HI_CHIP_REV);
		gpu->identity.customer_id = gpu_read(gpu, VIVS_HI_CHIP_CUSTOMER_ID);

		/*
		 * Reading these two registers on GC600 rev 0x19 result in a
		 * unhandled fault: external abort on non-linefetch
		 */
		if (!etnaviv_is_model_rev(gpu, 0x600, 0x19)) {
			gpu->identity.product_id = gpu_read(gpu, VIVS_HI_CHIP_PRODUCT_ID);
			gpu->identity.eco_id = gpu_read(gpu, VIVS_HI_CHIP_ECO_ID);
		}

		/*
		 * !!!! HACK ALERT !!!!
		 * Because people change device IDs without letting software
		 * know about it - here is the hack to make it all look the
		 * same.  Only for GC400 family.
		 */
		if ((gpu->identity.model & 0xff00) == 0x0400 &&
		    gpu->identity.model != chipModel_GC420) {
			gpu->identity.model = gpu->identity.model & 0x0400;
		}

		/* Another special case */
		if (etnaviv_is_model_rev(gpu, 0x300, 0x2201)) {
			u32 chipTime = gpu_read(gpu, VIVS_HI_CHIP_TIME);

			if (chipDate == 0x20080814 && chipTime == 0x12051100) {
				/*
				 * This IP has an ECO; put the correct
				 * revision in it.
				 */
				gpu->identity.revision = 0x1051;
			}
		}

		/*
		 * NXP likes to call the GPU on the i.MX6QP GC2000+, but in
		 * reality it's just a re-branded GC3000. We can identify this
		 * core by the upper half of the revision register being all 1.
		 * Fix model/rev here, so all other places can refer to this
		 * core by its real identity.
		 */
		if (etnaviv_is_model_rev(gpu, 0x2000, 0xffff5450)) {
			gpu->identity.model = chipModel_GC3000;
			gpu->identity.revision &= 0xffff;
		}

		if (etnaviv_is_model_rev(gpu, 0x1000, 0x5037) && (chipDate == 0x20120617))
			gpu->identity.eco_id = 1;

		if (etnaviv_is_model_rev(gpu, 0x320, 0x5303) && (chipDate == 0x20140511))
			gpu->identity.eco_id = 1;
	}


	gpu->idle_mask = ~VIVS_HI_IDLE_STATE_AXI_LP;
	/*
	 * (Linux looks the core up in its HWDB here, etnaviv_hwdb.c, and
	 * uses that instead of the registers on a match. None of the
	 * i.MX6's cores is in it, so the registers are always read.)
	 */

	gpu->identity.features = gpu_read(gpu, VIVS_HI_CHIP_FEATURE);

	/* Disable fast clear on GC700. */
	if (gpu->identity.model == chipModel_GC700)
		gpu->identity.features &= ~chipFeatures_FAST_CLEAR;

	/* These models/revisions don't have the 2D pipe bit */
	if ((gpu->identity.model == chipModel_GC500 &&
	     gpu->identity.revision <= 2) ||
	    gpu->identity.model == chipModel_GC300)
		gpu->identity.features |= chipFeatures_PIPE_2D;

	if ((gpu->identity.model == chipModel_GC500 &&
	     gpu->identity.revision < 2) ||
	    (gpu->identity.model == chipModel_GC300 &&
	     gpu->identity.revision < 0x2000)) {

		/*
		 * GC500 rev 1.x and GC300 rev < 2.0 doesn't have these
		 * registers.
		 */
		gpu->identity.minor_features0 = 0;
		gpu->identity.minor_features1 = 0;
		gpu->identity.minor_features2 = 0;
		gpu->identity.minor_features3 = 0;
		gpu->identity.minor_features4 = 0;
		gpu->identity.minor_features5 = 0;
	} else
		gpu->identity.minor_features0 =
				gpu_read(gpu, VIVS_HI_CHIP_MINOR_FEATURE_0);

	if (gpu->identity.minor_features0 &
	    chipMinorFeatures0_MORE_MINOR_FEATURES) {
		gpu->identity.minor_features1 =
				gpu_read(gpu, VIVS_HI_CHIP_MINOR_FEATURE_1);
		gpu->identity.minor_features2 =
				gpu_read(gpu, VIVS_HI_CHIP_MINOR_FEATURE_2);
		gpu->identity.minor_features3 =
				gpu_read(gpu, VIVS_HI_CHIP_MINOR_FEATURE_3);
		gpu->identity.minor_features4 =
				gpu_read(gpu, VIVS_HI_CHIP_MINOR_FEATURE_4);
		gpu->identity.minor_features5 =
				gpu_read(gpu, VIVS_HI_CHIP_MINOR_FEATURE_5);
	}

	/* GC600/300 idle register reports zero bits where modules aren't present */
	if (gpu->identity.model == chipModel_GC600 ||
	    gpu->identity.model == chipModel_GC300)
		gpu->idle_mask = VIVS_HI_IDLE_STATE_TX |
				 VIVS_HI_IDLE_STATE_RA |
				 VIVS_HI_IDLE_STATE_SE |
				 VIVS_HI_IDLE_STATE_PA |
				 VIVS_HI_IDLE_STATE_SH |
				 VIVS_HI_IDLE_STATE_PE |
				 VIVS_HI_IDLE_STATE_DE |
				 VIVS_HI_IDLE_STATE_FE;

	etnaviv_hw_specs(gpu);
}

static void etnaviv_gpu_load_clock(struct etna_dev *gpu, u32 clock)
{
	gpu_write(gpu, VIVS_HI_CLOCK_CONTROL, clock |
		  VIVS_HI_CLOCK_CONTROL_FSCALE_CMD_LOAD);
	gpu_write(gpu, VIVS_HI_CLOCK_CONTROL, clock);
}

static void etnaviv_gpu_update_clock(struct etna_dev *gpu)
{
	if (gpu->identity.minor_features2 &
	    chipMinorFeatures2_DYNAMIC_FREQUENCY_SCALING) {
		/* (Linux sets the core and shader clocks' rates here;
		   freq_scale is always 0 in this driver, the full rate,
		   which is what the platform leaves them at) */
	} else {
		unsigned int fscale = 1 << (6 - gpu->freq_scale);
		u32 clock = gpu_read(gpu, VIVS_HI_CLOCK_CONTROL);

		clock &= ~VIVS_HI_CLOCK_CONTROL_FSCALE_VAL__MASK;
		clock |= VIVS_HI_CLOCK_CONTROL_FSCALE_VAL(fscale);
		etnaviv_gpu_load_clock(gpu, clock);
	}

	/*
	 * Choose number of wait cycles to target a ~30us (1/32768) max latency
	 * until new work is picked up by the FE when it polls in the idle loop.
	 * If the GPU base frequency is unknown use 200 wait cycles.
	 */
	gpu->fe_waitcycles = gpu->base_rate_core >> (15 - gpu->freq_scale);
	if (gpu->fe_waitcycles < 200)
		gpu->fe_waitcycles = 200;
	if (gpu->fe_waitcycles > 0xffff)
		gpu->fe_waitcycles = 0xffff;
}

/* (0.22) *EtnaRender gpuclock: the GPU's clock divided by 2^scale with
   the FSCALE divider, as Linux's thermal cooling device does (it calls
   etnaviv_gpu_update_clock with gpu->lock held, at any time; the GC2000
   has no dynamic frequency scaling, so this is the divider path). Kept
   in freq_scale, so a reset brings it back too. Less current on the
   i.MX6's PU rail (GPU and VPU) for the same work, at less speed. */
void etnaviv_gpu_set_freq_scale(struct etna_dev *gpu, unsigned scale)
{
	if (scale > 3)
		scale = 3;
	gpu->freq_scale = scale;
	etnaviv_gpu_update_clock(gpu);
}

int etnaviv_hw_reset(struct etna_dev *gpu)
{
	u32 control, idle;
	unsigned int tries;
	int failed = 1;

	/*
	 * We hope that the GPU resets in under one second. (Linux tries
	 * for a second by the clock. This may run with interrupts off,
	 * when RISC OS's clock stands still, so the tries are counted:
	 * each takes 10 us at least.)
	 */
	for (tries = 0; tries < ETNA_RESET_TRIES; tries++) {
		unsigned int fscale = 1 << (6 - gpu->freq_scale);
		u32 pulse_eater = 0x01590880;

		/* disable clock gating */
		gpu_write_power_sync(gpu, VIVS_PM_POWER_CONTROLS, 0x0);

		/* disable pulse eater */
		pulse_eater |= BIT(17);
		gpu_write_power(gpu, VIVS_PM_PULSE_EATER, pulse_eater);
		pulse_eater |= BIT(0);
		gpu_write_power_sync(gpu, VIVS_PM_PULSE_EATER, pulse_eater);

		/* enable clock */
		control = VIVS_HI_CLOCK_CONTROL_FSCALE_VAL(fscale);
		etnaviv_gpu_load_clock(gpu, control);

		/* isolate the GPU. */
		control |= VIVS_HI_CLOCK_CONTROL_ISOLATE_GPU;
		gpu_write(gpu, VIVS_HI_CLOCK_CONTROL, control);

		/* set soft reset. (Linux's other way, for cores with the
		   security states, isn't needed: sec_mode is never
		   ETNA_SEC_KERNEL without the HWDB) */
		control |= VIVS_HI_CLOCK_CONTROL_SOFT_RESET;
		gpu_write(gpu, VIVS_HI_CLOCK_CONTROL, control);

		/* wait for reset. */
		plat_udelay(10);

		/* reset soft reset bit. */
		control &= ~VIVS_HI_CLOCK_CONTROL_SOFT_RESET;
		gpu_write(gpu, VIVS_HI_CLOCK_CONTROL, control);

		/* reset GPU isolation. */
		control &= ~VIVS_HI_CLOCK_CONTROL_ISOLATE_GPU;
		gpu_write(gpu, VIVS_HI_CLOCK_CONTROL, control);

		/* read idle register. */
		idle = gpu_read(gpu, VIVS_HI_IDLE_STATE);

		/* try resetting again if any module is not idle */
		if ((idle & gpu->idle_mask) != gpu->idle_mask) {
			continue;
		}

		/* read reset register. */
		control = gpu_read(gpu, VIVS_HI_CLOCK_CONTROL);

		/* is the GPU idle? */
		if (((control & VIVS_HI_CLOCK_CONTROL_IDLE_3D) == 0) ||
		    ((control & VIVS_HI_CLOCK_CONTROL_IDLE_2D) == 0)) {
			continue;
		}

		/* try resetting again if MMUv2 is not disabled */
		if (gpu->identity.minor_features1 & chipMinorFeatures1_MMU_VERSION) {
			if (gpu_read(gpu, VIVS_MMUv2_CONTROL) &
			    VIVS_MMUv2_CONTROL_ENABLE)
				continue;
		}

		/* enable debug register access */
		control &= ~VIVS_HI_CLOCK_CONTROL_DISABLE_DEBUG_REGISTERS;
		gpu_write(gpu, VIVS_HI_CLOCK_CONTROL, control);

		failed = 0;
		break;
	}

	if (failed) {
		idle = gpu_read(gpu, VIVS_HI_IDLE_STATE);
		control = gpu_read(gpu, VIVS_HI_CLOCK_CONTROL);

		plat_log(gpu, "GPU failed to reset: idle state", idle);
		plat_log(gpu, "GPU failed to reset: clock control", control);
		gpu->stats.reset_failures++;

		return -ETNA_EBUSY;
	}

	/* We rely on the GPU running, so program the clock */
	etnaviv_gpu_update_clock(gpu);

	gpu->state = ETNA_GPU_STATE_RESET;
	gpu->exec_state = -1;
	gpu->mmu_restored = 0;		/* Linux: gpu->mmu_context = NULL */

	return 0;
}

static void etnaviv_gpu_enable_mlcg(struct etna_dev *gpu)
{
	u32 pmc, ppc;

	/* enable clock gating */
	ppc = gpu_read_power(gpu, VIVS_PM_POWER_CONTROLS);
	ppc |= VIVS_PM_POWER_CONTROLS_ENABLE_MODULE_CLOCK_GATING;

	/* Disable stall module clock gating for 4.3.0.1 and 4.3.0.2 revs */
	if (gpu->identity.revision == 0x4301 ||
	    gpu->identity.revision == 0x4302)
		ppc |= VIVS_PM_POWER_CONTROLS_DISABLE_STALL_MODULE_CLOCK_GATING;

	gpu_write_power_sync(gpu, VIVS_PM_POWER_CONTROLS, ppc);

	pmc = gpu_read_power(gpu, VIVS_PM_MODULE_CONTROLS);

	/* Disable PA clock gating for GC400+ without bugfix except for GC420 */
	if (gpu->identity.model >= chipModel_GC400 &&
	    gpu->identity.model != chipModel_GC420 &&
	    !(gpu->identity.minor_features3 & chipMinorFeatures3_BUG_FIXES12))
		pmc |= VIVS_PM_MODULE_CONTROLS_DISABLE_MODULE_CLOCK_GATING_PA;

	/*
	 * Disable PE clock gating on revs < 5.0.0.0 when HZ is
	 * present without a bug fix.
	 */
	if (gpu->identity.revision < 0x5000 &&
	    gpu->identity.minor_features0 & chipMinorFeatures0_HZ &&
	    !(gpu->identity.minor_features1 &
	      chipMinorFeatures1_DISABLE_PE_GATING))
		pmc |= VIVS_PM_MODULE_CONTROLS_DISABLE_MODULE_CLOCK_GATING_PE;

	if (gpu->identity.revision < 0x5422)
		pmc |= BIT(15); /* Unknown bit */

	/* Disable TX clock gating on affected core revisions. */
	if (etnaviv_is_model_rev(gpu, 0x4000, 0x5222) ||
	    etnaviv_is_model_rev(gpu, 0x2000, 0x5108) ||
	    etnaviv_is_model_rev(gpu, 0x7000, 0x6202) ||
	    etnaviv_is_model_rev(gpu, 0x7000, 0x6203))
		pmc |= VIVS_PM_MODULE_CONTROLS_DISABLE_MODULE_CLOCK_GATING_TX;

	/* Disable SE and RA clock gating on affected core revisions. */
	if (etnaviv_is_model_rev(gpu, 0x7000, 0x6202))
		pmc |= VIVS_PM_MODULE_CONTROLS_DISABLE_MODULE_CLOCK_GATING_SE |
		       VIVS_PM_MODULE_CONTROLS_DISABLE_MODULE_CLOCK_GATING_RA;

	/* Disable SH_EU clock gating on affected core revisions. */
	if (etnaviv_is_model_rev(gpu, 0x8000, 0x7200) ||
	    etnaviv_is_model_rev(gpu, 0x8000, 0x8002) ||
	    etnaviv_is_model_rev(gpu, 0x9200, 0x6304))
		pmc |= VIVS_PM_MODULE_CONTROLS_DISABLE_MODULE_CLOCK_GATING_SH_EU;

	pmc |= VIVS_PM_MODULE_CONTROLS_DISABLE_MODULE_CLOCK_GATING_RA_HZ;
	pmc |= VIVS_PM_MODULE_CONTROLS_DISABLE_MODULE_CLOCK_GATING_RA_EZ;

	gpu_write_power_sync(gpu, VIVS_PM_MODULE_CONTROLS, pmc);
}

void etnaviv_gpu_start_fe(struct etna_dev *gpu, u32 address, u16 prefetch)
{
	gpu_write(gpu, VIVS_FE_COMMAND_ADDRESS, address);
	gpu_write(gpu, VIVS_FE_COMMAND_CONTROL,
		  VIVS_FE_COMMAND_CONTROL_ENABLE |
		  VIVS_FE_COMMAND_CONTROL_PREFETCH(prefetch));
}

static void etnaviv_gpu_setup_pulse_eater(struct etna_dev *gpu)
{
	/*
	 * Base value for VIVS_PM_PULSE_EATER register on models where it
	 * cannot be read, extracted from vivante kernel driver.
	 */
	u32 pulse_eater = 0x01590880;

	if (etnaviv_is_model_rev(gpu, 0x4000, 0x5208) ||
	    etnaviv_is_model_rev(gpu, 0x4000, 0x5222)) {
		pulse_eater |= BIT(23);

	}

	if (etnaviv_is_model_rev(gpu, 0x1000, 0x5039) ||
	    etnaviv_is_model_rev(gpu, 0x1000, 0x5040)) {
		pulse_eater &= ~BIT(16);
		pulse_eater |= BIT(17);
	}

	if ((gpu->identity.revision > 0x5420) &&
	    (gpu->identity.features & chipFeatures_PIPE_3D))
	{
		/* Performance fix: disable internal DFS */
		pulse_eater = gpu_read_power(gpu, VIVS_PM_PULSE_EATER);
		pulse_eater |= BIT(18);
	}

	gpu_write_power_sync(gpu, VIVS_PM_PULSE_EATER, pulse_eater);
}

void etnaviv_gpu_hw_init(struct etna_dev *gpu)
{
	if ((etnaviv_is_model_rev(gpu, 0x320, 0x5007) ||
	     etnaviv_is_model_rev(gpu, 0x320, 0x5220)) &&
	    gpu_read(gpu, VIVS_HI_CHIP_TIME) != 0x2062400) {
		u32 mc_memory_debug;

		mc_memory_debug = gpu_read(gpu, VIVS_MC_DEBUG_MEMORY) & ~0xff;

		if (gpu->identity.revision == 0x5007)
			mc_memory_debug |= 0x0c;
		else
			mc_memory_debug |= 0x08;

		gpu_write(gpu, VIVS_MC_DEBUG_MEMORY, mc_memory_debug);
	}

	/* enable module-level clock gating */
	etnaviv_gpu_enable_mlcg(gpu);

	/*
	 * Update GPU AXI cache atttribute to "cacheable, no allocate".
	 * This is necessary to prevent the iMX6 SoC locking up.
	 */
	gpu_write(gpu, VIVS_HI_AXI_CONFIG,
		  VIVS_HI_AXI_CONFIG_AWCACHE(2) |
		  VIVS_HI_AXI_CONFIG_ARCACHE(2));

	/* GC2000 rev 5108 needs a special bus config */
	if (etnaviv_is_model_rev(gpu, 0x2000, 0x5108)) {
		u32 bus_config = gpu_read(gpu, VIVS_MC_BUS_CONFIG);
		bus_config &= ~(VIVS_MC_BUS_CONFIG_FE_BUS_CONFIG__MASK |
				VIVS_MC_BUS_CONFIG_TX_BUS_CONFIG__MASK);
		bus_config |= VIVS_MC_BUS_CONFIG_FE_BUS_CONFIG(1) |
			      VIVS_MC_BUS_CONFIG_TX_BUS_CONFIG(0);
		gpu_write(gpu, VIVS_MC_BUS_CONFIG, bus_config);
	}

	/* setup the pulse eater */
	etnaviv_gpu_setup_pulse_eater(gpu);

	gpu_write(gpu, VIVS_HI_INTR_ENBL, ~0U);

	gpu->state = ETNA_GPU_STATE_INITIALIZED;
}

/* ---- written for this core, after Linux ---- */

/* Linux's etnaviv_gpu_start_fe_idleloop */
void
etnaviv_gpu_start_fe_idleloop (struct etna_dev *gpu)
{
  u16 prefetch;
  u32 address;

  /* setup the MMU */
  etnaviv_iommuv1_restore (gpu);

  /* Start command processor */
  prefetch = etnaviv_buffer_init (gpu);
  address = etnaviv_cmdbuf_get_va (gpu, &gpu->buffer);

  etnaviv_gpu_start_fe (gpu, address, prefetch);

  gpu->state = ETNA_GPU_STATE_RUNNING;
}

/* (0.04) What the core is, without resetting or starting it: the first
   lines of Linux's etnaviv_gpu_init, for the module's load (the rest
   waits until a program first uses the GPU). Only reads registers; the
   platform has the core powered and clocked. */
int
etna_probe (struct etna_dev *gpu)
{
  etnaviv_hw_identify (gpu);
  if (gpu->identity.model == 0)
    return -ETNA_ENXIO;
  if (gpu->identity.features & chipFeatures_PIPE_VG
      && gpu->identity.features & chipFeatures_FE20)
    return -ETNA_ENXIO;
  return 0;
}

/* Linux's etnaviv_gpu_init, without its power management: the platform
   has the core powered and clocked before this. */
int
etnaviv_gpu_init (struct etna_dev *gpu)
{
  u32 cmdbuf_paddr;
  int ret;

  etnaviv_hw_identify (gpu);

  if (gpu->identity.model == 0)
    return -ETNA_ENXIO;			/* Unknown GPU model */

  /* Exclude VG cores with FE2.0 */
  if (gpu->identity.features & chipFeatures_PIPE_VG
      && gpu->identity.features & chipFeatures_FE20)
    return -ETNA_ENXIO;

  gpu->state = ETNA_GPU_STATE_IDENTIFIED;

  ret = etnaviv_hw_reset (gpu);
  if (ret)
    return ret;

  ret = etnaviv_iommu_global_init (gpu);
  if (ret)
    return ret;

  /* Create buffer: */
  ret = etnaviv_cmdbuf_init (gpu, &gpu->buffer, SZ_4K);
  if (ret)
    return ret;

  /*
   * Set the GPU linear window to cover the cmdbuf region, as the GPU
   * won't be able to start execution otherwise. The alignment to 128M is
   * chosen arbitrarily but helps in debugging, as the MMU offset
   * calculations are much more straight forward this way.
   *
   * On MC1.0 cores the linear window offset is ignored by the TS engine,
   * leading to inconsistent memory views. Avoid using the offset on those
   * cores if possible, otherwise disable the TS feature. MMUv2 doesn't
   * expose this issue, as all TS accesses are MMU translated, so the
   * linear window offset won't be used.
   */
  cmdbuf_paddr = ALIGN_DOWN (etnaviv_cmdbuf_get_pa (gpu, &gpu->buffer), SZ_128M);

  if (!(gpu->identity.features & chipFeatures_PIPE_3D)
      || (gpu->identity.minor_features0 & chipMinorFeatures0_MC20)
      || (gpu->identity.minor_features1 & chipMinorFeatures1_MMU_VERSION))
    {
      if (cmdbuf_paddr >= SZ_2G)
	gpu->memory_base = SZ_2G;
      else
	gpu->memory_base = cmdbuf_paddr;
    }
  else if (cmdbuf_paddr + SZ_128M >= SZ_2G)
    {
      plat_log (gpu, "Need to move linear window on MC1.0, disabling TS", cmdbuf_paddr);
      gpu->identity.features &= ~chipFeatures_FAST_CLEAR;
      gpu->memory_base = SZ_2G;
    }

  /* Linux's etnaviv_iommu_context_init: MMU version 1 reaches the
     command memory only through the linear window */
  /* (0.17) the platform says how much command memory it gave: 256 KB
     (Linux's) to 2 MB, in 256 KB steps; anything else is taken as 256 KB */
  if (gpu->cmd_bytes < SUBALLOC_SIZE || gpu->cmd_bytes > SUBALLOC_MAX
      || gpu->cmd_bytes % SUBALLOC_SIZE)
    gpu->cmd_bytes = SUBALLOC_SIZE;
  gpu->cmdbuf_iova = gpu->cmd_pa - gpu->memory_base;
  if (gpu->cmd_pa < gpu->memory_base
      || gpu->cmdbuf_iova > 0x80000000u - gpu->cmd_bytes)
    {
      plat_log (gpu, "command buffer outside valid memory window", gpu->cmd_pa);
      return -ETNA_ENXIO;
    }

  /* Setup event management */
  gpu->event_bitmap = 0;
  for (int i = 0; i < ETNA_NR_EVENTS; i++)
    gpu->event[i] = 0;

  /* Now program the hardware */
  etnaviv_gpu_hw_init (gpu);
  return 0;
}

static int
fence_after (u32 a, u32 b)
{
  return (int32_t) (a - b) > 0;
}

/* Linux's irq_handler. Interrupts are off. Reading the acknowledge
   register clears it.

   polled: called from the service routine, not by the interrupt
   (etna_poll). Since reading the register is all it takes to find the
   GPU's finished work, the driver gets along without its interrupt, a
   centisecond late at worst: so a wrong interrupt number (which only a
   real machine can tell us) costs speed, not function. When the
   interrupt does work, it nearly always gets there first and the poll
   reads 0; when the poll wins, the interrupt that follows reads 0 and
   is counted as empty. */
static int
irq_work (struct etna_dev *gpu, int polled)
{
  u32 intr = gpu_read (gpu, VIVS_HI_INTR_ACKNOWLEDGE);

  if (intr == 0)
    {
      if (!polled)
	gpu->stats.irqs_empty++;
      return 0;
    }
  if (polled)
    {
      gpu->stats.polled++;
      gpu->stats.polled_events += (u32) __builtin_popcount (intr & 0x3fffffff);
    }
  else
    gpu->stats.irqs++;

  if (intr & VIVS_HI_INTR_ACKNOWLEDGE_AXI_BUS_ERROR)
    {
      plat_log (gpu, "AXI bus error", gpu_read (gpu, VIVS_HI_AXI_STATUS));
      gpu->stats.bus_errors++;
      intr &= ~VIVS_HI_INTR_ACKNOWLEDGE_AXI_BUS_ERROR;
    }

  if (intr & VIVS_HI_INTR_ACKNOWLEDGE_MMU_EXCEPTION)
    {
      /* (Linux prints MMU version 2's fault registers; version 1 has
	 none. The job is then treated as hung: drm_sched_fault.) */
      plat_log (gpu, "MMU exception", gpu_read (gpu, VIVS_FE_DMA_ADDRESS));
      gpu->stats.mmu_faults++;
      gpu->state = ETNA_GPU_STATE_FAULT;
      gpu->fault = 1;
      intr &= ~VIVS_HI_INTR_ACKNOWLEDGE_MMU_EXCEPTION;
    }

  while (intr)
    {
      int event = __builtin_ctz (intr);
      struct etna_job *job;

      intr &= ~(1u << event);
      gpu->stats.events++;

      job = gpu->event[event];
      if (!job)
	continue;
      gpu->event[event] = 0;

      /* Events can be processed out of order (see Linux). */
      if (fence_after (job->seq, gpu->completed_fence))
	gpu->completed_fence = job->seq;
      job->event = -1;
      job->done = 1;
      gpu->event_bitmap &= ~(1u << event);
    }
  /* (0.13) presents' ragged edges, now their jobs have ended */
  etna_present_edges (gpu);
  /* (0.15) waits parked in OS_UpCall 6: any job may be theirs */
  /* (0.15) the last finished job, published (after the edges) */
  etna_pub_done (gpu);
  if (gpu->sleepers)
    etna_sleep_wake (gpu, -1);
  /* the next job waiting goes on the GPU (Linux: the scheduler's work) */
  etna_pump (gpu);
  /* (0.27) 2D work held for a 3D job's fence may go now */
  etna_2d_kick (gpu);
  return 1;
}

int
etna_irq (struct etna_dev *gpu)
{
  return irq_work (gpu, 0);
}

int
etna_poll (struct etna_dev *gpu)
{
  if (gpu->state != ETNA_GPU_STATE_RUNNING && gpu->state != ETNA_GPU_STATE_FAULT)
    return 0;				/* nothing started: nothing to find */
  return irq_work (gpu, 1);
}

/* Linux's etnaviv_sched_timedout_job, its test of whether the job is
   getting anywhere: 1 if the front end has moved on since the last look
   (the timeout is then put off), 0 if it is hung. */
int
etna_job_progressing (struct etna_dev *gpu, struct etna_job *job)
{
  u32 dma_addr, primid = 0;
  int change;

  /*
   * If the GPU is still making forward progress on the front-end (which
   * should never loop) we shift out the timeout to give it a chance to
   * finish the job.
   */
  dma_addr = gpu_read (gpu, VIVS_FE_DMA_ADDRESS);
  change = (int) (dma_addr - gpu->hangcheck_dma_addr);
  if (job->exec_state == ETNA_PIPE_3D)
    {
      /* (0.07) interrupts off: the performance counters' look, from the
	 ticker, writes this register too */
      unsigned s = plat_irq_off ();
      gpu_write (gpu, VIVS_MC_PROFILE_CONFIG0,
		 VIVS_MC_PROFILE_CONFIG0_FE_CURRENT_PRIM << VIVS_MC_PROFILE_CONFIG0_FE__SHIFT);
      primid = gpu_read (gpu, VIVS_MC_PROFILE_FE_READ);
      plat_irq_restore (s);
    }
  if (gpu->state == ETNA_GPU_STATE_RUNNING
      && (gpu->completed_fence != gpu->hangcheck_fence
	  || change < 0 || change > 16
	  || (job->exec_state == ETNA_PIPE_3D && gpu->hangcheck_primid != primid)))
    {
      gpu->hangcheck_dma_addr = dma_addr;
      gpu->hangcheck_primid = primid;
      gpu->hangcheck_fence = gpu->completed_fence;
      return 1;
    }
  return 0;
}

/* The registers of a hung GPU, before the reset, with the command words
   the front end was at when they are in our command memory. */
void
etna_record_hang (struct etna_dev *gpu, struct etna_job *job)
{
  struct etna_hang h;
  memset (&h, 0, sizeof h);
  h.seq = job->seq;
  h.dma_address = gpu_read (gpu, VIVS_FE_DMA_ADDRESS);
  h.dma_low = gpu_read (gpu, VIVS_FE_DMA_LOW);
  h.dma_high = gpu_read (gpu, VIVS_FE_DMA_HIGH);
  h.dma_state = gpu_read (gpu, VIVS_FE_DMA_DEBUG_STATE);
  h.dma_status = gpu_read (gpu, VIVS_FE_DMA_STATUS);
  h.idle = gpu_read (gpu, VIVS_HI_IDLE_STATE);
  h.axi = gpu_read (gpu, VIVS_HI_AXI_STATUS);
  h.clock_control = gpu_read (gpu, VIVS_HI_CLOCK_CONTROL);
  h.stream_va = etnaviv_cmdbuf_get_va (gpu, &job->cmdbuf);
  h.stream_bytes = job->cmdbuf.size;
  u32 off = (h.dma_address & ~3u) - gpu->cmdbuf_iova;
  if (off < gpu->cmd_bytes)
    {
      u32 from = off >= 16 ? off - 16 : 0;
      if (from > gpu->cmd_bytes - 32)
	from = gpu->cmd_bytes - 32;
      h.words_at = gpu->cmdbuf_iova + from;
      for (int i = 0; i < 8; i++)
	h.words[i] = gpu->cmd[from / 4 + i];
    }
  if (!gpu->stats.first_hang.seq)
    gpu->stats.first_hang = h;
  gpu->stats.last_hang = h;
  /* (0.38) the job kept whole, once */
  struct etna_hang_save *k = gpu->hang_save;
  if (k && !k->magic)
    {
      k->version = 1;
      k->header_bytes = sizeof *k;
      k->hang = h;
      k->model = gpu->identity.model;
      k->revision = gpu->identity.revision;
      k->nbos = 0;
      for (u32 i = 0; i < job->nbos && i < ETNA_HANG_BOS; i++)
	{
	  struct etna_bo *b = &gpu->bos[job->bos[i]];
	  k->bo[i].va = etna_bo_iova (gpu, job->bos[i]);
	  k->bo[i].bytes = b->npages * ETNA_PAGE;
	  k->bo[i].handle = b->handle;
	  k->bo[i].flags = b->cached | b->imported << 1;
	  k->nbos++;
	}
      u32 at = h.stream_va - gpu->cmdbuf_iova, n = h.stream_bytes < gpu->hang_save_room ? h.stream_bytes : gpu->hang_save_room;
      if (at < gpu->cmd_bytes && n <= gpu->cmd_bytes - at)
	{
	  memcpy (k + 1, &gpu->cmd[at / 4], n);
	  k->saved_bytes = n;
	}
      k->magic = 0x484E5445;		/* "ETNH" */
    }
}

/* Linux's etnaviv_gpu_recover_hang: the GPU reset and set up again; the
   events it will never raise now are let go. Interrupts are off. */
void
etnaviv_gpu_recover_hang (struct etna_dev *gpu)
{
  plat_log (gpu, gpu->reset_asked ? "Resetting GPU on request" : "recover hung GPU!",
	    gpu_read (gpu, VIVS_FE_DMA_ADDRESS));
  gpu->stats.resets++;

  etnaviv_hw_reset (gpu);

  /* complete all events, the GPU won't do it after the reset */
  for (int i = 0; i < ETNA_NR_EVENTS; i++)
    gpu->event[i] = 0;
  gpu->event_bitmap = 0;

  etnaviv_gpu_hw_init (gpu);
  gpu->fault = 0;
}

/* Linux's etnaviv_gpu_hw_suspend, for when the module goes: the last
   WAIT becomes an END, the GPU is given 100 ms to go idle
   (etnaviv_gpu_wait_idle), and its interrupts are masked. */
void
etna_hw_stop (struct etna_dev *gpu)
{
  if (gpu->state == ETNA_GPU_STATE_RUNNING)
    {
      /* Replace the last WAIT with END */
      etnaviv_buffer_end (gpu);

      for (int i = 0; i < 20000; i++)
	{
	  u32 idle = gpu_read (gpu, VIVS_HI_IDLE_STATE);
	  if ((idle & gpu->idle_mask) == gpu->idle_mask)
	    break;
	  plat_udelay (5);
	}
      gpu->state = ETNA_GPU_STATE_INITIALIZED;
    }
  gpu->exec_state = -1;
  gpu_write (gpu, VIVS_HI_INTR_ENBL, 0);
}
