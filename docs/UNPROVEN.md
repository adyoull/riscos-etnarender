# What only an i.MX6 can settle

EtnaRender was written without the hardware. The GPU core's own
behaviour is taken from Linux's driver, which runs on these machines
every day; what follows is everything that rested on something else.

**Kits 4 to 12 ran on an R-Comp ARMX6 on 13 December 2026** (i.MX6
Quad, DIGPROG &00630005, RISC OS 5.31 of 21 Jul 2024), as did programs
through riscos-mesa (Mesa 26.1.6 etnaviv): what they settled is marked
SETTLED below. Still open after them: items 4-8 (they work on the ARMX6,
but other HALs may differ), 13 (QuadPlus), 18 (single-pipe copies), 19
(supertiled and split layouts on the chip), 21 (16 bpp), 22, the
SH-SHADER_CYCLES counter (23), and the GC880 (DualLite, Solo), which no
kit has run on.

## About RISC OS on the i.MX6

1. **The machine's name. SETTLED: there is none.** R-Comp's ROM on the
   ARMX6 answers OS_ReadSysInfo 9,7 (and 9,1 to 9,9 but 0 and 6) with
   0, so 0.04 refused the machine without `Force`. From 0.05 a machine
   with no name is taken if the IMXVideo module (R-Comp's i.MX6 video
   driver) is loaded: asked for by name, before any hardware is
   touched; the processor and DIGPROG checks stay either side. Other
   i.MX6 ROMs (Wandboard) may give a name; that still works.
2. **The interrupt's device number. SETTLED: 41.** The 3D core's interrupt is the
   GIC's number 41 (SPI 9). The module takes RISC OS's device number on
   this HAL to be the same. `IRQ <n>` and `EtnaRender$IRQ` set it.
   From 0.02 a wrong number no longer stops anything: the driver finds
   finished work by looking, says the interrupt isn't arriving, and
   test 4 fails on "its interrupt arrived" alone. (Still a risk: the
   vector for device 41 is claimed and enabled whatever it really is.
   `NoIRQ` claims nothing.) *Settled by: test 4.*
3. **HAL_IRQClear. SETTLED.** Called from the handler, as on the Pi's
   GIC: on the ARMX6, 133 interrupts for 222 jobs, none with nothing to
   do.
4. **What the HAL has done to the GPU's power and clock.** Unknown.
   The module does what Linux does at every start (supply on if off,
   power-up request, clock on), which is safe after U-Boot whatever
   state that left; whether RISC OS's HAL leaves anything that makes it
   unsafe isn't known. `*EtnaPower` shows the registers before and
   after. *Settled by: tests 1 and 2 (the core answers with its
   identity).*
5. **The supply's voltage.** If the PU supply is off, it is set to the
   SoC supply's target (Linux's device trees keep the two equal). A
   board whose PU rail is fed otherwise (the LDO bypassed, an external
   regulator) will have a non-zero target already and is left alone.
6. **Mapping the registers**: OS_Memory 13 on &00130000, &020C4000,
   &020C8000, &020DC000. Assumed to work as on other machines.
7. **The delay loop** (`plat_udelay`): 500 turns a microsecond, meant
   to be longer than asked on any Cortex-A9. Only "at least" matters.
8. **Wait-for-interrupt** in waits. `NoWFI` avoids it.
9. **Memory. SETTLED, with one fault found.** Physical memory pools,
   contiguous runs, pages not cached but bufferable all work on the
   ARMX6 (RAM from &10000000; RISC OS's page numbers count from
   there). The fault: 0.04's search for free pages stepped one page past
   each page in use, the ARMX6's first recommended runs are low down in
   busy memory, and it never got out (both runs took pages in use).
   0.05 skips further each try and starts the next search where the
   last free run was.

