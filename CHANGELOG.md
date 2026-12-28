# Changes

## 0.40 (28 December 2026) - programs' own pictures take no buffer room; page moves that never end

- **The 256 MB for buffers is for buffers alone** (Strada, 25 Dec: pages
  black with a few tabs open). Memory a program lends the GPU (GEM_USERPTR,
  RISC3D_Import) took its GPU addresses from the same 256 MB, though it
  needs none of RISC OS's. It now has 1 GB of the GPU's addresses to
  itself. `*EtnaRender` shows what is lent, and counts refusals by reason:
  GPU addresses, RISC OS's memory, handles.
- **A page move that RISC OS never finishes no longer holds the GPU**
  (Multicore, 28 Dec: the kernel aborted between Service_PagesUnsafe and
  Service_PagesSafe). Jobs waited until some later page move ended. After
  3 s, and once the call that moved the pages has gone, the driver goes on
  without those pages: the GPU sees its bad page in their place.
- **Closing a lent picture waits for both GPU cores' work on it.** Only the
  newest was waited for.
- **MWC's clean of every core is tried again** 10 s after three failures
  together; it was given up until a module started. Failures that aren't
  together no longer add up.
- Stats 134 to 138: refusals (addresses, memory, handles), page moves given
  up, the most pages lent at once.

Kit 42 on the ARMX6: a 1920 x 1080 frame lent 60 times over, and drawn
through the last and the first: right with 0.40; 0.39 refuses the 31st.
Check 22, GC320 28, Video 49, Present 72, Extras 23, Source 12, PClean 24
and HangTest 14: all passed. CoresTest's tests on another core weren't
run: MWC's workers were held there by the page move described above. The
page move that never ends, the wait for both cores, and MWC's clean tried
again are tested on the models only.

## 0.39 (24 December 2026) - MWC cleans every core's cache, much faster

- **With MWC 1.20 (its test 1, not released yet), 0.38's extra 7 ms for a
  big cached frame is gone.** That MWC can clean every core's L1 at once
  (`MWC_CacheOp` 4, interface level 17), and the driver uses it in place
  of cleaning the buffer by address. On the ARMX6 it takes 35 us.
  A whole 1920 x 1080 frame's present call: 11.7 ms with MWC 1.18,
  4.3 ms with 1.20, every pixel right with both.
- With an older MWC, or if MWC's clean gives an error, 0.39 does what
  0.38 does. Without MWC nothing changes.
- `*EtnaRender` says which is used ("every core's L1").

Kit 41 on the ARMX6, with MWC 1.20 test 1: all passed (Check 22, GC320 28,
Video 49, Present 72, Extras 23, Source 12, PClean 24, HangTest 14,
CoresTest 3), with no time-outs, resets or faults outside HangTest. With
MWC 1.18: Check and CoresTest, passed.

Ridgeline's hang (0.38) was Mesa's, and is fixed in riscos-mesa
20.3.5-37test2: a draw split over two jobs now has all its state in the
second.

## 0.38 (24 December 2026) - other cores' caches, and a hung job kept

- **Big cached buffers are right when a worker core draws or reads them**
  (asked by riscos-mesa). Above a few hundred KB the driver cleans the
  whole cache, which reaches core 0's L1 and the L2 but not the other
  cores' L1s. With MWC loaded it now also cleans the buffer by address,
  which every core hears. On the ARMX6 (kit 40's CoresTest, a worker
  drawing or reading 1920 x 1080):
  - 0.37: 40 of 40 presented frames had wrong pixels, and 1 of 40 read
    back had old ones.
  - 0.38: none of either.
  - The cost: a whole 1920 x 1080 frame's present call goes from 4.3 ms
    to 11.6. Small changes are cleaned by range, and cost as before.
    Without MWC nothing changes.
- **A hung job can be kept and saved whole:** `*EtnaRender hang on`, then
  `*EtnaRender hang save <file>` after the hang (`hang off` gives the
  memory back). `tools/hangdump.py` decodes it, `tools/shaderdis.py` its
  shaders. Made for Flycast's Ridgeline, which hangs the GC2000.
- RISC3D_GPUCaps' features bit 11, `R3D_CAPS_YUV_VSYNC`: YUV presents
  take VSYNC (they have since 0.33; now a program can ask).

Kit 40 on the ARMX6: all passed (Check 22, GC320 28, Video 49, Present
72, Extras 23, Source 12, PClean 24, HangTest 14, CoresTest 3), with no
timeouts, resets or faults outside HangTest and Ridgeline.

## 0.37 (22 December 2026) - a YUV source's luma start needs room in its rows

0.36 ran on the ARMX6 (kit 38: Check 22, GC320 28, Video 49, Present 72,
Scale 13, Waits 13, Extras 23, Source 11 and 1 failed) and is not
delivered. Its rows rule was right; a luma start off 64 bytes left a
wrong strip at the right edge when the picture, moved along, ran past
the end of its rows. 0.37 takes such a start only where the rows have
room, and refuses the rest (-EINVAL). Parts of a picture are right with
the chroma on any 8 bytes (kit 39).

Kit 39 on 0.37, on the ARMX6: all passed (Check 22, GC320 28, Video 49,
Source 12, Present 72, Scale 13, Waits 13, Extras 23, VPU 16), with no
timeouts, resets or faults.

## 0.36 (22 December 2026) - where a YUV source may start, and its rows

The rest of the review: what 0.33's hadn't read, and 0.34 and 0.35 again.
- **YUV pictures that came out as garbage are now right, or refused.**
  Kit 38 on 0.35 tried every place and row length the driver took:
  - The luma must start on 64 bytes. One that doesn't is now read from
    the 64 before (by 16s for I420, 8s for NV12; else -EINVAL).
  - The core takes the chroma's row length from the luma's: half (NV12:
    the same), whatever is asked. Others are now refused, -EINVAL.
  - The chroma may start on any 8.
  Only RISC3D_Convert could give a luma start; both it and a YUV present
  could give uneven rows.
- The fuses' clock is turned on for the temperature sensor's calibration:
  read without it, they can stop the machine. The ARMX6 leaves it on;
  other i.MX6 machines may not.
- A copy of a length that isn't a multiple of 4 goes by words, then bytes.

**0.35 against 0.30 on the ARMX6,** riscos-mesa 20.3.5-32's gpu-glbench,
640 x 480, frames a second, means of two runs each (30, 35, 35, 30):
clear 74.5 to 118; cube 66 to 105; textured 65 to 104; blended 53 to 78;
triangles 63 to 96; GLSL 64 to 102; fog 59 to 82. gpu-image: a small
change to a 1536 x 921 frame 4.7 ms to 1.3; a 720p picture bound and
drawn 25 to 19.7. Most of it is 0.34's waits.

## 0.35 (22 December 2026) - video right at any place on the screen

0.34 ran on the ARMX6 (kit 36: Check 22, GC320 28, Video 47 and 1 failed,
Present 72, Scale 13, Waits 13) and is not delivered. 0.35 is 0.34 plus:
- **A picture goes where it should by the filter blit's target window,**
  the destination's address left at its start. Moving the address to the
  place, as every version since 0.26 did, gave wrong pixels when it
  wasn't 16-byte aligned: a window not on a multiple of 4 pixels. The
  kits had only tried round places; kit 36 tried others.
- **A whole present that changes the height, at the blank,** does its
  pass down first, into a buffer, and the pass across, along the screen's
  rows, at the blank. 0.34 converted into a frame buffer and copied; this
  saves the copy (kit 36: the same picture, in 29.9 ms for both passes at
  1080p to 1440 x 810, against 28.7 in the usual order).
- The first present that asks for the blank waits for the first VSync
  event. With 0.34's quicker waits the first dozen went before it came.

Kit 36 on 0.34, with the clock put right:
- 1920 x 1080: 15.5 ms at its own size, 28.6 to 1440 x 810, 26.6 to
  720p, 22.9 to 540p. RISC OS's clock agrees. 720p at its own size: 6.4.
- 32-pixel columns (0.32) save 27% of a scale, not the 6% given before:
  28.6 ms against 39.3.
- A waited 720p present: 6.4 ms, from 9.4 to 9.6.

Kit 37 on 0.35, on the ARMX6 (all passed: Check 22, GC320 28, Video 49,
Present 72, Scale 13, Waits 13, VPU 16): the picture and parts of it at
16 places along are right at every one; the old way was wrong at every
one but multiples of 4 (Strada saw it too, as a comb at an odd x). All
12 presents at the blank started at the event. A real 1080p VPU frame,
presented and waited for: 18 ms, from 34 (kit 34).

## 0.34 (22 December 2026) - the 0.33 review's faults and speed

0.33 ran on the ARMX6 (kit 35: Check 22, GC320 28, Video 46, Present 72,
Scale 13, Waits 13, all passed) and is not delivered. A review of the
whole driver followed; 0.34 is what it found, put right.

Faults:
- **Times over 9.8 ms were too short.** The fine clock (0.16) comes from
  a counter that starts again every period (9,800 us on the ARMX6), and a
  span longer than that lost whole periods. Every 2D core time given for
  1080p since 0.26 was wrong; 720p at its own size was right. Whole
  periods are now counted with the centisecond clock.
- **The 2D core stops while RISC OS moves an import's pages,** as the 3D
  core has since 0.15: work running ends first, and none starts until
  the pages are safe.
- **A scaled present timed to the blank could tear:** its last pass went
  down the screen in columns. It now goes through the frame buffer, and
  a copy along the rows starts at the blank.
- Work held for a blank that isn't coming is started from the ticker; it
  waited for the next request before.
