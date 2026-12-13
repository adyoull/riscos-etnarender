#!/usr/bin/env python3
"""mkpctr.py: core/etna_pctr_names.h, the Vivante 3D core's performance
counter events, as Linux's etnaviv driver lists them (doms_3d in
etnaviv_perfmon.c), with how each is read.

    mkpctr.py LINUX/drivers/gpu/drm/etnaviv/etnaviv_perfmon.c \
              core/linux/state_hi.xml.h MESA/src/gallium/drivers/etnaviv/etnaviv_perfmon.c \
              > core/etna_pctr_names.h

An event's name is Linux's domain and signal, "HI-TOTAL_CYCLES"; its
description gives Mesa's name for it too (GALLIUM_HUD's, "hi-total-cycles").
The module has no table of pointers (its code is position-independent
with only a GOT), so the text is one string and the table holds offsets
into it.

SPDX-License-Identifier: GPL-2.0-only
Copyright (c) 2026 Andrew Youll
"""
import re, sys

linux = open(sys.argv[1]).read()
regs = dict(re.findall(r"#define\s+(VIVS_\w+)\s+(0x[0-9a-fA-F]+)", open(sys.argv[2]).read()))
mesa = open(sys.argv[3]).read()

# Mesa's names: .name = "hi-total-cycles", ... { "HI", "TOTAL_CYCLES" }
mesa_name = {}
for name, dom, sig in re.findall(r'\.name\s*=\s*"([^"]+)".*?\{\s*"(\w+)",\s*"(\w+)"\s*\}', mesa, re.S):
    mesa_name.setdefault((dom, sig), name)

body = linux[linux.index("doms_3d[] = {"):linux.index("doms_2d[]")]
domains = re.findall(r'\.name = "(\w+)",\s*\.profile_read = (\w+),\s*\.profile_config = (\w+),'
                     r'\s*\.nr_signals = (\d+),\s*\.signal = \(const struct etnaviv_pm_signal\[\]\) \{(.*?)\n\t\t\}\n\t\}',
                     body, re.S)
assert [d[0] for d in domains] == ["HI", "PE", "SH", "PA", "SE", "RA", "TX", "MC"], [d[0] for d in domains]

KIND = {"perf_reg_read": 0, "pipe_perf_reg_read": 1, "pipe_reg_read": 2,
        "hi_total_cycle_read": 3, "hi_total_idle_cycle_read": 4}

# what each counts, in words (Linux gives none)
WORDS = {
    "HI-TOTAL_READ_BYTES8": "Data read from memory by the core, in 8-byte units, all pixel pipes",
    "HI-TOTAL_WRITE_BYTES8": "Data written to memory by the core, in 8-byte units, all pixel pipes",
    "HI-TOTAL_CYCLES": "Core clock cycles (the GC2000's memory controller cycle counter)",
    "HI-IDLE_CYCLES": "Core clock cycles counted by the host interface (on the GC2000 Linux reads its total-cycles register for this)",
    "HI-AXI_CYCLES_READ_REQUEST_STALLED": "Cycles a read request waited for the AXI bus",
    "HI-AXI_CYCLES_WRITE_REQUEST_STALLED": "Cycles a write request waited for the AXI bus",
    "HI-AXI_CYCLES_WRITE_DATA_STALLED": "Cycles write data waited for the AXI bus",
    "PE-PIXEL_COUNT_KILLED_BY_COLOR_PIPE": "Pixels the colour pipe discarded (alpha test, blending, masks)",
    "PE-PIXEL_COUNT_KILLED_BY_DEPTH_PIPE": "Pixels the depth pipe discarded (depth and stencil tests)",
    "PE-PIXEL_COUNT_DRAWN_BY_COLOR_PIPE": "Pixels written by the colour pipe",
    "PE-PIXEL_COUNT_DRAWN_BY_DEPTH_PIPE": "Pixels written by the depth pipe",
    "SH-SHADER_CYCLES": "Cycles the shader cores were busy",
    "SH-PS_INST_COUNTER": "Pixel shader instructions run",
    "SH-RENDERED_PIXEL_COUNTER": "Pixels the pixel shader ran for",
    "SH-VS_INST_COUNTER": "Vertex shader instructions run",
    "SH-RENDERED_VERTICE_COUNTER": "Vertices the vertex shader ran for",
    "SH-VTX_BRANCH_INST_COUNTER": "Vertex shader branch instructions run",
    "SH-VTX_TEXLD_INST_COUNTER": "Vertex shader texture loads",
    "SH-PXL_BRANCH_INST_COUNTER": "Pixel shader branch instructions run",
    "SH-PXL_TEXLD_INST_COUNTER": "Pixel shader texture loads",
    "PA-INPUT_VTX_COUNTER": "Vertices into primitive assembly",
    "PA-INPUT_PRIM_COUNTER": "Primitives into primitive assembly",
    "PA-OUTPUT_PRIM_COUNTER": "Primitives out of primitive assembly",
    "PA-DEPTH_CLIPPED_COUNTER": "Primitives clipped against the near or far plane",
    "PA-TRIVIAL_REJECTED_COUNTER": "Primitives wholly outside the view, rejected",
    "PA-CULLED_COUNTER": "Primitives culled (facing away)",
    "SE-CULLED_TRIANGLE_COUNT": "Triangles the setup engine culled",
    "SE-CULLED_LINES_COUNT": "Lines the setup engine culled",
    "RA-VALID_PIXEL_COUNT": "Pixels the rasteriser produced",
    "RA-TOTAL_QUAD_COUNT": "2x2 quads the rasteriser produced",
    "RA-VALID_QUAD_COUNT_AFTER_EARLY_Z": "Quads left after the early depth test",
    "RA-TOTAL_PRIMITIVE_COUNT": "Primitives rasterised",
    "RA-PIPE_CACHE_MISS_COUNTER": "Rasteriser pipe cache misses",
    "RA-PREFETCH_CACHE_MISS_COUNTER": "Rasteriser prefetch cache misses",
    "RA-CULLED_QUAD_COUNT": "Quads culled by the early depth test",
    "TX-TOTAL_BILINEAR_REQUESTS": "Bilinear texture requests",
    "TX-TOTAL_TRILINEAR_REQUESTS": "Trilinear texture requests",
    "TX-TOTAL_DISCARDED_TEXTURE_REQUESTS": "Texture requests discarded",
    "TX-TOTAL_TEXTURE_REQUESTS": "Texture requests",
    "TX-MEM_READ_COUNT": "Texture unit reads from memory",
    "TX-MEM_READ_IN_8B_COUNT": "Texture unit data read from memory, in 8-byte units",
    "TX-CACHE_MISS_COUNT": "Texture cache misses",
    "TX-CACHE_HIT_TEXEL_COUNT": "Texels found in the texture cache",
    "TX-CACHE_MISS_TEXEL_COUNT": "Texels not found in the texture cache",
    "MC-TOTAL_READ_REQ_8B_FROM_PIPELINE": "Memory reads for the 3D pipeline, in 8-byte units",
    "MC-TOTAL_READ_REQ_8B_FROM_IP": "Memory reads for the front end and others, in 8-byte units",
    "MC-TOTAL_WRITE_REQ_8B_FROM_PIPELINE": "Memory writes from the 3D pipeline, in 8-byte units",
}

