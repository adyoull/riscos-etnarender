# What only an i.MX6 can settle

EtnaRender (0.04 now) was written without the hardware. The GPU core's own
behaviour is taken from Linux's driver, which runs on these machines
every day; what follows is everything that rests on something else.
Test kit 4 is ordered so that each test settles some of these.

## About RISC OS on the i.MX6

1. **The machine's name.** The module starts only if OS_ReadSysInfo 9,7
   gives a name with "mx6", "i.mx" or "wandboard" in it (any case). What
   the i.MX6 ROM really answers isn't known. If it is something else,
   the module refuses (safely); `Force` skips the test. The kit's Check
   writes the name to Results before anything else. *Settled by: Check's
   first line.*
2. **The interrupt's device number.** The 3D core's interrupt is the
   GIC's number 41 (SPI 9). The module takes RISC OS's device number on
   this HAL to be the same. `IRQ <n>` and `EtnaRender$IRQ` set it.
   From 0.02 a wrong number no longer stops anything: the driver finds
   finished work by looking, says the interrupt isn't arriving, and
   test 4 fails on "its interrupt arrived" alone. (Still a risk: the
   vector for device 41 is claimed and enabled whatever it really is.
   `NoIRQ` claims nothing.) *Settled by: test 4.*
3. **HAL_IRQClear** is called from the handler, as on the Pi's GIC.
   Assumed right for the i.MX6's HAL too. *Test 4, and no "interrupts
   with nothing to do" piling up.*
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
9. **Memory**: physical memory pools, contiguous memory from OS_Memory
   12, pages not cached but bufferable: the same RISC OS calls as
   V3DRender uses on the Pi 4, not yet used on an i.MX6.

15. **The clock sources** (0.02). Set as Linux sets them, by CBCMR's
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

18. **Free pages and the area limit** (0.04). OS_DynamicArea 25 on the
    free pool, OS_Memory 12 from an address up, OS_Memory 64 and
    OS_DynamicArea 8 are used as V3DRender uses them on the Pi 4's
    RISC OS 5.31. R-Comp's RISC OS for the ARMX6 may be older; each
    call's absence is allowed for (the driver falls back to what 0.03
    did), but which it has isn't known. *Settled by: `*EtnaRender`'s
    "Contiguous memory" and "Buffer memory" lines in Results.*
19. **The kit's own needs.** EtnaCheck is a GCC-built program: it needs
    SharedUnixLibrary and ARMEABISupport in !System, and a RISC OS and
    !System new enough for them. *Settled by: Check getting as far as
    the machine's name in Results.*

## About the GPU

10. **The simulated core's identity values** (features &E0296CAD and so
    on) are the etnaviv project's records for a GC2000 revision 5108,
    from memory, not read from a chip. The driver doesn't depend on
    them: it reads the real ones. Check prints them. *Test 2.*
11. **A bare clear.** Test 6 sends exactly the states Mesa sends for a
    clear by the resolve engine, but on a GPU nothing else has set up,
    where Mesa would have loaded its whole starting state first.
    Whether the engine needs any of that isn't known. If test 4 passes
    and test 6 hangs or draws wrongly, that is the first suspect, not
    the driver's MMU. *Test 6; Results shows which rows changed.*
12. **A stall that hangs.** HangTest's stream is a STALL with no
    semaphore sent. On the simulated GPU that stops the front end for
    ever. If the real one carries on, HangTest reports "no timeout",
    and another way to hang it is needed.
13. **The i.MX6 QuadPlus** (GC3000 by another name). The model is
    recognised as Linux does; if its MMU is version 2 the module says
    so and refuses. Not known which it is.
14. **Every buffer is uncached for the CPU.** Right, but slow to read
    back (V3DRender began the same way). Cached buffers need the
    Cortex-A9's outer cache (the i.MX6's L2) handled, which wants
    hardware to test on. (Mesa 26.3 itself uses cached read-back
    buffers on arm64 only: on 32-bit ARM it finds the cache work
    costs more than reading uncached memory. So this may never be
    worth doing here.)
