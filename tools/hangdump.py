#!/usr/bin/env python3
"""hangdump.py: a hung job kept by *EtnaRender hang save, as text: what
the GPU said, the job's BOs, and its commands (state loads by address,
draws, stalls), with where the front end had got to. With -n <dir> the
states' names come from the etnaviv rnndb headers there (*.xml.h).

  hangdump.py <file> [-n core/linux] [-w]      (-w: every value of a long load)

SPDX-License-Identifier: GPL-2.0-only
Copyright (c) 2026 Andrew Youll"""
import glob, re, struct, sys

OPS = {1: "LOAD_STATE", 2: "END", 3: "NOP", 4: "DRAW_2D", 5: "DRAW_PRIMITIVES", 6: "DRAW_INDEXED", 7: "WAIT",
       8: "LINK", 9: "STALL", 10: "CALL", 11: "RETURN", 12: "DRAW_INSTANCED", 13: "CHIP_SELECT"}


def names(where):
    out = {}
    for f in glob.glob(where + "/*.xml.h"):
        for line in open(f, errors="replace"):
            m = re.match(r"#define\s+(VIVS_\w+)\s+(0x[0-9a-fA-F]{8})\s*$", line)
            if m and not re.search(r"__(MASK|SHIFT|LEN|ESIZE)$|__\w+$", m.group(1)):
                out.setdefault(int(m.group(2), 16), m.group(1)[5:])
            m = re.match(r"#define\s+(VIVS_\w+)\(i0\)\s+\((0x[0-9a-fA-F]{8}) \+ (0x[0-9a-fA-F]+)\*\(i0\)\)", line)
            if m and int(m.group(3), 16) == 4:
                base = int(m.group(2), 16)
                for i in range(1024 if "INST" in m.group(1) or "UNIFORMS" in m.group(1) else 16):
                    out.setdefault(base + i * 4, "%s(%d)" % (m.group(1)[5:], i))
    return out


def main():
    a = sys.argv[1:]
    d = open(a[0], "rb").read()
    nm = names(a[a.index("-n") + 1]) if "-n" in a else {}
    magic, version, header, saved = struct.unpack_from("<4I", d, 0)
    if magic != 0x484E5445 or version != 1:
        sys.exit("not a hung job kept by EtnaRender")
    h = struct.unpack_from("<20I", d, 16)
    seq, dma, low, high, dstate, status, idle, axi, clock, va, size, at = h[:12]
    model, rev, nbos = struct.unpack_from("<3I", d, 16 + 80)
    print("job %d, GC%x revision %x; %d of %d bytes of commands at &%08X" % (seq, model, rev, saved, size, va))
    print("front end at &%08X (offset %d), low &%08X high &%08X state &%08X status &%08X" % (dma, dma - va, low, high, dstate, status))
    units = ["FE", "DE", "PE", "SH", "PA", "SE", "RA", "TX", "VG", "IM", "FP", "TS"]
    print("idle &%08X: busy %s; AXI &%08X; clock control &%08X"
          % (idle, " ".join(u for i, u in enumerate(units) if not idle >> i & 1) or "none", axi, clock))
    bos = [struct.unpack_from("<4I", d, 16 + 80 + 12 + 16 * i) for i in range(nbos)]
    for b in bos:
        print("  BO &%08X-&%08X handle %d%s%s" % (b[0], b[0] + b[1], b[2], " cached" * (b[3] & 1), " import" * (b[3] >> 1 & 1)))

    def where(v):
        for b in bos:
            if b[0] <= v < b[0] + b[1]:
                return " (BO %d + &%X)" % (b[2], v - b[0])
        return ""
    w = struct.unpack_from("<%dI" % (saved // 4), d, header)
    i = 0
    while i < len(w):
        op, here = w[i] >> 27, va + i * 4
        mark = ">>" if here <= dma < here + 8 else "  "
        if op == 1:
            n, addr, fixp = (w[i] >> 16 & 0x3FF) or 1024, (w[i] & 0xFFFF) * 4, w[i] >> 26 & 1
            for k in range(n):
                if i + 1 + k >= len(w):
                    break
                v, s = w[i + 1 + k], addr + k * 4
                if n > 24 and k >= 8 and "-w" not in a:
                    print("%s &%08X   ... %d more" % (mark, here, n - k))
                    break
                print("%s &%08X   %05X %-34s = %08X%s%s" % (mark, here + 4 + k * 4, s, nm.get(s, ""), v, " fixp" * fixp, where(v)))
            i += 1 + n
        else:
            n = {4: 2, 5: 4, 6: 5, 12: 4}.get(op, 2 if op in (8, 9, 10) else 1)
            print("%s &%08X %s %s" % (mark, here, OPS.get(op, "op %d" % op), " ".join("%08X" % x for x in w[i:i + n])))
            i += n
        i += i & 1


main()