events = []
for dom, read, config, nr, sigs in domains:
    rows = re.findall(r'\{\s*"(\w+)",\s*(\w+),\s*&?(\w+),?\s*\}', sigs)
    assert len(rows) == int(nr), (dom, len(rows), nr)
    for sig, data, fn in rows:
        name = "%s-%s" % (dom, sig)
        d = 0 if data == "0" else int(regs[data], 16)
        events.append((name, KIND[fn], int(regs[config], 16), int(regs[read], 16), d,
                       "[%s] %s (Mesa: %s)" % (dom, WORDS[name], mesa_name.get((dom, sig), "none"))))

text, offs = "", []
for name, kind, config, read, data, desc in events:
    n = len(text); text += name + "\0"
    k = len(text); text += desc + "\0"
    offs.append((n, k))
assert len(text) < 65536

print("/* etna_pctr_names.h: made by tools/mkpctr.py from Linux's etnaviv_perfmon.c")
print("   (GPL-2.0, Copyright (C) 2017 Etnaviv Project, Zodiac Inflight Innovations):")
print("   the 3D core's performance counter events (doms_3d), in Linux's order, and")
print("   how Linux reads each (its sample functions). Names are Linux's domain and")
print("   signal; descriptions give Mesa's name too. */")
print("#define ETNA_PCTR_EVENTS %d" % len(events))
print("#define ETNA_PCTR_PERF 0\t\t/* perf_reg_read: config <- data, then the profile register */")
print("#define ETNA_PCTR_PIPE_PERF 1\t/* pipe_perf_reg_read: the same on each pixel pipe, summed */")
print("#define ETNA_PCTR_PIPE_REG 2\t/* pipe_reg_read: register data on each pixel pipe, summed */")
print("#define ETNA_PCTR_CYCLES 3\t/* hi_total_cycle_read */")
print("#define ETNA_PCTR_IDLE 4\t/* hi_total_idle_cycle_read */")
print("struct etna_pctr_event { uint16_t name, desc; uint16_t config, read; uint32_t data; uint8_t kind, pad[3]; };")
print("static const struct etna_pctr_event etna_pctr_events[ETNA_PCTR_EVENTS] = {")
for (name, kind, config, read, data, desc), (n, k) in zip(events, offs):
    print("  { %5d, %5d, 0x%03x, 0x%03x, 0x%08x, %d, {0} },\t/* %s */" % (n, k, config, read, data, kind, name))
print("};")
print("static const char etna_pctr_text[] =")
for name, kind, config, read, data, desc in events:
    print('  "%s\\0"\n  "%s\\0"' % (name, desc))
print("  ;")
