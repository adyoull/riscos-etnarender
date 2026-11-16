# Changes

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