15. **The clock sources** (0.02). SETTLED as far as the ARMX6 goes: its
    HAL leaves CBCMR &00021324 (core pll2_pfd1, shaders pll3_pfd0 at
    720 MHz, as the chip's reset does), and with Linux's sources set
    every test ran clean. Set as Linux sets them, by CBCMR's
    bits as Linux's clock driver has them. Not known: what the HAL
    leaves in CBCMR; whether the HAL has the 3D clock on and minds it
    being gated off for some 20 us; and the rates shown (528, 594 MHz)
    are the sources' names in Linux, true only if the HAL leaves PLL2
    and its PFDs at their usual settings. `*EtnaPower` shows before
    and after; `KeepClocks` changes nothing. *Settled by: Results'
    *EtnaPower lines, and tests 5 to 7 running clean.*
16. **GPU time in the statistics** is counted by the service routine
    (each request, each turn of a wait), so it is right to about a
    centisecond a job when the interrupt works and coarser without it.

17. **Sharing the machine with R-Comp's 2D acceleration** (0.03). On
    the ARMX6 an add-on drives the GC320 in the same power domain. If
    its clock is running at start, EtnaRender asks for no power-up and
    touches only the 3D core's clock and clock sources. Not known:
    whether that add-on is how the domain gets powered at all (if it
    isn't loaded, the full sequence runs); whether it minds the 3D
    core being reset and run beside it (separate cores, separate
    interrupts, but one bus and one supply); whether it also uses the
    3D core for anything. *Settled by: Check run once with the add-on
    loaded and once without, and the desktop still drawing after.*

18. **Free pages and the area limit** (0.04). SETTLED: R-Comp's 5.31
    has all four calls; its area limit is 128 MB and lifting it gave the
    full 256 MB. OS_DynamicArea 25 on the
    free pool, OS_Memory 12 from an address up, OS_Memory 64 and
    OS_DynamicArea 8 are used as V3DRender uses them on the Pi 4's
    RISC OS 5.31. R-Comp's RISC OS for the ARMX6 may be older; each
    call's absence is allowed for (the driver falls back to what 0.03
    did), but which it has isn't known. *Settled by: `*EtnaRender`'s
    "Contiguous memory" and "Buffer memory" lines in Results.*
19. **The kit's own needs.** EtnaCheck is a GCC-built program: it needs
    SharedUnixLibrary and ARMEABISupport in !System. SETTLED as a real
    hurdle: the ARMX6 had SharedUnixLibrary 1.12 and no ARMEABISupport;
    1.16 and 1.08 had to be put in its !System first.

## About the GPU

10. **The simulated core's identity values** (features &E0296CAD and so
    on) are the etnaviv project's records for a GC2000 revision 5108,
    from memory, not read from a chip. The driver doesn't depend on
    them: it reads the real ones. Check prints them. *Test 2.*
11. **A bare clear. SETTLED: it works.** On the ARMX6 the 128 x 128
    clear was right in every pixel with both pixel pipes, guards
    untouched, and 1920 x 1088 clears ran at 76 a second. Test 6 sends exactly the states Mesa sends for a
    clear by the resolve engine, but on a GPU nothing else has set up,
    where Mesa would have loaded its whole starting state first.
    Whether the engine needs any of that isn't known. If test 4 passes
    and test 6 hangs or draws wrongly, that is the first suspect, not
    the driver's MMU. *Test 6; Results shows which rows changed.*
12. **A stall that hangs. SETTLED: it doesn't.** Kit 4's HangTest sent a
    STALL with no semaphore; the ARMX6's GC2000 went straight past it
    (the wait ended at once; no timeout, no reset). From 0.05 the kit
    asks the driver (EtnaRender_Debug 3) to make its job a LINK to
    itself, which keeps the front end going round for ever. Whether the
    real hang watch and reset then work is still to be seen: kit 5's
    HangTest.
13. **The i.MX6 QuadPlus** (GC3000 by another name). The model is
    recognised as Linux does; if its MMU is version 2 the module says
    so and refuses. Not known which it is.
14. **Cached buffers. SETTLED (0.09, 0.11).** On the ARMX6 the ARM reads
    a write-combined buffer at 38 MB/s and a cached one at 228 MB/s.
    ETNA_BO_CACHED is honoured with the kernel's cache ARMops (21
    Cache_CleanInvalidateRange; the whole cache, ARMop 0, above 1 MB);
    kit 9's check (the GPU's half of a picture seen, the CPU's kept)
    passed, so they clean the PL310 too. riscos-mesa reads back through
    them from 29test7.
14a. **Barriers and the PL310. SETTLED (0.10).** A DSB doesn't drain
    the PL310's store buffer, which holds and reorders writes to Normal
    non-cacheable memory (ring, streams, page table, Mesa's buffers).
    0.06-0.09's bare `dsb sy` let the GPU read stale stream words: GPU
    hangs about once in 200 jobs in ClassiCube. 0.10's barriers use the
    DSB_ReadWrite ARMop (and come before every register write): no
    hangs since (5,649 jobs, then everyday use).

## About the present (0.06; settled on the ARMX6 with 0.07)

0.07's present passed kit 7 on the ARMX6 at 32 bpp (1920 x 1200 TBGR):
the GPU's copies in step, the ragged edges, a 4x4-tiled source, 200
presents of 640 x 480 at 298 a second. 0.06 hung on the hardware: its
first stall (RA -> PE) was sent as the front end's STALL command, not
as Mesa's STALL_TOKEN state (see CHANGELOG 0.07). The register
programming follows Mesa's `etnaviv_rs.c` but for the second pipe's
addresses (always loaded here, with the values Mesa computes and skips
loading); that works on the GC2000.

15. **The RS writing the screen through the MMU.** Settled (0.07): the
    ARMX6's screen is one physical run at &10000000 (the start of RAM),
    mapped at GPU &F0000000, written by the RS.
16. **The screen not cached.** Settled for the ARMX6: dynamic area 2's
    flags are &160 (not cached).
17. **The RS copy from one raster buffer to another, at an offset into
    each.** Mesa only ever gives the RS 16-pixel, 4-row aligned
    addresses and strides that are multiples of 16 pixels; the present
    keeps to that. Whether the RS takes finer alignment (so that more of
    a window could go by the GPU) isn't known, and isn't tried.
18. **Single pipe mode.** A copy whose height isn't a multiple of 8 is
    sent as Mesa sends it: both pipes' offsets 0, the full height. Kit
    7's ragged case (rows 12-107, 96 high: a multiple of 8) didn't test
    it; with EtnaRender_Debug 4 flag 4 (every copy single-pipe) the
    other cases passed on the ARMX6 except P5, which then had the
    window-redraw pixels the kit 7 test now counts apart.
19. **The tiled resolve.** 4x4 tiles are Mesa's layout, modelled exactly;
    SETTLED on the ARMX6 (kit 12's patterned sources, resolved straight
    to the screen from 0.12, right pixel by pixel).
    Split 4x4: SETTLED on the ARMX6 (kit 13, 14 Dec 2026). The probe
    had the RS write a split surface as Mesa does, read it with the CPU
    (every pixel of a 64 x 32 and a 256 x 128 surface where the layout
    in docs/INTERFACE.md puts it), and read 30 parts back with the RS
    from 16 x 8 places, dual and single pipe, all right. 0.14's split
    presents passed in step, ragged and out of step. The model now uses
    that layout. Supertiled and split supertiled are still the model's
    own arrangement: the host test checks the states and addresses,
    not the pixels' order on a real GC2000. Split at 16 bpp isn't
    known, so it still goes through the staging buffer.
20. **SWAP_RB** between 32-bit formats is Mesa's; the GPU's top byte is
    the source's (X8R8G8B8 to A8R8G8B8 might set it to FF, but Mesa never
    asks the RS to convert, so it isn't relied on: alpha screens go by
    the CPU).
