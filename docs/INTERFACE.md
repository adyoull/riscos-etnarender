# EtnaRender's interface

For RISC3D and for the libdrm layer under Mesa's etnaviv driver
(riscos-mesa). Programs don't call EtnaRender: they use Mesa, which
finds the driver through RISC3D.

## Through RISC3D

EtnaRender registers with RISC3D_Register (&5AF81, found by name): r4 =
&29 (bit 0 a DRM device, bit 3 hardware text, bit 5 statistics), r5 =
its ioctl SWI (EtnaRender_Ioctl, &C3D83, provisional), r6 -> "etnaviv".
RISC3D_Info gives those back; RISC3D_Open gives an EtnaRender file in
r1; RISC3D_Close closes it. It registers again when a RISC3D arrives
(Service_ModulePostInit). The driver's entry answers:

| Reason | |
|---|---|
| 0 open, 1 close | a file |
| 2 sync | an error: there is no command stream |
| 3 describe | 0: on a GPU |
| 4 hardware | `GPU`, `Clock`, `GPU memory`, `Interrupt` lines (the last says if the interrupt isn't arriving) |
| 6 statistics | `struct r3d_stats` (RISC3D's `r3d_stats.h`): flags memory, clock, clients, resets; one engine, "3D"; a client per open file with its task, jobs, GPU time and buffer memory. Times are an estimate to the centisecond. Nothing waits |
| 5 desktop 2D, 7 counters | not offered |
 Files are closed when the Wimp task that opened them ends; a
command-line program must close its own (as with V3DRender).

## When the GPU is started (0.04)

At load EtnaRender checks the machine, turns the GPU's power and clock
on, reads what the core is and registers with RISC3D. Its memory (the
buffer area's address space, the page table, the command memory), the
core's reset and set-up and the interrupt are taken when a file is
first opened (RISC3D_Open, or EtnaRender_Open), and kept until the
module goes. So the first open takes longer than the rest (reset and
memory: some centiseconds) and can fail for want of memory, to be
tried again; a core that won't start gives the same error to every
open. Before then EtnaRender_Info gives the core, its clock and, in
r4, the address space that will be asked for; RISC3D's hardware text
says "none yet". `Early` (load option, or in `EtnaRender$Options`)
starts it at load.

## Requests

`EtnaRender_Ioctl`: r0 = file, r1 = request, r2 -> its structure.
Returns r0 = 0 or a negated Linux errno; no RISC OS error is raised for
those. Request numbers and structures are Linux's (`etnaviv_drm.h`,
unchanged); a shorter structure is taken with the rest zero.

| Request | Here |
|---|---|
| `DRM_IOCTL_VERSION` | "etnaviv", 1.4.0 (1.4 makes Mesa 26 look the core up in its own table). Strings are copied to the caller's buffers, lengths returned, as Linux |
| `ETNAVIV_GET_PARAM` | As Linux, pipe 0 only (other pipes: ENXIO). `SOFTPIN_START_ADDR` is ~0: no softpin |
| `ETNAVIV_GEM_NEW` | As Linux. Every cache mode gives the same mapping: not cached, write-combined |
| `ETNAVIV_GEM_INFO` | `offset` is the buffer's address in the program: the layer's `mmap` returns it, `munmap` does nothing |
| `ETNAVIV_GEM_CPU_PREP` / `CPU_FINI` | Waits as Linux (write: every job using the buffer; read: jobs that write it; `NOSYNC`: EBUSY). No cache work |
| `ETNAVIV_GEM_SUBMIT` | As Linux, with relocations and Linux's stream check. Refused with EINVAL: softpin, `FENCE_FD_IN`/`OUT`, performance monitor requests. A buffer listed twice: EALREADY, as Linux |
| `ETNAVIV_WAIT_FENCE`, `ETNAVIV_GEM_WAIT` | As Linux |
| `ETNAVIV_GEM_USERPTR` | EOPNOTSUPP (not yet) |
| `ETNAVIV_PM_QUERY_DOM` / `SIG` | EINVAL: no domains, which ends Mesa's listing |
| `DRM_IOCTL_GEM_CLOSE` | As Linux |
| `DRM_IOCTL_GET_CAP` | 0 for everything: no PRIME, no sync objects |

Not there at all (ENOTTY or EINVAL): PRIME, GEM_OPEN, GEM_FLINK, sync
objects.

A stream may be up to 128 KB less 8 bytes (Linux's own limit in
practice: the link back takes 8 bytes of the allocator's 128 KB run).

## Time

Timeouts (`struct drm_etnaviv_timespec`) are absolute, on the clock
OS_ReadMonotonicTime counts: `tv_sec` = centiseconds / 100, `tv_nsec` =
(centiseconds mod 100) x 10,000,000. Mesa makes them from
`clock_gettime (CLOCK_MONOTONIC)` plus the wait, so the layer must make
sure that clock is this one, or convert in `drmIoctl` for WAIT_FENCE,
GEM_CPU_PREP and GEM_WAIT. A time already past returns ETIMEDOUT (110)
at once if the job isn't done.

## The GPU's address space

MMU version 1: buffers are at &80000000 + their offset in EtnaRender's
buffer area (256 MB of address space by default: `Size`,
`EtnaRender$Size`). The area's pages are only claimed as buffers are
made. Addresses in streams are always relocations (no softpin).

## The module's own SWIs (for its kit and for RISC3D)

Chunk &C3D80 (provisional): Info, Open, Close, Ioctl, Reset, Debug.
Errors &81D380-&81D38B (provisional). See `riscos/module.c`.

## Mesa versions

The requests Mesa's etnaviv driver makes are the same in 26.1.6 and
26.3.1 (the header is identical; no new request). 26.3.x is the one to
build: see `REVIEW-2026-11-29.md`. Linux has an unmerged
`ETNAVIV_RESET_QUERY` (&0C, version 1.5); EtnaRender says 1.4 and
doesn't have it.

## Hangs

A job whose front end hasn't moved for 500 ms (Linux's test, looked at
when EtnaRender is next called or waited in), or that has been on the
GPU for 5 s, is taken to be hung: the GPU is reset, that job's fence is
let go, and the jobs behind it run again. `*EtnaRender` shows what the
GPU was doing. `*EtnaReset [all]` does it by hand.
