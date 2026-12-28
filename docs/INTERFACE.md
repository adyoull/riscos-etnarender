# EtnaRender's interface

For RISC3D and for the libdrm layer under Mesa's etnaviv driver
(riscos-mesa). Programs don't call EtnaRender: they use Mesa, which
finds the driver through RISC3D.

## Through RISC3D

EtnaRender registers with RISC3D_Register (&5AF81, found by name): r4 =
&7E9 (bit 0 a DRM device, bit 3 hardware text, bit 5 statistics, (0.08)
bit 6 counters, (0.15) bit 7 settings, (0.06) bit 8 the present, (0.23)
bit 9 reasons 12-14, (0.25) bit 10 reason 15), r5 =
its ioctl SWI (EtnaRender_Ioctl, &5B043), r6 -> "etnaviv".
RISC3D_Info gives those back; RISC3D_Open gives an EtnaRender file in
r1; RISC3D_Close closes it. It registers again when a RISC3D arrives
(Service_ModulePostInit). The driver's entry answers:

| Reason | |
|---|---|
| 0 open, 1 close | a file |
| 2 sync | an error: there is no command stream |
| 3 describe | 0: on a GPU |
| 4 hardware | `GPU`, `Clock`, `GPU memory`, `Interrupt` lines (the last says if the interrupt isn't arriving) |
| 6 statistics | `struct r3d_stats` (RISC3D's `r3d_stats.h`): flags memory, clock, clients, resets, (0.08) presents, and the temperature and ARM clock when they can be read; one engine, "3D"; a client per open file with its task, jobs, GPU time and buffer memory. Times are an estimate to the centisecond. Nothing waits |
| 7 counters (0.08) | RISC3D_Counters: see below |
| 5 desktop 2D | not offered |
| 12 wait (0.23, RISC3D 0.17, flags bit 9) | RISC3D_Wait: r1 file, r2 fence (a present's, at offset 60, or any of the file's), r3 timeout in cs (0 polls, -1 for ever) -> r0 0, -110 (ETIMEDOUT), -4 (EINTR: Escape only) or -errno. The program's own wait (OS_UpCall 6); the wait's own EINTR is asked again inside. A reset ends it. (0.24) A fence whose job the reset ended without running gives -5 (EIO: not done, and won't be); jobs the reset ran again give 0 when they end |
| 13 caps (0.23) | RISC3D_GPUCaps: r1 file (or 0), r2 -> buffer, r3 size -> r2 bytes filled (whole words, at most 40). EtnaRender: layouts &61 (&1E1 with two pixel pipes), formats &1F, present flags &38 (CPU_WROTE, FENCE, (0.25) IN_FENCE), align 16 x 4, src_rows 1, pitch align 1, page 4096, features &18C (FENCE + Wait; Import and Release; (0.25) bit 7 IN_FENCE, fences good from any file; bit 8 CPU_READ), max_rects 256 |
| 14 release (0.23) | RISC3D_Release: r1 file, r2 a handle from RISC3D_Import -> r0 0 or -errno; as GEM_CLOSE (the GPU's last use of the memory ends first, up to 2 s) |
| 15 CPU read (0.25, RISC3D 0.18, flags bit 10) | RISC3D_CPURead: r1 file, r2 address, r3 length -> r0 0 or -errno. The CPU is about to read bytes the GPU wrote (call it after a wait saw the fence pass): cleaned and invalidated by address in the caller's context (needn't be an import of this file), or the whole cache by the cost plan. Memory OS_ValidateAddress refuses: -14 (EFAULT); length 0: 0 |
 Files are closed when the Wimp task that opened them ends; a
command-line program must close its own (as with V3DRender).

## The performance counters (0.08)

Reason 7, as V3DRender 0.45 gives it (RISC3D's `r3d_stats.h`):

- r1 = 0, list: r2 = an event -> r0 -> its name, r1 -> its description
  (static). Error &82400C past the last (event 47), so a caller can count
  them.
- r1 = 1, select: r2 -> r3 words, event numbers (r3 at most 32; 0 stops).
  One selection for everyone: the last select wins. It stops when the
  selecting task ends (Service_WimpCloseDown, r0 = 0); a selection made
  by `*EtnaRender counters` (task 0) isn't stopped by any task's end.
  Error &82400D for an event past the last or more than 32.
- r1 = 2, read: r2 -> buffer, r3 = its size -> r3 = the size written: the
  400-byte `struct r3d_counters` (count, events[32], the selecting task
  at 132, now_ns at 136, values[32] as 64-bit totals since the select,
  at 144).

The events are Linux's for the 3D core (etnaviv_perfmon.c, doms_3d), in
Linux's order, named DOMAIN-SIGNAL; `*EtnaRender counters list` prints
them with their descriptions, which give Mesa's GALLIUM_HUD name too:

| | | | |
|---|---|---|---|
| 0 HI-TOTAL_READ_BYTES8 | 1 HI-TOTAL_WRITE_BYTES8 | 2 HI-TOTAL_CYCLES | 3 HI-IDLE_CYCLES |
| 4-6 HI-AXI_CYCLES_... (read request, write request, write data stalled) | 7-10 PE-PIXEL_COUNT_ KILLED_BY_COLOR_PIPE, KILLED_BY_DEPTH_PIPE, DRAWN_BY_COLOR_PIPE, DRAWN_BY_DEPTH_PIPE | 11 SH-SHADER_CYCLES | 12 SH-PS_INST_COUNTER |
| 13 SH-RENDERED_PIXEL_COUNTER | 14 SH-VS_INST_COUNTER | 15 SH-RENDERED_VERTICE_COUNTER | 16-19 SH- VTX_BRANCH, VTX_TEXLD, PXL_BRANCH, PXL_TEXLD _INST_COUNTER |
| 20-25 PA- INPUT_VTX, INPUT_PRIM, OUTPUT_PRIM, DEPTH_CLIPPED, TRIVIAL_REJECTED, CULLED (_COUNTER) | 26-27 SE-CULLED_TRIANGLE_COUNT, SE-CULLED_LINES_COUNT | 28-34 RA- VALID_PIXEL_COUNT, TOTAL_QUAD_COUNT, VALID_QUAD_COUNT_AFTER_EARLY_Z, TOTAL_PRIMITIVE_COUNT, PIPE_CACHE_MISS_COUNTER, PREFETCH_CACHE_MISS_COUNTER, CULLED_QUAD_COUNT | 35-43 TX- TOTAL_BILINEAR_REQUESTS, TOTAL_TRILINEAR_REQUESTS, TOTAL_DISCARDED_TEXTURE_REQUESTS, TOTAL_TEXTURE_REQUESTS, MEM_READ_COUNT, MEM_READ_IN_8B_COUNT, CACHE_MISS_COUNT, CACHE_HIT_TEXEL_COUNT, CACHE_MISS_TEXEL_COUNT |
| 44-46 MC- TOTAL_READ_REQ_8B_FROM_PIPELINE, TOTAL_READ_REQ_8B_FROM_IP, TOTAL_WRITE_REQ_8B_FROM_PIPELINE | | | |

Values are the hardware's own units: the BYTES8 and 8B events count
8-byte units (Mesa multiplies `hi-total-read-bytes` and
`tx-mem-read-bytes` by 8). On the GC2000 Linux reads HI-IDLE_CYCLES
from the host interface's total-cycles register, so it is a second
cycle count, not idle time; busy time is in reason 6.

How they are counted: the counters are free running, and a look adds
each one's 32-bit difference since the last into a 64-bit total. Looks
come with every request and every wait, and once a second while a
selection counts (OS_CallEvery), so no counter goes round 2^32 between
looks (the core clock's does in about 7 s). Per-pipe counters (pixel
pipe chosen in VIVS_HI_CLOCK_CONTROL; the PE events, the SH vertex and
branch/texture-load counts, three PA events, the HI byte counts) are
read only while no job is on the GPU (Linux: "to prevent GPU hang"), so
one is only lost if it goes round within one busy stretch. Module clock
gating is off while a selection counts (Linux turns it off around a
sampled job) and back on when it stops. A GPU reset loses what the
counters held: what was counted up to it is kept.

`*EtnaRender cache [<KB>]` (0.11) shows or sets from what size a cached
buffer's cleaning does the whole cache (default 1 MB; 0 puts that back).

`*EtnaRender cleancost` (0.24) measures again what a present's clean
costs (a range's start, a KB, the whole cache) and shows it; the
module measures it when it loads. `*EtnaRender` shows it as "clean
planned with".

`*EtnaRender hang on` (0.38) keeps the next job that hangs the GPU, whole:
the registers, its BOs' addresses and its stream (up to 128 KB).
`*EtnaRender hang save <file>` writes it and makes room for the next;
`hang off` gives the memory back. `tools/hangdump.py` decodes the file,
`tools/shaderdis.py` the shaders in it. BOs' contents aren't saved.

`*EtnaRender counters <event> ...` selects from the command line
(numbers or names, any case), `*EtnaRender counters` shows the totals,
`*EtnaRender counters list` the events, `*EtnaRender counters off`
stops them.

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
| `ETNAVIV_GEM_NEW` | As Linux. WC and UNCACHED: not cached, write-combined. (0.09) CACHED: mapped cached when the kernel's cache ARMops are there (else write-combined; the `NoCached` load option forces that) |
| `ETNAVIV_GEM_INFO` | `offset` is the buffer's address in the program: the layer's `mmap` returns it, `munmap` does nothing |
| `ETNAVIV_GEM_CPU_PREP` / `CPU_FINI` | Waits as Linux (write: every job using the buffer; read: jobs that write it; `NOSYNC`: EBUSY). (0.09) A cached BO: CPU_PREP cleans and invalidates it once the GPU is done, if a job may have written it since the CPU last looked; CPU_FINI cleans and invalidates it. WC BOs: no cache work |
| `ETNAVIV_GEM_SUBMIT` | As Linux, with relocations and Linux's stream check. Refused with EINVAL: softpin, `FENCE_FD_IN`/`OUT`, performance monitor requests. A buffer listed twice: EALREADY, as Linux |
| `ETNAVIV_WAIT_FENCE`, `ETNAVIV_GEM_WAIT` | As Linux |
| `ETNAVIV_GEM_USERPTR` | EOPNOTSUPP (not yet) |
| `ETNAVIV_PM_QUERY_DOM` / `SIG` | EINVAL: no domains, which ends Mesa's listing |
| `DRM_IOCTL_GEM_CLOSE` | As Linux |
| `DRM_IOCTL_GET_CAP` | 0 for everything: no PRIME, no sync objects |
| `DRM_IOCTL_RISCOS_PRESENT` (`'R'` 4) | (0.06) V3DRender's present: see below |

Not there at all (ENOTTY or EINVAL): PRIME, GEM_OPEN, GEM_FLINK, sync
objects.

A stream may be up to 128 KB less 8 bytes (Linux's own limit in
practice: the link back takes 8 bytes of the allocator's 128 KB run).

## Presenting a frame (0.06)

**`DRM_IOCTL_RISCOS_PRESENT`**: V3DRender's request, the same number,
structure and flag bits (`'R'`, nr 4, `_IOC(_IOC_WRITE, 'R', 0x04, 56)`;
the 48-byte form is also taken), so EGL's probe finds it. The
definitions are in `include/drm/drm_riscos.h`, which stands in for the
GPU-agnostic header RISC3D is to own. The GPU copies a program's
finished frame (a BO) to the screen: EGL's swap for a window on the
desktop.

```c
struct drm_riscos_present_rect { __s32 dst_x, dst_y, width, height, src_x, src_y; };
struct drm_riscos_present
{
  __u32 handle, format, flags;
  __u32 width, height;            /* the source's, pixels (1 to 8192) */
  __u32 uif_height_or_stride;     /* here: the source's stride, bytes a row */
  __u32 rect_count, pad;          /* pad: 0 (raster), or a tiled source's padded height */
  __u64 rects;                    /* rect_count rectangles, at most 256 */
  __u32 in_sync, out_sync;        /* in_sync: 0. out_sync: see "Order" */
  __u32 scaled_width, scaled_height;  /* (SCALE: not offered; ignored) */
};
/* V3DRender's: SRC_UIF 1, VSYNC 2, SRC_UIF_XOR 4, SCALE 8, LINEAR 16 */
/* Source layouts: PROPOSED FOR RISC3D'S SHARED drm_riscos.h, NOT YET AGREED */
#define DRM_RISCOS_PRESENT_SRC_TILED_4X4        0x100u
#define DRM_RISCOS_PRESENT_SRC_SUPERTILED_64X64 0x200u
#define DRM_RISCOS_PRESENT_SRC_MULTI_PIPE       0x400u  /* with one of the two above */
#define DRM_RISCOS_PRESENT_CLEAN_SRC            0x800u  /* (0.23) see below */
```

- **`CLEAN_SRC` (0.23, asked by Strada):** for a source the CPU caches
  and writes (a cached import, or a cached BO), the bytes the
  rectangles read are cleaned out of the CPU's caches just before the
  copy, in the caller's context. (0.24) Planned by cost: each
  rectangle (clipped) row by row or as one span from its first byte to
  its last, whichever costs less, all after one 764369 DSB; or the
  whole cache once if that costs less than the plan. The costs (a
  range's start, a KB, the whole cache) are measured when the module
  loads (`*EtnaRender cleancost` measures again and shows them;
  defaults without the HAL's fine clock). 0.23 went row by row (a span
  at half the stride), a DSB each, and the whole cache from 1 MB. Tiled sources: the whole buffer. Nothing for a write-combined
  BO. It replaces a GEM_CPU_FINI of the whole buffer before each present.
  0.22 and earlier refuse the flag with `-EINVAL`: try it, and fall back
  to CPU_PREP/CPU_FINI. `*EtnaRender`'s "sources cleaned" line counts it.

- **Source formats:** `ABGR8888`/`XBGR8888` (bytes R, G, B, A),
  `ARGB8888`/`XRGB8888` (bytes B, G, R, A), `RGB565` (R in the top bits).
- **Source layouts** (Mesa etnaviv's, as its resource gives them):
  - none of the layout flags: raster. `uif_height_or_stride` = bytes a
    row (at least `width` x bytes a pixel); `pad` 0. The frame must lie
    inside the BO.
  - `SRC_TILED_4X4` (Mesa's `ETNA_LAYOUT_TILED`),
    `SRC_SUPERTILED_64X64` (`ETNA_LAYOUT_SUPER_TILED`), either with
    `SRC_MULTI_PIPE` (`ETNA_LAYOUT_MULTI_TILED`,
    `ETNA_LAYOUT_MULTI_SUPERTILED`). `uif_height_or_stride` = Mesa's
    level stride (padded width x bytes a pixel, at most 65535), `pad` =
    Mesa's padded height. The padding must be Mesa's for the GC2000:
    width a multiple of 16 (tiled) or 64 (supertiled); height of 4 or
    64, twice that when split. Otherwise `-EINVAL`.
  - A layout of another GPU's (`SRC_UIF`, `SRC_UIF_XOR`): `-EINVAL`.
  - The source must be resolved of its tile status (fast clear) first:
    no TS is used. Mesa's `flush_resource` on a shared resource does this.
- **Rectangles:** in screen pixels from the top left, each with the
  source pixel it starts from, each clipped to the screen and to the
  source. A negative width or height: `-EINVAL`; 0: nothing.
- **Who copies what.** The GC2000's resolve engine (RS) copies only in
  blocks of 16 x 4 pixels, on 16-pixel, 4-row boundaries of both
  source and screen. So per rectangle:
  - the GPU copies the whole 16 x 4 blocks of the source inside it,
    when the rectangle is *in step*: `dst_x - src_x` a multiple of 16
    and `dst_y - src_y` a multiple of 4;
  - the rest (its ragged edges; all of a rectangle out of step) is
    copied by the CPU. (0.13) The same job's RS copies the blocks round
    those pixels into a staging BO of the driver's (one of four slots,
    linear, in the screen's format), and the CPU copies them on to the
    screen when the job has ended: from the GPU's interrupt, or wherever
    the driver next finds the job done. The request doesn't wait for it.
    When all four slots are waiting (a program presenting faster than
    the GPU copies), the request waits for the oldest one's job first.
    More than 96 pieces, or more than 65,536 pixels of blocks, in one
    present: as before 0.13 (the request waits for the job, then the CPU
    copies from the source). EtnaRender_Debug 4 flag 128
    (PRESENT_DBG_SYNC) always does that.
  - So EGL gets an all-GPU present by putting its frame on the screen
    in step and in whole blocks. A window at any position is still
    right; from 0.13 its present still doesn't hold the program up.
- **Tiled sources.** (0.12) A 4x4 tiled source (flags 0x100 alone;
  layout 5) is resolved by the RS straight from the tiles to the screen,
  each in-step rectangle in one pass. (0.13) So is a split 4x4 source at
  32 bpp (flags 0x500; layout 7), from 16 x 8 places (the rows a
  multiple of 8 in the source): both halves are read from the same
  offset. Kit 13's probe found the GC2000's split layout: 8 x 4 blocks
  shared between the two halves like a chessboard (half `((x / 8) ^
  (y / 4)) & 1`); in each half a band of 8 rows takes `stride x 4`
  bytes, and in it each 16 pixels across take four tiles, the band's
  top block then its bottom one. Supertiled sources (layouts 6, 8) and
  16 bpp split ones are first resolved whole (the padded frame) into a
  raster staging buffer of the driver's, as Mesa programs it, and the
  copies come from there. `*EtnaRender` counts each way ("tiled, to the
  screen", "split, to the screen", "tiled, resolved").
- **Pixels.** The GPU copies only between the same depth: 32 bpp to a
  32 bpp screen without alpha (R and B swapped by the RS when the orders
  differ), RGB565 to a 5:6:5 TRGB screen. The GPU leaves the top byte
  as the source has it (a screen without alpha ignores it). The CPU
  converts anything else, with alpha written as 1 (top byte FF; bit 15
  of 1:5:5:5).
- **Screens taken:** 32 bpp TBGR or TRGB, with or without alpha; 16 bpp
  5:6:5 and 1:5:5:5, TBGR or TRGB. Any other (4K colours, 8 bpp and
  below, 24 bpp packed, YCbCr, text): `-EINVAL`. Read afresh on each
  call: VDU variables 0, 3, 6, 9, 11, 12 and 148 (ScreenStart: the bank
  being written). The CPU caching the screen (dynamic area 2 without
  its not-cacheable flag): `-EBUSY`. The GPU reaches the screen through
  its MMU (mapped at &F0000000, again when it moves); a screen that
  isn't one physical run, or whose rows or start aren't on 16-pixel
  boundaries, is copied by the CPU.
- **Order:**
  - The GPU's part is a job of the calling file's, after its earlier
    jobs (one queue): it follows the program's drawing without a fence.
  - It is recorded on the source BO (and the staging buffer), so
    `GEM_CPU_PREP` (write) and `GEM_WAIT` on the source wait for it,
    and the next frame's drawing, also in the queue, comes after it.
  - **`out_sync`:** etnaviv has no sync objects. With the request made
    `_IOC_READ | _IOC_WRITE` (`DRM_IOCTL_RISCOS_PRESENT_FENCE`),
    `out_sync` comes back as the present's etnaviv fence, to wait on
    with `DRM_ETNAVIV_WAIT_FENCE` (pipe 0), or 0 when there was no GPU
    part (done by the time the call returns). With the write-only
    request nothing is written back. `in_sync` must be 0.
  - (0.13) A present returns once its job is queued; by the time its
    fence has passed, the CPU's part is on the screen too. Only one that
    falls back (above) returns after the GPU's part has finished and the
    CPU's is done. A mode change (Service_PreModeChange) drops edges
    still to come: the program's next frame draws the new screen.
- **Return values:** 0; `rect_count` 0 is a check (of the screen, and
  the source if `handle` isn't 0) that copies nothing: 0 if a present
  would be taken. `-ENOTTY` not offered; `-EOPNOTSUPP` `VSYNC`;
  `-EBUSY` a cached screen; `-ENOENT` no such BO; `-EINVAL` anything
  else wrong (the flags above, `SCALE`, `LINEAR`, a size other than 48
  or 56, a direction without `_IOC_WRITE`, rectangles but no BO);
  `-EFAULT` rectangles with no pointer; `-ETIMEDOUT` the GPU's part
  didn't finish within 6 s (the CPU's part is then not done).
- `*EtnaRender` shows presents, checks, refusals, rectangles, how many
  the GPU copied, pixels the CPU copied, tiled resolves, tiled and
  split rectangles straight to the screen, presents whose edges were
  copied when the job ended (and any dropped), waits and the screen's
  mapping.

### Through RISC3D: driver reason 9 (RISC3D 0.16)

The present is the driver's own call (`etna_present` in
`core/etna_present.c`: a BO handle, format, size, stride, layout,
padded height and rectangles -> a fence), with no request's structure
in it. The 'R' 4 request above is a thin translation into it, and so is
RISC3D's GPU-agnostic call (RISC3D 0.16 on):

- EtnaRender registers with RISC3D_Register flags bit 8 (`&169` in all, with the counters).
- `RISC3D_Present` (&5AF8A) reaches the driver as reason 9: r1 = file
  (as reason 0 gave it), r2 -> `struct r3d_present` (64 bytes,
  `include/risc3d/r3d_present.h`, a stand-in for RISC3D's header). Out:
  r0 = 0 or a negated errno (V clear); r1 = the fence.
- Only the fields `size` covers are read (4 to 64 bytes).
- Layouts: 0 raster (`pitch` bytes a row); 5 tiled 4x4, 6 supertiled
  64x64, 7 and 8 the same split between two pipes, `pitch` = Mesa's
  level stride. For 7 and 8 `pitch2` = the second half's offset (Mesa's
  stride x padded height / 2), which gives the padded height (0, or not
  whole rows: `-EINVAL`); for 5 and 6 the padded height is Mesa's
  padding of `height` (to 4 or 64 rows). 1 to 4 (V3D's and VC4's) and
  anything else: `-EINVAL`.
- `flags`: VSYNC `-EOPNOTSUPP`; SCALE, BILINEAR `-EINVAL`. `in_sync`
  and `out_sync` must be 0 (etnaviv has no sync objects). (0.23,
  RISC3D 0.17) `CPU_WROTE` (8): the bytes the rectangles read cleaned
  out of the CPU's caches first, as 'R' 4's `CLEAN_SRC` below (by
  address, in the caller's context: the kernel's ARMops reach every
  core's cache and the L2, after the 764369 DSB; the whole cache once
  above `*EtnaRender cache`); `FENCE` (16): taken (the fence is written
  at 60 with or without it). Any other bit: `-EINVAL`.
- (0.25, RISC3D 0.18) `IN_FENCE` (32): `in_sync` (offset 48) is a fence
  of this GPU's, from any file (another task's Mesa context, say): the
  copy comes after that job. The GPU's part by queue order (one queue,
  each job's end waiting for the PE, the present's start flushing and
  waiting again; the ragged edges through the driver's buffer); a copy
  the CPU does from the source (another depth, alpha) waits for the
  fence, cleans and invalidates what it reads, then copies. Not yet
  issued: -EINVAL; its job lost in a reset: -EIO, nothing presented; 0:
  nothing to wait for. Without the flag, in_sync must be 0. 'R' 4 takes
  the same as `DRM_RISCOS_PRESENT_IN_FENCE` (0x1000).
- (0.23) **A probe:** `handle` 0 and `rect_count` 0 asks only whether
  this screen can be presented to; format, layout and sizes are ignored.
- **Offset 60 (`fence`)**, as RISC3D settled it:
  the fence to wait on with `DRM_ETNAVIV_WAIT_FENCE` (0: no GPU part),
  written when `size` is 64. r1 has it anyway.
- (0.27) **YUV sources** (RISC3D's YUV design): `format` YU12 (I420)
  or NV12 goes to the 2D core (below), with the block's 72 bytes:
  `plane1` (64) the U or UV plane's offset, `plane2` (68) V's (0 for
  NV12), `pitch` the Y stride, `pitch2` the chroma stride; layout raster
  only. `flags` SCALE (with `scaled_width` and `scaled_height`, the
  rectangles' src coordinates in the scaled frame), BILINEAR, BT709
  (64), CPU_WROTE, FENCE and IN_FENCE taken; FULL_RANGE (128): -EINVAL;
  VSYNC: -EOPNOTSUPP before 0.33 (see below). Off, or another driver
  has the core: -ENODEV (19).
  One rectangle that is the whole (scaled) frame is converted straight
  onto the screen; otherwise the frame is converted into EtnaRender's
  buffer and each rectangle copied from it (a bit blit). The fence is
  the 2D work's: it waits like any other (RISC3D_Wait,
  DRM_ETNAVIV_WAIT_FENCE) and may be another job's in-fence.
- Reasons 10 and 11: see RESERVE and imports below (0.15).

## The 2D core: 'R' 0x20, DRM_IOCTL_RISCOS_ETNA_2D (0.26)

The i.MX6's GC320, for video: the first stage of RISC3D's YUV design.
EtnaRender's own request (read and write, `struct drm_riscos_etna_2d`,
140 bytes); no program writes a 2D stream. Off unless `*EtnaRender 2d
on`; refused while a Turbo Graphics module is loaded, without the PU
domain's power, or without the core's clock (turned on if off, and off
again when EtnaRender stops). `out[]` comes back with an error too:
out[0] is the state (1 up; 0 off; 2 another driver has it: Geminus or IMXGC320 (0.33); 3 no clock
or power; 4 not a GC320; 5 didn't reset).

| op | |
|---|---|
| 0 INFO | brings the core up if it can be; out[] its model, revision, features, minor features 0-3, date, time, clock. Answers 0 |
| 1 CLEAR | dst_width x dst_height of `colour` (A8R8G8B8) at the destination |
| 2 YUV | the source (I420 'YU12', YV12, NV12; even sizes; plane offsets and strides multiples of 8) converted to A8R8G8B8 and scaled to dst_width x dst_height (the filter blit, nearest; two passes when the height changes). BT.601, or BT.709 with flag 1. Full range (flag 2): EINVAL |

The destination: a BO (dst_offset 64-byte aligned, dst_stride a multiple
of 16, linear; flag 4 4x4-tiled with sizes multiples of 4), or the screen
(flag 8, 32 bpp, at dst_x, dst_y, inside it). The work is done when the
request returns (no fence). out[8] its time in microseconds, out[9] the
interrupt register after, out[10] whether line 42 was pending before (1)
and after (2) the acknowledge. Flags 16, 32 and 64 are the kit's
(DE_PE_CONTROL's YUVRGB, MINOR_TILED, DE_PE_CONTROL not written).

Stats words 114 2D work run, 115 timeouts, 116 refusals, 117 its
interrupt seen; (0.27) 118 YUV presents, 119 of them straight onto the
screen, 120 through the buffer.

**0.27: queued, with fences.** The 2D core has its own queue (8 deep)
and its own interrupt (device 42, claimed when the core is first used;
looked at by the service routine if the claim fails). Its work takes
numbers from the same sequence as the 3D core's jobs, so a fence means
the same whichever core it is: either core's work can wait for the
other's, and every wait (DRM_ETNAVIV_WAIT_FENCE, RISC3D_Wait, the
FENCES page's done word) takes both. The request has a 148-byte form:

| offset | |
|---|---|
| 140 | `in_fence`: with flag IN_FENCE (256), a fence of this GPU's the work waits for (not yet issued: -EINVAL; lost in a reset: -EIO) |
| 144 | `fence`: out, with flag ASYNC (128): the work's fence; the request returns at once |

Flag BILINEAR (512) scales with a bilinear kernel (else nearest). The
140-byte form is 0.26's and still works (synchronous); ASYNC or
IN_FENCE in it: -EINVAL. Without ASYNC the request waits, and out[10]
is the number of interrupts taken for the work (~0: the interrupt not
claimed). The setting `video2d` (reason 8) turns the core on and off as
`*EtnaRender 2d` does.

**0.29/0.30: RISC3D_Convert, driver reason 16.** r1 = file, r2 ->
`struct r3d_convert` (92 bytes, client 0.17; 88 taken: without
`dst_padded_height`) -> r0 = 0 or a negated errno, r1 = the fence (also
at 80 with flag FENCE 16). The source as a YUV present's (I420 or NV12,
`src_offset`, `src_pitch`, `plane1`, `plane2`, `pitch2`); `src_x`,
`src_y` (even; 0.30 gives the part to the VR's source rectangle, the
planes' addresses the frame's own),
`src_width`, `src_height`. The destination linear only (`dst_layout` 0;
`convert_layouts` = 1), XRGB8888 or ARGB8888, `dst_offset` and
`dst_pitch` multiples of 64, scaled to `dst_width` x `dst_height`
(BILINEAR 4). BT709 64; FULL_RANGE 128: -EINVAL. `in_fence`: any GPU
fence. Always queued.

**0.29: nothing waits on core 0 across the cores.** 2D work is held in
its queue for the 3D jobs still using its buffers (and a 3D in-fence);
a 3D job is held in the 3D queue for 2D work still using its buffers
(and a present's 2D in-fence), and goes when the 2D core's interrupt
says that work ended. Stats 121 converts, 122 3D jobs held for 2D work.

**0.32: the 2D core's work timed.** Stats 123 pieces timed, 124 and 125
the time waiting in the queue (total, longest, us), 126 and 127 the time
on the core (total, longest, us), 128 made while other 2D work ran, 129
made with a 3D fence not yet passed. `*EtnaRender` shows them;
`*EtnaRender 2d zero` sets them to 0. Scales that change the height do
their vertical pass in 32-pixel columns.

**0.33: YUV presents timed to the display's blank.** Reason 9 with a
YUV format takes `flags` VSYNC (1). The work that writes the screen
waits in the 2D queue for the next VSync event (RISC OS event 4, which
EtnaRender claims on EventV and enables with OS_Byte 14 the first time
it's asked for, and gives back at finalise): a whole-frame present that
keeps the height is one piece of work at the blank, as is one in pieces
at its own size from even pixels (0.34); any other converts at once into
a buffer and copies at the blank (a
whole one with a changed height does its pass down at once and its pass
across, along the screen's rows, at the blank: 0.35). The GC320 then writes the picture from the top as the beam
starts there. The
fence is the screen work's: it passes when the picture is on the
screen, so a player that waits for it is paced to the display. When no
VSync event has come in the last 5 cs (a display driver that raises
none), the work starts at once. Stats 130 VSYNC presents, 131 their
screen work started at the event, 132 started at once (no events), 133
(0.34) presents whose pieces each went straight onto the screen.
(0.40) 134 buffers and imports refused for want of GPU addresses, 135 of
RISC OS's memory, 136 of handles; 137 page moves given up; 138 the most
pages imported at once.
(0.34) If work it needs is lost, so is it: -EIO from the wait. Before a
mode change, screen work not begun is dropped and its fence passes.
A driver before 0.33 gives -EOPNOTSUPP (95): present again without
VSYNC. RGB presents still refuse VSYNC.

**0.36: YUV sources** (reasons 9 and 16, and 'R' 0x20): the chroma's
rows must be half as long as the luma's (NV12: as long), so the luma's
are a multiple of 16; -EINVAL otherwise. Before 0.36 others were taken
and the picture was garbage. The chroma may start on any 8 bytes; the
luma on 64, or (0.37) on any 16 (I420) or 8 (NV12) if the rows have room:
width + (start mod 64) no more than the row length; else -EINVAL (before
0.36 anything but 64 was garbage).

RISC3D reason 13's caps (0.27): with the setting on and the core free,
`formats` bits 5 (I420) and 6 (NV12) and `present_flags` SCALE,
BILINEAR and BT709; with Turbo Graphics holding it, `features` bit 10
(2D_GONE). (0.38) `features` bit 11 (YUV_VSYNC): YUV presents take VSYNC,
as they have since 0.33.

## Other cores' caches (0.38)

A whole-cache clean works by set and way: core 0's L1 and the L2, not the
other cores' L1s. When MWC is loaded, one done for a buffer (CPU_PREP,
CPU_FINI, a CLEAN_SRC present, RISC3D_CPURead) also cleans the buffer by
address, which all cores hear, so a worker may draw or read it. That
costs about 0.86 us a KB on the ARMX6 (7 ms for 1920 x 1080 x 4); the
"clean planned with" line shows it. (0.39) Where MWC's interface level is
17 or more (MWC 1.20), its own clean of every core's L1 (`MWC_CacheOp` 4)
is used instead: about 0.07 ms whatever the size. If it gives an error,
by address; after three errors together, by address for 10 s, then tried
again (0.40; until a module started, in 0.39). Cleans
of a range always reached every core. Write-combined buffers need none of this.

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
(0.06) The screen is mapped at &F0000000 for the present (up to 256
MB), so the buffer area must end below that (it does: 1.75 GB).

## The module's own SWIs (for its kit and for RISC3D)

Chunk &5B040 (allocated by RISC OS Allocations, 17 Dec 2026): Info,
Open, Close, Ioctl, Reset, Debug. Errors &824000-&824011 in the block
&824000-&8240FF. See `riscos/module.c`. (Until 0.19 the provisional
chunk &C3D80 and errors &81D380-&81D38F; each error keeps its place in
the block: &81D38x is now &82400x.)

EtnaRender_Debug (&5B045), for the kit only:

| r0 | |
|---|---|
| 0 | r1 = GPU address -> r0 = its page table entry |
| 1 | -> r0 memory base, r1 command memory's GPU address, r2 page table PA, r3 bad page PA |
| 3 | (0.05) r1 = file: that file's next job of 8 bytes or more is made to loop for ever (its first two words become a LINK to themselves), so that the hang watch and reset can be tested. r1 = 0 takes it back. A lone STALL doesn't hang a GC2000 |
| 6 | (0.27) RISC3D's call to the driver, as RISC3D makes it: r1 = the reason, r2-r7 its r1-r6 -> r1-r7 its r0-r6 (not 0 and 1: files through EtnaRender_Open). For the kit's Video test |
| 4 | (0.07) r1 = how presents are done, for testing on hardware (0: as they should be) -> r1 the old value. 1 the RS writes a BO the screen's size, the CPU copies it to the screen; 2 the screen through the linear window, not the MMU; 4 no dual-pipe split; 8 pipe 1's addresses not loaded; 16 no flush, stall and TS_MEM_CONFIG first; 32 no stall at the end; (0.12) 64 a 4x4 tiled source (0.13: and a split one) through the staging buffer, as 0.06-0.11; (0.13) 128 the ragged edges copied before the request returns, as 0.06-0.12 |

## Waits that let other programs run: OS_UpCall 6 (0.15)

As V3DRender's (its 0.52-0.58), with its mark. GEM_WAIT, WAIT_FENCE and
GEM_CPU_PREP, when the work isn't done and the request may wait, make
`OS_UpCall 6`:
- r0 = 6, r1 = a poll word (the wait's own: one of 32 a file, in the
  module's RMA, valid while the file is open), r2 = &52443356 ("V3DR",
  V3DRender's mark for a RISC3D driver's GPU wait), r3 = 1 if a claim
  ends the request with EINTR (the "sleep" setting on), else 0.
- EtnaRender sets the word to 1 when any job finishes (from the
  interrupt, then `OS_SetCallBack`), when the wait's deadline passes
  (within 5 cs), and when the file closes. It clears it itself.
- Claimed (r0 = 0): if the work is done, the request succeeds; else,
  sleep on, it ends with -EINTR (-4) and the program asks again (the
  timeouts are absolute); sleep off, the wait carries on.
- Not claimed: the wait goes on as before.
- A wait made inside its own file's UpCall ends at once with -EINTR.
- EtnaRender's own waits never make it.

## Memory kept and claimed ahead; RESERVE (0.15)

- A freed buffer's pages stay claimed and mapped where they are (out of
  the GPU's page table), and a new buffer goes where enough kept pages
  of its kind are, with no RISC OS call. Kept: the "keep" setting
  between programs; for each running program, what it has freed below
  the most its buffers have held (or its RESERVE), up to a quarter of
  the area; what is wanted ahead.
- Claimed ahead: the "ahead" setting (once a program has used the GPU)
  or what programs' RESERVEs ask for less what their buffers hold, no
  more than half the area; a megabyte at a time, from a callback the
  ticker asks for when no program has called for 5 cs; after RISC OS
  had none, not for a second.
- **DRM_IOCTL_RISCOS_RESERVE** ('R' 5, V3DRender's: `struct
  drm_riscos_reserve { __u64 bytes; __u32 flags; __u32 ready_kb; }`,
  read-write): bytes the program expects to make buffers of in all
  (0 withdraws); flags `NOW` (1) claims them before returning,
  `KEEP_ONLY` (2) only keeps freed pages for it. Also RISC3D_Reserve,
  driver reason 10: r1 file, r2 bytes, r3 flags -> r0 = 0 or -errno,
  r1 = KB claimed ahead now.

## RISC3D reason 8: settings (0.15, flags bit 7)

RISC3D 0.14's shape, V3DRender's keys:
- r1 = 0, describe setting r2: r0 -> key, r1 -> label, r2 -> unit, r3
  minimum, r4 maximum, r5 the value set (-1 not), r6 the value in use;
  past the last, r0 = 0.
- r1 = 1, set: r2 -> key, r3 = value (-1: the default) -> r0 the value
  in use. Errors &824010 (no such key) and &824011 (out of range); until 0.19
  both shared &81D38E.
- `keep`, "Memory kept for programs", MB, 0 to the area; `ahead`,
  "Memory claimed ahead", MB, 0 to half the area; `sleep`, "Let other
  threads run during GPU waits", 0 or 1; (0.27) `video2d`, "Use the 2D
  core for video", 0 or 1, off by default (RISC3D's YUV design). Defaults by RAM (more than
  1.5 GB: 32 and 32; else 16 and 8; sleep off).
- `*EtnaRender sleep on|off` and `*EtnaRender memory [<keep MB> [<ahead
  MB>]]` set the same values.

## DRM_IOCTL_RISCOS_FENCES: fences read without a SWI (0.15)

'R' 6, `_IOC (_IOC_READ | _IOC_WRITE, 'R', 0x06, 40)`, V3DRender's
`struct drm_riscos_fences` (in `include/drm/drm_riscos.h`):
- `base`: the area "EtnaRender fences", user mode may only read it, any
  task, any core; its address doesn't change while EtnaRender is loaded.
- `done_offset` 64: u32, the last job finished (an etnaviv fence). A
  fence is done if `(int32_t) (done - fence) >= 0`.
- `syncobj_count` 0 (etnaviv has no sync objects).
- `bo_offset`, `bo_count` 4096, `bo_stride` 8: by handle - 1, u32
  `last_seq` (the last job to use the BO: idle when it is 0 or done) and
  u32 `last_write_seq` (the last to write it: ready to read when 0 or
  done). Written as each job is submitted, before SUBMIT returns;
  zeroed when the handle closes, and the table when the file does.
- `version` 1. -ENOMEM if RISC OS won't give the area.
- A cached BO still needs GEM_CPU_PREP before the CPU reads it: that is
  where its caches are made right.

## Imports: GEM_USERPTR and RISC3D_Import (0.15)

- **DRM_ETNAVIV_GEM_USERPTR** (Linux's): `user_ptr` and `user_size`
  page-aligned, `flags` READ and/or WRITE (at least one); (0.27) also
  RISC OS's bits 0x10000 (the CPU doesn't cache it), 0x20000 (never
  writes it) and 0x40000 (never reads it), RISC3D_Import's flags 1, 2
  and 4 (older EtnaRenders refuse them: try with, then without);
  -EINVAL as Linux; -EFAULT if a page has no physical page (or is beyond 4 GB).
  -> `handle`. GEM_INFO's offset is the program's own address.
- **RISC3D_Import** (driver reason 11): r1 file, r2 address, r3 size
  (both page-aligned), r4 flags (1 the CPU doesn't cache it, 2 the CPU
  never writes it, 4 the CPU never reads it) -> r0 = 0 or -errno, r1
  the handle, r2 its GPU address.
- (0.40) The GPU addresses are from 1 GB kept for imports, after the
  buffers' own: importing takes none of the buffer memory (`EtnaRender$Size`,
  256 MB unless set before the module loads).
- The memory gets GPU addresses and the GPU's MMU points them at its
  physical pages, found at the import in the caller's context. It is
  never copied or zeroed. Cached (unless flag 1): cleaned at the import;
  GEM_CPU_PREP and GEM_CPU_FINI then keep it right as for a cached BO,
  in the program's own requests (flags 2 and 4 skip the FINI clean and
  the PREP invalidate).
- RISC OS may move a page (Service_PagesUnsafe(64), PagesSafe(64)): with
  an import's page in the list, no job starts and the running ones are
  waited for (about a second at most); then the MMU's entries follow
  the pages and jobs go on. (0.40) If RISC OS never says they're safe,
  jobs go on after 3 s, with the bad page in place of those pages.
- GEM_CLOSE (and the file's close) waits up to 2 s for the GPU's last
  use of an import before the memory is the program's alone again.

## Where a submit's time goes (0.16)

`*EtnaRender` shows "Submits timed: N, on average B bytes, b BOs, a
addresses" and "us each: T = taking a job + waiting for room + BOs +
copy in + check + addresses + copy out + queue", averages over the
submits timed (the wait for room averaged over them all, so the steps add
up to what a submit costs inside the driver). The statistics (RISC3D's
`struct r3d_stats` words, EtnaRender's own): 90 submits timed, 91-98 the
steps' microseconds in that order, 99-100 the bytes (low, high), 101 BOs,
102 addresses. Timed by the HAL's counter; "none (the HAL gives no fine
clock)" if it has none. (0.23) 103 presents with CLEAN_SRC that cleaned,
104 ranges cleaned, 105 their KB, 106 whole-cache cleans instead.
(0.24) 107 RISC3D_Waits answered -EIO (a reset lost the job), 108
rectangles cleaned as one span. (0.25) 109 presents with an in-fence,
110 their CPU copies that waited for it, 111 RISC3D_CPURead calls, 112
their KB by range, 113 their whole-cache cleans.

## Mesa versions

The requests Mesa's etnaviv driver makes are the same in 26.1.6 and
26.3.1 (the header is identical; no new request). 26.3.x is the one to
build: see `REVIEW-2026-11-29.md`. Linux has an unmerged
`ETNAVIV_RESET_QUERY` (&0C, version 1.5); EtnaRender says 1.4 and
doesn't have it.

## Memory ordering (0.10)

The i.MX6's Cortex-A9 has an outer PL310 L2 whose store buffer holds,
and may reorder, writes to Normal non-cacheable memory. EtnaRender's
barriers are the kernel's DSB_ReadWrite ARMop (OS_MMUControl 2, index
6), which drains it, and every GPU register write is preceded by one
(Linux's mb() and writel()). So the ring, the job streams and buffers
written by the CPU before a submit are in memory when the GPU reads
them. `*EtnaRender` says which barrier is in use. A program writing a
buffer the GPU then reads needs nothing more: the submit's barrier
covers its writes too.

## Hangs

A job whose front end hasn't moved for 500 ms (Linux's test, looked at
when EtnaRender is next called or waited in), or that has been on the
GPU for 5 s, is taken to be hung: the GPU is reset, that job's fence is
let go, and the jobs behind it run again. `*EtnaRender` shows what the
GPU was doing. `*EtnaReset [all]` does it by hand.
