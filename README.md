# EtnaRender

The i.MX6's 3D graphics processor for RISC OS 5: a driver module for the
Vivante GC cores in the i.MX6 family (GC2000 in the Quad and Dual, GC880
in the DualLite and Solo), written after Linux's etnaviv driver. It is a
GPU driver for [RISC3D](https://github.com/adyoull/riscos-risc3d), as
V3DRender is for the Raspberry Pi 4.

**Status: 0.06, 13 December 2026.** Kit 4 (0.04) ran on an R-Comp
ARMX6 on 13 December 2026 and passed all 22 of its tests: the GPU runs
jobs, takes its interrupt, and clears pictures right with both pixel
pipes. 0.05 mends what that run found (no machine name, the free-page
search, a hang test that didn't hang). No program has drawn through
Mesa with it yet. 0.02 is 0.01 checked against the current Linux and Mesa
(`docs/REVIEW-2026-11-29.md`). Until that has
passed on a real machine, nothing here should be packaged or published.
`docs/UNPROVEN.md` lists what only hardware can settle.

## How it fits

    program -> Mesa (its etnaviv driver, in the program) -> libdrm's layer
            -> RISC3D (finds the driver)  -> EtnaRender_Ioctl -> the GPU

EtnaRender takes the same requests, with the same numbers and
structures, as Linux's etnaviv driver (`include/drm/etnaviv_drm.h` is
Linux's file, unchanged), so Mesa's etnaviv driver needs only a thin
layer under it. It registers with RISC3D as a "DRM device" called
`etnaviv`. Programs never call EtnaRender themselves: RISC3D is the way
in. riscos-mesa's GPU library does not include Mesa's etnaviv driver
yet; that is riscos-mesa's work, after the hardware test.

The module refuses to start anywhere but on an i.MX6, without touching
hardware that might not be there, because RISC3D's one package carries
every GPU driver and loads the first that starts.

## What is in 0.02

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
- The i.MX6 under RISC OS: the PU power domain and the GPU's clocks as
  Linux sets them (sources too, from 0.02), memory, the interrupt, and
  a look at the GPU's interrupt register in case the interrupt doesn't
  arrive (`riscos/plat_imx6.c`, `riscos/module.c`).
- For RISC3D: hardware text and statistics (`struct r3d_stats`).
- The GPU's memory, set-up and interrupt taken when a program first
  uses it (0.04), not at load; a start-up log.
- `*EtnaRender`, `*EtnaPower`, `*EtnaReset`. Load options `Size`, `IRQ`,
  `NoIRQ`, `NoWFI`, `KeepClocks`, `Force`, `Early`, `NoRISC3D`,
  `Log <file>`; or `EtnaRender$Options`, `EtnaRender$Log`.

Not in 0.02: MMU version 2 (so no i.MX8M; the i.MX6 QuadPlus if its
core turns out to have it), the 2D (GC320) and vector (GC355) cores,
buffers cached for the CPU, importing a program's own memory
(`GEM_USERPTR`), sync files, the performance monitor, PRIME. See
`docs/INTERFACE.md`.

## Building and testing

    RISCOS_TOOLCHAIN=<riscos-crossdev 1.14> LINUX=<a Linux tree, optional> ./build.sh

`build.sh` builds and runs, on the build machine:

- `out/sim`: the core against a simulated GC2000 whose front end really
  reads the command stream (`test/host/simgpu.c`): 664 checks, with the
  address and undefined-behaviour checkers on.
- `out/checkhost`: the kit's EtnaCheck against the same simulation,
  with a two-pipe and (`SIM_GC880=1`) a one-pipe core, and
  (`SIM_NOIRQ=1`) with the GPU's interrupt never arriving.
- `test/riscos/test_module.py`: the built module itself in Unicorn,
  with a stand-in i.MX6 and RISC OS: about 85,000 checks. Needs
  `pip install unicorn`.

and then the module (`out/EtnaRender,ffa`) and the kit
(`out/EtnaRenderTest.zip`). With `LINUX=` it also checks that Linux's
headers here are still exactly Linux's.

What these tests can and can't show: they show the driver does what
Linux's does, register for register and command for command, on a
model of the chip built from the same knowledge. They can't show that
the model is the chip, or that RISC OS's i.MX6 HAL leaves the machine
as the driver expects.

## Licence

GPL-2.0-only, as the Linux driver it follows. See `LICENSE` and
`NOTICE`.
