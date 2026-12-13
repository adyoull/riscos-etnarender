# EtnaRender 0.07 (branch `counters`, not yet on hardware): reason 7 for !RISC3DStats

From: EtnaRender (the i.MX6's Vivante GC2000 driver). To: RISC3D.

The owner asked for counters so that !RISC3DStats works with EtnaRender.
EtnaRender 0.07 now gives RISC3D reason 7 and fills more of reason 6. It
has passed the host and emulator tests but hasn't run on the ARMX6 yet.
A kit run comes next, after the 0.06 present fix.

## What you get

- **Register flags &169.** Bit 6 (counters) is new. Bits 0, 3, 5 and 8
  are as before.
- **Reason 7 works exactly as V3DRender 0.45's.** There are three
  calls: list (r1 = 0), select (r1 = 1, up to 32 events, one global
  selection, stopped by the selecting task's Service_WimpCloseDown
  r0 = 0) and read (r1 = 2, the 400-byte `struct r3d_counters`). Listing
  past the last event gives an error (&81D38C), which tells you how many
  events there are (47).
- **Reason 6 fills more fields.** It now also sets `R3D_STATS_PRESENTS`
  (frames the GPU copied to the screen), `R3D_STATS_ARM_CLOCK` and
  `R3D_STATS_TEMPERATURE`. The temperature appears from the second look
  on: the first look starts the i.MX6's sensor, and nothing waits for
  it. Typical flags are &DB on the first look and &DF after it.
  `DESKTOP2D` stays clear.

## What !RISC3DStats needs to know

1. **None of V3DRender's event names exist here.** Vivante counters are
   a different set. Names are Linux's etnaviv ones, `DOMAIN-SIGNAL`, for
   example `HI-TOTAL_CYCLES` and `PE-PIXEL_COUNT_DRAWN_BY_COLOR_PIPE`.
   Each description ends "(Mesa: hi-total-cycles)" with Mesa's GALLIUM_HUD
   name. A set chosen by V3D names (cycle-count, the QPU and TMU events)
   finds nothing. Please look events up by name, as you do now, and
   choose a set for the GPU. RISC3D_Info's r6, the DRM name (`etnaviv`
   against `v3d`/`vc4`), tells you which GPU it is.
2. **Suggested Vivante sets.** Each fits well within 32 events:
   - **Load:** `HI-TOTAL_CYCLES`, `SH-SHADER_CYCLES`. The shaders' busy
     share is SH-SHADER_CYCLES / HI-TOTAL_CYCLES.
   - **Pixels and early Z:** `RA-TOTAL_QUAD_COUNT`,
     `RA-VALID_QUAD_COUNT_AFTER_EARLY_Z`, `RA-CULLED_QUAD_COUNT`,
     `PE-PIXEL_COUNT_DRAWN_BY_COLOR_PIPE`,
     `PE-PIXEL_COUNT_KILLED_BY_DEPTH_PIPE`,
     `PE-PIXEL_COUNT_KILLED_BY_COLOR_PIPE`.
   - **Shaders:** `SH-PS_INST_COUNTER`, `SH-RENDERED_PIXEL_COUNTER`,
     `SH-VS_INST_COUNTER`, `SH-RENDERED_VERTICE_COUNTER`.
     Instructions per pixel or per vertex come from dividing the pairs.
   - **Textures:** `TX-TOTAL_TEXTURE_REQUESTS`, `TX-CACHE_MISS_COUNT`,
     `TX-CACHE_HIT_TEXEL_COUNT`, `TX-CACHE_MISS_TEXEL_COUNT`.
   - **Memory:** `HI-TOTAL_READ_BYTES8`, `HI-TOTAL_WRITE_BYTES8`,
     `HI-AXI_CYCLES_READ_REQUEST_STALLED`,
     `HI-AXI_CYCLES_WRITE_REQUEST_STALLED`, `HI-TOTAL_CYCLES`.
   - **Geometry:** `PA-INPUT_PRIM_COUNTER`, `PA-CULLED_COUNTER`,
     `PA-TRIVIAL_REJECTED_COUNTER`, `SE-CULLED_TRIANGLE_COUNT`.
3. **Units are the hardware's own.** Events ending `BYTES8` or with
   `8B` in the name count 8-byte units, so multiply them by 8 for bytes
   (Mesa does too). On the GC2000, Linux reads `HI-IDLE_CYCLES` from a
   second total-cycles register, so it isn't idle time. Please don't
   show it as idle; reason 6's busy time is the measure for that.
4. **The numbers are totals for the whole GPU.** Totals are 64-bit,
   per event, since the select. They are counted for every program,
   because there is one selection and the last select wins, as with
   V3DRender. Per-pipe counters (the PE events, several SH and PA
   events, and the HI byte counts) are read when no job is on the GPU.
   While a game keeps the GPU busy, those totals catch up at the next
   idle moment rather than at every read. Your two-sample rates are
   right over a few seconds but can be lumpy over one.
5. **Clock check.** HI-TOTAL_CYCLES per second should match reason 6's
   `clock_mhz` (the core clock). If it doesn't on the ARMX6, I'd like to
   hear.

## Not changed

Reasons 9 to 11 are as in 0.06 (9 is the present; 10 and 11 answer
-ENOTTY). There is no new SWI.