21. **16 bpp R/B order.** The present takes ModeFlags bit 14 (TRGB) to
    put R at the top at 16 bpp as at 32, and bit 7 to mean 5:6:5. A
    C64K screen showing red and blue swapped would mean the opposite
    (V3DRender met this once).
21a. **(0.13) The ragged edges copied from the interrupt.** SETTLED on
    the ARMX6 (kit 13 with 0.14): staged by the job's RS, cleaned and
    invalidated with the range ARMop and copied in the interrupt, right
    pixel by pixel in every ragged and out-of-step case of P3 and P4.
    100 back-to-back ragged 640 x 480 presents: 52 cs staged against 89
    cs with the request waiting. What isn't measured: the interrupt's
    time with interrupts off (at most 65,536 pixels of blocks; a
    1280 x 720 window's edges are about 5,000).
21b. **(0.15) V3DRender's lessons, on the i.MX6.** Tested on the
    build machine and in the emulator; for the ARMX6 (kit 14's Extras):
    - OS_UpCall 6 from a GPU wait: made, and claimed in a TaskWindow
      (extras-sleep), as on the Pi.
    - Buffers made a second time from kept pages; RESERVE NOW's speed.
    - The fences' area read from user mode.
    - An import of the program's own memory (its application slot)
      written by the GPU. Not tested by the kit: RISC OS moving an
      import's page (Service_PagesUnsafe/Safe), which happens when a
      dynamic area claims specific pages, as the driver's own claims
      do. The handling is V3DRender's, which met it with the web
      browser on the Pi.
22. **A mode change while a present is on the GPU.** The present
    finishes its last job before mapping a moved screen, but a mode
    change itself doesn't wait for it: a job queued just before could
    write the old screen's memory. The window is one present's GPU time.
23. **(0.08) The performance counters.** SETTLED for most: on the
    ARMX6 HI-TOTAL_CYCLES counts 528 million a second (the core clock)
    and the pixel, quad and byte counts are sensible under glbench, with
    no hangs. Open: **SH-SHADER_CYCLES reads 0 in every test**, GLSL
    included; HI-IDLE_CYCLES is a second cycle counter on the GC2000.
    The original note: Linux reads them only at a sync
    point, with the front end stopped between two jobs. EtnaRender reads
    the per-pipe ones (choosing pixel pipe 1 in VIVS_HI_CLOCK_CONTROL,
    then 0 again) while the front end loops in its WAIT/LINK with no
    job, and the others (a profile-configuration write, then a read)
    at any time, as Linux's own hang check does with the FE domain. That
    neither disturbs a running GC2000 is the kit's to show: Check counts
    six events through EtnaCheck. Also unproven: that the counters are
    free running and not cleared by choosing them (Linux and Mesa assume
    so), that they keep counting with module clock gating off and the
    debug registers on, and what HI-IDLE_CYCLES counts on the GC2000.
24. **(0.08) The temperature. SETTLED:** the ARMX6 reads about 36-40 C
    and an ARM clock of 1020 MHz under load (336 MHz idle). The
    original note: The fuse's 25 C count and Linux's
    i.MX6Q constants; that RISC OS doesn't use TEMPMON itself (the first
    look sets it measuring once a second if it was off or idle); and
    the ARM clock read from PLL1, CCSR and CACRR. The ARMX6's own
    figures (792 or 996 MHz; a sensible temperature) will say.
