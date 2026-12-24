# EtnaRender

The i.MX6's 3D graphics processor for RISC OS 5: a driver module for the
Vivante GC cores in the i.MX6 family (GC2000 in the Quad and Dual, GC880
in the DualLite and Solo), written after Linux's etnaviv driver. It is a
GPU driver for [RISC3D](https://github.com/adyoull/riscos-risc3d), as
V3DRender is for the Raspberry Pi 4.

**Status: 0.38, 24 December 2026. Runs on real hardware.** Tested on
an R-Comp ARMX6 (i.MX6 Quad, GC2000 rev 5108, RISC OS 5.31) with
riscos-mesa's etnaviv (Mesa 26.1.6) through RISC3D: OpenGL 2.1, OpenGL
ES 2.0 and 1.1 programs draw on the GPU (ClassiCube, YSFlight,
ioquake3, the riscos-mesa tests), windows are presented by the GPU, and
the test kit passes (kit 13: Check 22/22, Present 72/72, Split 47/47;
kit 12: HangTest 14/14, Speed 18/18). glbench on the GPU is 1.5 to 6.7
times faster than software Mesa; its game scene goes from 20 to 103
frames a second.

Since the first runs:
- 0.07: the present (a frame copied to the screen by the GPU's resolve
  engine) works on the GC2000.
- 0.08: the GPU's performance counters and fuller statistics for
  !RISC3DStats (temperature, ARM clock, frames).
- 0.09/0.11: cached buffers for reading pictures back (6 times faster
  than write-combined memory on the ARMX6).
- 0.10: barriers that drain the i.MX6's PL310 cache: this ended the GPU
  hangs programs met (about one in 200 jobs before, none since).
- 0.12: a tiled frame goes straight to the screen in one pass (a
  640 x 480 present in 2.6 ms).
- 0.13/0.14: a present no longer waits for the GPU: the job's own
  copies stage the ragged edges, and the CPU copies them on when the
  job ends (100 ragged 640 x 480 presents in 52 cs against 89). Mesa's
  split (two-pipe) frames go straight to the screen too; the GC2000's
  split layout was found on the ARMX6.
- 0.15: what V3DRender has that is worth having here: waits that let
  other programs run (OS_UpCall 6), buffer memory kept and claimed
  ahead (with RESERVE and RISC3D's settings), fences read without a
  SWI, and imports of a program's own memory (Linux's GEM_USERPTR).
- 0.16/0.17: each submit's steps timed by the HAL's counter; up to 2 MB
  of command memory, and a program's stream checked where it is and
  copied once.
- 0.18: `*EtnaRender upcalls off` and `irqack`, switches for the 0 A.D.
  crash investigation.
- 0.19: the i.MX6's cache errata: a DSB before every cache clean by
  address (Cortex-A9 764369), new write-combined pages cleaned from L1
  and the PL310 once when claimed (the ARMX6's PL310 has its shared
  override off), and the fine clock accepted with the ARMX6's trimmed
  HAL period. Kit 18 adds a coherence soak test.
- 0.20: the allocated SWI chunk (&5B040) and error block (&824000).
- 0.21: new pages cleaned by address only (never the whole cache), and
  `*EtnaRender claimclean on|off`.
- 0.22: `*EtnaRender gpuclock 1|2|4|8` divides the GPU's clock (less
  current on the i.MX6's PU rail).
- 0.23: presents can clean just the source rectangles they read out of
  the CPU's caches (`DRM_RISCOS_PRESENT_CLEAN_SRC`, and RISC3D 0.17's
  `CPU_WROTE`); RISC3D 0.17's Wait, GPUCaps and Release (reasons 12-14).
- 0.24: a present's clean planned by measured cost (rows, a span or
  the whole cache; one DSB for the lot); RISC3D_Wait gives -EIO for a
  fence whose job a reset lost.
- 0.25: RISC3D 0.18's IN_FENCE (a present after another file's job, by
  queue order) and RISC3D_CPURead (reason 15).