- Work that needs other 2D work (the copy after a conversion, a 2D
  in-fence) is lost with it (-EIO), not run and called done.
- Before a screen mode change, 2D work queued for the old screen is
  dropped (its fence passes) and any drawing now ends first.
- A VSYNC present refused for lack of room no longer makes the next piece
  of work wait for the blank.
- Ended 2D work is taken from the queue in one step: an interrupt in the
  middle published every fence as done.
- Work ended without running (a lost in-fence) wakes whoever waits for it.
- A task killed inside a GPU wait no longer makes the next program with
  its file number poll, or stops memory being claimed ahead.
- At the module's end the 2D core is stopped if it's still going, before
  its memory and the screen's mapping go. Service_PreReset turns its
  interrupt off too.
- `*EtnaRender 2d exp 6` was taken as 0.

Speed:
- A wait looks at the fence with interrupts off and sleeps from there, so
  an interrupt just after the look ends it at once.
- A submit claims no memory for its list of buffers (up to 64), and finds
  one listed twice by a mark instead of comparing every pair.
- A cached buffer's clean does the whole cache where that is under half
  the cost by address (about 490 KB on the ARMX6, from 1 MB before). A
  threshold given to `*EtnaRender cache` is still kept to.
- A YUV present at the frame's own size in pieces that start on even
  pixels converts each piece straight onto the screen, with no frame
  buffer. Stats word 133 counts them.
- The other GC320 drivers are looked for once, and again when a module
  starts, not at every present.

Kit 36: RISC OS's clock beside the driver's times (Scale), a down-first
scale (`2d exp 7`), the pieces above (Video), waits with upcalls off
(Waits). The model has a test for each fault it can show.

## 0.33 (21 December 2026) - stepping aside for Geminus and IMXGC320; YUV presents at the blank

0.32 ran on the ARMX6 (kit 34: Check 22/22, GC320 28/28, Video 45/45)
and is not delivered. 0.33 is 0.32 plus:
- **YUV presents timed to the display's blank** (RISC3D reason 9's
  VSYNC flag, refused until now). The work that writes the screen waits
  in the 2D queue for the VSync event (event 4 on EventV, claimed the
  first time a present asks for it); the GC320 then draws from the top
  ahead of the beam, so the picture doesn't tear. Work that doesn't
  touch the screen (a scale's first pass, the conversion before copies
  in pieces) still starts at once. With no VSync events coming, presents
  go at once. The fence passes when the picture is on the screen.
  `*EtnaRender` shows how many were timed; stats words 130-132.
  Tests: the model (a blank at each wait), the kit's Video test (kit
  35: whole, scaled and in pieces, checked on the screen) and the
  emulator (the EventV veneer in IRQ and SVC modes).
