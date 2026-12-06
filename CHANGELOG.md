# Changes

## 0.04 (6 December 2026) - not yet run on hardware

What V3DRender has learnt on real machines since 0.03 (its 0.20 to
0.60), where it applies here. And one fault of this project's own.

- **Kit 3 was broken: its Check, CheckForce and HangTest were empty
  files.** The edit that changed "0.02" to "0.03" in them truncated
  them, and nothing looked inside the zip. Kit 4 has them back, and
  `build.sh` now stops if a kit file is empty, names another version
  than the module, or the zip isn't six files with something in each.
- **The GPU is started when a program first uses it, not when the
  module loads** (V3DRender 0.35, after a CM4 that wouldn't start with
  the driver loaded at boot). At load: the machine is checked, the
  GPU's power and clock are turned on, the core is identified, RISC3D
  is told. The 256 MB of address space, the page table, the command
  memory, the core's reset and set-up and the interrupt wait for the
  first open. `Early` gives the old order. A core that won't start
  then is reported to that program and not tried again; memory that
  can't be had is tried again at the next open.
- **A start-up log** (V3DRender 0.24 to 0.33): every step goes into
  `EtnaRender$Step`, and with `Log <file>` or `EtnaRender$Log`, into a
  file, written and closed line by line before the step is taken:
  what RISC OS calls the machine, DIGPROG, the clock and power
  registers as found, the core's model and revision, the memory, the
  interrupt, failures with their error. On a machine nobody has run
  this on, the last line is where it stopped. The kit turns it on.
- **Options from `EtnaRender$Options`** when the module is loaded with
  none (V3DRender 0.33), plus `NoRISC3D`.
- **Contiguous memory from free pages first** (V3DRender 0.35 and 0.50,
  ReelHWAccel r26): the page table and command memory took whatever run
  RISC OS recommended, in use or not, and a page in use is moved under
  its owner. Done to a GCC-built program's first page, that leaves
  ARMEABISupport with a stale record and some later program an "EMT
  trap" at start; and these claims are made inside a GCC-built
  program's first call. Now a run of free pages is looked for (up to
  64 tries) before the first recommendation is fallen back on.
  `*EtnaRender` counts both.
- **RISC OS's limit on a dynamic area's size** (V3DRender 0.30): 5.30
  holds areas to 128 MB unless raised, and 0.03 took the 256 MB it
  asked for as given: buffers would have been placed past the area's
  end. The limit is lifted while the area is made and put back, and
  the size RISC OS returns is the size used. Under 16 MB is an error
  (&81D38B).
- **Service_WimpCloseDown with r0 not 0** (V3DRender 0.36): the task
  isn't ending, it is starting a program inside itself; its GPU files
  were being closed. Now only when r0 is 0.
- **The interrupt's handler runs its C in SVC mode** with SVC's r14 and
  SPSR kept (V3DRender 0.34: a SWI made in IRQ mode gave a CM4 "abort
  on instruction fetch at &0"). Nothing under EtnaRender's handler
  makes a SWI; this is so nothing added later can. The emulator now
  fails any SWI in IRQ mode and checks SVC's registers across every
  interrupt.
- **If the interrupt can't be claimed**, or the HAL gives no routine to
  clear it, the driver polls instead of failing to start (V3DRender
  0.35); the HAL's routine is never called if it wasn't given
  (V3DRender 0.24).
- A start that fails part-way frees what it had claimed, without
  running the shutdown of a GPU that was never set up (V3DRender 0.24).
- The kit's EtnaCheck is built with riscos-crossdev 1.14 (UnixLib
  5.0.3.12): 1.12's UnixLib (5.0.3.9) could trap at a program's start
  (V3DRender's kit 40). Check loads SharedUnixLibrary and ARMEABISupport
  first (ReelHWAccel: "SWI &59D01 not known" on a machine where nothing
  had loaded them).
- Tests: the module in the emulator about 85,000 checks. The emulator's
  build step now prints what failed. Twelve mutations of 0.04's code:
  eleven caught; the one not caught is the guard against calling a HAL
  routine that wasn't given, which no path reaches now (the vector
  isn't claimed without the routine).

Not taken, because they wait for hardware or for Mesa to ask: claiming
buffer pages ahead and keeping them between programs, RESERVE, the
buffer area in pieces, sleeping waits (UpCall 6), published fences,
request and GPU-busy counters, RISC3D's settings (reason 8) and
performance counters (reason 7), cached buffers.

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
