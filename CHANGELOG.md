# Changes

## 0.03 (29 November 2026) - not yet run on hardware

The first machine it will run on is an R-Comp ARMX6: an i.MX6 Quad, so
a GC2000 with two pixel pipes.

- **A power domain already in use is left alone.** The GPU's power
  domain also holds the 2D core (GC320), which R-Comp's graphics
  acceleration add-on for the ARMX6 and mini.m drives for the desktop.
  0.02 asked the power controller for a power-up at every start, as
  Linux does from off; what that request does to a core at work isn't
  known. Now, if the supply is on and the 2D core's clock is running,
  no power-up is asked for and only the 3D core's clock is touched.
  `*EtnaPower` says when this happened.
- riscos-mesa's 27test5 handoff (Mesa's etnaviv is in libMesaGPU)
  checked against the driver: the hardware database's identity
  parameters, ENXIO for cores past the first, the deadline clock and
  the errno numbers are all as it expects. Nothing to change.
- Kit 3. The module in the emulator: about 61,000 checks.

## 0.02 (29 November 2026) - not yet run on hardware

Checked against Linux (mainline at a30be8b2de97: the etnaviv driver is
unchanged since 0.01's tree), Mesa 26.3.1's etnaviv driver and what the
lists and the web have on the i.MX6's GPU: `docs/REVIEW-2026-11-29.md`.

- **The GPU's clock sources are set as Linux sets them** (its
  `clk-imx6q.c`: "so that the maximum specified clock rates ... are
  not exceeded"). 0.01 left them as found, which on a Quad at the
  chip's defaults is the core at 594 MHz and the shaders at 720 MHz,
  the over-clocking Linux fixed as "a severe GPU stability issue". Now:
  Quad and Dual, core 528 MHz and shaders 594 MHz; DualLite and Solo,
  core 594 MHz. `KeepClocks` leaves them. `*EtnaPower` shows the
  sources before and after; `*EtnaRender` the shader clock too.
- **The driver no longer depends on its interrupt.** The service
  routine reads the GPU's interrupt register itself, so a wrong device
  number (it is still a guess) costs a little time, not every job. A
  missing interrupt is noticed after four finds, reported, and waits
  stop sleeping for it. `NoIRQ` runs without claiming it at all.
- **RISC3D's allocated numbers:** registers with RISC3D_Register at
  &5AF81, found by name (0.01 called the provisional &C3D01, which no
  RISC3D answers any more, so 0.01 loads but is never listed).
- **Describes itself to RISC3D:** hardware text (reason 4: core, clocks,
  memory, interrupt) for Configure's window, and statistics (reason 6,
  `struct r3d_stats`) for !RISC3DStats: one engine, jobs, GPU time
  (the service routine's estimate, to the centisecond), memory, resets,
  and each program's jobs, time and memory.
- Statistics added to the end of `struct etna_stats`: `polled`,
  `polled_events`, `busy_cs`.
- **Build:** the position-independence check checked nothing (both
  links came out at the same base with this toolchain); it now does,
  and refuses identical images. 0.01's module passes the real check.
- Kit 2: EtnaCheck tells "the GPU never ran the job" from "it ran, the
  interrupt didn't arrive", and carries on in the second case.
- Tests: the core 664 checks, the module in the emulator about 54,000,
  the kit on the simulator with and without the interrupt; 24 mutations
  of the new code, each caught.

Still provisional: the SWI chunk &C3D80 and the error block &81D380
(asked for from RISC OS Allocations; not allocated yet).

## 0.01 (16 November 2026) - not yet run on hardware

The first version: the i.MX6's 3D core (Vivante GC2000 or GC880, MMU
version 1) driven as Linux's etnaviv driver drives it, behind RISC3D as
a DRM device called `etnaviv`.

- The core (`core/`): identify, reset, clock gating, the front end's
  command ring with events, MMU version 1 and the linear window, the
  command stream check, buffers, files, submits with relocations,
  fences and waits, four jobs on the GPU at once, hang detection (500
  ms without progress, or 5 s whatever) with reset and the innocent
  jobs run again.
- The module (`riscos/`): refuses to start off an i.MX6 without
  touching hardware (processor, then the machine's name, then the
  i.MX6's identity register; `Force` skips the name); powers the PU
  domain and the 3D core's clock as Linux does; SWIs Info, Open, Close,
  Ioctl, Reset, Debug in the provisional chunk &C3D80; errors from
  &81D380; `*EtnaRender`, `*EtnaPower`, `*EtnaReset`; load options
  `Size`, `IRQ`, `NoWFI`, `Force`; `EtnaRender$Size`, `EtnaRender$IRQ`.
- Tests: the core against a simulated GC2000 (607 checks), the module
  in an emulator with a stand-in i.MX6 (about 33,000), the kit's
  EtnaCheck against the simulation.
- Test kit 1 (`EtnaRenderTest`): Check, CheckForce, HangTest.