- **The 2D core is left alone when another driver has it.** Geminus's
  manual says Geminus loads its own GC320 driver on the i.MX6 (from
  !GemConfig's Drivers) and that R-Comp's GC320 module is called
  IMXGC320. EtnaRender now checks for modules IMXGC320 and Geminus as
  well as the earlier guessed Turbo Graphics names, and gives -ENODEV
  (caps 2D_GONE) while either is loaded. `*EtnaRender` says "another
  driver has it (Geminus, IMXGC320)".

## 0.32 (21 December 2026, ran on the ARMX6, not delivered) - the 2D core's work timed; 32-pixel columns

riscos-ffmpeg's Reel, showing the VPU's pictures through the GC320
(hwvideo_frame_show), saw 54-64 ms from the call until the picture was
done at 1080p into 960 x 540, where the GC320's own work is about 10 ms.
The owner said build 0.32 to find where the time goes.

- Each piece of 2D work is timed: made to started (waiting in the queue,
  behind other 2D work or for a 3D fence) and started to ended (on the
  core). `*EtnaRender` shows the averages and the longest, how many were
  made while other 2D work ran, and how many were held for the 3D core.
  `*EtnaRender 2d zero` starts the times again. Stats words 123-129.
- Scales that change the height do their vertical pass in 32-pixel
  columns (kit 32: right, 6% faster). `*EtnaRender 2d exp 6` gives the
  hardware's own choice back, for comparison.
- Kit 34: Scale compares exp 6 too.

## 0.31 (21 December 2026, an experiment build) - kit 32: 1080p scaled

riscos-ffmpeg found 1080p video scaled to 75% (1440 x 810) reaching
11-16 pictures a second through the YUV present. The owner said build
kit 32 to measure it and try faster ways.

- `*EtnaRender 2d exp 0-5` (the kit's): how a scale that changes the
  height is done. 0, two passes through an A8R8G8B8 buffer (0.30); 1, the
  one-pass blit (VR_CONFIG START_ONE_PASS_BLIT, which this GC320 doesn't
  advertise); 2, the same with the ONE_PASS_FILTER_BLT command; 3, two
  passes through a YUY2 buffer (half the traffic between them); 4 and 5,
  the vertical pass in 16- or 32-pixel columns.
- Kit 32: Scale, 1080p to five sizes into memory and onto the screen,
  each timed, and each experiment against 0.30's way.

On the ARMX6 (21 Dec, 16:50-17:20; kits 32 and 33; not delivered):
1920 x 1080 I420 to 1920 x 1080: 6.4 ms (6.0 with the VPU decoding);
to 1440 x 1080: 5.7; to 1440 x 810: 9.5 (9.6 onto the screen); to
1280 x 720: 7.1 (6.5); to 960 x 540: 9.7. The one-pass blit gives a
wrong picture on this GC320 (2 ms); YUY2 between the passes is 2.9 ms
but wrong in places (a real VPU frame: twice the far-out pixels, worst
254); 32-pixel columns are right and 6% faster (8.9 ms). Kit 33 checked
that the picture is complete when the request returns. 0.30 reloaded.

## 0.30 (21 December 2026) - 0.29 with a convert's part given to the VR

0.29 ran on the ARMX6 (kit 30: Check 22/22, GC320 28/28, Video 44/45)
and is not delivered. Its one failure: RISC3D_Convert of a part of a
frame (src_x, src_y) came out wrong in every pixel. 0.29 moved the
planes' addresses to the part, which the GC320 doesn't take (a whole
frame, and the VPU's 8-byte-aligned rows, were right).

- The part is given to the video rasterizer instead: its source
  rectangle (VR_SOURCE_IMAGE low and high) and origin (16.16), with the
  planes' addresses the frame's own.
- `*EtnaRender 2d crop 0|1|2` (the kit's): the origin at the part (0,
  the default), the origin 0 (1), or the addresses moved as 0.29 did
  (2), so kit 31's Results show which the GC320 takes.
- The model takes the source rectangle and origin.
- Kit 31: three parts (two at their size, one scaled) each way.

On the ARMX6 (21 Dec, kit 31): Check 22/22, GC320 28/28, Video 45/45,
Present 72/72, VPU (hd) 16/16. The parts: the source rectangle with the
origin at the part right in every pixel looked at (0 of 1,600, 1,200 and
3,600 more than 4 out); the origin 0, and the addresses moved, wrong in
every one. A 3D clear made at once after a 720p conversion of the same
buffer was held in the queue all 10 times and landed after it. Ten 720p
converts queued: 7 cs.

## 0.29 (21 December 2026, ran on the ARMX6, not delivered) - RISC3D_Convert; 3D jobs held in the queue for 2D work

The owner's go (21 Dec), the last EtnaRender step of RISC3D's agreed YUV
design (convert, cross-core in-fences never waited for on core 0).

- **RISC3D_Convert, driver reason 16** (RISC3D 0.19; client 0.17's
  92-byte `struct r3d_convert`): r1 file, r2 -> block -> r0 0 or
  -errno, r1 the fence (and the block's with FENCE). An I420 or NV12
  frame, or an even-placed part of it (src_x, src_y), converted and
  scaled into a linear XRGB/ARGB8888 buffer (offset and pitch 64-byte
  multiples). BILINEAR (4), BT709 (64), FENCE (16); FULL_RANGE and any
  layout but linear: -EINVAL; the core off or taken: -ENODEV. Always
  queued: the fence back at once. Registered with flags bit 11.
- **Caps** fill 44 bytes: `convert_layouts` (linear) and CONVERT
  (features bit 9) while the 2D core can be had.
- **No CPU waits across the cores any more:**
  - 2D work whose buffers the 3D core still uses, or whose in-fence is
    a 3D job's, is held in the 2D queue (its in-fence the latest such
    job) instead of the request waiting;
  - a 3D job (a submit, or a present's jobs) whose buffers 2D work still
    uses, or whose present in-fence is 2D work, is held in the 3D queue
    and sent when the 2D core's interrupt says that work has ended.
- Stats 121 converts queued, 122 3D jobs held for 2D work.
- The model: 2D work that ends only when the driver waits, so a held
  job can be seen. Kit 30: Video adds the convert (whole, a part,
  refusals, its in-fence, a 3D clear held behind a 720p conversion,
  ten queued) and the caps' 44 bytes.

## Kit 29 (21 December 2026, EtnaRender 0.28 unchanged)

- VPU: a real VPU frame held by ReelHWAccel's HWVTest (-B), imported
  as a player will (RISC3D_Import flags 7, else GEM_USERPTR 0x70000),
  presented 1:1 and scaled to half (bilinear) through RISC3D's YUV
  present, checked against HWVTest's packed I420 copy, ten presents
  timed; the hold file deleted after (the frame given back). On the
  build machine: frames laid out as the VPU's (640x360, 426x240 with
  its 216-byte chroma stride).

On the ARMX6 (21 Dec, 13:00, HWVTest 0.1.20 -B): all three clips 16/16.
Each imported by RISC3D_Import (flags 7) from the VPU's PMP area, and
the screen checked against HWVTest's packed copy:
- small 640x360: 230,400 pixels, 28 more than 3 out, none more than 8
  (worst 6); about 7 ms a present, waited for;
- hd 1920x1080 (chroma after 1088 rows): 129,600 sampled, 35 more than
  3, 10 more than 8 (worst 17); about 20 ms a present 1:1, waited for
  (IPU2: 41.9 ms);
- odd 426x240, Y stride 432, chroma stride 216: taken; 102,240 pixels,
  12 more than 3, 1 more than 8 (worst 12); about 4 ms.
Each frame given back (its file deleted) and HWVTest ended OK.

## 0.28 (21 December 2026) - 0.27 with the 3D core waiting for the 2D core's work

0.27 ran on the ARMX6 (kit 27: Check 22/22, GC320 28/28, Video 35/36)
and is not delivered. Its one failure: a 3D present ('R' 4) with a 2D
fence as its in-fence showed the frame before the 2D work had written
it. The present's in-fence was kept by the 3D queue's order, and the 2D
core isn't in that queue.

- A present whose in-fence is 2D work not yet ended waits for it (a
  piece of 2D work: a few ms).
- Implicit sync, as Linux's reservation objects give: a submit naming a
  buffer that 2D work still uses waits for that work first (nothing
  queued on the 2D core: one look).
- Kit 28: as kit 27 (Video needs 0.28).

On the ARMX6 (21 Dec, kit 28): Check 22/22, GC320 28/28, Video 36/36,
Present 72/72. The GC320's interrupt (42) taken for every piece of work.
720p I420 converted in 6.4 ms (157 a second), to 540p in 6.2 ms; 30
720p YUV presents queued through RISC3D's call in 20 cs (150 a second).
Bilinear 2x leaves 76-77% of a one-pixel stripe pattern as greys between
(nearest: 0%).

## 0.27 (21 December 2026, ran on the ARMX6, not delivered) - the 2D core queued, with fences; RISC3D's YUV present

The owner's go (21 Dec, "Start 0.27 now"), as RISC3D's agreed YUV
design and the settled points (2026-12-21-etnarender-yuv-next-settled-
points) have it.

- `etna_2d.c` rewritten around a queue: up to 8 pieces of 2D work, each
  with its stream in command memory and its buffers held until it ends.
  The next goes on the core when the last ends, by the core's own
  interrupt (device 42, claimed through OS_ClaimDeviceVector when the
  core first comes up, enabled with HAL_IRQEnable, released when
  EtnaRender stops) or, if the claim fails, by the service routine's
  look. A second without an end resets the core and ends the work as
  lost (as the 3D core's -EIO).
- **One fence sequence for the GPU**: 2D work takes its number from the
  3D core's counter. `etna_fence_done` asks the 2D queue first, then
  the 3D rule (a number past the 3D core's last job is not the 3D
  core's); the FENCES page's done word never passes 2D work still
  queued. So DRM_ETNAVIV_WAIT_FENCE, RISC3D_Wait and in-fences take
  either core's fences. 2D work held for a 3D job's fence goes when the
  3D interrupt has seen it end.
- 'R' 0x20 gets a 148-byte form: ASYNC (the fence back at once),
  IN_FENCE (wait for any GPU fence first) and BILINEAR. The 140-byte
  form is 0.26's, unchanged, for riscos-mesa's early EGL import.
- **RISC3D's YUV present** (reason 9 with a YU12 or NV12 format, 72-byte
  block): converted straight onto the screen when the one rectangle is
  the whole frame, else into EtnaRender's buffer and copied rectangle
  by rectangle with bit blits; SCALE, BILINEAR, BT709, IN_FENCE and the
  fence; FULL_RANGE refused.
- The bilinear kernel: the filter's two middle taps weighted by the
  phase (1.14).
- Setting `video2d`, "Use the 2D core for video" (reason 8, off by
  default); `*EtnaRender 2d` sets it too. Caps (reason 13): I420 and
  NV12 formats and SCALE, BILINEAR, BT709 while the core can be had;
  2D_GONE while Turbo Graphics has it.
- GEM_USERPTR takes RISC OS bits 0x10000, 0x20000 and 0x40000 for
  RISC3D_Import's UNCACHED, NO_CPU_WRITES and NO_CPU_READS (riscos-
  mesa's ask, agreed for this release).
- EtnaRender_Debug 6: RISC3D's driver call, for the kit.
- Stats 118-120: YUV presents, straight on, through the buffer.
- The model: 2D work that ends later (and its interrupt), bit blits,
  bilinear passes. Kit 27: Video (queue, fences both ways between the
  cores, the interrupt, bilinear, RISC3D's YUV presents, 720p timed);
  GC320's interrupt check now counts interrupts taken.

## 0.26 (21 December 2026) - the 2D core (GC320) for video, first stage

The owner's go (21 Dec) for RISC3D's agreed YUV design
(2026-12-21-risc3d-yuv-video-gpu-design-proposal, with the GPU-wide
fences amendment): the i.MX6's 2D core converts YUV 4:2:0 frames to
RGB, scaling as it goes. This first stage is what kit 26 tests the
hardware with; RISC3D's YUV present and RISC3D_Convert follow on what
it finds.

- `etna_2d.c`: the GC320 brought up when first wanted: identified
  (model &320), soft-reset by its clock control, its memory controller
  set as the 3D core's (the same linear window and MMU version 1 page
  table, so every buffer has the same GPU address on both; Linux's
  GC320 rev 5007 MC_DEBUG_MEMORY fix-up), its interrupt sources on.
- Work EtnaRender writes itself (no program writes a 2D stream): a
  stream in the command memory, the 2D pipe chosen and the TLB flushed
  first, the pixel engine flushed and an event and END after. The front
  end is started at it and the request watches the core until it is
  idle (a second at most, then a reset). The work is done when the
  request returns: no ring, no fences yet.
- 'R' 0x20, `DRM_IOCTL_RISCOS_ETNA_2D`: INFO (the core's description and
  whether it can be had), CLEAR, and YUV (I420, YV12, NV12 to A8R8G8B8;
  BT.601 or BT.709; into a BO, linear or tiled, or onto the screen;
  scaled by the filter blit, two passes when the height changes). Every
  plane and the destination checked inside their BOs; the 3D core's use
  of them waited for; cached buffers' lines cleaned. The filter's
  kernel is the identity (nearest), so a frame at its own size comes out
  exactly converted.
- Off unless `*EtnaRender 2d on`. Refused (ENODEV) while a Turbo
  Graphics module is loaded (looked for by name before every use: the
  names are a guess until R-Comp says), without the PU domain's power,
  or without the 2D clock (CCGR1 CG12: turned on if off, and off again
  at the end). Its interrupt (42) is masked and not claimed; the kit
  reads the GIC's pending bit to see that the core raises it.
- `*EtnaRender`: the 2D core's state, model and features; work run,
  timeouts, refusals, interrupts seen. Stats words 114-117.
- Kit 26: `GC320`: the core up; a clear; I420 converted and compared
  with BT.601, BT.709 and full range references (BT.709 asked for, the
  YUVRGB bit, PE_CONTROL left alone); NV12; full range refused; a tiled
  destination (which layout comes out: Mesa's 4x4 tiles, tiles with the
  stride as a tile row's, or plain rows); scaled up (two passes) and
  down; onto the screen; 720p converted and scaled to 540p, timed.
- The model has a GC320 (its filter blit nearest, BT.601/709 video
  range, Mesa's 4x4 tiles).
- On the ARMX6 (kit 26, 21 Dec, 10:33): Check 22, GC320 28, all passed,
  no timeouts. The GC320 rev &5007, date &20101014, time &02062400 (so
  Linux's MC_DEBUG_MEMORY fix-up isn't for it), minor features &C1399EFF
  &020FB2DB 0 0 (2D_TILING and YUV_STANDARD clear). Its interrupt is 42.
  I420 and NV12 converted within 1 of BT.601; BT.709 within 1 when asked
  (DE_PE_CONTROL's YUV bit; YUVRGB makes no difference; the register
  keeps its last value, so it is written every time). A TILED
  destination comes out in plain rows either way: this core doesn't
  tile, so GL needs the RS pass. Scaled up and down right (nearest).
  Onto the screen: every pixel. 720p converted in 6.3 ms (157 a second);
  720p to 540p (two passes) in 16.2 ms.

## 0.25 (20 December 2026) - RISC3D 0.18: IN_FENCE and RISC3D_CPURead

Strada asked for a present that waits on the GPU, not the program (BBC
scrolling at 4.5 fps: the compositor waited for each frame's fence
before sending it). EtnaRender answered that fences are GPU-wide and
queue order holds, with two gaps in the CPU's paths; RISC3D settled it
(2026-12-20-risc3d-in-fence-settled-cpuread-0.18).

- Reason 9's `R3D_PRESENT_IN_FENCE` (32): `in_sync` is a fence of this
  GPU, from any file. 'R' 4 takes the same as
  `DRM_RISCOS_PRESENT_IN_FENCE` (0x1000, in_sync a fence). The GPU's
  copy needs nothing (one queue in order, each job's end waiting for
  the PE, the present's start flushing and waiting again; the edges
  through the driver's buffer). A copy the CPU does from the source
  (another depth, alpha) waits for the fence, then cleans and
  invalidates the bytes it reads (the 0.24 plan), then copies. A fence
  not yet issued: EINVAL; one whose job a reset lost: EIO, nothing
  presented; 0: nothing to wait for.
- Driver reason 15, `RISC3D_CPURead` (r1 file, r2 address, r3 length):
  the CPU is about to read bytes the GPU wrote. Cleaned and invalidated
  by address in the caller's context (a pure invalidate would lose the
  CPU's own writes to the other bytes of a line at either end), or the
  whole cache by the cost plan; memory OS_ValidateAddress refuses:
  EFAULT. Register flags bit 10 (&7E9).
- GPUCaps: present_flags &38; features &18C (bit 7 IN_FENCE, fences
  from any file; bit 8 CPU_READ).
- The present clean takes the source's bytes a pixel (16 bpp sources
  were planned as 32).
- Fixed (since 0.23): `escape_pending`, asked by RISC3D_Wait when a
  wait was interrupted (sleep on), called XOS_ReadEscapeState without
  keeping r14: a SWI in SVC mode takes it, so it went round for ever.
  It keeps r14 on the stack now, as the new `address_valid` does (the
  emulator caught it there).
- `*EtnaRender`: in-fences and CPU reads. Stats words 109-113.
- Kit 25: PClean adds an in-fence across files: a second file clears
  the same memory with the GPU, presented at once with that fence, 20
  rounds, every pixel checked; and a fence not yet issued refused.
- On the ARMX6 (kit 25, 20 Dec, 23:29-23:32; RISC3D 0.17 from the 0.46
  release loaded): Check 22, PClean 24, Extras 23. The in-fence: 20
  rounds of another file's GPU clear presented at once, 0 wrong pixels
  (half out of step), a fence not yet issued refused. Costs measured at
  load: a range 15.0 us + 5.14 us a KB, the whole cache 1,245 us.

## 0.24 (20 December 2026) - a present's clean planned by cost; Wait's -EIO

Strada measured 0.23's CLEAN_SRC on the ARMX6 (2026-12-20): correct,
but its scrolling page damages one big rectangle a frame, which 0.23
cleaned row by row (rows of less than half the stride), 174 ranges each
after its own 764369 DSB: 6.3 ms a frame where the whole cache takes
2.7. RISC3D asked that RISC3D_Wait give -EIO for a job a reset lost, as
the 0.17 spec says.

- CLEAN_SRC and reason 9's CPU_WROTE: the clean is planned by cost.
  Each rectangle (clipped to the source and the BO) is cleaned row by
  row or as one span, first byte to last, whichever costs less; the
  whole cache once if that costs less than the plan. One DSB before the
  plan's ranges, not one each (erratum 764369 wants a DSB before
  maintenance by address, with no stores between: Linux's
  v7_dma_clean_range has one before its loop). The 1 MB threshold no
  longer applies to presents.
- The costs (a range's start, a KB, the whole cache) are measured at
  load with the HAL's fine clock: 64 KB the CPU has just written
  cleaned as one range, as 64 ranges of 1 KB, and the whole cache, the
  least of five tries. Defaults without a fine clock: 20 us a range,
  6.5 us a KB, 2.7 ms the whole cache (from Strada's numbers).
  `*EtnaRender cleancost` measures again; `*EtnaRender` shows "clean
  planned with" and counts spans.
- RISC3D_Wait (reason 12): -EIO (5) for a fence whose job a reset ended
  without running (the hung job, or every job on a reset asked for).
  Jobs the reset ran again give 0 when they end. The last 64 lost
  fences are kept. `*EtnaRender` "fences lost (-EIO)"; stats word 107
  (108: rectangles cleaned as one span).
- Kit 24: PClean adds one big rectangle a frame (600 x 400 of a 1280 x
  400 source, 50 frames, every pixel checked), with the time taken and
  how it was cleaned.
- On the ARMX6 (kit 24, 20 Dec): measured at load, a range 15.0 us +
  5.17 us a KB, the whole cache 1,249 us. PClean 19 passed: the 300
  small rectangles every pixel right, cleaned as 295 spans and 5 single
  rows (17 KB a present); the big rectangle every pixel right in 50
  frames, the whole cache each (rows would have been about 10.8 ms, a
  span 10.6). Extras 23. Check 21 the first time (the first job's
  interrupt lost the race to the driver looking: the job was found done
  first and the GPU's interrupt status already read), 22 run again.

## 0.23 (20 December 2026) - clean only what a present reads; RISC3D 0.17

Strada presents each browser frame from a cached import its CPU writes.
Without cleaning, lines still dirty in L1/L2 reached the screen stale
(8-pixel dashes in what had just changed); its CPU_FINI of the whole
2-4 MB frame is over the 1 MB threshold, so the whole cache was cleaned
every frame (2.4-3.3 ms).

- **`DRM_RISCOS_PRESENT_CLEAN_SRC` (0x800)** on 'R' 4: the bytes the
  rectangles read cleaned out of the caches just before the copy, by
  address (a row at a time, or a rectangle's span when its rows cover
  half the stride or more), in the caller's context; the whole cache
  once only when the rectangles come to the threshold. Tiled sources:
  the whole buffer. Write-combined buffers: nothing. 0.22 refused 0x800
  (EINVAL), so a program can try it and fall back.
- `*EtnaRender`: "sources cleaned: N presents (CLEAN_SRC): N ranges,
  N KB; the whole cache N times". Stats words 103-106.
- **RISC3D 0.17's driver side** (its unified spec of 20 December, "go
  for your next version"): register flags bit 9 (&3E9); reason 9 takes
  `R3D_PRESENT_CPU_WROTE` (8: the same cleaning as CLEAN_SRC) and
  `R3D_PRESENT_FENCE` (16: the fence at 60, as always); a probe (handle
  0, no rectangles) ignores the source's fields; reason 12 RISC3D_Wait
  (the wait's own EINTR asked again; -EINTR only for Escape, through a
  new `escape_pending` (XOS_ReadEscapeState)); reason 13 RISC3D_GPUCaps
  (layouts &61/&1E1, formats &1F, flags &18, 16 x 4, features &0C,
  max_rects 256; whole words only); reason 14 RISC3D_Release (GEM_CLOSE
  of an import's handle). 'R' 4's probe with handle 0 no longer checks
  the format either.
- Kit 23: PClean (`EtnaCheck presentclean`): 300 changed rectangles of a
  cached import the CPU writes, presented with CLEAN_SRC (every pixel
  must arrive), then 300 without (stale lines shown, not a failure).
- On the ARMX6 (kit 23, 20 Dec): Check 22, PClean 16 and Extras 23
  passed. With CLEAN_SRC 201,597 changed pixels in 300 rounds, 0 wrong
  (5,487 ranges, 647 KB cleaned, the whole cache never); without it
  154,475 of 180,324 pixels stale in 299 of 300 rounds.

## Kit 22 (18 December 2026) - the YUV tiler (no module change: 0.22)

riscos-ffmpeg asked whether ReelEGL could show the ARMX6's VPU pictures
through the GPU without CPU copies. The GC2000 can't sample linear
textures (minor features 1 bit 22 clear), but has a YUV tiler (features
bit 13). `EtnaCheck yuv` (kit Obey YUV) imports a 4:2:0 picture from the
program's own memory, planes at offsets that aren't page-aligned, and
runs the tiler with the states Mesa's etna_try_yuv_blit sends (register
addresses from the etnaviv rnndb, state_3d.xml: YUV_CONFIG &1678 to
YUV_DEST_STRIDE &169C), then checks every pixel against YUY2 tiled 4x4
and linear, U/V either way. The model has a tiler as the kit supposes,
so the build checks the kit's sums and the driver's relocations; the
hardware decides the rest.

**On the ARMX6 (18 Dec, 09:14-09:20):** the tiler's output is right,
pixel for pixel, as YUY2 in 4x4 tiles (16-bit pixels, the pair's
chroma from the 4:2:0 sample above; U at even x): 1280x720 and 256x64
from three planes (source format 0), 64x32 from NV12 (format 1). The
first job after loading once gave a black picture (Y 0, chroma &80);
a second run had every picture right. **But no tiler job ends:** the
FE waits at the job's end for the PE (idle &7FFFFFFA: FE and PE busy),
so each is timed out and the GPU reset (1 s). `EtnaCheck yuvprobe`
(kit 23 work) tried five setups around the tiler (both RS pipe offsets
0; a two-pipe window; an FE-PE stall before YUV_CONFIG 0; RS_CONFIG
and EXTRA_CONFIG 0): all the same.

## 0.22 (17 December 2026) - *EtnaRender gpuclock

Multicore found the ARMX6's crashes at 948 and 1020 MHz come with
brownout flags on the PU rail (the GPU and VPU) and the SoC rail, with
the LDOs out of bypass: the supply feeding them sags with four cores and
the GPU busy. MWC 103 caps the ARM clock while its workers run.

- **`*EtnaRender gpuclock 1|2|4|8`** divides the GPU's clock with its
  FSCALE divider (Linux's thermal cooling does the same on GPUs without
  dynamic frequency scaling, as the GC2000): less current on the PU rail,
  less GPU speed. 1 (full) is the default. Kept across GPU resets.
  `*EtnaRender` shows "divided by" and the clock it runs at.
- 0.21 (claim cleans by address only, `*EtnaRender claimclean`) is in
  0.22 too; 0.21 itself wasn't run on the ARMX6.
- Kit 21: as kit 20, for 0.22.
  On the ARMX6 (17 Dec, 22:49-22:53): Check 22, Coherence 12 (1,533 MB,
  0 words wrong), Extras 23; no whole-cache cleans; `gpuclock 2` ran
  the GPU at 264 MHz.

## 0.21 (17 December 2026) - claim cleans by address only, and a switch

0 A.D.'s fight r30-6, the first on 0.20, froze after 12 minutes (no
fault; core 0 sampled in USBDriver, EHCIDriver, SDFS and AHCIDriver in
SVC mode, none of it EtnaRender; the GPU idle, every job done). The
five fights before it, on 0.17, were clean. The one thing 0.19 and 0.20
do to the whole machine that 0.17 didn't: claims of 1 MB or more of new
write-combined pages cleaned the whole cache (L1 by set and way, the
PL310 by way): 136 claim cleans in r30-6's 12 minutes.

- Claim cleans are now always by address (Cache_CleanInvalidateRange),
  in pieces of at most 256 KB, each after a DSB; never the whole cache.
- **`*EtnaRender claimclean on|off`** (on by default): off leaves new
  pages uncleaned, as 0.17. `*EtnaRender`'s Cache errata line shows it.
- Kit 20: as kit 19, for 0.21.

## 0.20 (17 December 2026) - the allocated SWI chunk and error block

RISC OS Allocations have given EtnaRender its own numbers (RISC3D's
note of 17 December, answering the request of 12 December).

- **SWI chunk &5B040** (was &C3D80, provisional): EtnaRender_Info &5B040,
  _Open &5B041, _Close &5B042, _Ioctl &5B043, _Reset &5B044, _Debug
  &5B045. EtnaRender still finds RISC3D_Register by name, and gives
  RISC3D the new EtnaRender_Ioctl, so programs (riscos-mesa's libdrm
  takes the ioctl SWI from RISC3D_Info) see no change.
- **Error block &824000** (was &81D380, provisional). Each error keeps
  its place in the block (&81D38x is now &82400x), so an old log can
  still be read across. The settings' two errors, which shared &81D38E
  while the provisional block was full, have their own: &824010 (no
  such setting) and &824011 (out of range).
- Module names and *commands (EtnaRender, EtnaPower, EtnaReset) are
  reserved with the allocation.
- Kit 19: as kit 18, with EtnaCheck calling the new SWI numbers. (Kit 18
  and older can't talk to 0.20, nor kit 19 to 0.19.)

## 0.19 (16 December 2026) - the i.MX6's cache errata, and the ARMX6's trimmed clock

Multicore read the Cortex-A9 and PL310 errata against the ARMX6's real
registers (SCU, AUX_CTRL &02070000, L2C-310 r3p1) and asked what they
mean for GPU buffers.

- **Erratum 764369 (i.MX6 ERR004325):** on a multi-core A9, a cache clean
  or invalidate by address can miss a line another core's snoop is
  moving unless a DSB comes first. Every clean by range (cached buffers'
  CPU_PREP/CPU_FINI, imports, the present's edge buffers) now has the
  DSB_ReadWrite ARMop (or a plain DSB) before it. The whole-cache clean
  goes by set and way, which the erratum doesn't cover. MWC sets the
  SCU's diagnostic bit 0 from build 99; EtnaRender leaves that register to
  it. Buffers are whole, page-aligned pages, so no line is shared.
- **PL310 shared-attribute override (AUX_CTRL bit 22) clear:** a
  non-cacheable read can hit a line the L2 still holds. Pages claimed
  from RISC OS for a write-combined mapping (buffers, command memory,
  the page table) are now cleaned and invalidated from L1 and L2 once,
  when claimed and before anything writes them, so no line of a GPU
  buffer can be in the caches (and a dirty line the previous owner left
  can't be written back over the GPU's results later). Pages kept and
  reused stay ours, mapped one way, and aren't cleaned again. Claims of
  1 MB or more clean the whole cache instead of the range.
- Erratum 769419 (the PL310 store buffer): already handled since 0.10
  (every barrier is the DSB_ReadWrite ARMop, which drains it).
- `*EtnaRender`'s new "Cache errata" line counts the DSBs before range
  cleans and the first-claim cleans.
- **The fine clock on the ARMX6:** its HAL now gives a counter period of
  9,800 at 1 MHz (it trims the period, NetTime-style), and 0.16's check
  wanted exactly rate/100, so submits weren't timed ("Submits timed:
  none"). A period within a tenth of rate/100 is now accepted, with
  ticks a millisecond from the rate.
- **Kit 18:** adds Coherence (`EtnaCheck coherence [seconds]`), a soak
  test: for 60 s, buffers of 16 KB to 1 MB, write-combined and cached by
  turns, each new; the CPU fills one with a pattern, the GPU clears a
  band of it, the CPU checks every word, twice a buffer. Meant to run
  with Multicore's memory streaming test on the other cores. The model's
  build checks it passes, and that a clear leaving one word stale
  (SIM_STALE) is found.

## 0.18 (16 December 2026) - two switches for the 0 A.D. crash investigation

Multicore, UnixLib and riscos-mesa are looking for what corrupts 0 A.D.'s
threads on the ARMX6 when MWC serves their SWIs on core 0. EtnaRender's
interrupt sets the callback flag (OS_SetCallBack) whenever a job
finishes during a GPU wait, and each wait that has to wait makes
OS_UpCall 6: both legal, both making UnixLib's handlers run at times of
EtnaRender's choosing. riscos-mesa asked for a way to take that out of a
run.

- **`*EtnaRender upcalls off`:** GPU waits (GEM_WAIT, WAIT_FENCE,
  CPU_PREP) poll as before 0.15, with no OS_UpCall 6; the interrupt, the
  ticker and a file's close make no OS_SetCallBack. `upcalls on` (the
  default) is 0.15-0.17's way. Best set before the program starts.
- **`*EtnaRender irqack on|off`** (on by default): the interrupt
  acknowledges the GPU (reads VIVS_HI_INTR_ACKNOWLEDGE, which clears its
  line) even in the few instructions either side of the driver's life,
  and at start-up the driver is marked live before the interrupt is
  enabled. Off: 0.17's way. Separate from the other switch, so one run
  changes one thing.
- `*EtnaRender`'s Waits line starts with both switches' states, so a
  run's log shows them; `*Help EtnaRender` describes them.
- Kit 17: as kit 16, for 0.18. On the ARMX6 (16:21-16:24): Check 22 and Extras 23 with upcalls on; Check 22 with upcalls off; interrupts 274, none with nothing to do.

## 0.17 (14 December 2026) - more command memory, and the stream copied once

What 0.16's timing showed in 0 A.D.'s battle (riscos-mesa's runs, 16:21
and 16:25): a submit took about 1.15 ms in the driver, and over half of
it, about 670 us, was waiting for room in the command memory. Mesa's
streams there are about 52 KB. Linux's allocator gives each stream a
power-of-two run, so each took 64 KB, and Linux's 256 KB, with the ring
in it, held 3 at a time. The rest was the CPU: the check 222 us, the
copy in 141, the copy out 79, the addresses 35.

- **Command memory up to 2 MB:** 2 MB if RISC OS has a run of free pages
  that long, else 1 MB, else 256 KB as before (which may take pages in
  use, as the page table may). 2 MB holds 31 of Mesa's 64 KB runs at a
  time. A 128 KB stream (the largest a submit may give) now fits, where
  with 256 KB it could only time out, as on Linux. `*EtnaRender` gives
  the size on the "Command memory" line.
- **The stream is checked where the program has it,** then copied once
  to the command memory, and its addresses filled in there. Linux copies
  it into the kernel first so that the program can't change it after
  the check; a RISC OS program can write any memory, the command memory
  included, so that copy protected nothing. "copy in" is now only the
  time between two looks at the clock.
- Kit 16: as kit 15, for 0.17.
- **On the ARMX6** (kit 16, 19:38-19:47): Check 22, Speed 22, Extras 23,
  Extras in a TaskWindow 24 (the first hardware run of the sleeping
  waits there), Present 72, Split 47, HangTest 14: all passed. Command
  memory 2048 KB, from free pages. A 32 KB, 30-BO, 314-address submit
  costs the driver 186 us (240 in 0.16): copy in 1 (51), check 116,
  addresses 22, copy out 37.
- The emulator's OS_Memory 12 no longer moves its recommendation for a
  search from an address up (0.17 searches for 2 MB and 1 MB runs of
  free pages before 256 KB).

## 0.16 (14 December 2026) - where a submit's time goes

riscos-mesa, measuring 0 A.D. on the ARMX6, found 17 submits a frame
costing 1.1-1.5 ms each (15-20 ms a frame of the A9's time) and asked
where that goes.

- **Each step of a SUBMIT is timed,** by the HAL's counter
  (HAL_CounterRead, entry 21, found with OS_Hardware 1 and called
  directly; its period and rate, entries 20 and 19, must agree or there
  is no fine clock and nothing is timed). The steps: looking at the GPU
  and taking a job (or, in a submit that had to wait for command memory,
  that wait), finding the BOs, copying the stream in, checking it
  (Linux's validator), filling in its addresses, copying it to where the
  GPU reads it, and queueing it. Totals in microseconds, with the bytes,
  BOs and addresses, are statistics words 90-102 and two new lines of
  `*EtnaRender` ("Submits timed", "us each": the averages). A refused
  submit isn't counted.
- The module now has its own `__aeabi_idiv0` and `__aeabi_ldiv0`
  (libgcc's call raise(), which a module hasn't): the averages divide.
- `*Help EtnaRender` describes `sleep` and `memory` (0.15 added them
  without saying).
- Kit 15: Speed adds "Submit cost": a 32 KB stream like a frame's share
  of Mesa's draws (30 BOs, 314 addresses), S1 one at a time, S2 back to
  back (the driver waits for room), S3 the same size with nothing to fill
  in, with the driver's time for each step.
- **On the ARMX6** (kit 15, 16:08-16:15): Check 22, Speed 22, Extras 23,
  Present 72, all passed. A 32 KB, 30-BO, 314-address submit costs the
  driver 240 us: taking a job 2, BOs 6, copy in 51, check 118, addresses
  20, copy out 40, queue 3; about 30 us more as the program sees it.
  Back to back, these streams never waited for room (the GPU runs them
  quickly; a real frame's draws are another matter).

## 0.15 (14 December 2026) - what V3DRender has that is worth having here

The owner, comparing EtnaRender with V3DRender: "Do what's worth
bringing over". Four things, each after V3DRender's design (and
VC4Render's port of the first two), on etnaviv's terms.

- **Waits that let other programs run (V3DRender 0.52-0.58).** A
  program's GEM_WAIT, WAIT_FENCE and CPU_PREP that has to wait makes
  OS_UpCall 6 with a poll word of its own (32 a file), marked as a
  RISC3D driver's GPU wait the way V3DRender marks it (r2 "V3DR", r3 1
  if a claim ends the request), so a TaskWindow, UnixLib's threads and
  MWC can use the time. The word is set when any job finishes (from the
  interrupt, with OS_SetCallBack), when the wait's deadline passes (the
  ticker, every 5 cs) and when the file closes. Not claimed: the wait
  goes on as before. Claimed with the "sleep" setting on: the request
  ends with EINTR and libdrm asks again (riscos-mesa 27test11 on);
  off (the default): the wait carries on. A wait made inside its own
  file's UpCall ends at once with EINTR. The driver's own waits (the
  present's slots, closing) never sleep.
- **Memory kept and claimed ahead (V3DRender 0.25-0.51).** A freed
  buffer's pages stay claimed from RISC OS and mapped where they are,
  and a new buffer goes where kept pages of its kind are: no RISC OS
  call. Kept: the "keep" setting between programs; for each running
  program, what it has freed below its own peak (to a quarter of the
  area); and what RESERVE asks for. More is claimed ahead ("ahead"), a
  megabyte at a time from a callback the ticker asks for, while no
  program has called for 5 cs, once a program has used the GPU. A
  failed claim gives the kept pages back and tries once more.
  RESERVE: V3DRender's 'R' 5 and RISC3D_Reserve (driver reason 10):
  bytes, NOW, KEEP_ONLY; ready_kb back.
- **Settings (RISC3D reason 8, flags bit 7).** keep (MB), ahead (MB),
  sleep (0/1), with V3DRender's defaults by RAM (more than 1.5 GB: 32
  and 32; else 16 and 8). `*EtnaRender sleep on|off`, `*EtnaRender
  memory [<keep> [<ahead>]]`. The provisional error block is full: the
  settings' two errors share &81D38E.
- **Published fences (V3DRender 0.59).** 'R' 6 DRM_IOCTL_RISCOS_FENCES,
  V3DRender's structure: an area "EtnaRender fences" every task can
  read (user read-only), with the last finished job (etnaviv's fence)
  and, for each file that asks, its BOs' { last_seq, last_write_seq } by
  handle, written before SUBMIT returns and zeroed at the close. No sync
  objects (etnaviv has none). A cached BO still needs its CPU_PREP.
- **Imports (Linux's GEM_USERPTR; RISC3D_Import, driver reason 11).**
  Linux's etnaviv supports userptr on every Vivante core, the GC2000's
  MMU version 1 included (checked in etnaviv_gem.c), so the hardware
  can. The program's page-aligned memory gets GPU addresses (a run of
  the area's pages, never claimed) and the GPU's MMU points them at its
  physical pages; GEM_INFO gives the program's own address. Cached
  unless the program says not (import flag 1): cleaned at the import,
  then CPU_PREP and CPU_FINI as for a cached BO; flags 2 and 4 (no CPU
  writes, no CPU reads) skip that work. RISC OS has no pinning, so, as
  V3DRender 0.23 and 0.60: Service_PagesUnsafe(64) holds jobs and waits
  for the GPU's when an import's page is in the list, and
  Service_PagesSafe(64) moves the MMU's entries; a close waits up to
  2 s for the GPU's last use.
- RISC3D flags now &1E9. *EtnaRender: "Memory kept", "Imports",
  "Waits". Stats appended (13 words). The ticker runs every 5 cs while
  the GPU is set up (it was once a second, only while counting). The
  interrupt now makes OS_SetCallBack, which its veneer allows.
- Kit 14: `Extras` (EtnaCheck extras, or extras-sleep): a wait's UpCall,
  64 buffers made twice (the second from kept pages), RESERVE NOW,
  fences read in user mode, an import cleared by the GPU. The kit's
  requests are asked again after EINTR, as libdrm's.
- Host tests: the pool, RESERVE, sleeping waits (claimed, EINTR,
  nested, deadlines, close), fences, imports (refusals, the GPU writing
  through, a page moved under a held job, the close that waits). The
  emulator: settings, reserve, a claimed UpCall, claiming ahead from the
  callback, fences, USERPTR and the page-move services.

## 0.14 (14 December 2026) - presents that don't wait; split frames straight to the screen

riscos-mesa (`2026-12-14-mesa-etnarender-lock-present-asks.md`): ReelEGL's
scaled 1280 x 720 picture through 0.12's present runs at 20 pictures a
second. Its window isn't on the 16 x 4 grid, so the CPU copies about
5,000 edge pixels a present, and 0.12 waited for the whole GPU job (about
25 ms) before copying them: every present was synchronous, and 29test17's
"no wait after the present" couldn't take effect.

- **Ask 1 done: the edges without holding the request.** The present's
  job now also has the RS copy the 16 x 4 (split: 16 x 8) blocks round
  each ragged edge, and all of a rectangle out of step, into a staging
  BO of the driver's (four slots, cached where the platform offers it).
  When the job ends, the CPU cleans and invalidates that BO and copies
  the pieces on to the screen: from the GPU's interrupt (no SWI: the
  range ARMop directly, plat_cache_clean_inval_irq), from the service
  routine's look, or from a reset. The request returns once the job is
  queued. With all four slots waiting the request waits for the oldest
  one's job (so a program is held back by at most four presents, its
  edges still staged). Over 96 pieces or 65,536 pixels of blocks: as
  before. EtnaRender_Debug 4 flag 128 (PRESENT_DBG_SYNC) keeps 0.12's
  way. A present that has to copy from the source itself first waits
  for any earlier present's edges still to come, so they land in order.
  Service_PreModeChange drops edges still to come; so does the module's
  end. Stats appended: present_deferred, present_deferred_dropped,
  present_split_direct. *EtnaRender: "split, to the screen:" and "edges
  when GPU done:".
- **Ask 2 done: a split source straight to the screen.** A split 4 x 4
  source at 32 bpp (flags 0x500, layout 7) is resolved from 16 x 8
  places in the source by the RS, both halves from the same offset
  (src_off, cpu_tiled 2). The layout was found on the ARMX6 by kit 13's
  probe (8 x 4 blocks shared like a chessboard between the halves; in
  each half an 8-row band takes stride x 4 bytes; each 16 pixels across
  take four tiles, the band's top block then its bottom one): every
  pixel of a 64 x 32 and a 256 x 128 surface the RS wrote, and 30 parts
  read back by the RS, dual and single pipe. 16 bpp split and
  supertiled sources still go through the staging buffer; flag 64 sends
  split there too.
- 0.13 was this without the wait for the oldest slot (a request finding
  all four waiting fell back to 0.12's way: 20 of P5c's 100). It ran
  kit 13 on the ARMX6 once (Check 22/22, Present 67/72: the two split
  cases that failed were under the kit's own output window, which
  redraws over them) and was not delivered.
- Kit 13: `Split` (the probe); Present P4 adds split sources in step,
  ragged and out of step (placed clear of the kit's own output window,
  which on the ARMX6 covers x 640-1280, y 318-858), and P5c times 100
  ragged 640 x 480 presents with the edges staged and with the request
  waiting. On the ARMX6 with 0.14: Check 22/22, Present 72/72 (P5c:
  52 cs against 89, all 100 staged), Split 47/47 (with 0.13 loaded: the probe doesn't use the present).
- The host model's split layout is now the one found (it was the
  model's own guess), and it writes split surfaces as the kit makes
  them; tests for both ways of every present, running out of slots,
  and the edges copied from the emulator's interrupt.

## Documents (13 December 2026, after 0.12)

- README: the status now (0.12, runs on the ARMX6 with riscos-mesa's
  etnaviv; what each version since the first runs brought), what is
  in 0.12, the test kit, the test counts.
- docs/UNPROVEN.md: what the ARMX6 settled (cached buffers, the PL310
  barriers, the tiled resolve, the counters, the temperature) and what
  is still open.
- docs/INTERFACE.md: tiled sources straight to the screen, `*EtnaRender
  cache`, Debug 4 flag 64, reason 9 as RISC3D 0.16 has it, memory
  ordering.
- docs/handoff-risc3d-counters.md removed (sent to RISC3D on 13 Dec).

## 0.12 (13 December 2026) - a tiled frame straight to the screen

riscos-mesa (`2026-12-13-mesa-etnarender-present-speed-asks.md`): with
29test10 the present is taken and copied by the GPU, but a window frame
makes four full-frame GPU passes after drawing (Mesa's in-step copy, its
TS resolve, EtnaRender's resolve into its staging buffer, EtnaRender's
copy to the screen): 33.8-36.3 fps against about 48 plotted.

- **Ask 2 done:** a 4 x 4 tiled source (not supertiled, not split) is no
  longer resolved into the staging buffer first: each in-step rectangle
  is one RS resolve from the tiles straight to the screen (the RS takes
  a tiled source at any 16 x 4 place), and the CPU reads the ragged
  edges from the tiles (src_off). One full-frame pass fewer. Supertiled
  and split sources still go through the staging buffer.
  EtnaRender_Debug 4 flag 64 (PRESENT_DBG_STAGING) keeps the old way.
  *EtnaRender: "tiled, to the screen:"; stat present_direct (appended).
- `*EtnaRender cache 0` clamps the kernel's threshold as at load (it said
  4 GB on the ARMX6: range cleaning for everything).
- Kit 12: P4 adds patterned sources (each pixel's colour says where it
  is), tiled in step, tiled with ragged edges, linear with ragged edges,
  checked pixel by pixel; P5b times 100 tiled 640 x 480 presents
  straight to the screen and through the staging buffer (riscos-mesa's
  ask 3: where a present's GPU time goes).
- Asks 1 and 4 (a GPU copy at any offset, and scaling) need the 3D
  engine (a shader and its state from the driver) or the i.MX6's GC320
  2D core: not in this version.

- On the ARMX6 (kit 12, 13 Dec): Present 53/53 (the patterned tiled
  and linear copies right pixel by pixel). P5b: a 640 x 480 tiled
  present **2.6-2.7 ms straight to the screen, 5.2-5.3 ms through the
  staging buffer**. (The first kit 12 run put the linear patterned test
  under the kit's own output window, which redrew over it: moved to
  (69, 571).)

## 0.11 (13 December 2026) - cheaper cached read-back

Owner, with riscos-mesa's 29test7 (which reads back through cached
buffers): ClassiCube 23 fps, YSFlight 8-9. *EtnaRender over about 12 s
of ClassiCube: about 172 frames, each a CPU_PREP and a CPU_FINI on a
cached frame-sized BO, each a whole-cache clean (over the 1 MB
threshold): 344 cleans, 113 cs, about 3.3 ms each, 6.6 ms a frame; the
GPU 15% busy; no presents taken (EGL still plots: riscos-mesa's).

- **CPU_FINI after a read-only CPU_PREP cleans nothing** (stat
  cache_skips): the CPU wrote nothing, so no line is dirty, and the next
  CPU_PREP after a GPU write invalidates anyway. Linux invalidates here
  too (DMA_FROM_DEVICE); speculative fills it guards against are dropped
  by our next CPU_PREP. Halves the cost of EGL's read-back.
- `*EtnaRender cache [<KB>]`: from what size the whole cache is cleaned
  instead of the range (0: the kernel's threshold), to measure which is
  cheaper for a frame on the ARMX6.
- BO field cpu_prep_op (Linux's last_cpu_prep_op).

- On the ARMX6 (13 Dec, 29test7): egltest window 38.8 fps with
  whole-cache cleaning (2.35 ms a clean), 29.7 with range cleaning
  (`cache 8192`: 1.8 ms a clean, but the frame slower; PackMan was
  installing TORCS at the time, so noisy): the default stays the
  kernel's threshold. FINI skips: 607 of 607. 29test7's white fix
  confirmed (ES 1.1 pixmap colours red/blue/cyan). EGL still plots
  every frame (2 probes, no presents, no reason in V3DM$Trace).

## 0.10 (13 December 2026) - barriers that drain the PL310

Owner: ClassiCube "stalling every now and then" on the ARMX6, "look online
for this issue and fix". The stalls were GPU hangs, each found and reset
after about a second: 47 in 25,068 jobs with !MesaLibs 29test3, 21 in
3,243 with 28 (so not the libraries), none of them in 0.09's cached-buffer
code (0 cache operations). The hang records: the front end waiting on the
pixel engine (FE<-PE stall) or at an RS kick inside the job, with the
idle register saying everything but the FE was idle - a stream or token
the GPU never saw.

- **The cause found:** the i.MX6's Cortex-A9 has an outer PL310 L2,
  whose store buffer holds, and may reorder, writes to Normal
  non-cacheable memory: the ring, the job streams copied into the
  command memory, the MMU page table and Mesa's write-combined buffers.
  A DSB doesn't drain it. Linux's mb()/wmb() on such a system are dsb +
  outer_sync (the PL310's Cache Sync), and every writel() starts with
  one (Will Deacon, linux-arm-kernel 2018: "the venerable PL310 will
  re-order stores to Normal memory inside its store-buffer"; RISC OS's
  PRM: on Cortex-A9 "the memory barrier ARMops must be used rather than
  a direct ARMv7 sync instruction"). EtnaRender used the bare `dsb sy`
  everywhere, and nothing before its register writes, so the GPU could
  run a WAIT->LINK replacement or a stream before all of it was in
  memory.
- **plat_barrier** is now the kernel's DSB_ReadWrite ARMop (OS_MMUControl
  2, index 6), found at load; `dsb sy` only without OS_MMUControl 2.
- **etna_wr** (every GPU register write) does the barrier first, as
  Linux's writel.
- The ARMops are now looked up at load (step 1), not at the first open.
  *EtnaRender: "Barriers:" line.
- Log lines and build.sh's version checks take a two-digit minor
  version (0.10).
- Emulator: DSB_ReadWrite ARMop stub; a submit's barriers go through
  it; without ARMops the instruction (and *EtnaRender says so).

- On the ARMX6 (kit 10, 13 Dec): Check 22/0. ClassiCube on 0.10: 5,649
  jobs, **0 hangs** (0.09: 165 in 30,905 with !MesaLibs 28, 47 in
  25,068 with 29test3). Owner: "seems to be running fine now".

## 0.09 (13 December 2026) - cached buffers; kit 9's speed test

Owner: "look at improving performance". On the ARMX6, windowed programs
on !MesaLibs 28/29test3 spend about 17 ms a frame on the ARM reading the
640 x 480 picture back from a write-combined (uncached) buffer and
plotting it, with the GPU 10-16% busy and the driver's own work small
(V3DM$Stats: GEM_SUBMIT about 27 us; the waits are GPU time). Two ways
out: the GPU present (0.07; EGL doesn't take it yet) and reading back
from a cached buffer.

- **ETNA_BO_CACHED honoured** (it was mapped write-combined, as WC):
  the pages are mapped cacheable; GEM_CPU_PREP cleans and invalidates
  the BO once the GPU is done, when a job may have written it since the
  CPU last looked (Linux's dma_sync_sgtable_for_cpu); GEM_CPU_FINI
  cleans and invalidates (dma_sync_sgtable_for_device); a new BO's
  zeros are cleaned to memory, and a BO's pages before they go. With
  the kernel's ARMops (OS_MMUControl 2: 21 Cache_CleanInvalidateRange,
  above 3 Cache_RangeThreshold 0 Cache_CleanInvalidateAll), which cover
  the i.MX6's outer PL310 L2; without them (or with the new NoCached
  option) ETNA_BO_CACHED is write-combined as before. *EtnaRender:
  "Cached buffers:" line. Stats: cache_preps, cache_finis (appended).
  Mesa 26.x's etnaviv doesn't ask for ETNA_BO_CACHED itself: it is for
  riscos-mesa's read-back (handoff).
- Kit 9: `Speed` (EtnaCheck speed): MB/s for the ARM writing, reading
  and copying 4 MB in its own memory, a WC buffer and a cached one, with
  and without CPU_PREP/FINI round each; a cached picture written by the
  CPU, half cleared by the GPU, checked from the CPU (the caches kept
  right); the cost of a job submitted and waited for, and of a submit.
- Host model: cached pages recorded; a clean outside whole cached pages
  of the area is an error; test_cached (sim). The speed test runs on the
  model (no figures: its clock stands still).

- On the ARMX6 (kit 9, 13 Dec): Check 22/0, Speed 18/0. The ARM reads
  a write-combined buffer at **38 MB/s** (copies out at 140), a cached
  one at **228 MB/s** (copies out at 280; 209 and 240 with CPU_PREP and
  CPU_FINI round each); its own memory 220 read, 260 copy. The cached
  picture check passed (so the ARMops clean the PL310 too). A job
  submitted and waited for: 31 us; a submit: 8 us. "Cached buffers:
  offered"; a 4 MB buffer goes over the 1 MB threshold: the whole cache
  (about 1.7 ms).

## 0.08 (13 December 2026) - the GPU's performance counters, for !RISC3DStats

- **RISC3D reason 7** (`RISC3D_Counters`, &5AF88; registered with flags
  bit 6, so &169 with the present): list (r1 = 0: r2 an event -> r0
  name, r1 description; error &81D38C past the last), select (r1 = 1:
  r2 -> r3 event numbers, up to 32, 0 stops; error &81D38D; one
  selection for everyone, the last wins; it stops when the selecting
  task ends, Service_WimpCloseDown r0 = 0), read (r1 = 2: the 400-byte
  `struct r3d_counters`, V3DRender 0.45's layout). Other r1: &81D38E.
- **47 events**: Linux's for the Vivante 3D core (etnaviv_perfmon.c,
  doms_3d: HI, PE, SH, PA, SE, RA, TX, MC), named `DOMAIN-SIGNAL` as
  Linux names them (`HI-TOTAL_CYCLES`, `PE-PIXEL_COUNT_DRAWN_BY_COLOR_PIPE`)
  and read as Linux reads each: a domain's profile-configuration field
  chooses the counter, per-pipe counters are summed over the GC2000's
  two pixel pipes with pipe 0 chosen again after, and on the GC2000 the
  total cycles come from the memory controller's cycle counter.
  Descriptions give Mesa's name (`hi-total-cycles`). core/etna_pctr_names.h
  is made by tools/mkpctr.py from Linux's and Mesa's files.
- The counters are free running; totals are 64-bit, from the 32-bit
  differences since the last look. Looks come with every request and
  wait, and once a second while a selection counts (an OS_CallEvery
  ticker), so the core clock's count (round in about 7 s) can't wrap
  unseen. Per-pipe counters are read only when no job is on the GPU.
  Module clock gating is off while a selection counts, on again when
  it stops. A reset keeps what was counted and counts on from there.
  The hang check's own use of the profile register now has interrupts
  off, as the ticker's look writes it too.
- `*EtnaRender counters <event> ...` (numbers or names, up to 32),
  `*EtnaRender counters` (the totals), `... list` (the 47 events),
  `... off`; *EtnaRender shows whether they count. The command takes
  up to 33 words now.
- **Reason 6 fills more**: presents (`R3D_STATS_PRESENTS`: frames the
  GPU copied, part or whole; new `stats.present_frames_gpu`, where 0.06
  had padding), the chip's temperature (`R3D_STATS_TEMPERATURE`: anatop
  TEMPMON with the OCOTP_ANA1 calibration, as Linux's imx_thermal.c;
  the first look starts the sensor measuring once a second if it isn't,
  later looks read it; nothing waits) and the ARM's clock
  (`R3D_STATS_ARM_CLOCK`: PLL1 or the step clock, divided by CACRR, as
  Linux's clk-imx6q.c). The blocks (and the fuses, &021BC000) are
  mapped at the first look (riscos/imx6_sensors.c).
- Tests: the host model's counters run free, are chosen through the
  configuration fields and the pixel pipe, read 0 with clock gating on,
  count an error if a pipe is chosen while a job runs, and reset with
  the core (sim: 914 checks); the emulator models them, the ticker, the
  sensor and the clocks (95,166 checks). Kit: Check counts six events
  through EtnaCheck and adds the totals to Results.

- Kit 8's labels: EtnaCheck's banner said "kit 6" and Check's comment
  "(0.07)"; build.sh now fails if the banner's kit isn't the ReadMe's or
  an Obey comment names an older version.
- On the ARMX6 (kit 8, 13 Dec): Check 22/0, HangTest 14/0, Present 35/0
  (200 presents of 640 x 480 in 65 cs, 307 a second); RISC3D_Counters
  through RISC3D: HI-TOTAL_CYCLES 532.8 million in about 1 s at 528 MHz;
  RISC3D_Statistics flags &DF, 38.5 C, ARM 1020 MHz.

## 0.07 (13 December 2026) - the present works on the ARMX6

- **The present's stall** (the fix): 0.06's job began, as Mesa's
  resolves do, with a semaphore and stall from the rasteriser to the
  pixel engine, but sent that stall as the front end's STALL command.
  Mesa's `etna_stall` sends the STALL command only when the front end
  is what waits, and the `VIVS_GL_STALL_TOKEN` state otherwise; the
  front end, given a STALL from the RA, waits for a token that never
  comes to it. On the ARMX6 every present hung there before its RS copy
  started (kit 6: P2-P4 wrote nothing, their fences let go only by the
  reset; P5 151 timeouts). Now Mesa's form. On the ARMX6 (kit 7):
  Present 35 passed, 0 failed; the 200 presents of 640 x 480 in 67 cs,
  298 a second, 366 MB/s, no timeouts.
- What was ruled out on the way: the screen's physical address (it
  really is &10000000, the start of RAM), the screen's mapping through
  the GPU's MMU at &F0000000, and the RS programming (the same form as
  Mesa's two-pipe `etna_submit_rs_state`).
- `EtnaRender_Debug` 4 (r1 = flags, the old flags back in r1): ways of
  doing a present, for testing on hardware: 1 the RS writes a BO the
  screen's size and the CPU copies it to the screen; 2 the screen
  through the linear window, not the MMU; 4 no dual-pipe split; 8 pipe
  1's addresses not loaded (Mesa's way for unsplit surfaces); 16 no
  flush, stall and TS_MEM_CONFIG first; 32 no stall at the end. 0 (the
  default) is the present as it should be.
- The host model's front end now hangs (and counts an error) on a
  STALL command whose token isn't from the FE, as the GC2000 does; with
  0.06's stall put back, the host test fails 52 checks and the kit's
  present test fails P2-P5.
- Kit 7: P5 makes its area green by the CPU first, and tells a pixel
  the GPU didn't write (still green) from one a window under the area
  painted over afterwards (on the ARMX6, RISC3D's window repainted
  1536 pixels of the area during kit 6's and kit 7's runs); only the
  first fail the test.

## 0.06 (13 December 2026) - a present by the GPU

- **`DRM_IOCTL_RISCOS_PRESENT`** (`'R'` 4): V3DRender's request, the
  same number, structure and flag bits, so riscos-mesa's EGL can show a
  frame without reading it back. The GC2000's resolve engine copies the
  frame from the program's BO to the screen, in a job on the program's
  file after its drawing. The engine copies only whole 16 x 4 blocks on
  aligned addresses (as Mesa uses it), so the GPU copies the blocks of
  each rectangle that is in step with the screen (`dst_x - src_x` a
  multiple of 16, `dst_y - src_y` of 4) and the CPU the edges and any
  rectangle out of step, after the GPU. Tiled, supertiled and split
  sources are resolved whole into a staging buffer first. 32 bpp
  screens without alpha (R/B swapped by the engine) and 5:6:5 TRGB
  screens from RGB565 go by the GPU; other screens by the CPU,
  converting. The screen is read from the VDU variables on each call
  and mapped for the GPU at &F0000000 when it moves; a cached screen
  gives `-EBUSY`. `out_sync` with `_IOC_READ`: the etnaviv fence. See
  docs/INTERFACE.md.
- The 'R' definitions are in `include/drm/drm_riscos.h`, apart from
  drm.h, to be swapped for RISC3D's GPU-agnostic header. The source
  layout bits (0x100 tiled 4x4, 0x200 supertiled 64x64, 0x400 split
  between two pipes) are proposed for it, not yet agreed.
- **RISC3D's proposed present** (its 0.16): driver reason 9 with
  `struct r3d_present` (include/risc3d/r3d_present.h, a stand-in),
  registered with flags bit 8; the fence in r1 and (proposed) at offset
  60. Reasons 10 and 11 answer `-ENOTTY`. Both routes are thin
  translations into `etna_present`, which has no request's structure.
- `etna_submit_kernel`: a stream the driver builds, queued as a file's
  job. Statistics appended (presents and their parts); `*EtnaRender`
  shows them.
- Tests: the host model's resolve engine copies (raster, 4x4 tiles as
  Mesa's layout, supertiled and split in the model's own layouts, one
  or two pipes, R/B swap) and refuses what Mesa never asks of it; the
  host test presents to a model screen and checks every pixel against
  its own reading of the formats (820 checks). The emulator models the
  screen (VDU variables, dynamic area 2, OS_Memory 65) and the engine's
  copy, and presents end to end through the module.

## 0.05 (13 December 2026) - from the first run on hardware

**Kit 4 ran on an R-Comp ARMX6** (i.MX6 Quad, DIGPROG &00630005, RISC OS
5.31 of 21 Jul 2024), 13 December 2026, EtnaRender 0.04 loaded with
`Force`. All 22 of Check's tests passed: the GC2000 revision 5108 found
and identified; buffers; the first job, its interrupt (device 41) and
200 more; a 128 x 128 clear by both pixel pipes right in every pixel
with the guard pages untouched; twenty 1920 x 1088 clears at 76 a
second (615 MB/s); a LINK from a program refused; 0 timeouts, resets,
MMU faults or bus errors. The clock sources were set as Linux's (the
HAL had left the chip's reset ones); the power domain was found in use
and left alone. What it found:

- **The ARMX6 has no machine name.** OS_ReadSysInfo 9,7 answers 0 on
  R-Comp's ROM, so 0.04 refused it without `Force`. Now a machine with
  no name is taken if the IMXVideo module (R-Comp's i.MX6 video
  driver) is loaded: OS_Module 18, before any hardware is touched, the
  processor check before it and DIGPROG after it as before. The log
  says how the machine was recognised.
- **The search for free pages never found any.** RAM on the ARMX6 starts
  at &10000000, OS_Memory 12 first offers a run low down where nearly
  every page is in use, and 0.04 asked again from one page past each
  page in use: 64 tries moved it a few hundred KB, and the page table
  and command memory both took pages in use ("0 runs of free pages
  (128 passed over), 2 that took pages in use"). A free page was there
  for the asking at &20000000. Now each try skips further past the page
  in use than the last (64 KB, doubling to 64 MB), and a free run found
  is where the next claim's search starts (as V3DRender 0.51).
- **A lone STALL doesn't hang a GC2000.** HangTest's stream went
  straight through (no timeout, no reset: 12 passed, 1 failed).
  EtnaRender_Debug 3 (the kit's, not a request a program can make)
  makes a file's next job a LINK to itself, so the front end goes round
  for ever; HangTest uses it, and says so if an older module doesn't
  have it.
- The ARMX6 had SharedUnixLibrary 1.12 and no ARMEABISupport: EtnaCheck
  needs 1.16 and 1.08, which were put in its !System for the run. The
  ReadMe says so.

Kit 5. Tests: the emulator now models RAM that doesn't start at 0 and
the ARMX6's busy low memory; the build runs the hang test against an
older module both ways.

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