- 0.26: the i.MX6's 2D core (GC320) for video, first stage: YUV 4:2:0
  to RGB (and scaled) by the filter blit, into a buffer or onto the
  screen, through EtnaRender's own 'R' 0x20; off unless `*EtnaRender 2d
  on`, never while Turbo Graphics has the core.
- 0.29/0.30: RISC3D_Convert (reason 16) into a linear buffer for GL; jobs
  held in each core's queue for the other's, never waited for.
- 0.27/0.28: the 2D core queued with its own interrupt and the GPU's one
  fence sequence; RISC3D's YUV present (I420, NV12; scaled, bilinear,
  BT.709) straight to the screen; the setting "Use the 2D core for
  video".

The SWI chunk (&5B040) and error block (&824000) are EtnaRender's own,
allocated by RISC OS Allocations on 17 December 2026 (0.20 moved to
them from the provisional &C3D80 and &81D380). `docs/UNPROVEN.md` lists what the
ARMX6 has and hasn't settled; `CHANGELOG.md` has every version.

## How it fits

    program -> Mesa (its etnaviv driver, in the program) -> libdrm's layer
            -> RISC3D (finds the driver)  -> EtnaRender_Ioctl -> the GPU

EtnaRender takes the same requests, with the same numbers and
structures, as Linux's etnaviv driver (`include/drm/etnaviv_drm.h` is
Linux's file, unchanged), so Mesa's etnaviv driver needs only a thin
layer under it. It registers with RISC3D as a "DRM device" called
`etnaviv`. Programs never call EtnaRender themselves: RISC3D is the way
in. riscos-mesa's GPU library (libMesaGPU in !MesaLibs) includes Mesa's
etnaviv driver and uses this one through RISC3D.

The module refuses to start anywhere but on an i.MX6, without touching
hardware that might not be there, because RISC3D's one package carries
every GPU driver and loads the first that starts.

## What is in 0.15

- Identifying the core, reset, clock gating and set-up: Linux's
  functions, with Linux's text (`core/etna_hw.c`).
- The front end's command ring, with events, MMU flushes and pipe
  switches: Linux's `etnaviv_buffer.c` (`core/etna_buffer.c`).
- MMU version 1: one 2 MB page table, the "linear window" for the
  command memory (`core/etna_mmu.c`).
- Linux's check on command streams from programs (`core/etna_cmd.c`).
- Buffers, files, submits with relocations, fences, waits, up to four
  jobs on the GPU at once (as Linux), hang detection and recovery
  (`core/etna_gem.c`, `core/etna_submit.c`, `core/etna_ioctl.c`).
- Cached buffers (`ETNA_BO_CACHED`), kept right in GEM_CPU_PREP and
  GEM_CPU_FINI with the kernel's cache ARMops, which cover the PL310.
- Barriers through the kernel's DSB_ReadWrite ARMop, and before every
  register write, as Linux's mb() and writel() (the PL310 holds writes
  to uncached memory otherwise).
- The present: a program's frame (linear or Mesa's tiled layouts) copied
  to the screen's visible rectangles by the resolve engine, 4x4 tiled
  and split frames straight from their tiles; the edges the engine
  can't place staged by it and copied by the CPU when the job ends, so
  the request doesn't wait (`core/etna_present.c`). Through
  RISC3D_Present (driver reason 9) or V3DRender's 'R' 4 request.
- The GPU's performance counters (RISC3D_Counters: 47 events, Linux's
  names) and statistics (`struct r3d_stats`), for !RISC3DStats.
- (0.15) Waits that let other programs run (OS_UpCall 6); buffer
  memory kept and claimed ahead, RESERVE ('R' 5, RISC3D_Reserve) and
  settings (RISC3D reason 8); published fences ('R' 6); imports
  (GEM_USERPTR, RISC3D_Import), held still while RISC OS moves pages.
- The i.MX6 under RISC OS: the PU power domain and the GPU's clocks as
  Linux sets them, memory, the interrupt, and a look at the GPU in case
  the interrupt doesn't arrive (`riscos/plat_imx6.c`, `riscos/module.c`);
  the chip's temperature and the ARM's clock (`riscos/imx6_sensors.c`).
- The GPU's memory, set-up and interrupt taken when a program first
  uses it, not at load; a start-up log.
- `*EtnaRender [counters ... | cache <KB> | sleep on|off | memory ...]`,
  `*EtnaPower`, `*EtnaReset`.
  Load options `Size`, `IRQ`, `NoIRQ`, `NoWFI`, `NoCached`, `KeepClocks`,
  `Force`, `Early`, `NoRISC3D`, `Log <file>`; or `EtnaRender$Options`,
  `EtnaRender$Log`.

Not in 0.15: MMU version 2 (so no i.MX8M; the i.MX6 QuadPlus if its
core turns out to have it), the 2D (GC320) and vector (GC355) cores, a
GPU copy at any screen position or scaled (that needs the 3D engine or
the GC320), sync files, PRIME. See `docs/INTERFACE.md`.

## The test kit

`out/EtnaRenderTest.zip` (kit 18): `Check` (the GPU's first tests and
six performance counters), `HangTest` (a job that never ends is found
and the GPU reset), `Present` (copies to the screen checked pixel by
pixel, and timed), `Speed` (the ARM reading and writing GPU buffers;
what a job costs), `Split` (the GC2000's split layout, and the RS
reading parts of it), `Extras` (0.15's waits, memory, fences and
imports), `Coherence` (kit 18: GPU writes and CPU reads of new buffers,
every word checked for 60 s, to run alongside Multicore's memory
streaming test). Each appends to `Results`; see the kit's ReadMe.

## Building and testing

    RISCOS_TOOLCHAIN=<riscos-crossdev 1.14> LINUX=<a Linux tree, optional> ./build.sh

`build.sh` builds and runs, on the build machine:

- `out/sim`: the core against a simulated GC2000 whose front end really
  reads the command stream (`test/host/simgpu.c`): 1,280 checks, with the
  address and undefined-behaviour checkers on.
- `out/checkhost`: the kit's EtnaCheck against the same simulation,
  with a two-pipe and (`SIM_GC880=1`) a one-pipe core, and
  (`SIM_NOIRQ=1`) with the GPU's interrupt never arriving.
- `test/riscos/test_module.py`: the built module itself in Unicorn,
  with a stand-in i.MX6 and RISC OS: about 136,000 checks. Needs
  `pip install unicorn`.

and then the module (`out/EtnaRender,ffa`) and the kit
(`out/EtnaRenderTest.zip`). With `LINUX=` it also checks that Linux's
headers here are still exactly Linux's.

What these tests can and can't show: they show the driver does what
Linux's does, register for register and command for command, on a
model of the chip built from the same knowledge. They can't show that
the model is the chip: that's what the kit on a real i.MX6 is for (and
the model has been corrected where the ARMX6 showed it wrong).

## Licence

GPL-2.0-only, as the Linux driver it follows. See `LICENSE` and
`NOTICE`.
