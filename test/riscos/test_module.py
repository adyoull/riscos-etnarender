#!/usr/bin/env python3
"""test_module.py: EtnaRender,ffa itself, run in Unicorn (emu.py) with a
stand-in for the parts of an i.MX6 and RISC OS it uses:

- a Cortex-A9 (or not: the refusals), the HAL's platform name
  (OS_ReadSysInfo 9,7);
- the i.MX6's anatop, CCM and GPC blocks as MMIO: the PU supply's
  target, the clock gates, the power-up request (which clears itself
  after a few reads, as the hardware's does);
- the Vivante core's registers as MMIO, with a front end that reads the
  command stream from the module's command memory as the hardware does
  (through the linear window), follows LINKs, waits at WAIT/LINK, raises
  events, and carries out the resolve engine's clear through the page
  table the module wrote;
- OS_Memory 12, 13 and 65, physical memory pools (OS_DynamicArea 0, 1,
  21 and 22, mapped page by page), OS_Hardware 0 and 1 (a HAL_IRQClear
  that counts its calls), OS_ClaimDeviceVector and its release.

The interrupt is delivered by calling the module's device vector entry
in IRQ mode, with its own stack, as the kernel does. The test runs the
GPU and delivers its interrupt between the module's SWIs.

Usage: test_module.py MODULE
SPDX-License-Identifier: GPL-2.0-only
Copyright (c) 2026 Andrew Youll
"""
import struct
import os
import sys

from unicorn import UcError
from unicorn.arm_const import UC_ARM_REG_CPSR, UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_SPSR
import unicorn.arm_const as armc
import emu
from emu import Machine, Module, EmuError, REGS, SCRATCH, RETURN, X_BIT

GPU_LOG = 0x60000000            # where OS_Memory 13 maps things
ANATOP_LOG = 0x61000000
CCM_LOG = 0x62000000
GPC_LOG = 0x63000000
OCOTP_LOG = 0x64000000          # (0.07) the fuses (temperature calibration)
GPU2D_LOG = 0x65000000          # (0.26) the 2D core: reads 0 until written (not a GC320)
GICD_LOG = 0x66000000           # (0.26) the interrupt distributor
HAL_CLEAR = RETURN + 0x100      # a HAL routine: counts, returns
HAL_COUNTER = RETURN + 0x120    # (0.16) HAL_CounterRead: a 1 MHz count down from 9999
ARMOP_RANGE = RETURN + 0x200    # (0.09) Cache_CleanInvalidateRange: records r0, r1, returns
ARMOP_THRESHOLD = RETURN + 0x208  # Cache_RangeThreshold: 1 MB
ARMOP_ALL = RETURN + 0x210      # Cache_CleanInvalidateAll: counts, returns
ARMOP_DSB = RETURN + 0x218      # (0.10) DSB_ReadWrite: counts, returns
IRQ_STACK = 0x31000000
AREA_BASE = 0x80000000          # dynamic areas are given out from here
SCREEN_LOG = 0x38000000         # (0.06) the screen: where the CPU sees it
SCREEN_PA = 0x4F800000          # ... and where it is
SCREEN_BYTES = 0x200000
NAME_AT = SCRATCH + 0x8000      # the platform name string

# the registers and states used (Linux's state_hi.xml.h, state.xml.h)
HI_CLOCK_CONTROL, HI_IDLE_STATE, HI_AXI_CONFIG = 0x000, 0x004, 0x008
HI_INTR_ACKNOWLEDGE, HI_INTR_ENBL = 0x010, 0x014
HI_CHIP_IDENTITY, HI_CHIP_FEATURE, HI_CHIP_MODEL, HI_CHIP_REV = 0x018, 0x01C, 0x020, 0x024
HI_CHIP_MINOR_0, HI_CHIP_SPECS, HI_CHIP_MINOR_1 = 0x034, 0x048, 0x074
FE_COMMAND_ADDRESS, FE_COMMAND_CONTROL, FE_DMA_ADDRESS = 0x654, 0x658, 0x664
MC_MMU_FE, MC_MMU_PE, MC_BASE_FE, MC_BASE_PE = 0x400, 0x408, 0x41C, 0x428
GL_PIPE_SELECT, GL_EVENT, GL_FLUSH_MMU = 0x3800, 0x3804, 0x3810
RS_KICKER, RS_CONFIG, RS_DEST_STRIDE, RS_WINDOW_SIZE = 0x1600, 0x1604, 0x1614, 0x1620
RS_CLEAR_CONTROL, RS_FILL_VALUE, RS_PIPE_DEST_ADDR, RS_PIPE_OFFSET = 0x163C, 0x1640, 0x16E0, 0x1700
RS_SOURCE_STRIDE, RS_PIPE_SOURCE_ADDR = 0x160C, 0x16C0
# (0.07) the performance counters' registers
PM_POWER_CONTROLS = 0x100
MC_PROFILE_CYCLE_COUNTER, HI_PROFILE_TOTAL_CYCLES = 0x438, 0x078
HI_PROFILE_READ_BYTES8, HI_PROFILE_WRITE_BYTES8 = 0x040, 0x044
PCTR_DOMAINS = {0x450: (0x470, 0), 0x454: (0x470, 16), 0x45C: (0x470, 24), 0x460: (0x474, 0),
                0x464: (0x474, 8), 0x448: (0x474, 16), 0x44C: (0x474, 24), 0x468: (0x478, 0),
                0x46C: (0x478, 8)}


def pctr_step(read, field, pipe):
    """what each job adds to a counter (the model's own)"""
    return 1000 + read * 3 + field * 37 + pipe * 501

checks = failures = 0


def check(cond, what):
    global checks, failures
    checks += 1
    if not cond:
        failures += 1
        print("FAIL:", what)


class IMX6(Machine):
    def __init__(self, a9=True, name="ARMX6", digprog=0x00630105, pu_target=0, no_armops=False):
        # (emu.py's Machine picks its processor as it is made: a Cortex-A15
        # unless told otherwise here)
        emu.UC_CPU_ARM_CORTEX_A15 = armc.UC_CPU_ARM_CORTEX_A9 if a9 else armc.UC_CPU_ARM_CORTEX_A15
        super().__init__()
        uc = self.uc
        self.name = name
        uc.mem_write(NAME_AT, (name or "").encode() + b"\0")
        # anatop: PMU_REG_CORE: ARM target 16, PU target, SoC target 16
        self.anatop = {0x140: 16 | pu_target << 9 | 16 << 18, 0x170: 0, 0x260: digprog,
                       # (0.07) PLL1 at 792 MHz (24 x 66 / 2), PLL2 528, its PFD2 at 396
                       # (fraction 24); the temperature sensor powered down
                       0x000: 0x80002042, 0x030: 0x80002001, 0x100: 0x1018101B, 0x180: 1, 0x190: 0}
        self.ocotp = {0x4E0: 1372 << 20 | 0x5D6 << 8 | 0x69}  # count 1372 at 25 C
        self.temp_count = 1340                  # what the sensor measures
        # CCM: GPU clocks gated off, everything else as a running machine
        # (CBCMR: gpu3d core from source 0, mmdc_ch0_axi, divided by 4)
        self.ccm = {0x18: 0x0C020304, 0x6C: 0x00F00000, 0x74: 0x0F000300, 0x80: 0x00000003,
                    0x00C: 0x100, 0x010: 0}     # (0.07) CCSR: ARM from PLL1; CACRR: divided by 1
        self.gpc = {0x000: 0x00100000, 0x260: 0, 0x26C: 0}
        self.pup_reads = 0
        self.ccm_writes, self.anatop_writes, self.gpc_writes = [], [], []
        self.tempmon_writes = []
        # (0.07) the performance counters: the model's counters run from
        # the last reset (events since it x pctr_step x pctr_scale); the
        # cycle counter with the clock (5,280,000 a cs)
        self.pctr_events0 = 0
        self.pctr_time0 = 0
        self.pctr_scale = 1
        self.pctr_gated_reads = 0
        self.pctr_busy_pipe_selects = 0
        self.tickers = []
        self.upcalls = []                 # (0.15) OS_UpCall 6: (r1, r2, r3)
        self.user_moved = {}
        self.upcall_claim = False
        self.setcallbacks = 0
        self.callbacks = []               # OS_AddCallBack: (entry, r12)
        self.gpu = {}
        self.model, self.revision = 0x2000, 0x5108
        self.features, self.minor0, self.minor1 = 0xe0296cad, 0xc9799eff, 0x2efbf2d9
        self.specs = 8 | 6 << 4 | 10 << 8 | 16 << 12 | 4 << 20 | 2 << 25 | 9 << 28
        self.state = {}
        self.fe_running = False
        self.fe_freeze = False
        self.semaphore = False
        self.pc = 0
        self.gpu_resets = self.fe_starts = self.events = self.rs_kicks = self.fe_ends = 0
        self.gpu_errors = []
        self.touched = 0                        # accesses to the i.MX6's own registers
        self.gpu_touched = 0
        self.mem13 = []
        uc.mmio_map(GPU_LOG, 0x4000, self._gpu_read, None, self._gpu_write, None)
        uc.mmio_map(ANATOP_LOG, 0x1000, self._blk_read, self.anatop, self._blk_write, "anatop")
        uc.mmio_map(CCM_LOG, 0x1000, self._blk_read, self.ccm, self._blk_write, "ccm")
        uc.mmio_map(GPC_LOG, 0x1000, self._gpc_read, None, self._blk_write, "gpc")
        uc.mmio_map(OCOTP_LOG, 0x1000, self._blk_read, self.ocotp, self._ro_write, "ocotp")
        self.gpu2d, self.gicd = {}, {}
        uc.mmio_map(GPU2D_LOG, 0x4000, self._blk_read, self.gpu2d, self._blk_write, "gpu2d")
        uc.mmio_map(GICD_LOG, 0x1000, self._blk_read, self.gicd, self._blk_write, "gicd")
        uc.mem_write(HAL_CLEAR, struct.pack("<I", 0xE12FFF1E))     # BX lr
        self.hal_clears = 0
        uc.hook_add(1 << 2, self._code, begin=HAL_CLEAR, end=HAL_CLEAR)  # UC_HOOK_CODE
        uc.mem_write(HAL_COUNTER, struct.pack("<I", 0xE12FFF1E))   # BX lr (r0 set by the hook)
        self.counter, self.counter_reads = 9999, 0
        uc.hook_add(1 << 2, self._counter, begin=HAL_COUNTER, end=HAL_COUNTER)
        # (0.09) the kernel's cache ARMops (OS_MMUControl 2)
        uc.mem_write(ARMOP_RANGE, struct.pack("<II", 0xE12FFF1E, 0))
        uc.mem_write(ARMOP_THRESHOLD, struct.pack("<II", 0xE3A00601, 0xE12FFF1E))  # MOV r0,#&100000; BX lr
        uc.mem_write(ARMOP_ALL, struct.pack("<I", 0xE12FFF1E))
        uc.mem_write(ARMOP_DSB, struct.pack("<I", 0xE12FFF1E))
        self.cache_ranges, self.cache_alls, self.no_armops, self.dsbs = [], 0, no_armops, 0
        self.wc_cleans, self.range_after_dsb, self.last_armop = [], [], 0   # (0.19)
        self.dsb_seen = False
        uc.hook_add(1 << 2, self._armop, begin=ARMOP_RANGE, end=ARMOP_DSB)
        uc.mem_map(IRQ_STACK, 0x10000)
        self.areas = {}          # number -> dict(base, pages, claimed{idx: pa}, mapped{idx: idx})
        self.area_next = AREA_BASE
        self.phys_next = 0x4F000                # OS_Memory 12 recommends from page &4F000
        # (0.05) a page's physical address is ram_base + page * 4096: on
        # the ARMX6, RAM starts at &10000000 and page 0 is there. RAM ends
        # at page ram_top: OS_Memory 12 has no run past it.
        self.ram_base = 0
        self.ram_top = 0x100000
        self.first_fixed = None
        self.asked_from = []
        self.vector = None
        self.hal_calls = []
        self.time = 1000
        self.risc3d = None
        self.vars = {}
        self.task = 0
        self.swi_names = []
        self.task_names = {}
        self.modules = set()                      # modules loaded, by name (OS_Module 18)
        self.module_lookups = []
        self.mwc_level, self.mwc_refuses, self.cleans = 0, False, []   # (0.39)
        self.files = {}
        self.handles = {}
        self.irq_swis = 0
        self.da25 = True                          # RISC OS 5.29 on: free pages can be told
        self.busy = set()                         # physical pages in use by others
        self.runs_offered = []
        self.da_clamp = 128 << 20                 # RISC OS 5.30's
        self.clamp_sets = []
        # (0.06) the screen: 640x480, 32 bpp TBGR, not cached, one
        # physical run (scr_scatter: pages not in order)
        uc.mem_map(SCREEN_LOG, SCREEN_BYTES)
        uc.mem_write(SCREEN_LOG, b"\x5A" * SCREEN_BYTES)
        self.scr = dict(flags=0, ncolour=0xFFFFFFFF, stride=2560, log2bpp=5, w=640, h=480, start=SCREEN_LOG)
        self.scr_cached = False
        self.scr_scatter = False
        self.vdu_reads = 0
        self.rs_copies = 0

    # -- the i.MX6's blocks
    def _blk_read(self, uc, off, size, regs):
        self.touched += 1
        if regs is self.anatop and off == 0x180:
            v = regs.get(off, 0)
            if v & 2 and not v & 1:             # measuring: a count, finished
                v = (v & ~0xFFF04) | 4 | (self.temp_count & 0xFFF) << 8
            return v
        return regs.get(off, 0)

    def _ro_write(self, uc, off, size, value, which):
        self.gpu_errors.append("%s register &%x written" % (which, off))

    def _blk_write(self, uc, off, size, value, which):
        self.touched += 1
        if which == "anatop" and 0x180 <= off < 0x1A0:
            # (0.07) the temperature sensor: SET (+4) and CLR (+8) registers
            self.tempmon_writes.append((off, value))
            base = off & ~0xF
            if off & 0xF == 4:
                self.anatop[base] = self.anatop.get(base, 0) | value
            elif off & 0xF == 8:
                self.anatop[base] = self.anatop.get(base, 0) & ~value
            else:
                self.anatop[base] = value
            return
        getattr(self, which + "_writes").append((off, value))
        getattr(self, which)[off] = value
        if which == "gpc" and off == 0 and value & 2:
            self.pup_reads = 3                  # the request takes a few reads

    def _gpc_read(self, uc, off, size, ud):
        self.touched += 1
        if off == 0 and self.gpc[0] & 2:
            self.pup_reads -= 1
            if self.pup_reads <= 0 and not getattr(self, "pup_stuck", False):
                self.gpc[0] &= ~2
        return self.gpc.get(off, 0)

    # -- the GPU core
    def powered(self):
        return (self.anatop[0x140] >> 9) & 0x1F and (self.ccm[0x6C] >> 26) & 3 == 3

    def _gpu_read(self, uc, off, size, ud):
        self.gpu_touched += 1
        if not self.powered():
            self.gpu_errors.append("GPU register &%x read without power or clock" % off)
            return 0
        ident = {HI_CHIP_IDENTITY: 0, HI_CHIP_MODEL: self.model, HI_CHIP_REV: self.revision,
                 0x028: 0x20120617, 0x02C: 0x11092800, HI_CHIP_FEATURE: self.features,
                 HI_CHIP_MINOR_0: self.minor0, HI_CHIP_MINOR_1: self.minor1, HI_CHIP_SPECS: self.specs}
        if off in ident:
            return ident[off]
        if off == HI_INTR_ACKNOWLEDGE:
            if getattr(self, "fe_on_poll", False) and self.fe_running:
                self.run_fe()                   # (0.06) the front end runs while the module waits
            v = self.gpu.get(off, 0)
            self.gpu[off] = 0
            return v
        if off == HI_IDLE_STATE:
            if getattr(self, "fe_auto", False) and self.fe_running:
                self.run_fe()                   # (a real front end doesn't wait to be run)
            return 0x7FFFFFFE if self.fe_running else 0x7FFFFFFF
        if off == HI_CLOCK_CONTROL:
            return self.gpu.get(off, 0) | 0x30000
        if off == FE_DMA_ADDRESS:
            return self.pc
        c = self.pctr_read(off)
        if c is not None:
            return c
        return self.gpu.get(off, 0)

    # -- (0.07) the performance counters
    def pctr_pipe(self):
        return (self.gpu.get(HI_CLOCK_CONTROL, 0) >> 20) & 1

    def fe_busy(self):
        """a job on the GPU: the front end isn't parked in its wait loop"""
        if not self.fe_running:
            return False
        w, nxt, target = self.fe_word(self.pc), self.fe_word(self.pc + 8), self.fe_word(self.pc + 12)
        return not (w is not None and w >> 27 == 7 and nxt is not None and nxt >> 27 == 8 and target == self.pc)

    def pctr_value(self, read, field, pipe):
        return ((self.events - self.pctr_events0) * pctr_step(read, field, pipe) * self.pctr_scale) & 0xFFFFFFFF

    def pctr_read(self, off):
        if off in (MC_PROFILE_CYCLE_COUNTER, HI_PROFILE_TOTAL_CYCLES):
            return ((self.time - self.pctr_time0) * 5_280_000) & 0xFFFFFFFF
        gated = self.gpu.get(PM_POWER_CONTROLS, 0) & 1
        if off in (HI_PROFILE_READ_BYTES8, HI_PROFILE_WRITE_BYTES8):
            if gated:
                self.pctr_gated_reads += 1
                return 0
            return self.pctr_value(off, 0, self.pctr_pipe())
        if off not in PCTR_DOMAINS or off == 0x450:
            return None
        if gated:
            self.pctr_gated_reads += 1
            return 0
        config, shift = PCTR_DOMAINS[off]
        return self.pctr_value(off, (self.gpu.get(config, 0) >> shift) & 0xFF, self.pctr_pipe())

    def _gpu_write(self, uc, off, size, value, ud):
        self.gpu_touched += 1
        if not self.powered():
            self.gpu_errors.append("GPU register &%x written without power or clock" % off)
            return
        if off == HI_CLOCK_CONTROL and value & 0x1000:      # soft reset
            self.gpu_resets += 1
            self.pctr_events0, self.pctr_time0 = self.events, self.time   # (0.07) counters back to 0
            self.gpu = {off: value}
            self.state = {}
            self.fe_running = self.fe_freeze = self.semaphore = False
            return
        if off == HI_CLOCK_CONTROL and value & 0xF00000 and self.fe_busy():
            self.pctr_busy_pipe_selects += 1      # (0.07) Linux: "to prevent GPU hang"
            self.gpu_errors.append("pixel pipe chosen while a job was on the GPU")
        if off == FE_COMMAND_CONTROL and value & 0x10000:
            if self.fe_running:
                self.gpu_errors.append("front end started while running")
            if self.gpu.get(MC_MMU_FE) != self.pt_pa():
                self.gpu_errors.append("front end started before the MMU was set up")
            self.fe_running = True
            self.fe_starts += 1
            self.pc = self.gpu.get(FE_COMMAND_ADDRESS, 0)
        self.gpu[off] = value

    def area(self, name):
        for a in self.areas.values():
            if a["name"] == name:
                return a
        return None

    def pt_pa(self):
        a = self.area("EtnaRender page table")
        return a["claimed"][0] if a and 0 in a["claimed"] else None

    def screen_pa(self, va):
        """the screen's pages: one run, or (scr_scatter) pairs swapped"""
        page = (va - SCREEN_LOG) >> 12
        if self.scr_scatter:
            page ^= 1
        return SCREEN_PA + (page << 12) + (va & 0xFFF)

    def phys_to_log(self, pa):
        """a physical address in one of our areas -> where it is mapped"""
        if SCREEN_PA <= pa < SCREEN_PA + SCREEN_BYTES:
            page = (pa - SCREEN_PA) >> 12
            if self.scr_scatter:
                page ^= 1
            return SCREEN_LOG + (page << 12) + (pa & 0xFFF)
        for a in self.areas.values():
            for idx, p in a["claimed"].items():
                if p == pa & ~0xFFF and idx in a["mapped"]:
                    return a["base"] + idx * 4096 + (pa & 0xFFF)
        return None

    def fe_word(self, addr):
        if addr >= 0x80000000:
            return None
        cmd = self.area("EtnaRender commands")
        off = addr + self.gpu.get(MC_BASE_FE, 0) - cmd["claimed"][0]
        if not 0 <= off < len(cmd["claimed"]) * 4096 or off & 3:   # (0.17: up to 2 MB)
            return None
        return self.word(cmd["base"] + off)

    def gpu_log(self, addr):
        """a GPU address as the pixel engine reaches it"""
        if addr < 0x80000000:
            return self.phys_to_log(addr + self.gpu.get(MC_BASE_PE, 0))
        pt = self.area("EtnaRender page table")
        if self.gpu.get(MC_MMU_PE) != pt["claimed"][0]:
            return None
        pte = self.word(pt["base"] + ((addr - 0x80000000) >> 12) * 4)
        if pte == pt["claimed"][512]:
            return None                          # the bad page
        return self.phys_to_log(pte + (addr & 0xFFF))

    def gpu_bytes(self, addr, n, data=None):
        """read (or write) n bytes at a GPU address, a page at a time"""
        out = b""
        while n > 0:
            k = min(n, 4096 - (addr & 0xFFF))
            at = self.gpu_log(addr)
            if at is None:
                self.gpu_errors.append("RS through an unmapped page (&%08x)" % addr)
                raise ValueError
            if data is None:
                out += bytes(self.uc.mem_read(at, k))
            else:
                self.uc.mem_write(at, data[:k])
                data = data[k:]
            addr, n = addr + k, n - k
        return out

    def rs_copy(self):
        """(0.06) the resolve engine's copy as the present programs it: a
        linear or 4x4-tiled source (Mesa's layout) to a linear destination,
        the same format, R and B swapped on SWAP_RB; dual pipe mode when
        pipe 1's offset isn't 0"""
        self.rs_copies += 1
        st = self.state
        config, window = st[RS_CONFIG], st[RS_WINDOW_SIZE]
        width, height = window & 0xFFFF, window >> 16
        fmt = config & 0x1F
        bpp = {4: 2, 5: 4, 6: 4}.get(fmt)
        if bpp is None or (config >> 8) & 0x1F != fmt or width & 15:
            self.gpu_errors.append("RS copy not modelled (config &%08x, width %d)" % (config, width))
            return
        sstride, dstride = st[RS_SOURCE_STRIDE], st[RS_DEST_STRIDE]
        tiled = bool(config & 0x80)
        if sstride & 0xC0000000 or dstride & 0xC0000000 or config & 0x4000:
            self.gpu_errors.append("RS copy: supertiled, split or tiled destination: not modelled here")
            return
        ss, ds = sstride & 0x3FFFF, dstride & 0x3FFFF
        if tiled:
            ss >>= 2
        src, dst = st[RS_PIPE_SOURCE_ADDR], st[RS_PIPE_DEST_ADDR]
        if src % (16 * bpp) or dst % (16 * bpp) or ds % (16 * bpp) or (not tiled and ss % (16 * bpp)):
            self.gpu_errors.append("RS copy: off a 16-pixel boundary")
            return
        y1 = st.get(RS_PIPE_OFFSET + 4, 0) >> 16
        rows = height * 2 if y1 else height
        if y1 and y1 != height:
            self.gpu_errors.append("RS copy: pipe 1 doesn't start where pipe 0 ends")
            return
        try:
            for y in range(rows):
                if tiled:
                    row = bytearray(width * bpp)
                    for x in range(0, width, 4):     # a 4x4 tile's row of 4 pixels
                        o = (y // 4) * ss * 4 + (x // 4) * 16 * bpp + (y % 4) * 4 * bpp
                        row[x * bpp:(x + 4) * bpp] = self.gpu_bytes(src + o, 4 * bpp)
                else:
                    row = bytearray(self.gpu_bytes(src + y * ss, width * bpp))
                if config & 0x20000000:
                    row[0::4], row[2::4] = row[2::4], row[0::4]
                self.gpu_bytes(dst + y * ds, width * bpp, bytes(row))
        except ValueError:
            return

    def rs_kick(self):
        self.rs_kicks += 1
        st = self.state
        if st.get(RS_CLEAR_CONTROL, 0) & 0x30000 == 0:
            return self.rs_copy()
        width, height = st[RS_WINDOW_SIZE] & 0xFFFF, st[RS_WINDOW_SIZE] >> 16
        fill, stride = st[RS_FILL_VALUE], st[RS_DEST_STRIDE] & 0xFFFFF
        for pipe in range(2):
            y0 = st.get(RS_PIPE_OFFSET + 4 * pipe, 0) >> 16
            if pipe and not y0:
                break
            for y in range(height):
                row = self.gpu_log(st[RS_PIPE_DEST_ADDR] + (y0 + y) * stride)
                if row is None:
                    self.gpu_errors.append("RS wrote through an unmapped page")
                    return
                self.uc.mem_write(row, struct.pack("<I", fill) * width)

    def run_fe(self, budget=100000):
        """the front end runs until it waits, ends or is frozen"""
        while self.fe_running and not self.fe_freeze and budget > 0:
            budget -= 1
            w = self.fe_word(self.pc)
            if w is None:
                self.gpu_errors.append("FE fetch outside the command memory at &%08x" % self.pc)
                self.fe_freeze = True
                return
            op = w >> 27
            if op == 1:                           # LOAD_STATE
                n = (w >> 16) & 0x3FF or 1024
                for i in range(n):
                    reg = ((w & 0xFFFF) + i) * 4
                    v = self.fe_word(self.pc + 4 + 4 * i)
                    self.state[reg] = v
                    if reg == 0x3808:               # a semaphore token is on its way
                        self.semaphore = True
                    if reg == GL_EVENT:
                        self.events += 1
                        self.gpu[HI_INTR_ACKNOWLEDGE] = self.gpu.get(HI_INTR_ACKNOWLEDGE, 0) | 1 << (v & 31)
                    if reg == RS_KICKER and v == 0xBEEBBEEB:
                        self.rs_kick()
                self.pc += 4 * ((n + 2) & ~1)
            elif op == 2:                         # END
                self.fe_running = False
                self.fe_ends += 1
            elif op == 3:                         # NOP
                self.pc += 8
            elif op == 7:                         # WAIT: idle if the LINK comes back here
                nxt, target = self.fe_word(self.pc + 8), self.fe_word(self.pc + 12)
                if nxt is not None and nxt >> 27 == 8 and target == self.pc:
                    return
                self.pc += 8
            elif op == 8:                         # LINK
                self.pc = self.fe_word(self.pc + 4)
            elif op == 9:                         # STALL with no semaphore: for ever
                if not self.semaphore:
                    self.fe_freeze = True
                    return
                self.semaphore = False
                self.pc += 8
            else:
                self.gpu_errors.append("FE met command &%08x" % w)
                self.fe_freeze = True

    def _code(self, uc, address, size, ud):
        self.hal_clears += 1

    def _counter(self, uc, address, size, ud):
        """(0.16) HAL_CounterRead: 7 ticks (microseconds) a look"""
        self.counter_reads += 1
        self.counter = (self.counter - 7) % getattr(self, "counter_period", 10000)
        uc.reg_write(REGS[0], self.counter)

    def _armop(self, uc, address, size, ud):
        if address == ARMOP_RANGE:
            r0, r1 = uc.reg_read(REGS[0]), uc.reg_read(REGS[1])
            # (0.19) every range clean comes right after a DSB (764369);
            # (0.24) or in a run of them after one (a present's plan)
            self.range_after_dsb.append(self.last_armop in (ARMOP_DSB, ARMOP_RANGE) and self.dsb_seen)
            # (0.19) a range of write-combined pages: a first-claim clean
            if self._wc_range(r0, r1):
                self.wc_cleans.append((r0, r1))
            else:
                self.cache_ranges.append((r0, r1))
        elif address == ARMOP_ALL:
            self.cache_alls += 1
            self.cleans.append("all")
        elif address == ARMOP_DSB:
            self.dsbs += 1
            self.dsb_seen = True
        self.last_armop = address

    def _wc_range(self, start, end):
        """(0.19) all of start..end in an area, mapped not cacheable"""
        for a in self.areas.values():
            if a["base"] <= start < a["base"] + max(a.get("max", 0), a.get("pages", 0) * 4096):
                idx = [(start - a["base"]) // 4096 + i for i in range((end - start + 4095) // 4096)]
                fl = a.get("flags", {})
                if idx and all(i in fl and fl[i] & (1 << 5) for i in idx):
                    return True
        return False

    def gpu_irq(self):
        """run the GPU, then deliver its interrupt if it has one"""
        self.run_fe()
        if self.gpu.get(HI_INTR_ACKNOWLEDGE, 0) & self.gpu.get(HI_INTR_ENBL, 0):
            self.irq()
            return True
        return False

    def irq(self):
        uc = self.uc
        check(self.vector is not None, "the device vector is claimed")
        dev, entry, r12 = self.vector
        saved_svc_sp = uc.reg_read(UC_ARM_REG_SP)
        # (V3DRender 0.34) SVC's r14 and SPSR as the interrupted code had
        # them: the handler runs its C in SVC mode and must put them back
        uc.reg_write(UC_ARM_REG_CPSR, 0x93)
        uc.reg_write(UC_ARM_REG_LR, 0xDEADBEE0)
        uc.reg_write(UC_ARM_REG_SPSR, 0x60000010)
        uc.reg_write(UC_ARM_REG_CPSR, 0x92)            # IRQ mode, IRQs off
        uc.reg_write(UC_ARM_REG_SP, IRQ_STACK + 0xFFF4)  # not 8-aligned on purpose
        uc.reg_write(UC_ARM_REG_LR, RETURN)
        uc.reg_write(REGS[12], r12)
        uc.reg_write(REGS[0], dev)
        self.fault = None
        uc.emu_start(entry, RETURN, count=2_000_000)
        if self.fault:
            raise EmuError(self.fault)
        check(uc.reg_read(UC_ARM_REG_PC) == RETURN, "the interrupt returned")
        check(uc.reg_read(UC_ARM_REG_SP) == IRQ_STACK + 0xFFF4, "the IRQ stack is balanced")
        check(uc.reg_read(UC_ARM_REG_CPSR) & 0x1F == 0x12, "still in IRQ mode")
        uc.reg_write(UC_ARM_REG_CPSR, 0x93)
        check(uc.reg_read(UC_ARM_REG_LR) == 0xDEADBEE0, "SVC's r14 kept through the interrupt")
        check(uc.reg_read(UC_ARM_REG_SPSR) == 0x60000010, "SVC's SPSR kept through the interrupt")
        check(uc.reg_read(UC_ARM_REG_SP) == saved_svc_sp, "SVC's stack balanced")
        uc.reg_write(UC_ARM_REG_SP, saved_svc_sp)

    def event(self, entry, r12, number, mode=0x92):
        """(0.33) EventV calls a claimant: r0 the event, back through lr to
        pass it on; in IRQ mode (the VSync event) or SVC"""
        uc = self.uc
        saved_svc_sp = uc.reg_read(UC_ARM_REG_SP)
        uc.reg_write(UC_ARM_REG_CPSR, 0x93)
        uc.reg_write(UC_ARM_REG_LR, 0xDEADBEE0)
        uc.reg_write(UC_ARM_REG_SPSR, 0x60000010)
        uc.reg_write(UC_ARM_REG_CPSR, mode)
        sp = IRQ_STACK + 0xFFF4 if mode == 0x92 else saved_svc_sp - 0x40
        uc.reg_write(UC_ARM_REG_SP, sp)
        uc.reg_write(UC_ARM_REG_LR, RETURN)
        uc.reg_write(REGS[0], number)
        uc.reg_write(REGS[1], 0x11111111)
        uc.reg_write(REGS[12], r12)
        self.fault = None
        uc.emu_start(entry, RETURN, count=2_000_000)
        if self.fault:
            raise EmuError(self.fault)
        ok = (uc.reg_read(UC_ARM_REG_PC) == RETURN and uc.reg_read(UC_ARM_REG_SP) == sp
              and uc.reg_read(UC_ARM_REG_CPSR) & 0x1F == mode & 0x1F and uc.reg_read(REGS[0]) == number
              and uc.reg_read(REGS[1]) == 0x11111111 and uc.reg_read(REGS[12]) == r12)
        uc.reg_write(UC_ARM_REG_CPSR, 0x93)
        if mode == 0x92:
            ok = ok and uc.reg_read(UC_ARM_REG_LR) == 0xDEADBEE0 and uc.reg_read(UC_ARM_REG_SPSR) == 0x60000010
        uc.reg_write(UC_ARM_REG_SP, saved_svc_sp)
        return ok

    def run_callbacks(self):
        """(0.15) the callbacks asked for come due: SVC mode"""
        cbs, self.callbacks = self.callbacks, []
        for entry, r12 in cbs:
            self.call(entry, {12: r12})

    def ticker(self):
        """(0.07) the OS_CallEvery events come due: each is called in IRQ mode"""
        uc = self.uc
        for every, entry, r12 in list(self.tickers):
            saved_svc_sp = uc.reg_read(UC_ARM_REG_SP)
            uc.reg_write(UC_ARM_REG_CPSR, 0x93)
            uc.reg_write(UC_ARM_REG_LR, 0xDEADBEE0)
            uc.reg_write(UC_ARM_REG_SPSR, 0x60000010)
            uc.reg_write(UC_ARM_REG_CPSR, 0x92)
            uc.reg_write(UC_ARM_REG_SP, IRQ_STACK + 0xFFF4)
            uc.reg_write(UC_ARM_REG_LR, RETURN)
            uc.reg_write(REGS[12], r12)
            self.fault = None
            uc.emu_start(entry, RETURN, count=2_000_000)
            if self.fault:
                raise EmuError(self.fault)
            check(uc.reg_read(UC_ARM_REG_PC) == RETURN and uc.reg_read(UC_ARM_REG_SP) == IRQ_STACK + 0xFFF4
                  and uc.reg_read(UC_ARM_REG_CPSR) & 0x1F == 0x12, "the ticker returned, in IRQ mode, stack balanced")
            uc.reg_write(UC_ARM_REG_CPSR, 0x93)
            check(uc.reg_read(UC_ARM_REG_LR) == 0xDEADBEE0 and uc.reg_read(UC_ARM_REG_SPSR) == 0x60000010,
                  "SVC's r14 and SPSR kept through the ticker")
            uc.reg_write(UC_ARM_REG_SP, saved_svc_sp)

    # -- the OS
    def swi(self, number):
        uc = self.uc
        r = [uc.reg_read(x) for x in REGS[:13]]
        base = number & ~X_BIT
        out = lambda i, v: uc.reg_write(REGS[i], v & 0xFFFFFFFF)
        if base == 0x1E and r[0] == 18:           # OS_Module 18: look a module up by name
            name = self.cstr(r[1])
            self.module_lookups.append(name)
            if name not in self.modules:
                return self._fail(number, 0x102, "Module '%s' not found" % name)
            out(1, 1)
            out(3, 0x20400000)
            return
        if base == 0x5B140 and self.mwc_level:    # (0.39) MWC_Info
            out(8, self.mwc_level)
            return
        if base == 0x5B154 and self.mwc_level:    # (0.39) MWC_CacheOp
            check(r[0] == 4, "MWC_CacheOp 4")
            self.cleans.append("L1s")
            if self.mwc_refuses:
                return self._fail(number, 0x824410, "MWC: a worker didn't answer")
            return
        if base == 0x3A:                          # (0.25) OS_ValidateAddress: RMA and the caller's buffers
            ok = (emu.RMA <= r[0] <= r[1] <= emu.RMA + emu.RMA_SIZE) or (SCRATCH <= r[0] <= r[1] <= SCRATCH + 0x100000)
            self._set_flags(v=False, c=not ok)
            return
        if base == 0x6B:                          # (0.09) OS_MMUControl 2: an ARMop's address
            if self.no_armops or r[0] & 0xFF != 2:
                return self._fail(number, 0x1E6, "OS_MMUControl")
            op = {21: ARMOP_RANGE, 3: ARMOP_THRESHOLD, 0: ARMOP_ALL, 6: ARMOP_DSB}.get(r[0] >> 8)
            if op is None:
                return self._fail(number, 0x1E6, "ARMop %d" % (r[0] >> 8))
            out(0, op)
            return
        if base == 0x58:                          # OS_ReadSysInfo 9,7
            check(r[0] == 9 and r[1] == 7, "OS_ReadSysInfo 9,7")
            out(0, NAME_AT if self.name is not None else 0)
            return
        if base == 0x68:                          # OS_Memory
            reason = r[0] & 0xFF
            if reason == 13:
                self.mem13.append(r[1])
                out(3, {0x00130000: GPU_LOG, 0x020C8000: ANATOP_LOG, 0x020C4000: CCM_LOG,
                        0x020DC000: GPC_LOG, 0x021BC000: OCOTP_LOG, 0x00134000: GPU2D_LOG,
                        0x00A01000: GICD_LOG}[r[1]])
                return
            if reason == 12:
                pages = (r[1] + 4095) // 4096
                if getattr(self, "no_contiguous", False):
                    return self._fail(number, 0x1E7, "No contiguous memory")
                start = self.phys_next
                if self.first_fixed is not None and not r[0] & (1 << 9):
                    start = self.first_fixed           # (always the same first offer)
                if r[0] & (1 << 9):
                    self.asked_from.append(r[4])
                    # from an address up, below a limit (RISC OS 5.29 on):
                    # the first run at or after it, whoever is using it
                    if not self.da25:
                        return self._fail(number, 0x1E6, "OS_Memory 12 flags")
                    check(r[5] == 0 and r[6] == 0xFFFFFFFF and r[7] == 0, "runs asked for below 4 GB")
                    start = max(0, (r[4] - self.ram_base + 4095) // 4096)
                # (pages locked in place, as this module's own are, aren't offered)
                locked = {(pa - self.ram_base) // 4096 for a in self.areas.values() for pa in a["claimed"].values()}
                while True:
                    hit = [p for p in range(start, start + pages) if p in locked]
                    if not hit:
                        break
                    start = max(hit) + 1
                if start + pages > self.ram_top:
                    return self._fail(number, 0x1E7, "No contiguous memory")
                if not r[0] & (1 << 9):
                    # (the recommendation moves on as runs are recommended;
                    # (0.17) a search from an address up doesn't move it)
                    self.phys_next = max(self.phys_next, start + pages + 5)
                self.runs_offered.append((start, pages))
                out(3, start)
                return
            if reason == 64 and self.da25:
                check(r[0] == 64 | 1 << 8 | 1 << 13 and r[2] == 1, "OS_Memory 64: page number in, physical address out")
                page = self.word(r[1])
                self.uc.mem_write(r[1] + 12, struct.pack("<II", (self.ram_base + page * 4096) & 0xFFFFFFFF, 0))
                return
            if reason == 65 and SCRATCH + 0x80000 <= r[1] < SCRATCH + 0x100000:
                # (0.15) a program's memory, for imports: its own pages
                # at physical &38000000 on, unless moved
                page = (r[1] - SCRATCH - 0x80000) // 4096
                pa = self.user_moved.get(page, 0x38000000 + page * 4096) + (r[1] & 4095)
                out(0, pa)
                out(1, 0)
                return
            if reason == 65 and SCREEN_LOG <= r[1] < SCREEN_LOG + SCREEN_BYTES:
                out(0, self.screen_pa(r[1]))
                out(1, 0)
                return
            if reason == 65:
                for a in self.areas.values():
                    i = (r[1] - a["base"]) // 4096
                    if 0 <= i < a["pages"] and i in a["mapped"]:
                        pa = a["claimed"][i] + (r[1] & 4095)
                        out(0, pa)
                        out(1, pa >> 32)
                        return
                return self._fail(number, 0xFC, "bad address")
        if uc.reg_read(UC_ARM_REG_CPSR) & 0x1F == 0x12:
            self.irq_swis += 1
            check(False, "no SWI is made in IRQ mode (&%X)" % base)
        if base == 0x33:                          # (0.15) OS_UpCall
            check(r[0] == 6, "OS_UpCall 6 only")
            self.upcalls.append((r[1], r[2], r[3]))
            if self.upcall_claim:
                out(0, 0)
            return
        if base == 0x1B:                          # OS_SetCallBack
            self.setcallbacks += 1
            return
        if base == 0x54:                          # OS_AddCallBack
            self.callbacks.append((r[0], r[1]))
            return
        if base == 0x5F:                          # OS_RemoveCallBack
            self.callbacks = [c for c in self.callbacks if c != (r[0], r[1])]
            return
        if base == 0x51:                          # OS_ReadMemMapInfo: 2 GB of 4 KB pages
            out(0, 4096)
            out(1, 524288)
            return
        if base == 0x2A:                          # (0.15) OS_ChangeDynamicArea: grow
            a = self.areas.get(r[0])
            check(a is not None and a.get("unmap"), "only the fences' area grows")
            if a["plain"] + r[1] > a["max"]:
                return self._fail(number, 0x1E5, "Not enough memory")
            a["plain"] += r[1]
            out(1, r[1])
            return
        if base == 0x3C:                          # (0.07) OS_CallEvery
            self.tickers.append((r[0], r[1], r[2]))
            return
        if base == 0x3D:                          # OS_RemoveTickerEvent
            before = len(self.tickers)
            self.tickers = [t for t in self.tickers if (t[1], t[2]) != (r[0], r[1])]
            check(len(self.tickers) == before - 1, "a ticker event that was there is removed")
            return
        if base == 0x24:                          # OS_SetVarVal
            self.vars[self.cstr(r[0])] = bytes(self.uc.mem_read(r[1], r[2])).decode("latin-1")
            return
        if base == 0x0D:                          # OS_Find
            if r[0] == 0:
                self.handles.pop(r[1], None)
                return
            name = self.cstr(r[1])
            if (r[0] & 0xC0) == 0x80:
                self.files[name] = b""
            elif name not in self.files:
                if r[0] & 8:
                    return self._fail(number, 0xD6, "File '%s' not found" % name)
                out(0, 0)
                return
            h = 50 + len(self.handles)
            self.handles[h] = name
            out(0, h)
            return
        if base == 0x09 and r[0] == 2:            # OS_Args 2: extent
            out(2, len(self.files[self.handles[r[1]]]))
            return
        if base == 0x0C and r[0] == 1:            # OS_GBPB 1: write at
            name = self.handles[r[1]]
            data = self.files[name]
            check(r[4] == len(data), "the log is appended to")
            self.files[name] = data[:r[4]] + bytes(self.uc.mem_read(r[2], r[3]))
            return
        if base == 0x08 and r[0] == 18:           # OS_File 18: set type
            return
        if base == 0x23:                          # OS_ReadVarVal
            val = self.vars.get(self.cstr(r[0]))
            if val is None:
                return self._fail(number, 0x124, "System variable not found")
            self.uc.mem_write(r[1], val.encode())
            out(2, len(val))
            return
        if base == 0x66 and r[0] == 2 and r[1] == 2:   # the screen's area: its flags
            out(2, SCREEN_BYTES)
            out(3, SCREEN_LOG)
            out(4, 0 if self.scr_cached else 0x30)   # bit 5: not cacheable
            return
        if base == 0x66:                          # OS_DynamicArea
            return self.dynamic_area(number, r, out)
        if base == 0x31:                          # OS_ReadVduVariables
            self.vdu_reads += 1
            s = self.scr
            known = {0: s["flags"], 3: s["ncolour"], 6: s["stride"], 9: s["log2bpp"],
                     11: s["w"] - 1, 12: s["h"] - 1, 148: s["start"]}
            i = 0
            while True:
                v = self.word(r[0] + 4 * i)
                if v == 0xFFFFFFFF:
                    break
                check(v in known, "VDU variable %d is modelled" % v)
                self.uc.mem_write(r[1] + 4 * i, struct.pack("<I", known.get(v, 0) & 0xFFFFFFFF))
                i += 1
            return
        if base == 0x42:                          # OS_ReadMonotonicTime
            self.time += 1
            out(0, self.time)
            return
        if base == 0x400F2:                       # Wimp_ReadSysInfo 5
            out(0, self.task)
            return
        if base == 0x7A:                          # OS_Hardware
            if r[8] == 1:
                check(r[9] in (3, 21), "OS_Hardware 1 looks up HAL_IRQClear or (0.16) HAL_CounterRead")
                if r[9] == 21:
                    if getattr(self, "no_counter", False):
                        return self._fail(number, 0x1E6, "No such HAL routine")
                    out(0, HAL_COUNTER)
                    out(1, 0x5C5C5C5C)
                    return
                if getattr(self, "no_hal_clear", False):
                    return self._fail(number, 0x1E6, "No such HAL routine")
                out(0, HAL_CLEAR)
                out(1, 0x5B5B5B5B)
            elif r[9] in (19, 20):                # (0.16) HAL_CounterRate, HAL_CounterPeriod
                out(0, getattr(self, "counter_rate", 1000000) if r[9] == 19 else getattr(self, "counter_period", 10000))
            else:
                self.hal_calls.append((r[9], r[0]))
            return
        if base == 0x4B:                          # OS_ClaimDeviceVector
            if getattr(self, "no_vector", False):
                return self._fail(number, 0x1E6, "Bad device number")
            self.vector = (r[0], r[1], r[2])
            return
        if base == 0x4C:
            check(self.vector == (r[0], r[1], r[2]), "the same vector is released")
            self.vector = None
            return
        if base == 0x39:                          # OS_SWINumberFromString
            name = self.cstr(r[1])
            self.swi_names.append(name)
            if self.mwc_level and name in ("MWC_Info", "MWC_CacheOp"):
                out(0, 0x5B140 if name == "MWC_Info" else 0x5B154)
                return
            if getattr(self, "no_risc3d", False) or getattr(self, "no_swi_names", False) \
               or name != "RISC3D_Register":
                return self._fail(number, 0x1E6, "SWI name not known")
            out(0, 0x5AF81)
            return
        if base == 0x42680:                       # TaskManager_TaskNameFromHandle
            if r[0] not in self.task_names:
                return self._fail(number, 0x1E6, "Bad task handle")
            uc.mem_write(NAME_AT + 0x100, self.task_names[r[0]].encode() + b"\r")
            out(0, NAME_AT + 0x100)
            return
        if base == 0xC3D01:                       # RISC3D's old, provisional number
            check(False, "the provisional RISC3D_Register (&C3D01) isn't called any more")
            return self._fail(number, 0x1E6, "SWI &C3D01 not known")
        if base == 0x5AF81:                       # RISC3D_Register (a stand-in RISC3D)
            if getattr(self, "no_risc3d", False):
                return self._fail(number, 0x1E6, "SWI &5AF81 not known")
            if r[0] == 0:
                self.risc3d = dict(entry=r[1], r12=r[2], name=self.cstr(r[3]),
                                   flags=r[4], ioctl=r[5], drm=self.cstr(r[6]))
            else:
                check(self.risc3d and self.risc3d["entry"] == r[1], "deregisters what it registered")
                self.risc3d = None
            return
        if base in (0xD4, 0xD8):                  # OS_ConvertHex8 / Cardinal4
            s = ("%08X" % r[0]) if base == 0xD4 else str(r[0])
            uc.mem_write(r[1], s.encode() + b"\0")
            out(0, r[1])
            return
        return super().swi(number)

    def dynamic_area(self, number, r, out):
        reason = r[0]
        if reason == 0 and not r[4] & (1 << 20):
            # (0.15) an ordinary area: the published fences'
            check(r[8] and self.cstr(r[8]) == "EtnaRender fences" and r[4] & 0xF == 1 and r[4] & (1 << 7),
                  "an ordinary area: the fences', user read-only, not draggable")
            if getattr(self, "no_plain_area", False):
                return self._fail(number, 0x1E5, "Not enough memory")
            n = 300 + len(self.areas) + getattr(self, "area_serial", 0)
            self.area_serial = getattr(self, "area_serial", 0) + 1
            size = (r[5] + 0xFFFFF) & ~0xFFFFF
            self.uc.mem_map(self.area_next, size)
            self.areas[n] = dict(base=self.area_next, pages=0, claimed={}, mapped={}, flags={},
                                 name=self.cstr(r[8]), max=r[5], plain=r[2], unmap=size)
            out(1, n)
            out(3, self.area_next)
            self.area_next += size
            return
        if reason == 0:
            check(r[4] & (1 << 20) and r[4] & (1 << 8), "a PMP with specific pages")
            n = 300 + len(self.areas) + getattr(self, "area_serial", 0)
            self.area_serial = getattr(self, "area_serial", 0) + 1
            size = (r[5] + 0xFFFFF) & ~0xFFFFF
            if size > getattr(self, "space", 0x20000000):
                return self._fail(number, 0x1E5, "Not enough address space")
            # (RISC OS 5.30: an area's maximum is clamped, 128 MB unless raised)
            got = min(r[5], self.da_clamp) if self.da_clamp else r[5]
            self.areas[n] = dict(base=self.area_next, pages=r[9], claimed={}, mapped={},
                                 flags={}, name=self.cstr(r[8]), max=got)
            out(1, n)
            out(3, self.area_next)
            out(5, got)
            self.area_next += size
            return
        if reason == 25:
            # PMP_GetPages on the free pool, by physical page: index -1
            # for a page that isn't the pool's
            if not self.da25:
                return self._fail(number, 0x1E6, "OS_DynamicArea 25")
            check(r[1] == 6, "the free pool is asked")
            claimed = {(pa - self.ram_base) // 4096 for a in self.areas.values() for pa in a["claimed"].values()}
            for k in range(r[3]):
                e = r[2] + 16 * k
                page = self.word(e + 4)
                taken = page in self.busy or page in claimed
                self.uc.mem_write(e, struct.pack("<I", 0xFFFFFFFF if taken else page))
            return
        if reason == 8:                           # the clamps: r2 for areas of a given size
            if getattr(self, "no_clamp_call", False):
                return self._fail(number, 0x1E6, "Unknown OS_DynamicArea reason")
            old = self.da_clamp
            if r[2]:
                self.da_clamp = 0 if r[2] == 0xFFFFFFFF else r[2]
                self.clamp_sets.append(r[2])
            out(2, old if old else 0xFFFFFFFF)
            return
        if reason == 1 and self.areas.get(r[1], {}).get("unmap"):
            a = self.areas.pop(r[1])
            self.uc.mem_unmap(a["base"], a["unmap"])
            return
        if reason == 1:
            a = self.areas.pop(r[1])
            check(not a["mapped"] and not a["claimed"], "an area is empty when removed (%s)" % a["name"])
            return
        a = self.areas[r[1]]
        for i in range(r[3]):
            e = r[2] + 12 * i
            idx, page, flags = self.word(e), self.word(e + 4), self.word(e + 8)
            if reason == 21:
                if page == 0xFFFFFFFF:
                    check(idx not in a["mapped"], "a mapped page isn't released")
                    a["claimed"].pop(idx, None)
                else:
                    check(flags & (1 << 15), "pages are locked")
                    check(idx not in a["claimed"], "a page isn't claimed twice")
                    if page == 0xFFFFFFFE:      # the kernel picks: scattered
                        pa = 0x18000000 + ((idx * 7919 + r[1] * 101) % 60000) * 4096
                        if getattr(self, "high_memory", False):
                            pa += 0x100000000    # beyond 4 GB
                    else:
                        pa = self.ram_base + page * 4096
                    a["claimed"][idx] = pa
            elif reason == 22:
                addr = a["base"] + idx * 4096
                if page == 0xFFFFFFFF:
                    if idx in a["mapped"]:
                        del a["mapped"][idx]
                        self.uc.mem_unmap(addr, 4096)
                else:
                    check(idx in a["claimed"], "a mapped page was claimed")
                    a["flags"][idx] = flags
                    a["mapped"][idx] = idx
                    self.uc.mem_map(addr, 4096)
                    self.uc.mem_write(addr, b"\xAA" * 4096)
            else:
                return self._fail(number, 0x1E6, "OS_DynamicArea %d" % reason)


def initialise(mod, tail, max_steps=20_000_000):
    """RISC OS passes the command tail in r10. (0.04) The module starts
    the GPU when a program first uses it; the tests written for 0.01 to
    0.03 expect it started at load, so they get the Early option unless
    the tail says FirstUse (which is taken out) or Raw."""
    m = mod.m
    if "FirstUse" in tail:
        tail = tail.replace("FirstUse", "").strip()
    elif tail != "Raw":
        tail = (tail + " Early").strip()
    else:
        tail = ""
    t = SCRATCH + 0x1000
    m.uc.mem_write(t, tail.encode() + b"\0")
    keep = {7: 0x7007, 8: 0x8008, 9: 0x9009, 11: 0xB00B}
    out, v, _ = m.call(mod.base + mod.init, {10: t, 12: m.pw, **keep}, max_steps=max_steps)
    for i, val in keep.items():
        check(out[i] == val, "initialisation keeps r%d" % i)
    return m.cstr(out[0] + 4) if v else None


DATA = None
ARG = SCRATCH + 0x3000
BUF = SCRATCH + 0x4000


def load(tail="NoWFI", **kw):
    m = IMX6(**kw)
    mod = Module(m, DATA, 0x20010000)
    r = initialise(mod, tail)
    # (0.24) the load measures a present clean's costs (RMA, by range and
    # whole): the tests below count from after it
    m.load_cleans = (len(m.cache_ranges), m.cache_alls)
    m.cache_ranges, m.cache_alls = [], 0
    return m, mod, r


def ioc(direction, nr, size):
    return direction << 30 | size << 16 | ord("d") << 8 | (0x40 + nr)


def ioctl(mod, f, request, data):
    mod.m.uc.mem_write(ARG, data)
    out, e = mod.swi(3, {0: f, 1: request, 2: ARG})
    check(e is None, "EtnaRender_Ioctl raises no error (%s)" % e)
    r = out[0] - (1 << 32) if out[0] & 0x80000000 else out[0]
    return r, bytes(mod.m.uc.mem_read(ARG, len(data)))


def get_param(mod, f, p):
    r, d = ioctl(mod, f, ioc(3, 0, 16), struct.pack("<IIQ", 0, p, 0))
    return r, struct.unpack("<IIQ", d)[2]


def new_bo(mod, f, size):
    r, d = ioctl(mod, f, ioc(3, 2, 16), struct.pack("<QII", size, 0x20000, 0))
    h = struct.unpack("<QII", d)[2]
    r2, d = ioctl(mod, f, ioc(3, 3, 16), struct.pack("<IIQ", h, 0, 0))
    return r or r2, h, struct.unpack("<IIQ", d)[2]


def submit(mod, f, words, bos=(), relocs=(), exec_state=0):
    m = mod.m
    stream = struct.pack("<%dI" % len(words), *words)
    m.uc.mem_write(BUF, stream)
    bo_at, rel_at = BUF + 0x2000, BUF + 0x3000
    m.uc.mem_write(bo_at, b"".join(struct.pack("<IIQ", fl, h, 0) for fl, h in bos) or b"\0")
    m.uc.mem_write(rel_at, b"".join(struct.pack("<IIQI4x", so, i, ro, 0) for so, i, ro in relocs) or b"\0")
    a = struct.pack("<IIIIIIQQQIiQII", 0, 0, exec_state, len(bos), len(relocs), len(stream),
                    bo_at, rel_at, BUF, 0, 0, 0, 0, 0)
    r, d = ioctl(mod, f, ioc(3, 6, len(a)), a)
    return r, struct.unpack_from("<I", d)[0]


def wait_fence(mod, f, fence, cs=None):
    m = mod.m
    if cs is None:
        a = struct.pack("<IIIIqq", 0, fence, 1, 0, 0, 0)        # NONBLOCK
    else:
        t = m.time + cs
        a = struct.pack("<IIIIqq", 0, fence, 0, 0, t // 100, (t % 100) * 10_000_000)
    return ioctl(mod, f, ioc(1, 7, len(a)), a)[0]


NOP = 3 << 27
HANG_WORDS = 20              # struct etna_hang, in words
STAT_POLLED = 56             # struct etna_stats: polled, polled_events, busy_cs


def load_state(reg, *values):
    w = [1 << 27 | len(values) << 16 | reg >> 2, *values]
    return w + [0] * (len(w) & 1)


def refusals():
    # not a Cortex-A9 (a Pi 4, a Titanium ...): refused with nothing touched
    m, mod, err = load(a9=False)
    check(err and "i.MX6" in err, "refuses on another processor: %s" % err)
    check(not m.mem13 and m.touched == 0 and m.gpu_touched == 0, "... without touching anything")
    check(0x58 not in m.swis, "... or asking anything")
    check(not m.heap and not m.areas and m.vector is None and m.risc3d is None, "... or keeping anything")
    # a Cortex-A9 that isn't an i.MX6 by name (a PandaBoard)
    for name in ("PandaBoard ES", "Raspberry Pi 2", None, ""):
        m, mod, err = load(name=name)
        check(err and "i.MX6" in err and not m.mem13 and m.touched == 0 and m.gpu_touched == 0,
              "refuses on a Cortex-A9 called %r, untouched" % name)
    # (0.05) R-Comp's ROM on the ARMX6 gives no name (OS_ReadSysInfo 9,7
    # returns 0): its IMXVideo module is taken instead, before any hardware
    for name in (None, ""):
        m = IMX6(name=name)
        m.modules = {"IMXVideo"}
        mod = Module(m, DATA, 0x20010000)
        err = initialise(mod, "NoWFI Log L")
        check(err is None, "starts with no name (%r) and IMXVideo loaded: %s" % (name, err))
        check(m.module_lookups == ["IMXVideo"], "... having asked for IMXVideo by name")
        check("recognised by: no name, but the IMXVideo module is there" in m.files["L"].decode(), "... and logged so")
        check(mod.finalise() is None, "... and stops")
    # a name that isn't an i.MX6's, even with IMXVideo there: refused
    m = IMX6(name="PandaBoard ES")
    m.modules = {"IMXVideo"}
    mod = Module(m, DATA, 0x20010000)
    err = initialise(mod, "NoWFI")
    check(err and "i.MX6" in err and m.touched == 0 and not m.mem13, "a wrong name with IMXVideo: refused, untouched")
    # IMXVideo there, but not a Cortex-A9: refused before it is asked about
    m = IMX6(a9=False, name=None)
    m.modules = {"IMXVideo"}
    mod = Module(m, DATA, 0x20010000)
    err = initialise(mod, "NoWFI")
    check(err and not m.module_lookups and m.touched == 0, "not an A9: refused before IMXVideo is asked about")
    # IMXVideo there, no name, but the identity register says no i.MX6 3D
    m = IMX6(name=None, digprog=0x00600002)
    m.modules = {"IMXVideo"}
    mod = Module(m, DATA, 0x20010000)
    err = initialise(mod, "NoWFI")
    check(err and m.gpu_touched == 0, "no name, IMXVideo, but a SoloLite: refused, GPU untouched")
    # the names taken
    for name in ("ARMX6", "iMx6", "i.MX6 Quad", "Wandboard Quad", "Freescale i.MX 6"):
        m, mod, err = load(name=name)
        check(err is None, "starts on %r: %s" % (name, err))
        check(mod.finalise() is None, "... and stops")
    # Force: the name isn't asked about, the i.MX6's identity register is
    m, mod, err = load("NoWFI Force", name="PandaBoard ES", digprog=0x00410000)
    check(err and "i.MX6" in err, "Force on something else: the identity register refuses")
    check(m.mem13 == [0x020C8000, 0x020C4000, 0x020DC000] and m.gpu_touched == 0,
          "... having read only that (%s)" % [hex(x) for x in m.mem13])
    check(not m.anatop_writes and not m.ccm_writes and not m.gpc_writes, "... and written nothing")
    m, mod, err = load("force NoWFI", name="Something new", digprog=0x00610003)
    check(err is None, "Force on an i.MX6 DualLite with an unknown name starts: %s" % err)
    mod.finalise()
    # an i.MX6 Solo Lite (&60): no 3D core
    m, mod, err = load(digprog=0x00600002)
    check(err and "i.MX6" in err and m.gpu_touched == 0, "refuses an i.MX6 SoloLite, GPU untouched")
    # a GPU that doesn't answer
    m = IMX6()
    m.model = 0
    mod = Module(m, DATA, 0x20010000)
    err = initialise(mod, "NoWFI")
    check(err and "Vivante" in err, "no core: %s" % err)
    check(not m.heap and not m.areas and m.vector is None and m.risc3d is None, "... everything given back")
    # MMU version 2
    m = IMX6()
    m.minor1 |= 0x10000000
    mod = Module(m, DATA, 0x20010000)
    err = initialise(mod, "NoWFI")
    check(err and "version 2" in err, "MMU version 2: %s" % err)
    check(not m.heap and not m.areas and m.vector is None, "... everything given back")
    # the power controller never answers
    m = IMX6()
    m.pup_stuck = True
    mod = Module(m, DATA, 0x20010000)
    err = initialise(mod, "NoWFI", max_steps=400_000_000)     # (10 ms of delay loop)
    check(err and "power" in err and m.gpu_touched == 0, "power-up never finishes: %s" % err)
    # no contiguous memory; memory beyond 4 GB
    m = IMX6()
    m.no_contiguous = True
    mod = Module(m, DATA, 0x20010000)
    err = initialise(mod, "NoWFI")
    check(err and "contiguous" in err and not m.areas and not m.heap, "no contiguous memory: %s" % err)
    m = IMX6()
    m.high_memory = True
    mod = Module(m, DATA, 0x20010000)
    err = initialise(mod, "NoWFI")
    check(err and "4 GB" in err and not m.areas and not m.heap, "bad page beyond 4 GB: %s" % err)


def counters(m, mod, d):
    """(0.07) RISC3D's reason 7: the GPU's performance counters"""
    out, e = mod.swi(1, {0: 0})
    fd = out[0]
    # the GPU idle first (what earlier tests left finished)
    r, fence = submit(mod, fd, [NOP, 0])
    for i in range(20):
        m.gpu_irq()
        if wait_fence(mod, fd, fence) == 0:
            break
    check(wait_fence(mod, fd, fence) == 0, "counters: the GPU idle to start with")
    def r7(r1, r2=0, r3=0):
        o, v, _ = m.call(d["entry"], {0: 7, 1: r1, 2: r2, 3: r3, 12: d["r12"]})
        return o, (m.word(o[0]) if v else None)
    o, e = r7(0, 0)
    check(e is None and m.cstr(o[0]) == "HI-TOTAL_READ_BYTES8" and "(Mesa: hi-total-read-bytes)" in m.cstr(o[1]),
          "reason 7 list: event 0 (%s / %s)" % (m.cstr(o[0]), m.cstr(o[1]) if e is None else ""))
    o, e = r7(0, 46)
    check(e is None and m.cstr(o[0]) == "MC-TOTAL_WRITE_REQ_8B_FROM_PIPELINE", "... event 46")
    o, e = r7(0, 47)
    check(e == 0x82400C, "... past the last (47): an error (&%X)" % (e or 0))
    names = {}
    for ev in range(47):
        o, e = r7(0, ev)
        names[m.cstr(o[0])] = ev
    cyc, drawn, shc = names["HI-TOTAL_CYCLES"], names["PE-PIXEL_COUNT_DRAWN_BY_COLOR_PIPE"], names["SH-SHADER_CYCLES"]
    check(len(names) == 47 and (cyc, drawn, shc) == (2, 9, 11), "47 events, all named differently")
    buf = SCRATCH + 0x7800
    m.uc.mem_write(buf, b"\xEE" * 400)
    o, e = r7(2, buf, 400)
    check(e is None and o[3] == 400 and struct.unpack_from("<I", bytes(m.uc.mem_read(buf, 4)))[0] == 0,
          "read, nothing chosen: count 0, 400 bytes")
    o, e = r7(3)
    check(e == 0x82400E, "an unknown reason 7 call: an error")

    # chosen by a task
    task_before = m.task
    m.task = 0x5555                     # (not the files' owner)
    sel = SCRATCH + 0x7C00
    m.uc.mem_write(sel, struct.pack("<3I", cyc, drawn, shc))
    o, e = r7(1, sel, 3)
    check(e is None and len(m.tickers) == 1 and m.tickers[0][0] == 4, "select 3: the ticker, every 5 cs (%s)" % m.tickers)
    check(not m.gpu.get(PM_POWER_CONTROLS, 0) & 1, "... module clock gating off while counting")
    t0 = m.time
    for i in range(3):
        r, fence = submit(mod, fd, [NOP, 0])
        m.gpu_irq()
        check(r == 0 and wait_fence(mod, fd, fence, 10) == 0, "a job while counting")
    o, e = r7(2, buf, 400)
    blk = bytes(m.uc.mem_read(buf, 400))
    count, = struct.unpack_from("<I", blk)
    events = struct.unpack_from("<3I", blk, 4)
    task, now = struct.unpack_from("<IQ", blk, 132)
    vals = struct.unpack_from("<3Q", blk, 144)
    check(o[3] == 400 and count == 3 and events == (cyc, drawn, shc) and task == 0x5555,
          "read: 3 events, the task (%d %s &%X)" % (count, events, task))
    check(vals[1] == 3 * (pctr_step(0x454, 2, 0) + pctr_step(0x454, 2, 1)), "... pixels drawn, both pipes (%d)" % vals[1])
    check(vals[2] == 3 * pctr_step(0x45C, 4, 0), "... shader cycles (%d)" % vals[2])
    check(0 < vals[0] <= (m.time - t0) * 5_280_000 and now == (m.time) * 10_000_000,
          "... core cycles, and the clock (%d, %d)" % (vals[0], now))
    m.ticker()
    o, e = r7(2, buf, 400)
    check(struct.unpack_from("<Q", bytes(m.uc.mem_read(buf + 152, 8)))[0] == vals[1], "the ticker looked; the totals still right")
    m.uc.mem_write(sel, struct.pack("<I", 47))
    check(r7(1, sel, 1)[1] == 0x82400D, "select an event past the last: an error")
    check(r7(1, sel, 33)[1] == 0x82400D, "select 33: an error")
    check(r7(1, 0, 2)[1] == 0x82400D, "select from nowhere: an error")
    m.uc.mem_write(sel, struct.pack("<3I", cyc, drawn, shc))
    # another task ending leaves them; the selecting task's end stops them
    m.call(mod.base + mod.service, {0: 0, 1: 0x53, 2: 0x1234, 12: m.pw})
    check(len(m.tickers) == 1, "another task's end: still counting")
    m.call(mod.base + mod.service, {0: 1, 1: 0x53, 2: 0x5555, 12: m.pw})
    check(len(m.tickers) == 1, "the task starting a program within itself: still counting")
    m.call(mod.base + mod.service, {0: 0, 1: 0x53, 2: 0x5555, 12: m.pw})
    o, e = r7(2, buf, 400)
    check(struct.unpack_from("<I", bytes(m.uc.mem_read(buf, 4)))[0] == 0,
          "the task's end: stopped (the ticker stays: (0.15) it runs while the GPU is set up)")
    check(m.gpu.get(PM_POWER_CONTROLS, 0) & 1, "... clock gating on again")

    # from the command line: by name or number, kept through closedowns
    m.task = task_before
    check(mod.command("EtnaRender", "counters 2 pe-pixel_count_drawn_by_color_pipe", 3) is None, "*EtnaRender counters <events>")
    check(len(m.tickers) == 1, "... counting")
    r, fence = submit(mod, fd, [NOP, 0])
    m.gpu_irq()
    wait_fence(mod, fd, fence, 10)
    m.call(mod.base + mod.service, {0: 0, 1: 0x53, 2: 0x5555, 12: m.pw})
    m.output = ""
    check(mod.command("EtnaRender", "counters", 1) is None
          and "2 HI-TOTAL_CYCLES: " in m.output
          and "9 PE-PIXEL_COUNT_DRAWN_BY_COLOR_PIPE: %d\n" % (pctr_step(0x454, 2, 0) + pctr_step(0x454, 2, 1)) in m.output,
          "*EtnaRender counters: the totals\n" + m.output)
    m.output = ""
    mod.command("EtnaRender")
    check("Counters:              2 events counting" in m.output, "*EtnaRender: the counters")
    m.output = ""
    check(mod.command("EtnaRender", "counters list", 2) is None
          and "46 MC-TOTAL_WRITE_REQ_8B_FROM_PIPELINE: [MC]" in m.output and m.output.count("\n") == 47,
          "*EtnaRender counters list")
    check(mod.command("EtnaRender", "counters NOSUCH", 2) == "There is no such EtnaRender counter event", "a name that isn't one")
    check(mod.command("EtnaRender", "counters 47", 2) == "There is no such EtnaRender counter event", "a number past the last")
    check((mod.command("EtnaRender", "frogs", 1) or "").startswith("Syntax: *EtnaRender"), "*EtnaRender frogs: syntax")
    check(mod.command("EtnaRender", "counters " + " ".join(["1"] * 33), 34) is not None, "33 events: refused")
    check(mod.command("EtnaRender", "counters off", 2) is None and len(m.tickers) == 1, "*EtnaRender counters off")
    m.output = ""
    mod.command("EtnaRender", "counters", 1)
    check("No counters are counting" in m.output, "... nothing counting")
    check(m.pctr_gated_reads == 0 and m.pctr_busy_pipe_selects == 0, "no counter read gated, no pipe chosen while busy")
    check(not m.gpu_errors, "the GPU saw nothing wrong: %s" % m.gpu_errors[:3])
    # leaving it counting: the module's end takes the ticker away
    mod.command("EtnaRender", "counters 2", 2)
    check(len(m.tickers) == 1, "counting again (for the module's end)")
    check(mod.swi(2, {0: fd})[1] is None, "the file closed")
    m.fe_auto = True                    # (the front end runs by itself when the module goes)


def main():
    global DATA
    DATA = open(sys.argv[1], "rb").read()
    refusals()

    m, mod, err = load()
    check(mod.title == "EtnaRender", "title")
    check(err is None, "initialises: %s" % err)
    if err:
        return
    # power: the PU supply set to the SoC supply's target; the power-up
    # asked for; the 3D core's clock on, the others as they were
    check((m.anatop[0x140] >> 9) & 0x1F == 16 and m.anatop[0x140] & 0x1F == 16
          and (m.anatop[0x140] >> 18) & 0x1F == 16, "PU supply on at the SoC supply's target")
    check(len(m.anatop_writes) == 1, "one write to the supply register")
    check(m.gpc[0x260] & 1 and (0, 0x00100002) in m.gpc_writes and not m.gpc[0] & 2,
          "power-up requested and seen to finish")
    check(m.ccm[0x6C] == 0x0CF00000, "CCGR1: gpu3d on, gpu2d as it was (&%08X)" % m.ccm[0x6C])
    check(m.ccm[0x74] == 0x0F000300 and m.ccm[0x80] == 3, "CCGR3 and CCGR6 as they were")
    # the clock sources as Linux sets them on a Quad: the core's as it was
    # here (mmdc_ch0_axi), the shaders' from pll3_pfd0 (720 MHz, the
    # chip's default) to pll2_pfd1 (594 MHz); dividers and the rest kept
    check(m.ccm[0x18] == 0x0C020204, "CBCMR: shaders from pll2_pfd1 (&%08X)" % m.ccm[0x18])
    w = m.ccm_writes
    i = w.index((0x18, 0x0C020204))
    check([o for o, v in w].count(0x18) == 1, "CBCMR written once")
    check(i > 0 and w[i - 1][0] == 0x6C and not w[i - 1][1] & 0x0C000000,
          "the 3D clock was gated off for the change")
    during = [v for o, v in m.ccm_writes if o == 0x6C and v & 0x0C000000][0]
    check(during & 0x0F000000 == 0x0F000000, "both GPU clocks on while the domain came up")
    check(m.mem13 == [0x020C8000, 0x020C4000, 0x020DC000, 0x00130000], "the four blocks mapped")
    check(not m.gpu_errors, "the GPU wasn't touched without power: %s" % m.gpu_errors[:2])
    check(m.gpu_resets == 1 and m.gpu.get(HI_INTR_ENBL) == 0xFFFFFFFF, "the core reset and set up")
    check(m.gpu.get(HI_AXI_CONFIG) == 0x2200, "AXI cache attributes (the i.MX6 lock-up fix)")
    check(not m.fe_running, "the front end waits for the first job")

    # memory
    bo_area, pt, cmd = (m.area("EtnaRender buffers"), m.area("EtnaRender page table"),
                        m.area("EtnaRender commands"))
    check(bo_area and bo_area["pages"] == 65536 and not bo_area["claimed"], "256 MB of buffer space, none claimed")
    check(pt and len(pt["mapped"]) == 513 and all(pt["claimed"][i] == pt["claimed"][0] + i * 4096
                                                   for i in range(512)), "2 MB page table, contiguous, + bad page")
    check(cmd and len(cmd["mapped"]) == 512 and all(cmd["claimed"][i] == cmd["claimed"][0] + i * 4096
                                                     for i in range(512)), "(0.17) 2 MB command memory, contiguous")
    check(all(fl & 0xF == 2 and fl & 0x20 for a in (pt, cmd) for fl in a["flags"].values()),
          "both privileged-only and not cached")
    bad = pt["claimed"][512]
    check(m.word(pt["base"]) == bad and m.word(pt["base"] + 0x1FFFFC) == bad, "the table is full of the bad page")
    check(m.word(pt["base"] + 0x200000) == 0xDEAD55AA, "the bad page is marked as Linux's")
    print("  page table at physical &%X, command memory at &%X" % (pt["claimed"][0], cmd["claimed"][0]))

    # the vector and RISC3D
    check(m.vector and m.vector[0] == 41 and (1, 41) in m.hal_calls, "device 41 claimed and enabled")
    d = m.risc3d
    check(d is not None and d["flags"] == 0xFE9 and d["ioctl"] == 0x5B043 and d["drm"] == "etnaviv",
          "registered with RISC3D (&5AF81) as a DRM device with hardware text, statistics, counters (%s)" % d)
    check(m.swi_names == ["RISC3D_Register"], "RISC3D's SWI found by name")

    out, e = mod.swi(0)
    check(e is None and out[0] == 40 and out[1] == 0x2000 and out[2] == 0x5108, "EtnaRender_Info")
    check(out[3] == 132000000, "core clock from CBCMR: 528 MHz / 4 = %d" % out[3])
    check(out[4] == 256 << 20 and out[5] == 0 and out[6] == 0 and m.cstr(out[7]) == "etnaviv", "... sizes, name")
    stats = out[8]
    stat = lambda i: m.word(stats + 4 * i)

    # RISC3D's calls
    o, v, _ = m.call(d["entry"], {0: 0, 12: d["r12"]})
    check(not v and o[0] == 1 and o[1] == 0 and o[2] == 0, "RISC3D open -> a file")
    f = o[0]
    o, v, _ = m.call(d["entry"], {0: 3, 12: d["r12"]})
    check(not v and o[0] == 0, "RISC3D describe -> 0, on a GPU")
    o, v, _ = m.call(d["entry"], {0: 2, 1: f, 12: d["r12"]})
    check(v, "RISC3D sync refused (no command stream)")
    o, v, _ = m.call(d["entry"], {0: 5, 1: 0xFFFFFFFF, 12: d["r12"]})
    check(v, "RISC3D desktop 2D refused (not offered)")
    # hardware (reason 4): label, tab, value lines; the size in r2
    hw = SCRATCH + 0x6000
    m.uc.mem_write(hw, b"\xEE" * 512)
    o, v, _ = m.call(d["entry"], {0: 4, 1: hw, 2: 256, 12: d["r12"]})
    text = m.cstr(hw)
    check(not v and o[2] == len(text) + 1, "RISC3D hardware: %d bytes" % o[2])
    check(text == "GPU\tVivante GC2000, revision 5108\nClock\t132 MHz core, 594 MHz shaders\n"
          "GPU memory\t0 KB in use of 262144 KB\nInterrupt\tdevice 41\n", "... says %r" % text)
    m.uc.mem_write(hw, b"\xEE" * 512)
    o2, v, _ = m.call(d["entry"], {0: 4, 1: hw, 2: 10, 12: d["r12"]})
    check(not v and o2[2] == o[2] and bytes(m.uc.mem_read(hw, 12)) == b"GPU\tVivan\0\xEE\xEE",
          "... cut to a small buffer, ended, nothing beyond it")
    o2, v, _ = m.call(d["entry"], {0: 4, 1: hw, 2: 0, 12: d["r12"]})
    check(not v and o2[2] == o[2] and m.uc.mem_read(hw, 1) == b"G", "... and nothing written to none")

    # requests
    check(get_param(mod, f, 1) == (0, 0x2000) and get_param(mod, f, 2) == (0, 0x5108), "GET_PARAM model, revision")
    check(get_param(mod, f, 0x15) == (0, 2), "two pixel pipes")
    check(get_param(mod, f, 0x1B) == (0, 0xFFFFFFFFFFFFFFFF), "no softpin")
    out, e = mod.swi(3, {0: 9, 1: ioc(3, 0, 16), 2: ARG})
    check(e and "file" in e, "a bad file is an error: %s" % e)
    name_at = BUF + 0x100
    r, dv = ioctl(mod, f, 3 << 30 | 36 << 16 | ord("d") << 8, struct.pack("<iiiIIIIII", 0, 0, 0, 15, name_at, 0, 0, 0, 0))
    check(r == 0 and struct.unpack_from("<iii", dv) == (1, 4, 0) and m.cstr(name_at)[:7] == "etnaviv",
          "DRM version: etnaviv 1.4")

    # a buffer: in the buffers area, readable and writable by programs, in the page table
    r, h, addr = new_bo(mod, f, 3 * 4096)
    check(r == 0 and h == 1 and addr == bo_area["base"], "a buffer at the area's start (&%X)" % addr)
    check(sorted(bo_area["mapped"]) == [0, 1, 2], "three pages claimed and mapped")
    check(all(bo_area["flags"][i] & 0xF == 0 and bo_area["flags"][i] & 0x20 for i in range(3)),
          "user read/write, not cached")
    check(bytes(m.uc.mem_read(addr, 3 * 4096)) == bytes(3 * 4096), "zeroed")
    check([m.word(pt["base"] + 4 * i) for i in range(4)] == [bo_area["claimed"][i] for i in range(3)] + [bad],
          "its pages are in the GPU's page table")
    out, e = mod.swi(5, {0: 0, 1: 0x80001000})
    check(out[0] == bo_area["claimed"][1], "EtnaRender_Debug 0")
    out, e = mod.swi(5, {0: 1})
    check(out[0] == cmd["claimed"][0] & ~0x7FFFFFF and out[1] == cmd["claimed"][0] - out[0]
          and out[2] == pt["claimed"][0] and out[3] == bad, "EtnaRender_Debug 1: window, command address, table")
    memory_base, cmd_iova = out[0], out[1]
    out, e = mod.swi(0)
    check(out[5] == 3 * 4096 and out[6] == 1, "Info: 12 KB in use, one file")

    # the first job
    r, fence = submit(mod, f, [NOP, 0, NOP, 0])
    check(r == 0 and fence == 1, "a job: fence 1")
    check(m.fe_starts == 1 and m.gpu[FE_COMMAND_ADDRESS] == cmd_iova, "the front end started at the ring")
    check(m.gpu[FE_COMMAND_CONTROL] == 0x10002, "... enabled, prefetch 2")
    check(all(m.gpu[r] == pt["claimed"][0] for r in (0x400, 0x404, 0x408, 0x40C, 0x410)), "the five page table registers")
    check(all(m.gpu[r] == memory_base for r in (0x418, 0x41C, 0x420, 0x424, 0x428)), "the five memory base registers")
    check(wait_fence(mod, f, 1) == -16, "not finished yet: EBUSY")
    check(m.gpu_irq(), "the GPU ran it and raised its interrupt")
    check(m.hal_clears == 1, "HAL_IRQClear called from the handler")
    check(m.events == 1 and m.state.get(GL_PIPE_SELECT) == 0 and m.state.get(GL_FLUSH_MMU) == 0x1F,
          "pipe selected, MMU flushed (a buffer was mapped), event raised")
    check(wait_fence(mod, f, 1) == 0, "finished")
    check(stat(0) == 1 and stat(1) == 1 and stat(3) == 1, "statistics: 1 job, 1 interrupt, 1 event")
    POLLED = STAT_POLLED
    check(stat(POLLED) == 0 and stat(2) == 0, "nothing found by looking, no empty interrupts")
    check(not m.gpu_errors, "the GPU saw nothing wrong: %s" % m.gpu_errors[:3])

    # a clear by the resolve engine into the buffer, through the page table
    m.uc.mem_write(addr, b"\x77" * (3 * 4096))
    words = (load_state(RS_CONFIG, 0x606) + load_state(RS_DEST_STRIDE, 64 * 4)
             + load_state(RS_PIPE_DEST_ADDR, 0))
    reloc_at = (len(words) - 1) * 4
    words += (load_state(RS_PIPE_OFFSET, 0, 8 << 16) + load_state(RS_WINDOW_SIZE, 64 | 8 << 16)
              + load_state(RS_CLEAR_CONTROL, 0x1FFFF) + load_state(RS_FILL_VALUE, 0x44332211)
              + load_state(RS_KICKER, 0xBEEBBEEB))
    r, fence = submit(mod, f, words, bos=[(2, h)], relocs=[(reloc_at, 0, 4096)])
    check(r == 0 and fence == 2, "a clear: fence 2 (%d)" % r)
    m.gpu_irq()
    check(wait_fence(mod, f, 2) == 0 and m.rs_kicks == 1, "the clear ran")
    check(m.state.get(RS_PIPE_DEST_ADDR) == 0x80001000, "the relocation: the buffer's GPU address + 4096")
    px = bytes(m.uc.mem_read(addr, 3 * 4096))
    check(px[4096:8192] == struct.pack("<I", 0x44332211) * 1024, "64 x 16 pixels have the colour")
    check(px[:4096] == b"\x77" * 4096 and px[8192:] == b"\x77" * 4096, "the pages either side untouched")
    check(not m.gpu_errors, "the GPU saw nothing wrong: %s" % m.gpu_errors[:3])
    r, _ = submit(mod, f, load_state(RS_PIPE_DEST_ADDR, 0x1234))
    check(r == -22 and stat(10) == 1, "an address without a relocation is refused")

    # six jobs at once: four on the GPU, the others fed by the interrupt handler
    for i in range(6):
        r, fence = submit(mod, f, [NOP, 0])
        check(r == 0 and fence == 3 + i, "job %d" % (3 + i))
    n = 0
    while m.gpu_irq():
        n += 1
    check(wait_fence(mod, f, 8) == 0 and m.events == 8, "all six done (in %d interrupts)" % n)
    check(not m.gpu_errors, "the GPU saw nothing wrong: %s" % m.gpu_errors[:3])

    # *EtnaRender and *EtnaPower
    m.output = ""
    check(mod.command("EtnaRender") is None, "*EtnaRender")
    text = m.output
    for want in ("Vivante GC00002000 revision 00005108", "Core clock (MHz):      132",
                 "Shader clock (MHz):    594", "  found by looking:    0", "GPU time (cs):         ",
                 "Interrupt device:      41", "Buffer memory (KB):    262144", "  in use (KB):         12",
                 "Files open:            1", "Jobs:                  8", "Interrupts:            ",
                 "Timeouts:              0", "Streams refused:       1",
                 "Log: load state touches restricted state &000016E0"):
        check(want in text, "*EtnaRender shows %r" % want)
    check("hang" not in text, "no hang shown")
    m.output = ""
    check(mod.command("EtnaPower") is None, "*EtnaPower")
    check("PMU_REG_CORE &00400010 (PU target 0, SoC target 16)" in m.output
          and "PMU_REG_CORE &00402010 (PU target 16, SoC target 16)" in m.output
          and "CCGR1 &00F00000" in m.output and "CCGR1 &0CF00000" in m.output
          and "EtnaRender turned it on" in m.output, "*EtnaPower: before and after\n" + m.output)
    check("CBCMR &0C020304" in m.output and "CBCMR &0C020204" in m.output
          and "Clock sources then: core mmdc_ch0_axi, shaders pll3_pfd0_720m" in m.output
          and "Clock sources now:  core mmdc_ch0_axi, shaders pll2_pfd1_594m" in m.output
          and "EtnaRender set them as Linux does." in m.output, "*EtnaPower: the clock sources")
    check("NOT ARRIVING" not in text, "the interrupt isn't called missing")

    # statistics (RISC3D's reason 6): struct r3d_stats, 288 bytes + 56 a client
    st = SCRATCH + 0x7000
    m.task_names = {0: "?", 0x4321: "Demo"}
    m.task = 0x4321
    out, e = mod.swi(1, {0: 0})
    fd = out[0]
    new_bo(mod, fd, 5 * 4096)
    m.uc.mem_write(st, bytes(1024))
    t_before = m.time
    o, v, _ = m.call(d["entry"], {0: 6, 1: st, 2: 1024, 12: d["r12"]})
    blk = bytes(m.uc.mem_read(st, 1024))
    ver, size, flags, neng, now, used, limit, mhz, maxmhz, temp, arm, resets, timeouts = \
        struct.unpack_from("<IIIIQQQIIiIII", blk)
    check(not v and o[2] == 288 + 2 * 56 and (ver, size) == (1, 400), "statistics: version 1, 400 bytes for two programs")
    # (0.07) presents and the ARM's clock too; the temperature once the
    # sensor, started by this first look, has measured
    check(flags == 0xDB, "... memory, clock, clients, resets, presents, ARM clock (&%X)" % flags)
    n_presents, = struct.unpack_from("<I", blk, 64)
    check(arm == 792 and n_presents == 0 and temp == 0, "... ARM 792 MHz, no presents, no temperature yet (%d, %d, %d)" % (arm, n_presents, temp))
    check((0x188, 1) in m.tempmon_writes and (0x184, 2) in m.tempmon_writes and m.anatop[0x190] == 0x8000,
          "... the sensor powered up, measuring once a second (%s)" % m.tempmon_writes)
    m.uc.mem_write(st, bytes(1024))
    o2, v2, _ = m.call(d["entry"], {0: 6, 1: st, 2: 1024, 12: d["r12"]})
    blk2 = bytes(m.uc.mem_read(st, 1024))
    flags2, = struct.unpack_from("<I", blk2, 8)
    temp2, = struct.unpack_from("<i", blk2, 48)
    c1 = 10 ** 10 // (15423 * 1372 - 4148468)
    want_mc = 1372 * c1 + 25000 + 3580 - 1340 * c1
    check(flags2 == 0xDF and temp2 == want_mc, "... then the temperature: %d mC (want %d, flags &%X)" % (temp2, want_mc, flags2))
    nw = len(m.tempmon_writes)
    m.call(d["entry"], {0: 6, 1: st, 2: 1024, 12: d["r12"]})
    check(len(m.tempmon_writes) == nw, "... the sensor left alone after that")
    check(now == (t_before + 2) * 10_000_000, "... its clock in ns (the request's start read it too)")
    check((used, limit, mhz, maxmhz) == (8 * 4096, 256 << 20, 132, 132), "... memory and clock")
    name, jobs, busy = struct.unpack_from("<12sIQ", blk, 88)
    check(neng == 1 and name.rstrip(b"\0") == b"3D" and jobs == 8, "... one engine, 8 jobs")
    check(busy == stat(POLLED + 2) * 10_000_000, "... its busy time, the driver's estimate (%d cs)" % stat(POLLED + 2))
    check(struct.unpack_from("<I", blk, 280)[0] == 2, "... two clients")
    c0 = struct.unpack_from("<I28sI4xQQ", blk, 288)
    c1 = struct.unpack_from("<I28sI4xQQ", blk, 344)
    check(c0[0] == 0 and c0[1].rstrip(b"\0") == b"" and c0[2] == 8 and c0[4] == 3 * 4096,
          "... the first: no task, 8 jobs, 12 KB (%s)" % (c0,))
    check(c1[0] == 0x4321 and c1[1].rstrip(b"\0") == b"Demo" and c1[2] == 0 and c1[4] == 5 * 4096,
          "... the second: task Demo, 20 KB (%s)" % (c1,))
    check(c0[3] == busy and c1[3] == 0, "... the GPU time is the first's")
    # a buffer with room for one client; one too small for the header
    m.uc.mem_write(st, bytes(1024))
    o, v, _ = m.call(d["entry"], {0: 6, 1: st, 2: 288 + 56 + 55, 12: d["r12"]})
    blk = bytes(m.uc.mem_read(st, 1024))
    check(o[2] == 400 and struct.unpack_from("<II", blk) == (1, 344) and struct.unpack_from("<I", blk, 280)[0] == 1
          and blk[344:] == bytes(1024 - 344), "... one client fits: size 344, nothing after")
    m.uc.mem_write(st, b"\xEE" * 1024)
    o, v, _ = m.call(d["entry"], {0: 6, 1: st, 2: 287, 12: d["r12"]})
    check(o[2] == 400 and bytes(m.uc.mem_read(st, 1024)) == b"\xEE" * 1024, "... too small: only the size, nothing written")
    out, e = mod.swi(2, {0: fd})
    m.task = 0
    check(e is None and mod.swi(0)[0][5] == 3 * 4096, "that program's file closed, its 20 KB back")

    # a hang: the front end stops at a STALL nothing answers; a wait
    # sees it, the GPU is reset, the job behind it runs
    r, f9 = submit(mod, f, [9 << 27, 0x701])
    r2, f10 = submit(mod, f, [NOP, 0])
    check((r, f9, r2, f10) == (0, 9, 0, 10), "a stalling job and a good one")
    m.run_fe()
    check(m.fe_freeze, "the front end is stuck")
    t0 = m.time
    check(wait_fence(mod, f, 10, 30) == -110 and m.gpu_resets == 1, "a short wait times out (ETIMEDOUT), no reset yet")
    # (the emulator can't deliver an interrupt inside a SWI, so the watch
    # is driven by short requests, and the GPU run between them)
    n = 0
    while m.gpu_resets == 1 and n < 400:
        wait_fence(mod, f, 10)
        n += 1
    check(m.gpu_resets == 2, "the watch resets the GPU (after %d cs)" % (m.time - t0))
    check(80 <= m.time - t0 <= 140, "... about a second after the job stuck")
    check(stat(4) == 1 and stat(5) == 1 and stat(6) == 1, "1 timeout, 1 reset, 1 job run again")
    check(m.fe_starts == 2 and m.gpu.get(HI_INTR_ENBL) == 0xFFFFFFFF, "the front end restarted, interrupts on")
    check(wait_fence(mod, f, 9) == 0, "the hung job's fence is let go")
    d3 = m.risc3d
    o, v, _ = m.call(d3["entry"], {0: 12, 1: f, 2: 9, 3: 0, 12: d3["r12"]})
    check(not v and o[0] == (1 << 32) - 5, "(0.24) but RISC3D_Wait says -EIO for it: the reset lost it")
    check(m.gpu_irq(), "the GPU runs the job that was behind it")
    check(wait_fence(mod, f, 10) == 0, "the good job finished")
    o, v, _ = m.call(d3["entry"], {0: 12, 1: f, 2: 10, 3: 0, 12: d3["r12"]})
    check(not v and o[0] == 0, "(0.24) ... and 0 for the one run again")
    check(stat(4) == 1 and stat(5) == 1, "and no second reset")
    m.output = ""
    mod.command("EtnaRender")
    check("First hang: job 9" in m.output and "Log: recover hung GPU!" in m.output, "*EtnaRender shows the hang")
    check("  fences lost (-EIO):  1" in m.output, "(0.24) ... and the lost fence")
    check("  clean planned with:  a range " in m.output and "(measured)" in m.output,
          "(0.24) ... and the clean's costs, measured at load")
    hang_line = [l for l in m.output.split("\n") if l.startswith("  at &")]
    check(hang_line and "&48000000 &00000701" in hang_line[0], "... with the STALL it stopped at: %s" % hang_line)
    m.output = ""
    mod.command("EtnaRender", "cleancost", 1)
    check("clean planned with:  a range " in m.output, "(0.24) *EtnaRender cleancost measures again")
    check(not m.gpu_errors, "the GPU saw nothing wrong: %s" % m.gpu_errors[:3])

    # (0.05) the kit's hang test: on the ARMX6 a lone STALL didn't hang
    # the GC2000. EtnaRender_Debug 3 makes a file's next job loop for ever
    # (its first two words a LINK to themselves): not a request
    out, e = mod.swi(5, {0: 3, 1: 7})
    check(e and "file" in e, "Debug 3 on a file that isn't open: refused (%s)" % e)
    out, e = mod.swi(5, {0: 3, 1: f})
    check(e is None, "Debug 3: the next job loops")
    r, f11 = submit(mod, f, [NOP, 0])
    r2, f12 = submit(mod, f, [NOP, 0])
    check((r, f11, r2, f12) == (0, 11, 0, 12), "a job to loop and a good one")
    m.run_fe()
    check(not m.fe_freeze and m.fe_running and m.fe_word(m.pc) == 0x40000001 and m.fe_word(m.pc + 4) == m.pc,
          "the front end goes round a LINK to itself at &%08X" % m.pc)
    t0 = m.time
    n = 0
    while m.gpu_resets == 2 and n < 400:
        wait_fence(mod, f, 12)
        m.run_fe(50)
        n += 1
    check(m.gpu_resets == 3 and 80 <= m.time - t0 <= 140, "the watch resets the GPU (after %d cs)" % (m.time - t0))
    check(stat(4) == 2 and stat(5) == 2, "2 timeouts, 2 resets in all")
    check(wait_fence(mod, f, 11) == 0, "the looping job's fence is let go")
    m.gpu_irq()                                 # (may have been found by looking already)
    check(wait_fence(mod, f, 12) == 0, "the good job behind it finished")
    r, f13 = submit(mod, f, [NOP, 0])
    check(r == 0 and m.gpu_irq() and wait_fence(mod, f, f13) == 0 and m.gpu_resets == 3,
          "the one after that runs as normal: only one job was made to loop")
    out, e = mod.swi(5, {0: 3, 1: f})
    out, e = mod.swi(5, {0: 3, 1: 0})
    r, f14 = submit(mod, f, [NOP, 0])
    check(e is None and r == 0 and m.gpu_irq() and wait_fence(mod, f, f14) == 0 and m.gpu_resets == 3,
          "Debug 3 with 0 takes it back")
    check(not m.gpu_errors, "the GPU saw nothing wrong: %s" % m.gpu_errors[:3])

    # the SVC stack
    print("  deepest SVC stack: %d bytes" % m.stack_used())
    check(m.stack_used() < 3000, "the SVC stack use is modest")

    # *EtnaReset all with jobs waiting
    m.fe_freeze = True
    resets = m.gpu_resets
    for i in range(3):
        submit(mod, f, [NOP, 0])
    m.output = ""
    check(mod.command("EtnaReset", "all", 1) is None and "Files closed: 1" in m.output, "*EtnaReset all: " + m.output)
    # (0.15) the buffers' pages are kept (claimed and mapped, out of the
    # GPU's page table), up to the "keep" setting
    check(m.gpu_resets == resets + 1 and len(bo_area["claimed"]) <= 32 * 256, "GPU reset, the buffer gone")
    check(m.word(pt["base"]) == bad, "... and out of the page table")
    out, e = mod.swi(0)
    check(out[5] == 0 and out[6] == 0, "nothing in use, no files")

    # files belong to tasks: Service_WimpCloseDown closes the task's
    m.task = 0x1234
    out, e = mod.swi(1, {0: 0})
    f1 = out[0]
    m.task = 0x5678
    out, e = mod.swi(1, {0: 0})
    f2 = out[0]
    new_bo(mod, f1, 4096)
    # (r0 not 0: the task is starting a program inside itself and carries
    # on: its files stay. V3DRender 0.36)
    m.call(mod.base + mod.service, {0: 1, 1: 0x53, 2: 0x1234, 12: m.pw})
    out, e = mod.swi(0)
    check(out[6] == 2 and out[5] == 4096, "a task that isn't ending keeps its file and buffer")
    m.call(mod.base + mod.service, {0: 0, 1: 0x53, 2: 0x1234, 12: m.pw})
    out, e = mod.swi(0)
    check(out[6] == 1 and out[5] == 0, "the ended task's file and buffer are gone")
    out, e = mod.swi(2, {0: f2})
    check(e is None, "EtnaRender_Close")
    out, e = mod.swi(2, {0: f2})
    check(e and "file" in e, "closing twice is an error")
    out, e = mod.swi(4, {0: 1})
    check(e is None and m.gpu_resets == resets + 2, "EtnaRender_Reset")
    out, e = mod.swi(9)
    check(e and "out of range" in e, "an unknown SWI")

    # a new RISC3D arriving: registered again
    m.risc3d = None
    title = SCRATCH + 0x5000
    m.uc.mem_write(title, b"RISC3D\0")
    m.call(mod.base + mod.service, {1: 0xDA, 2: title, 12: m.pw})
    check(m.risc3d is not None, "registers with a RISC3D loaded later")
    # Service_PreReset: the GPU's interrupts off
    m.call(mod.base + mod.service, {1: 0x45, 12: m.pw})
    check(m.gpu.get(HI_INTR_ENBL) == 0, "Service_PreReset masks the GPU's interrupts")

    # going: a job in flight is given a second, then everything is released
    out, e = mod.swi(1, {0: 0})
    r, fence = submit(mod, out[0], [NOP, 0])
    counters(m, mod, d)
    check(mod.finalise() is None and not m.tickers, "finalises (the counters' ticker taken away)")
    check(m.risc3d is None and m.vector is None and (2, 41) in m.hal_calls, "deregistered, vector released, IRQ disabled")
    check(not m.areas and not m.heap, "no areas or RMA left (%s, %d)" % (list(m.areas), len(m.heap)))
    check(not m.fe_running or m.fe_ends, "the front end stopped")
    check((m.anatop[0x140] >> 9) & 0x1F == 16 and m.ccm[0x6C] == 0x0CF00000, "power and clock left on")

    # again on the same machine: the supply is on already and is left alone
    writes = len(m.anatop_writes)
    mod2 = Module(m, DATA, 0x20040000)
    check(initialise(mod2, "NoWFI Size 64 IRQ=50") is None, "loads again, at another address")
    check(len(m.anatop_writes) == writes, "the supply register isn't written when it is on")
    check(m.area("EtnaRender buffers")["pages"] == 16384, "Size 64: a 64 MB area")
    check(m.vector[0] == 50 and (1, 50) in m.hal_calls, "IRQ=50: device 50")
    m.output = ""
    mod2.command("EtnaPower")
    check("The PU supply was on already." in m.output, "*EtnaPower says so")
    check(mod2.finalise() is None and not m.areas and not m.heap, "and goes")
    m.vars = {"EtnaRender$Size": "32", "EtnaRender$IRQ": "77"}
    mod3 = Module(m, DATA, 0x20040000)
    check(initialise(mod3, "nowfi") is None, "loads with the variables set")
    check(m.area("EtnaRender buffers")["pages"] == 8192 and m.vector[0] == 77, "EtnaRender$Size and EtnaRender$IRQ")
    mod3.finalise()
    # little address space: the area is halved until it fits
    m.vars = {}
    m.space = 0x04000000
    mod4 = Module(m, DATA, 0x20040000)
    check(initialise(mod4, "NoWFI") is None, "loads with 64 MB of address space")
    check(m.area("EtnaRender buffers")["pages"] == 16384, "... with a 64 MB area")
    # no RISC3D: loads all the same
    mod4.finalise()
    m.no_risc3d = True
    check(initialise(mod4, "NoWFI") is None and m.risc3d is None, "loads without RISC3D")
    mod4.finalise()
    # a RISC3D whose SWI name can't be looked up: its allocated number
    m.no_risc3d = False
    m.no_swi_names = True
    check(initialise(mod4, "NoWFI") is None and m.risc3d is not None, "registers by number if the name isn't found")
    mod4.finalise()
    check(not m.gpu_errors, "the GPU saw nothing wrong: %s" % m.gpu_errors[:3])
    clocks()
    domain_in_use()
    polling()
    first_use()
    free_pages()
    presents()
    cached()


def clocks():
    """the GPU's clock sources, as Linux's clk-imx6q.c sets them"""
    # a Quad as the chip leaves reset (CBCMR &00022324): core 594 MHz,
    # shaders 720 MHz -> core mmdc_ch0_axi (528), shaders pll2_pfd1 (594)
    # (and with the 3D clock found on: it is gated off for the change)
    m = IMX6()
    m.ccm[0x18] = 0x00022324
    m.ccm[0x6C] = 0x0CF00000
    mod = Module(m, DATA, 0x20010000)
    check(initialise(mod, "NoWFI") is None, "a Quad with the reset clock sources starts")
    check(m.ccm[0x18] == 0x00022204, "CBCMR &00022324 -> &%08X (core 528, shaders 594)" % m.ccm[0x18])
    w = m.ccm_writes
    i = w.index((0x18, 0x00022204))
    check(w[i - 1] == (0x6C, 0x00F00000) and w[i + 1] == (0x6C, 0x0CF00000),
          "the 3D clock, found on, was off for the change and put back after")
    out, e = mod.swi(0)
    check(out[3] == 528000000, "the core clock is 528 MHz")
    m.output = ""
    mod.command("EtnaRender")
    check("Core clock (MHz):      528" in m.output and "Shader clock (MHz):    594" in m.output, "*EtnaRender: 528 and 594")
    m.output = ""
    mod.command("EtnaPower")
    check("Clock sources then: core pll2_pfd1_594m, shaders pll3_pfd0_720m" in m.output
          and "Clock sources now:  core mmdc_ch0_axi, shaders pll2_pfd1_594m" in m.output, "*EtnaPower: then and now")
    check(not m.gpu_errors, "the GPU saw nothing wrong: %s" % m.gpu_errors[:3])
    mod.finalise()
    # loaded again: nothing to change, nothing written
    n = [o for o, v in m.ccm_writes].count(0x18)
    check(initialise(mod, "NoWFI") is None and [o for o, v in m.ccm_writes].count(0x18) == n,
          "loaded again: CBCMR is right already and isn't written")
    m.output = ""
    mod.command("EtnaPower")
    check("They were as Linux sets them already." in m.output, "*EtnaPower says so")
    mod.finalise()
    # KeepClocks: as found
    m = IMX6()
    m.ccm[0x18] = 0x00022324
    mod = Module(m, DATA, 0x20010000)
    check(initialise(mod, "NoWFI KeepClocks") is None and m.ccm[0x18] == 0x00022324
          and 0x18 not in [o for o, v in m.ccm_writes], "KeepClocks: CBCMR not written")
    out, e = mod.swi(0)
    check(out[3] == 594000000, "... the core clock is 594 MHz")
    m.output = ""
    mod.command("EtnaPower")
    check("They were left as found (KeepClocks)." in m.output, "*EtnaPower says so")
    mod.finalise()
    # a DualLite as the chip leaves reset: the core is from pll2_pfd1
    # already, and bits 8-9 are its 2D core's, which isn't ours
    m = IMX6(digprog=0x00610003)
    m.ccm[0x18] = 0x00022324
    m.model, m.revision = 0x880, 0x5106
    mod = Module(m, DATA, 0x20010000)
    check(initialise(mod, "NoWFI") is None and 0x18 not in [o for o, v in m.ccm_writes],
          "a DualLite at reset: CBCMR is right and isn't written")
    m.output = ""
    mod.command("EtnaRender")
    check("Core clock (MHz):      594" in m.output and "Shader clock" not in m.output, "... one clock, 594 MHz")
    hw = SCRATCH + 0x6000
    o, v, _ = m.call(m.risc3d["entry"], {0: 4, 1: hw, 2: 256, 12: m.risc3d["r12"]})
    check("Clock\t594 MHz\n" in m.cstr(hw), "... and in the hardware text: %r" % m.cstr(hw))
    mod.finalise()
    # a DualLite whose core was put on another source: only bits 4-5 change
    m = IMX6(digprog=0x00610003)
    m.ccm[0x18] = 0x00022314
    mod = Module(m, DATA, 0x20010000)
    check(initialise(mod, "NoWFI") is None and m.ccm[0x18] == 0x00022324,
          "a DualLite with the core on pll3: -> pll2_pfd1, the 2D core's source untouched (&%08X)" % m.ccm[0x18])
    mod.finalise()


def domain_in_use():
    """an ARMX6 with R-Comp's 2D acceleration running: the PU domain is
    up and the GC320 is at work in it when EtnaRender starts"""
    m = IMX6(pu_target=16)
    m.ccm[0x6C] = 0x03F00000                     # gpu2d clock on, gpu3d off
    m.ccm[0x18] = 0x00022324
    mod = Module(m, DATA, 0x20010000)
    check(initialise(mod, "NoWFI") is None, "starts with the 2D core running")
    check(not m.gpc_writes and not m.anatop_writes, "no power-up asked for, the supply not written")
    check(all(v & 0x03000000 == 0x03000000 for o, v in m.ccm_writes if o == 0x6C),
          "the 2D core's clock never off")
    check(not [o for o, v in m.ccm_writes if o in (0x74, 0x80)], "the vector and video cores' clocks not written")
    check(m.ccm[0x6C] == 0x0FF00000 and m.ccm[0x18] == 0x00022204, "the 3D clock on, its sources set")
    check(not m.gpu_errors and m.gpu_resets == 1, "the 3D core reset and set up")
    m.output = ""
    mod.command("EtnaPower")
    check("the domain was in use, and no power-up was asked for" in m.output
          and "The PU supply was on already." in m.output, "*EtnaPower says so")
    out, e = mod.swi(1, {0: 0})
    r, fence = submit(mod, out[0], [NOP, 0])
    m.gpu_irq()
    check(r == 0 and wait_fence(mod, out[0], fence) == 0, "a job runs")
    m.fe_auto = True
    check(mod.finalise() is None and m.ccm[0x6C] == 0x0FF00000, "goes; the clocks left on")
    # the supply on but the 2D core's clock off (loaded a second time,
    # or a HAL that powers the domain): the power-up is asked for, as before
    m = IMX6(pu_target=16)
    mod = Module(m, DATA, 0x20010000)
    check(initialise(mod, "NoWFI") is None and (0, 0x00100002) in m.gpc_writes and not m.anatop_writes,
          "supply on, 2D clock off: power-up asked for")
    m.output = ""
    mod.command("EtnaPower")
    check("the domain was in use" not in m.output, "... and not called in use")
    mod.finalise()
    # the 2D clock on but the supply off can't be a core at work: the full sequence
    m = IMX6()
    m.ccm[0x6C] = 0x03F00000
    mod = Module(m, DATA, 0x20010000)
    check(initialise(mod, "NoWFI") is None and (0, 0x00100002) in m.gpc_writes and len(m.anatop_writes) == 1,
          "2D clock on, supply off: supply and power-up as usual")
    mod.finalise()


def first_use():
    """0.04: the GPU is started when a program first uses it; the
    start-up log; the options variable; RISC OS's limit on an area"""
    m = IMX6()
    m.vars["EtnaRender$Options"] = "NoWFI Log RAM::0.$.EtnaLog"
    mod = Module(m, DATA, 0x20010000)
    check(initialise(mod, "Raw") is None, "loads with no options given: EtnaRender$Options is read")
    log = lambda: m.files.get("RAM::0.$.EtnaLog", b"").decode()
    # at load: looked at the machine, power and clock, what the core is, RISC3D
    check(not m.areas and m.vector is None and not m.hal_calls, "at load: no memory areas, no interrupt")
    check(m.gpc_writes and m.ccm[0x18] == 0x0C020204, "... the power and clock are on")
    check(m.gpu_resets == 0 and not m.fe_running and not m.gpu_errors, "... the core read, not reset or started")
    check(m.risc3d is not None and m.risc3d["flags"] == 0xFE9, "... registered with RISC3D")
    check(m.vars.get("EtnaRender$Step") == "ready", "EtnaRender$Step says ready")
    steps = [l.split(": ", 1)[1] for l in log().splitlines()]
    check(steps[:3] == ["1 checks", "options: NoWFI Log RAM::0.$.EtnaLog", "RISC OS calls this machine: " + (m.name or "")],
          "the log begins: %s" % steps[:3])
    check(steps[3] == "recognised by: its name" and steps[4] == "the processor's DIGPROG &630105" and "2 power and clock" in steps
          and "CBCMR was &C020304" in steps and "3 what the GPU is" in steps and "model &2000" in steps
          and "revision &5108" in steps and "8 RISC3D" in steps and "registered with RISC3D" in steps
          and steps[-1] == "ready", "... and goes on to ready:\n" + log())
    check(not any(s.startswith(("5 ", "6 ", "7 ")) for s in steps), "... without memory, set-up or interrupt")
    check(all(l.split(" cs  EtnaRender 0.40: ")[0].isdigit() for l in log().splitlines()), "each line timed and versioned")
    out, e = mod.swi(0)
    check(e is None and (out[1], out[2], out[3]) == (0x2000, 0x5108, 132000000), "Info knows the core and its clock")
    check(out[4] == 256 << 20 and out[5] == 0 and out[6] == 0, "... and the address space it will ask for")
    stats = out[8]
    check(m.word(stats) == 0, "... and its statistics are there, at nothing")
    out, e = mod.swi(3, {0: 1, 1: 0, 2: ARG})
    check(e and "file" in e, "no file is valid yet: %s" % e)
    out, e = mod.swi(2, {0: 1})
    check(e and "file" in e, "... to close either")
    out, e = mod.swi(4, {0: 1})
    check(e is None and m.gpu_resets == 0, "Reset has nothing to reset")
    out, e = mod.swi(5, {0: 1})
    check(e is None and out[:4] == [0, 0, 0, 0], "Debug answers nothing")
    m.output = ""
    mod.command("EtnaRender")
    check("Vivante GC00002000 revision 00005108" in m.output and "Not started yet" in m.output
          and "will ask for (MB): 256" in m.output and "Buffer memory" not in m.output, "*EtnaRender says it isn't started\n" + m.output)
    m.output = ""
    mod.command("EtnaReset")
    check("nothing to reset" in m.output, "*EtnaReset says so")
    m.output = ""
    mod.command("EtnaPower")
    check("When EtnaRender started:" in m.output, "*EtnaPower works")
    d = m.risc3d
    hw = SCRATCH + 0x6000
    m.call(d["entry"], {0: 4, 1: hw, 2: 256, 12: d["r12"]})
    check("GPU memory\tnone yet: taken when a program first uses the GPU (up to 256 MB)\n" in m.cstr(hw),
          "RISC3D's hardware text says so: %r" % m.cstr(hw))
    st = SCRATCH + 0x7000
    m.uc.mem_write(st, bytes(512))
    o, v, _ = m.call(d["entry"], {0: 6, 1: st, 2: 512, 12: d["r12"]})
    blk = bytes(m.uc.mem_read(st, 64))
    check(not v and o[2] == 288 and struct.unpack_from("<QQ", blk, 24) == (0, 0), "RISC3D's statistics: no memory, no clients")
    # services before first use touch nothing
    touched = m.gpu_touched
    m.call(mod.base + mod.service, {0: 0, 1: 0x53, 2: 0x1234, 12: m.pw})
    m.call(mod.base + mod.service, {1: 0x45, 12: m.pw})
    check(m.gpu_touched == touched, "services before first use leave the GPU alone")
    check(not m.areas and m.vector is None, "still nothing taken")
    # the first program: RISC3D's open
    o, v, _ = m.call(d["entry"], {0: 0, 12: d["r12"]})
    f = o[0]
    check(not v and f == 1, "the first open starts the GPU and gives file 1")
    check(len(m.areas) == 3 and m.vector is not None and m.vector[0] == 41 and (1, 41) in m.hal_calls,
          "... memory areas and the interrupt taken now")
    check(m.gpu_resets == 1 and not m.gpu_errors, "... the core reset and set up")
    steps = [l.split(": ", 1)[1] for l in log().splitlines()]
    i = steps.index("5 memory")
    check(steps[i - 1] == "ready" and steps[i + 1] == "buffer area, pages &10000" and steps[i + 3] == "6 GPU set-up"
          and steps[i + 4] == "7 interrupt" and steps[i + 6] == "interrupt claimed, device &29"
          and steps[i + 7:] == ["GPU ready", "first program opened the GPU"], "... and the log has it:\n" + log())
    check(m.vars.get("EtnaRender$Step") == "GPU ready", "EtnaRender$Step says GPU ready")
    # RISC OS's 128 MB limit on an area was lifted for ours, and put back
    out, e = mod.swi(0)
    check(out[4] == 256 << 20, "the whole 256 MB of address space, past RISC OS's 128 MB limit")
    check(m.clamp_sets == [0xFFFFFFFF, 128 << 20] and m.da_clamp == 128 << 20, "the limit was lifted, then put back as it was")
    r, fence = submit(mod, f, [NOP, 0])
    check(r == 0 and m.gpu_irq() and wait_fence(mod, f, fence) == 0, "a job runs")
    check(m.irq_swis == 0, "no SWI in IRQ mode")
    o, v, _ = m.call(d["entry"], {0: 0, 12: d["r12"]})
    check(not v and o[0] == 2 and len(m.areas) == 3 and m.gpu_resets == 1, "a second open starts nothing again")
    n = len(log().splitlines())
    m.fe_auto = True
    check(mod.finalise() is None and not m.areas and m.vector is None and not m.heap, "goes, everything given back")
    check(": final" in log().splitlines()[-1] and len(log().splitlines()) == n + 1, "the log ends: final")

    # never used: goes with nothing to give back but the device
    m, mod, err = load("NoWFI FirstUse")
    check(err is None and not m.areas and m.vector is None, "loaded, unused")
    check(mod.finalise() is None and not m.heap and m.gpu_resets == 0 and m.risc3d is None, "... and gone, the GPU never started")
    check(not m.files, "no log unless asked for")

    # the log named by EtnaRender$Log; the option wins over the variable
    m = IMX6()
    m.vars["EtnaRender$Log"] = "Var"
    mod = Module(m, DATA, 0x20010000)
    check(initialise(mod, "NoWFI FirstUse") is None and list(m.files) == ["Var"], "EtnaRender$Log names the log")
    mod.finalise()
    m = IMX6()
    m.vars["EtnaRender$Log"] = "Var"
    m.vars["EtnaRender$Options"] = "Size 32"
    mod = Module(m, DATA, 0x20010000)
    check(initialise(mod, "NoWFI Log=Opt FirstUse") is None and list(m.files) == ["Opt"], "the Log option wins")
    out, e = mod.swi(0)
    check(out[4] == 256 << 20, "options given: EtnaRender$Options isn't read")
    mod.finalise()

    # a refusal is logged, with its step
    m = IMX6(name="PandaBoard ES")
    mod = Module(m, DATA, 0x20010000)
    err = initialise(mod, "Log L FirstUse")
    text = m.files["L"].decode()
    check(err and "RISC OS calls this machine: PandaBoard ES" in text and "failed: &824001 " + err in text
          and text.splitlines()[-1].endswith("final (fatal)"), "a refusal is in the log:\n" + text)
    check(m.vars["EtnaRender$Step"] == "1 checks" and m.touched == 0, "... EtnaRender$Step stays at the step; nothing touched")

    # NoRISC3D
    m, mod, err = load("NoWFI NoRISC3D FirstUse Log L")
    check(err is None and m.risc3d is None and "not registering (NoRISC3D)" in m.files["L"].decode(), "NoRISC3D: not registered")
    out, e = mod.swi(1, {0: 0})
    check(e is None and out[0] == 1 and len(m.areas) == 3, "... its own Open starts the GPU")
    m.fe_auto = True
    mod.finalise()

    # the GPU won't start at first use (it has stopped answering): an error
    # for that open and every later one, nothing kept, not tried again
    m, mod, err = load("NoWFI FirstUse Log L")
    model, m.model = m.model, 0
    out, e = mod.swi(1, {0: 0})
    check(e and "didn't answer" in e and not m.areas and m.vector is None, "a core that won't start: %s" % e)
    n = m.gpu_touched
    m.model = model
    out, e2 = mod.swi(1, {0: 0})
    check(e2 == e and m.gpu_touched == n and not m.areas, "... isn't tried again")
    m.output = ""
    mod.command("EtnaRender")
    check("It was tried and failed: " + e in m.output, "*EtnaRender says so")
    check("failed: &824002" in m.files["L"].decode(), "... and the log")
    check(mod.finalise() is None and not m.heap, "goes")

    # no memory for it at first use: that open fails; a later one can succeed
    m, mod, err = load("NoWFI FirstUse")
    m.space = 1 << 20
    out, e = mod.swi(1, {0: 0})
    check(e is not None and not m.areas, "no address space at first use: %s" % e)
    m.space = 0x20000000
    out, e = mod.swi(1, {0: 0})
    check(e is None and out[0] == 1 and len(m.areas) == 3, "... tried again when there is")
    m.fe_auto = True
    mod.finalise()

    # the interrupt can't be claimed: the driver polls, and says so
    for knob, why in (("no_vector", "couldn't be claimed"), ("no_hal_clear", "no interrupt-clear routine")):
        m, mod, err = load("FirstUse Log L")
        setattr(m, knob, True)
        out, e = mod.swi(1, {0: 0})
        f = out[0]
        check(e is None and m.vector is None and not m.hal_calls, "%s: starts all the same" % knob)
        check(why in m.files["L"].decode(), "... logged")
        r, fence = submit(mod, f, [NOP, 0])
        m.run_fe()
        check(r == 0 and wait_fence(mod, f, fence) == 0, "... a job finishes, found by looking")
        m.output = ""
        mod.command("EtnaRender")
        check("COULDN'T BE CLAIMED" in m.output and "NOT ARRIVING" not in m.output, "... *EtnaRender says so")
        hw = SCRATCH + 0x6000
        m.call(m.risc3d["entry"], {0: 4, 1: hw, 2: 256, 12: m.risc3d["r12"]})
        check("Interrupt\tcouldn't be claimed (polled)\n" in m.cstr(hw), "... and the hardware text")
        m.fe_auto = True
        check(mod.finalise() is None and not m.hal_calls, "... goes without touching the HAL")

    # (0.16) no fine clock: the HAL has no counter, or its numbers don't
    # agree; submits go on untimed and *EtnaRender says so
    for attr, value, why in (("no_counter", True, "no HAL_CounterRead"),
                             ("counter_rate", 2000000, "a rate twice the period's 100 times"),
                             ("counter_period", 8900, "(0.19) a period trimmed by more than a tenth")):
        setattr(IMX6, attr, value)
        try:
            m, mod, err = load("FirstUse")
        finally:
            delattr(IMX6, attr)
        out, e = mod.swi(1, {0: 0})
        f = out[0]
        r, fence = submit(mod, f, [NOP, 0])
        m.run_fe()
        check(r == 0 and wait_fence(mod, f, fence) == 0, "(0.16) %s: a job all the same" % why)
        m.output = ""
        mod.command("EtnaRender")
        check("Submits timed:         none (the HAL gives no fine clock)" in m.output, "... *EtnaRender says so")
        check(m.counter_reads <= 1, "... the counter not read for submits (%d)" % m.counter_reads)
        m.fe_auto = True
        mod.finalise()

    # (0.19) the ARMX6's HAL: the period trimmed to 9,800 at 1 MHz (within
    # a tenth of rate/100): the fine clock is used, 1,000 ticks a ms
    IMX6.counter_period = 9800
    try:
        m, mod, err = load("FirstUse")
    finally:
        del IMX6.counter_period
    out, e = mod.swi(1, {0: 0})
    f = out[0]
    for i in range(3):
        r, fence = submit(mod, f, [NOP, 0])
        m.run_fe()
        check(r == 0 and wait_fence(mod, f, fence) == 0, "(0.19) a trimmed HAL period: job %d" % i)
    m.output = ""
    mod.command("EtnaRender")
    timed = [l for l in m.output.splitlines() if l.startswith("Submits timed:")]
    check(timed and "none" not in timed[0] and int(timed[0].split(":")[1].split(",")[0]) >= 3,
          "... the submits timed (%s)" % timed)
    check(m.counter_reads > 0, "... by the HAL's counter")
    m.fe_auto = True
    mod.finalise()

    # a RISC OS that clamps the area and doesn't know the call to lift it
    m, mod, err = load("NoWFI")
    check(m.clamp_sets == [0xFFFFFFFF, 128 << 20], "(Early) the limit lifted and put back")
    mod.finalise()
    m = IMX6()
    m.no_clamp_call = True
    mod = Module(m, DATA, 0x20010000)
    check(initialise(mod, "NoWFI") is None, "starts where the limit can't be lifted")
    out, e = mod.swi(0)
    check(out[4] == 128 << 20, "... and knows it has 128 MB, not the 256 it asked for")
    knows = out[4] == 128 << 20
    m.output = ""
    mod.command("EtnaRender")
    check("Buffer memory (KB):    131072 (asked for 262144: RISC OS gave less)" in m.output, "... *EtnaRender says so")
    out, e = mod.swi(1, {0: 0})
    f = out[0]
    # (a buffer that would fit in what was asked for but not in what was
    # got: refused at once, not placed past the area's real end)
    # (only asked if the driver knows its real size: otherwise it would
    # go and claim 200 MB of pages here, which takes this test an hour)
    r, d = ioctl(mod, f, ioc(3, 2, 16), struct.pack("<QII", 200 << 20, 0x20000, 0)) if knows else (0, b"")
    check(r == -12 and not any(a["claimed"] for a in m.areas.values() if a["name"] == "EtnaRender buffers"),
          "... a 200 MB buffer is refused, nothing claimed (%d)" % r)
    mod.swi(2, {0: f})
    mod.finalise()
    # an area under 16 MB is no use
    m = IMX6()
    m.da_clamp = 8 << 20
    m.no_clamp_call = True
    mod = Module(m, DATA, 0x20010000)
    err = initialise(mod, "NoWFI")
    check(err and "address space" in err and not m.areas and not m.heap, "8 MB of address space: refused, nothing kept (%s)" % err)


def free_pages():
    """0.04: the contiguous claims (page table, command memory) take
    free pages where they can: a claimed page in use is moved by RISC OS
    under its owner"""
    def used(m):
        # (by the area's own page order: the run first, then any odd page)
        return {a["name"]: [(pa - m.ram_base) // 4096 for i, pa in sorted(a["claimed"].items())]
                for a in m.areas.values() if a["name"] != "EtnaRender buffers"}
    # all free: the first runs offered are taken
    m, mod, err = load("NoWFI")
    check(err is None and len(m.runs_offered) == 2, "two runs asked for, both free")
    m.output = ""
    mod.command("EtnaRender")
    check("Contiguous memory:     2 runs of free pages (0 passed over), 0 that took pages in use" in m.output, "*EtnaRender says so")
    first = m.runs_offered[0][0]
    mod.finalise()
    # a page in use in the middle of the first run offered, and one in the
    # next: passed over, a later run taken, the pages in use left alone
    m = IMX6()
    m.busy = {first + 300, first + 300 + 512 + 5 - 290}
    mod = Module(m, DATA, 0x20010000)
    check(initialise(mod, "NoWFI") is None, "starts with pages in use where the first runs are")
    pt = used(m)["EtnaRender page table"]
    check(not (set(pt) | set(used(m)["EtnaRender commands"])) & m.busy, "no page in use was claimed")
    check(pt[:512] == list(range(pt[0], pt[0] + 512)) and pt[0] > max(m.busy), "the page table is one run, past them (%d)" % pt[0])
    m.output = ""
    mod.command("EtnaRender")
    check("Contiguous memory:     2 runs of free pages (2 passed over), 0 that took pages in use" in m.output,
          "*EtnaRender: 2 passed over\n" + [l for l in m.output.splitlines() if "Contiguous" in l][0])
    out, e = mod.swi(1, {0: 0})
    r, fence = submit(mod, out[0], [NOP, 0])
    check(r == 0 and m.gpu_irq() and wait_fence(mod, out[0], fence) == 0, "a job runs from that memory")
    m.fe_auto = True
    mod.finalise()
    # a RISC OS that can't tell: the first recommendation, as 0.03
    m = IMX6()
    m.da25 = False
    m.busy = {first + 300}
    mod = Module(m, DATA, 0x20010000)
    check(initialise(mod, "NoWFI Log L") is None and used(m)["EtnaRender page table"][0] == first,
          "where free pages can't be told, the first run offered is used")
    m.output = ""
    mod.command("EtnaRender")
    check("0 runs of free pages (0 passed over), 2 that took pages in use" in m.output, "... and counted as such")
    check("contiguous memory took pages that were in use; runs &2" in m.files["L"].decode(), "... and logged")
    mod.finalise()
    # nothing free anywhere up to the top of RAM: gives up and takes the first
    m = IMX6()
    m.ram_top = first + 200000
    m.busy = set(range(first, m.ram_top, 100))
    mod = Module(m, DATA, 0x20010000)
    check(initialise(mod, "NoWFI") is None and used(m)["EtnaRender page table"][0] == first,
          "no free run below the top of RAM: the first one offered")
    m.output = ""
    mod.command("EtnaRender")
    line = [l for l in m.output.splitlines() if "Contiguous" in l][0]
    # (the 64 pages of command memory fit between pages in use 100 apart)
    check("1 runs of free pages" in line and "1 that took pages in use" in line and "(0 passed over)" not in line,
          "... the page table took pages in use, the command memory didn't: " + line)
    mod.finalise()

    # (0.05) the ARMX6 as kit 4 found it: RAM from &10000000 (page 0
    # there), OS_Memory 12 first offering a run low down, at page 19456,
    # where nearly every page is in use; free pages higher up. 0.04
    # stepped one page past each page in use and never got out.
    m = IMX6()
    m.ram_base, m.ram_top, m.phys_next = 0x10000000, 0x7FB00, 19456
    m.first_fixed = 19456                       # (it offers the same low run each time)
    m.busy = set(range(0, 48000, 37)) | set(range(5, 48000, 211))
    mod = Module(m, DATA, 0x20010000)
    check(initialise(mod, "NoWFI Log L") is None, "an ARMX6 with its low memory in use: starts")
    m.output = ""
    mod.command("EtnaRender")
    line = [l for l in m.output.splitlines() if "Contiguous" in l][0]
    check(" 2 runs of free pages" in line and " 0 that took pages in use" in line, "... both runs of free pages: " + line)
    u = used(m)
    pt, cmd = u["EtnaRender page table"], u["EtnaRender commands"]
    check(not (set(pt) | set(cmd)) & m.busy, "... no page in use claimed")
    check(pt[:512] == list(range(pt[0], pt[0] + 512)) and pt[0] >= 48000, "... the page table one run, above the busy pages (%d)" % pt[0])
    check(cmd[0] >= pt[0] + 512, "... the command memory after it (%d)" % cmd[0])
    check(0x10000000 + (pt[0] + 512) * 4096 in m.asked_from,
          "... its search started where the last free run ended, not low down again")
    out, e = mod.swi(0)
    check("pages that were in use" not in m.files["L"].decode(), "... nothing in the log about pages in use")
    check(m.risc3d is not None, "... registered")
    o, v, _ = m.call(m.risc3d["entry"], {0: 0, 12: m.risc3d["r12"]})
    r, fence = submit(mod, o[0], [NOP, 0])
    check(r == 0 and m.gpu_irq() and wait_fence(mod, o[0], fence) == 0, "... a job runs (its page table at PA &%08X)" % (0x10000000 + pt[0] * 4096))
    m.fe_auto = True
    mod.finalise()


def polling():
    """the GPU's finished work found without its interrupt"""
    # NoIRQ: no vector, no HAL calls; jobs finish all the same
    m, mod, err = load("NoIRQ")
    check(err is None and m.vector is None and not m.hal_calls, "NoIRQ: starts, no vector claimed, the HAL not asked")
    out, e = mod.swi(0)
    stats = out[8]
    stat = lambda i: m.word(stats + 4 * i)
    POLLED = STAT_POLLED
    out, e = mod.swi(1, {0: 0})
    f = out[0]
    for i in range(6):
        r, fence = submit(mod, f, [NOP, 0])
        check(r == 0 and fence == i + 1, "NoIRQ: job %d" % (i + 1))
    n = 0
    while wait_fence(mod, f, 6) != 0 and n < 20:
        m.run_fe()                              # the GPU works; nobody is told
        n += 1
    check(wait_fence(mod, f, 6) == 0 and m.events == 6, "NoIRQ: all six finish (%d turns)" % n)
    check(stat(0) == 6 and stat(1) == 0 and stat(2) == 0 and stat(POLLED) >= 2 and stat(POLLED + 1) == 6,
          "... 6 jobs, no interrupts, 6 events found by looking in %d looks" % stat(POLLED))
    m.output = ""
    mod.command("EtnaRender")
    check("Interrupt:             not used (NoIRQ)" in m.output and "NOT ARRIVING" not in m.output, "*EtnaRender says so")
    hw = SCRATCH + 0x6000
    m.call(m.risc3d["entry"], {0: 4, 1: hw, 2: 256, 12: m.risc3d["r12"]})
    check("Interrupt\tnot used (NoIRQ)\n" in m.cstr(hw), "and the hardware text")
    # a hang is still seen and recovered from
    r, f7 = submit(mod, f, [9 << 27, 0x701])
    r2, f8 = submit(mod, f, [NOP, 0])
    m.run_fe()
    n = 0
    while m.gpu_resets == 1 and n < 400:
        wait_fence(mod, f, 8)
        n += 1
    check(m.gpu_resets == 2 and wait_fence(mod, f, 7) == 0, "NoIRQ: a hang is reset")
    m.run_fe()
    check(wait_fence(mod, f, 8) == 0, "NoIRQ: the job behind it finishes")
    m.fe_auto = True
    check(mod.finalise() is None and m.vector is None and not m.hal_calls and not m.areas and not m.heap,
          "NoIRQ: goes, with nothing to release")
    check(m.fe_ends == 1 and not m.fe_running, "... the front end stopped at an END")
    check(not m.gpu_errors, "the GPU saw nothing wrong: %s" % m.gpu_errors[:3])

    # the interrupt claimed but never arriving (a wrong device number)
    m, mod, err = load("NoWFI IRQ=99")
    out, e = mod.swi(0)
    stats = out[8]
    out, e = mod.swi(1, {0: 0})
    f = out[0]
    for i in range(5):
        r, fence = submit(mod, f, [NOP, 0])
        m.run_fe()
        check(wait_fence(mod, f, fence) == 0, "no interrupt arriving: job %d finishes" % fence)
        m.output = ""
        mod.command("EtnaRender")
        check(("NOT ARRIVING" in m.output) == (i >= 3), "... called missing after four (%d)" % (i + 1))
    check("Log: the GPU's interrupt isn't arriving: polling instead; device &00000063" in m.output, "... and logged")
    hw = SCRATCH + 0x6000
    m.call(m.risc3d["entry"], {0: 4, 1: hw, 2: 256, 12: m.risc3d["r12"]})
    check("Interrupt\tdevice 99, not arriving (polled)\n" in m.cstr(hw), "... and in the hardware text")
    m.fe_auto = True
    check(mod.finalise() is None and (2, 99) in m.hal_calls and m.vector is None, "goes: device 99 disabled, released")

    # both: the interrupt works, and a look gets there first now and then
    m, mod, err = load()
    out, e = mod.swi(0)
    stats = out[8]
    out, e = mod.swi(1, {0: 0})
    f = out[0]
    for i in range(8):
        r, fence = submit(mod, f, [NOP, 0])
        if i % 2:
            m.gpu_irq()
        else:
            m.run_fe()
            check(wait_fence(mod, f, fence) == 0, "found by a look")
            check(m.gpu.get(HI_INTR_ACKNOWLEDGE, 0) == 0, "... which took the event")
            m.irq()                             # the interrupt, late: nothing left
        check(wait_fence(mod, f, fence) == 0, "job %d done once" % fence)
    check(stat(0) == 8 and stat(1) == 4 and stat(2) == 4 and stat(POLLED) == 4 and stat(3) == 8,
          "8 jobs: 4 by interrupt, 4 by looking, 4 empty interrupts, 8 events")
    m.output = ""
    mod.command("EtnaRender")
    check("NOT ARRIVING" not in m.output, "an interrupt that works isn't called missing")
    m.fe_auto = True
    mod.finalise()

def cached():
    """(0.09) ETNA_BO_CACHED: mapped cacheable (no PAGE_NOT_CACHEABLE),
    cleaned and invalidated through the kernel's ARMop by address over
    the BO (the whole cache above 1 MB) at creation, at CPU_PREP after
    the GPU wrote it, at CPU_FINI and before the pages go; WC BOs never;
    without the ARMops (or with NoCached) CACHED is write-combined"""
    m, mod, err = load()
    check(err is None, "loads")
    m.fe_auto = m.fe_on_poll = True
    out, e = mod.swi(1, {0: 0})
    f = out[0]
    area = [a for a in m.areas.values() if a["name"] == "EtnaRender buffers"][0]
    r, d = ioctl(mod, f, ioc(3, 2, 16), struct.pack("<QII", 8192, 0x10000, 0))
    h = struct.unpack("<QII", d)[2]
    r2, d = ioctl(mod, f, ioc(3, 3, 16), struct.pack("<IIQ", h, 0, 0))
    cpu = struct.unpack("<IIQ", d)[2]
    check(r == 0 and r2 == 0, "a cached BO")
    idx = (cpu - area["base"]) // 4096
    check(not area["flags"][idx] & (1 << 5) and not area["flags"][idx + 1] & (1 << 5),
          "its pages mapped cacheable")
    check(m.cache_ranges == [(cpu, cpu + 8192)], "its zeros cleaned to memory, by address (%s)" % m.cache_ranges)
    PREP = ioc(1, 4, 16)
    prep = lambda op: ioctl(mod, f, PREP, struct.pack("<IIqq", h, op, (m.time + 100) // 100, 0))[0]
    check(prep(1) == 0 and len(m.cache_ranges) == 1, "CPU_PREP before the GPU wrote it: nothing to clean")
    r, fence = submit(mod, f, [NOP, 0], bos=[(2, h)])            # ETNA_SUBMIT_BO_WRITE
    check(r == 0 and wait_fence(mod, f, fence, 100) == 0, "a job writing it")
    check(prep(1) == 0 and m.cache_ranges[-1] == (cpu, cpu + 8192) and len(m.cache_ranges) == 2,
          "CPU_PREP after the GPU wrote it cleans and invalidates it")
    check(prep(1) == 0 and len(m.cache_ranges) == 2, "again: nothing (the CPU's copy is right)")
    FINI = ioc(1, 5, 8)
    check(ioctl(mod, f, FINI, struct.pack("<II", h, 0))[0] == 0 and len(m.cache_ranges) == 2,
          "(0.11) CPU_FINI after a read-only CPU_PREP: nothing cleaned")
    check(prep(2) == 0 and len(m.cache_ranges) == 2, "CPU_PREP to write, the CPU's copy right: nothing")
    check(ioctl(mod, f, FINI, struct.pack("<II", h, 0))[0] == 0 and len(m.cache_ranges) == 3,
          "CPU_FINI after a CPU_PREP to write cleans and invalidates it")
    m.output = ""
    mod.command("EtnaRender")
    check("Cached buffers:        offered; 1 CPU_PREPs and 1 CPU_FINIs cleaned, 1 CPU_FINIs after reading skipped" in m.output,
          "*EtnaRender says so\n" + m.output)
    m.output = ""
    check(mod.command("EtnaRender", "cache 4096", 2) is None and "cleaned from 4096 KB (the kernel's threshold: 1024 KB)" in m.output,
          "*EtnaRender cache <KB>\n" + m.output)
    mod.command("EtnaRender", "cache 0", 2)
    check(ioctl(mod, f, 0x40086409, struct.pack("<II", h, 0))[0] == 0, "closed")   # DRM_IOCTL_GEM_CLOSE
    check(len(m.cache_ranges) == 4, "cleaned before its pages went")
    # 2 MB: the whole cache ((0.19) the 2 MB of command memory, write-
    # combined, was cleaned whole once when it was claimed at load)
    a0 = m.cache_alls
    r, d = ioctl(mod, f, ioc(3, 2, 16), struct.pack("<QII", 2 << 20, 0x10000, 0))
    check(r == 0 and m.cache_alls == a0 + 1 and len(m.cache_ranges) == 4, "a 2 MB cached BO: the whole cache cleaned (%d)" % (m.cache_alls - a0))
    # (0.39) with MWC 1.20: every core's L1 by MWC's own clean, before the
    # whole cache; an older MWC, or one that refuses, by address
    def mwc_started():
        m.uc.mem_write(SCRATCH + 0x5000, b"MWC\0")
        m.call(mod.base + mod.service, {1: 0xDA, 2: SCRATCH + 0x5000, 12: m.pw})
    def big_clean():
        m.cleans = []
        r, d = ioctl(mod, f, ioc(3, 2, 16), struct.pack("<QII", 2 << 20, 0x10000, 0))
        check(r == 0, "a 2 MB cached BO")
        got = m.cleans[:]
        ioctl(mod, f, 0x40086409, struct.pack("<II", struct.unpack("<QII", d)[2] or struct.unpack("<QII", d)[3], 0))
        return got
    saved_modules = set(m.modules)
    m.modules = saved_modules | {"MWC"}
    for level, refuses, want in ((16, False, ["all"]), (17, False, ["L1s", "all"]), (17, True, ["all"])):
        m.mwc_level, m.mwc_refuses = level, refuses
        mwc_started()
        got = big_clean()
        if not refuses and level >= 17:
            got = got[3:]                         # the three it timed
        got = [x for x in got if x == "all" or not refuses]
        check(got == want, "(0.39) MWC level %d%s: %s" % (level, " refusing" if refuses else "", got))
        m.output = ""
        mod.command("EtnaRender")
        check(("us by MWC" in m.output) == (level >= 17 and not refuses), "(0.39) *EtnaRender says which\n" + m.output)
    # (0.40) it refused more than three times: by address for 10 s, then
    # tried again, and used for good once it answers
    m.mwc_refuses = False
    check(big_clean() == ["all"], "(0.40) not asked again at once")
    m.time += 1100
    check(big_clean() == ["L1s", "all"] and big_clean() == ["L1s", "all"], "(0.40) asked again after 10 s, and used")
    m.modules, m.mwc_level, m.mwc_refuses = saved_modules, 0, False
    mwc_started()
    # (0.19) erratum 764369: every clean by range came right after the
    # DSB_ReadWrite ARMop; and pages claimed write-combined were cleaned
    # from the caches once (by range, or whole for the big claims)
    check(m.range_after_dsb and all(m.range_after_dsb),
          "(0.19) a DSB before every range clean (%d of %d)" % (sum(m.range_after_dsb), len(m.range_after_dsb)))
    n_wc = len(m.wc_cleans)
    m.output = ""
    mod.command("EtnaRender")
    line = [l for l in m.output.splitlines() if l.startswith("Cache errata:")]
    # (0.21) never the whole cache for a claim: by address, in pieces of
    # at most 256 KB, each after a DSB
    check(m.wc_cleans and all(e - b <= 256 << 10 for b, e in m.wc_cleans),
          "(0.21) claim cleans by address, 256 KB at most a piece (%d pieces, largest %d KB)"
          % (len(m.wc_cleans), max([e - b for b, e in m.wc_cleans] or [0]) >> 10))
    m.output = ""
    mod.command("EtnaRender", "claimclean off", 2)
    n_off = len(m.wc_cleans)
    mapped0 = sum(len(a.get("mapped", {})) for a in m.areas.values())
    r3, d3 = ioctl(mod, f, ioc(3, 2, 16), struct.pack("<QII", 2 << 20, 0x20000, 0))   # 2 MB write-combined
    h3 = struct.unpack_from("<I", d3, 12)[0] if r3 == 0 else 0
    mapped1 = sum(len(a.get("mapped", {})) for a in m.areas.values())
    check(r3 == 0 and len(m.wc_cleans) == n_off,
          "(0.21) *EtnaRender claimclean off: a new 2 MB buffer, no cleaning (%d; %d pages newly mapped)"
          % (len(m.wc_cleans) - n_off, mapped1 - mapped0))
    if h3:
        ioctl(mod, f, 0x40086409, struct.pack("<II", h3, 0))      # DRM_IOCTL_GEM_CLOSE
    mod.command("EtnaRender", "claimclean on", 2)
    # (0.22) *EtnaRender gpuclock: FSCALE 64 >> n in HI_CLOCK_CONTROL
    fs = lambda: (m.gpu.get(HI_CLOCK_CONTROL, 0) >> 2) & 0x7F
    f0 = fs()
    mod.command("EtnaRender", "gpuclock 2", 2)
    f2 = fs()
    m.output = ""
    mod.command("EtnaRender")
    div = [l for l in m.output.splitlines() if "divided by:" in l]
    mod.command("EtnaRender", "gpuclock 8", 2)
    f8 = fs()
    e = mod.command("EtnaRender", "gpuclock 3", 2)
    mod.command("EtnaRender", "gpuclock 1", 2)
    f1 = fs()
    check(f0 == 64 and f2 == 32 and f8 == 8 and f1 == 64 and div and "(*EtnaRender gpuclock), running at " in div[0],
          "(0.22) *EtnaRender gpuclock 2, 8, 1: FSCALE %d, %d, %d, %d; %s" % (f0, f2, f8, f1, div))
    r, fence = submit(mod, f, [NOP, 0])
    m.run_fe()
    check(r == 0 and wait_fence(mod, f, fence) == 0, "(0.22) ... and jobs still run")
    m.output = ""
    mod.command("EtnaRender")
    line = [l for l in m.output.splitlines() if l.startswith("Cache errata:")]
    check(n_wc > 0 and line and "claimclean on (by address)" in line[0] and " DSBs before range cleans (764369); claimclean " in line[0] and "; new write-combined pages cleaned " in line[0],
          "(0.19) new write-combined pages cleaned once; *EtnaRender says so (%d, %s)" % (n_wc, line))
    # (0.10) barriers through the DSB_ReadWrite ARMop (it drains the PL310):
    # a submit's WAIT replacement and its register writes use it
    d0 = m.dsbs
    r, fence = submit(mod, f, [NOP, 0])
    check(r == 0 and wait_fence(mod, f, fence, 100) == 0 and m.dsbs >= d0 + 2,
          "a submit's barriers go through the DSB_ReadWrite ARMop (%d)" % (m.dsbs - d0))
    m.output = ""
    mod.command("EtnaRender")
    check("Barriers:              the kernel's DSB_ReadWrite ARMop" in m.output, "*EtnaRender: the barriers")
    # WC: never
    n0 = len(m.cache_ranges)
    r, hw, cw = new_bo(mod, f, 4096)
    idx = (cw - area["base"]) // 4096
    check(r == 0 and area["flags"][idx] & (1 << 5) and len(m.cache_ranges) == n0, "a WC BO: not cached, no cleaning")
    mod.swi(2, {0: f})
    # without the ARMops (looked up at load), CACHED is write-combined
    m, mod, err = load(no_armops=True)
    out, e = mod.swi(1, {0: 0})
    f = out[0]
    area = [a for a in m.areas.values() if a["name"] == "EtnaRender buffers"][0]
    r, d = ioctl(mod, f, ioc(3, 2, 16), struct.pack("<QII", 4096, 0x10000, 0))
    h = struct.unpack("<QII", d)[2]
    r2, d = ioctl(mod, f, ioc(3, 3, 16), struct.pack("<IIQ", h, 0, 0))
    idx = (struct.unpack("<IIQ", d)[2] - area["base"]) // 4096
    check(r == 0 and area["flags"][idx] & (1 << 5) and not m.cache_ranges,
          "no ARMops: CACHED is write-combined, nothing cleaned (r %d, flags %s, ranges %s, alls %d)"
          % (r, hex(area["flags"].get(idx, -1)), m.cache_ranges[:3], m.cache_alls))
    m.output = ""
    mod.command("EtnaRender")
    check("not offered (no cache ARMops)" in m.output and "DSB only" in m.output and m.dsbs == 0,
          "*EtnaRender says why; barriers are the instruction")
    mod.swi(2, {0: f})
    # NoCached
    m, mod, err = load("NoWFI NoCached")
    out, e = mod.swi(1, {0: 0})
    f = out[0]
    area = [a for a in m.areas.values() if a["name"] == "EtnaRender buffers"][0]
    r, d = ioctl(mod, f, ioc(3, 2, 16), struct.pack("<QII", 4096, 0x10000, 0))
    h = struct.unpack("<QII", d)[2]
    r2, d = ioctl(mod, f, ioc(3, 3, 16), struct.pack("<IIQ", h, 0, 0))
    idx = (struct.unpack("<IIQ", d)[2] - area["base"]) // 4096
    check(r == 0 and area["flags"][idx] & (1 << 5) and not m.cache_ranges, "NoCached: CACHED is write-combined")
    m.output = ""
    mod.command("EtnaRender")
    check("not offered (NoCached)" in m.output, "*EtnaRender says NoCached")
    mod.swi(2, {0: f})


def presents():
    """(0.06) DRM_IOCTL_RISCOS_PRESENT, end to end: the module reads the
    screen as RISC OS gives it, maps it for the GPU, and its stream, run
    by the model's front end and resolve engine, puts the frame there"""
    m, mod, err = load()
    check(err is None, "loads")
    m.fe_auto = m.fe_on_poll = True
    out, e = mod.swi(1, {0: 0})
    f = out[0]
    sw, sh, stride = 128, 64, 512
    r, h, cpu = new_bo(mod, f, stride * sh)
    check(r == 0, "a frame's BO")
    px = lambda x, y: bytes(((x * 7 + y * 3) & 0xFF, (x + y * 11) & 0xFF, (x * 5 ^ y) & 0xFF, 0x80))
    frame = b"".join(b"".join(px(x, y) for x in range(sw)) + b"\0" * (stride - sw * 4) for y in range(sh))
    m.uc.mem_write(cpu, frame)
    RECT = struct.Struct("<6i")
    RECTS = BUF + 0x6000
    PRESENT_RW = 3 << 30 | 56 << 16 | ord("R") << 8 | 4

    def present(flags=0, rects=(), handle=h, fmt=0x34324258, w=sw, hh=sh, st=stride, pad=0, request=PRESENT_RW):
        m.uc.mem_write(RECTS, b"".join(RECT.pack(*rc) for rc in rects) or b"\0")
        a = struct.pack("<IIIIIIIIQIIII", handle, fmt, flags, w, hh, st, len(rects), pad,
                        RECTS if rects else 0, 0, 0, 0, 0)
        r, d = ioctl(mod, f, request, a)
        return r, struct.unpack_from("<I", d, 44)[0]

    def screen_px(x, y):
        return bytes(m.uc.mem_read(SCREEN_LOG + y * m.scr["stride"] + x * 4, 4))

    def screen_ok(rect, gpu_box=None):
        """every pixel of the (unclipped) rectangle is the source's, R, G, B;
        top byte the source's inside gpu_box (screen x0, y0, x1, y1), FF
        outside it; the pixels round it untouched"""
        dx, dy, w, hh, sx, sy = rect
        bad = 0
        for y in range(dy - 1, dy + hh + 1):
            for x in range(dx - 1, dx + w + 1):
                if not (0 <= x < m.scr["w"] and 0 <= y < m.scr["h"]):
                    continue
                got = screen_px(x, y)
                if dx <= x < dx + w and dy <= y < dy + hh:
                    want = px(x - dx + sx, y - dy + sy)
                    inside = gpu_box and gpu_box[0] <= x < gpu_box[2] and gpu_box[1] <= y < gpu_box[3]
                    want = want[:3] + (b"\x80" if inside else b"\xff")
                else:
                    want = b"\x5a" * 4
                if got != want:
                    bad += 1
        return bad == 0

    # a check, then the whole frame in step with the screen: the GPU alone
    check(present() == (0, 0), "a check (rect_count 0): taken")
    check(m.vdu_reads >= 1, "... the screen read from the VDU variables")
    rect = (32, 16, sw, sh, 0, 0)
    r, sync = present(rects=[rect])
    check(r == 0 and sync > 0, "a present: out_sync %d (%d)" % (sync, r))
    rw = wait_fence(mod, f, sync, 50)
    check(rw == 0, "... its fence finishes (%d; kicks %d, events %d, errors %s, frozen %s)" % (rw, m.rs_kicks, m.events, m.gpu_errors[:2], m.fe_freeze))
    check(m.rs_copies == 1 and not m.gpu_errors, "... one RS copy, nothing wrong: %s" % m.gpu_errors[:3])
    check(screen_ok(rect, (32, 16, 32 + sw, 16 + sh)), "... the frame on the screen, by the GPU")
    pt = m.area("EtnaRender page table")
    pte = m.word(pt["base"] + ((0xF0000000 - 0x80000000) >> 12) * 4)
    check(pte == SCREEN_PA, "the screen mapped at &F0000000 (&%08x)" % pte)

    # ragged: (0.13) the GPU the middle, and the blocks round the edges
    # into a slot's BO in the same job; the CPU copies the edges on from
    # there when the job ends (in the interrupt), so the request doesn't
    # wait (top byte the source's everywhere). With Debug 4 flag 128, as
    # 0.06-0.12: the CPU waits, then copies them from the source (FF).
    m.uc.mem_write(SCREEN_LOG, b"\x5A" * SCREEN_BYTES)
    rect = (35, 18, 60, 30, 3, 2)
    c0 = m.rs_copies
    r, sync = present(rects=[rect])
    check(r == 0 and sync > 0 and wait_fence(mod, f, sync, 50) == 0, "ragged: a job (%d)" % r)
    check(m.rs_copies == c0 + 4, "... the middle and three edges' blocks by the GPU (%d)" % (m.rs_copies - c0))
    check(screen_ok(rect, (35, 18, 95, 48)), "... edges copied when it ended, from what the GPU staged")
    out, e = mod.swi(5, {0: 4, 1: 128})
    m.uc.mem_write(SCREEN_LOG, b"\x5A" * SCREEN_BYTES)
    c0 = m.rs_copies
    r, sync = present(rects=[rect])
    check(e is None and r == 0 and sync > 0 and m.rs_copies == c0 + 1, "flag 128: a GPU part only (%d)" % r)
    check(wait_fence(mod, f, sync) == 0, "... already finished (the CPU waited for it)")
    check(screen_ok(rect, (48, 20, 80, 48)), "... edges by the CPU (top byte FF), the middle by the GPU")

    # out of step: flag 128, the CPU alone; (0.13) otherwise the RS stages
    # its blocks and the CPU copies them on when the job ends
    m.uc.mem_write(SCREEN_LOG, b"\x5A" * SCREEN_BYTES)
    rect = (37, 16, 40, 20, 0, 0)
    c0 = m.rs_copies
    check(present(rects=[rect]) == (0, 0) and m.rs_copies == c0, "out of step, flag 128: no job")
    check(screen_ok(rect), "... the CPU copied it")
    mod.swi(5, {0: 4, 1: 0})
    m.uc.mem_write(SCREEN_LOG, b"\x5A" * SCREEN_BYTES)
    r, sync = present(rects=[rect])
    rw = wait_fence(mod, f, sync, 50) if sync else -1
    check(r == 0 and sync > 0 and m.rs_copies == c0 + 1 and rw == 0, "out of step: staged by the GPU (%d, %d, %d, %s)" % (r, sync, m.rs_copies - c0, m.gpu_errors[:3]))
    check(screen_ok(rect, (37, 16, 77, 36)), "... copied when it ended")
    m.output = ""
    mod.command("EtnaRender")
    check("  edges when GPU done: 2 presents (0 dropped" in m.output, "*EtnaRender counts them")

    # a tiled source: (0.12) straight to the screen, one RS resolve from
    # the tiles; with Debug 4 flag 64, resolved into the staging buffer
    # and copied on
    ts = sw * 4
    r, th, tcpu = new_bo(mod, f, ts * sh)
    tiled = bytearray(ts * sh)
    for y in range(sh):
        for x in range(sw):
            o = (y // 4) * ts * 4 + (x // 4) * 64 + ((y % 4) * 4 + x % 4) * 4
            tiled[o:o + 4] = px(x, y)
    m.uc.mem_write(tcpu, bytes(tiled))
    m.uc.mem_write(SCREEN_LOG, b"\x5A" * SCREEN_BYTES)
    rect = (16, 8, sw, sh, 0, 0)
    c0 = m.rs_copies
    r, sync = present(flags=0x100, rects=[rect], handle=th, st=ts, pad=sh)
    check(r == 0 and wait_fence(mod, f, sync, 50) == 0, "a tiled source (%d)" % r)
    check(m.rs_copies == c0 + 1 and not m.gpu_errors, "... one resolve, straight to the screen: %s" % m.gpu_errors[:3])
    check(screen_ok(rect, (16, 8, 16 + sw, 8 + sh)), "... the frame untiled on the screen")
    m.uc.mem_write(SCREEN_LOG, b"\x5A" * SCREEN_BYTES)
    rect = (35, 18, 60, 30, 3, 2)                 # ragged: the edges' blocks staged from the tiles
    c0 = m.rs_copies
    r, sync = present(flags=0x100, rects=[rect], handle=th, st=ts, pad=sh)
    check(r == 0 and wait_fence(mod, f, sync, 50) == 0 and m.rs_copies == c0 + 4, "a tiled source, ragged (%d)" % r)
    check(screen_ok(rect, (35, 18, 95, 48)), "... the middle and the edges' blocks from the tiles by the GPU")
    mod.swi(5, {0: 4, 1: 128})
    m.uc.mem_write(SCREEN_LOG, b"\x5A" * SCREEN_BYTES)
    c0 = m.rs_copies
    r, sync = present(flags=0x100, rects=[rect], handle=th, st=ts, pad=sh)
    check(r == 0 and wait_fence(mod, f, sync, 50) == 0 and m.rs_copies == c0 + 1, "... flag 128 (%d)" % r)
    check(screen_ok(rect, (48, 20, 80, 48)), "... edges by the CPU from the tiles, the middle by the GPU")
    out, e = mod.swi(5, {0: 4, 1: 64})            # EtnaRender_Debug 4: through the staging buffer
    m.uc.mem_write(SCREEN_LOG, b"\x5A" * SCREEN_BYTES)
    rect = (16, 8, sw, sh, 0, 0)
    c0 = m.rs_copies
    r, sync = present(flags=0x100, rects=[rect], handle=th, st=ts, pad=sh)
    check(e is None and r == 0 and wait_fence(mod, f, sync, 50) == 0 and m.rs_copies == c0 + 2 and not m.gpu_errors,
          "... flag 64: a resolve and a copy: %s" % m.gpu_errors[:3])
    check(screen_ok(rect, (16, 8, 16 + sw, 8 + sh)), "... the frame untiled on the screen")
    mod.swi(5, {0: 4, 1: 0})

    # R and B the other way (XRGB8888): swapped by the RS
    m.uc.mem_write(SCREEN_LOG, b"\x5A" * SCREEN_BYTES)
    r, sync = present(rects=[(0, 0, 16, 4, 0, 0)], fmt=0x34325258)
    check(r == 0 and wait_fence(mod, f, sync, 50) == 0 and m.state[RS_CONFIG] & 0x20000000, "XRGB: SWAP_RB")
    check(screen_px(0, 0) == bytes((px(0, 0)[2], px(0, 0)[1], px(0, 0)[0], 0x80)), "... swapped")

    # the screen's pages not one run: the CPU, no job
    m.scr_scatter = True
    m.scr["start"] = SCREEN_LOG + 0x1000          # (another bank: looked up again)
    m.uc.mem_write(SCREEN_LOG, b"\x5A" * SCREEN_BYTES)
    copies = m.rs_copies
    check(present(rects=[(0, 0, 32, 8, 0, 0)]) == (0, 0) and m.rs_copies == copies, "scattered screen: the CPU")
    check(bytes(m.uc.mem_read(SCREEN_LOG + 0x1000, 4)) == px(0, 0)[:3] + b"\xff", "... it wrote the screen")
    m.scr_scatter = False
    m.scr["start"] = SCREEN_LOG

    # refusals: a cached screen, 8 bpp, VSYNC, the old V3D flags
    m.scr_cached = True
    check(present(rects=[(0, 0, 16, 4, 0, 0)])[0] == -16, "a cached screen: -EBUSY")
    m.scr_cached = False
    m.scr.update(log2bpp=3, ncolour=255)
    check(present(rects=[(0, 0, 16, 4, 0, 0)])[0] == -22, "8 bpp: -EINVAL")
    m.scr.update(log2bpp=5, ncolour=0xFFFFFFFF)
    check(present(flags=2, rects=[(0, 0, 16, 4, 0, 0)])[0] == -95, "VSYNC: -EOPNOTSUPP")
    check(present(flags=1, rects=[(0, 0, 16, 4, 0, 0)])[0] == -22, "UIF: -EINVAL")
    check(present(rects=[(0, 0, 16, 4, 0, 0)], handle=99)[0] == -2, "no such BO: -ENOENT")
    # the write-only request (V3DRender's) and its 48-byte form
    W56, W48 = 1 << 30 | 56 << 16 | ord("R") << 8 | 4, 1 << 30 | 48 << 16 | ord("R") << 8 | 4
    check(present(rects=[(0, 0, 16, 4, 0, 0)], request=W56)[0] == 0, "the write-only request")
    check(present(rects=[(0, 0, 16, 4, 0, 0)], request=W48)[0] == 0, "the 48-byte request")

    # 16 bpp 5:6:5 TRGB (R at the top, as RGB565): the GPU
    m.scr.update(log2bpp=4, ncolour=65535, flags=1 << 7 | 1 << 14, stride=1280)
    s16 = 256
    r, h16, c16 = new_bo(mod, f, s16 * 16)
    m.uc.mem_write(c16, bytes(range(256)) * 16)
    m.uc.mem_write(SCREEN_LOG, b"\x5A" * SCREEN_BYTES)
    copies = m.rs_copies
    r, sync = present(rects=[(16, 4, 128, 16, 0, 0)], handle=h16, fmt=0x36314752, st=s16, hh=16)
    check(r == 0 and sync and wait_fence(mod, f, sync, 50) == 0 and m.rs_copies == copies + 1,
          "565: the GPU (%d, sync %d, copies %d, errors %s)" % (r, sync, m.rs_copies - copies, m.gpu_errors[:2]))
    check(bytes(m.uc.mem_read(SCREEN_LOG + 4 * 1280 + 32, 256)) == bytes(range(256)), "... exactly")
    m.scr.update(log2bpp=5, ncolour=0xFFFFFFFF, flags=0, stride=2560)

    # (0.06) RISC3D's route: driver reason 9 (r1 = file, r2 -> struct
    # r3d_present, as RISC3D proposed for its 0.16), the same present
    d = m.risc3d
    BLOCK = BUF + 0x5000

    def r3d(handle=h, fmt=0x34324258, layout=0, pitch=stride, w=sw, hh=sh, flags=0, rects=(), pitch2=0, size=64,
            reason=9, sync=(0, 0)):
        m.uc.mem_write(RECTS, b"".join(RECT.pack(*rc) for rc in rects) or b"\0")
        blk = struct.pack("<16I", size, handle, fmt, layout, pitch, w, hh, flags, 0, 0, len(rects),
                          RECTS if rects else 0, sync[0], sync[1], pitch2, 0xEEEEEEEE)
        m.uc.mem_write(BLOCK, blk)
        o, v, _ = m.call(d["entry"], {0: reason, 1: f, 2: BLOCK, 12: d["r12"]})
        check(not v, "reason %d raises no error" % reason)
        res = o[0] - (1 << 32) if o[0] & 0x80000000 else o[0]
        return res, o[1], struct.unpack_from("<I", bytes(m.uc.mem_read(BLOCK + 60, 4)))[0]

    check(d["flags"] & 0x100, "registered with the present (flags bit 8)")
    m.uc.mem_write(SCREEN_LOG, b"\x5A" * SCREEN_BYTES)
    rect = (48, 20, sw, sh, 0, 0)
    copies = m.rs_copies
    res, fence, at60 = r3d(rects=[rect])
    check(res == 0 and fence > 0 and at60 == fence, "reason 9: a present, fence %d in r1 and at 60 (%d)" % (fence, res))
    check(wait_fence(mod, f, fence, 50) == 0 and m.rs_copies == copies + 1, "... the GPU copied it")
    check(screen_ok(rect, (48, 20, 48 + sw, 20 + sh)), "... the frame on the screen")
    m.uc.mem_write(SCREEN_LOG, b"\x5A" * SCREEN_BYTES)
    rect = (16, 8, sw, sh, 0, 0)
    res, fence, at60 = r3d(handle=th, layout=5, pitch=ts, rects=[rect])
    check(res == 0 and fence and wait_fence(mod, f, fence, 50) == 0, "reason 9: a 4x4-tiled source (%d)" % res)
    check(screen_ok(rect, (16, 8, 16 + sw, 8 + sh)), "... untiled on the screen")
    res, fence, at60 = r3d(rects=[rect], size=48)
    check(res == 0 and fence and at60 == 0xEEEEEEEE, "a 48-byte block: the fence in r1 only")
    check(r3d()[:2] == (0, 0), "reason 9: a probe")
    check(r3d(layout=1, rects=[rect])[0] == -22, "a V3D layout: -EINVAL")
    check(r3d(layout=7, pitch=ts, handle=th, rects=[rect])[0] == -22, "a split layout with pitch2 0: -EINVAL")
    check(r3d(flags=1, rects=[rect])[0] == -95, "VSYNC: -EOPNOTSUPP")
    check(r3d(flags=2, rects=[rect])[0] == -22, "SCALE: -EINVAL")
    check(r3d(sync=(5, 0), rects=[rect])[0] == -22, "a sync object: -EINVAL")
    check(r3d(reason=11)[0] == -22, "reason 11 with a present's arguments: -EINVAL (0.15: imports are taken)")

    # (0.23) RISC3D 0.17: flags bit 9; CPU_WROTE and FENCE taken, others
    # still refused; the probe ignores the source's fields
    check(d["flags"] & 0x200, "(0.23) registered with reasons 12-14 (flags bit 9)")
    res, fence, at60 = r3d(flags=0x18, rects=[rect])
    check(res == 0 and fence and at60 == fence and wait_fence(mod, f, fence, 50) == 0,
          "(0.23) CPU_WROTE | FENCE: taken, the fence at 60 (%d)" % res)
    check(r3d(flags=0x40, rects=[rect])[0] == -22, "(0.23) an unknown flag (64): still -EINVAL")
    # (0.25) RISC3D 0.18: IN_FENCE (32), the fence in in_sync (offset 48)
    check(d["flags"] & 0x400, "(0.25) registered with reason 15 (flags bit 10)")
    res, fence3, _ = r3d(flags=0x30, sync=(fence, 0), rects=[rect])
    check(res == 0 and fence3 and wait_fence(mod, f, fence3, 50) == 0, "(0.25) IN_FENCE on a passed fence: taken (%d)" % res)
    check(r3d(flags=0x30, sync=(fence3 + 50, 0), rects=[rect])[0] == -22, "(0.25) ... a fence not yet issued: -EINVAL")
    check(r3d(flags=0x10, sync=(fence, 0), rects=[rect])[0] == -22, "(0.25) ... in_sync without IN_FENCE: -EINVAL")
    check(r3d(handle=0, fmt=0xDEADBEEF, layout=99, w=0, hh=0)[:2] == (0, 0),
          "(0.23) a probe with handle 0: the source's fields ignored")
    # reason 13: the caps, whole and short
    CAPS = SCRATCH + 0x7C00
    m.uc.mem_write(CAPS, b"\xEE" * 64)
    o, v, _ = m.call(d["entry"], {0: 13, 1: f, 2: CAPS, 3: 64, 12: d["r12"]})
    c = struct.unpack("<4I2H5I", bytes(m.uc.mem_read(CAPS, 40)))
    check(not v and o[0] == 0 and o[2] == 44 and c[0] == 44 and c[1] in (0x61, 0x1E1) and c[2] == 0x1F
          and c[3] == 0x38 and c[4:6] == (16, 4) and c[6:9] == (1, 1, 4096) and c[9] == 0x18C and c[10] == 256
          and m.word(CAPS + 40) == 0 and bytes(m.uc.mem_read(CAPS + 44, 4)) == b"\xEE" * 4,
          "(0.23; 0.29: 44 bytes) reason 13: the caps (%s)" % (c,))
    m.uc.mem_write(CAPS, b"\xEE" * 64)
    o, v, _ = m.call(d["entry"], {0: 13, 1: 0, 2: CAPS, 3: 10, 12: d["r12"]})
    check(not v and o[0] == 0 and o[2] == 8 and m.word(CAPS) == 8 and bytes(m.uc.mem_read(CAPS + 8, 4)) == b"\xEE" * 4,
          "(0.23) ... a 10-byte buffer: two whole words, no file needed")
    # reason 12: a fence that has passed; one that hasn't, polled
    o, v, _ = m.call(d["entry"], {0: 12, 1: f, 2: fence, 3: 0, 12: d["r12"]})
    check(not v and o[0] == 0, "(0.23) reason 12: a passed fence: 0")
    m.fe_auto = False
    r9, fence2 = submit(mod, f, [NOP, 0])
    o, v, _ = m.call(d["entry"], {0: 12, 1: f, 2: fence2, 3: 0, 12: d["r12"]})
    check(not v and r9 == 0 and o[0] == (1 << 32) - 110, "(0.23) ... a fence not yet passed, polled: -ETIMEDOUT")
    m.run_fe()
    m.fe_auto = True
    check(wait_fence(mod, f, fence2, 50) == 0, "(0.23) ... and then it passes")
    o, v, _ = m.call(d["entry"], {0: 12, 1: 999, 2: 1, 3: 0, 12: d["r12"]})
    check(not v and o[0] == (1 << 32) - 22, "(0.23) ... not a file: -EINVAL")
    # (0.26) the 2D core ('R' 0x20): off by default, refused (ENODEV) with
    # out[0] 0; INFO answers 0 and says why it can't be had
    req2d = 3 << 30 | 140 << 16 | ord('R') << 8 | 0x20
    r, dd = ioctl(mod, f, req2d, struct.pack("<I", 1) + b"\0" * 136)
    o2 = struct.unpack("<35I", dd)
    check(r == -19 and o2[19] == 0, "(0.26) the 2D core off: a clear refused (ENODEV), state 0 (%d %d)" % (r, o2[19]))
    r, dd = ioctl(mod, f, req2d, b"\0" * 140)
    check(r == 0, "(0.26) ... INFO answers 0 (%d)" % r)
    m.output = ""
    mod.command("EtnaRender", "2d on", 2)
    r, dd = ioctl(mod, f, req2d, b"\0" * 140)
    o2 = struct.unpack("<35I", dd)
    check(r == 0 and o2[19] in (3, 4), "(0.26) ... on: INFO's state %d (the model's 2D core reads 0)" % o2[19])
    mod.command("EtnaRender", "2d zero", 2)	# (0.32) accepted
    # (0.33) another GC320 driver loaded (Geminus, R-Comp's IMXGC320): state 2
    for other in ("Geminus", "IMXGC320"):
        saved = set(m.modules)
        ioctl(mod, f, req2d, b"\0" * 140)      # (0.34) looked: none there
        m.modules = saved | {other}
        # (0.34) looked for again when a module has started, not before
        m.uc.mem_write(SCRATCH + 0x5000, other.encode() + b"\0")
        looks = len(m.module_lookups)
        r, dd = ioctl(mod, f, req2d, b"\0" * 140)
        check(struct.unpack("<35I", dd)[19] != 2 and len(m.module_lookups) == looks, "(0.34) no lookups in between")
        m.call(mod.base + mod.service, {1: 0xDA, 2: SCRATCH + 0x5000, 12: m.pw})
        r, dd = ioctl(mod, f, req2d, b"\0" * 140)
        o2 = struct.unpack("<35I", dd)
        check(r == 0 and o2[19] == 2, "(0.33) %s loaded: INFO's state 2 (%d %d)" % (other, r, o2[19]))
        r, dd = ioctl(mod, f, req2d, struct.pack("<I", 1) + b"\0" * 136)
        check(r == -19, "(0.33) ... a clear refused: ENODEV (%d)" % r)
        m.modules = saved
    mod.command("EtnaRender", "2d off", 2)
    # (0.27) the 148-byte form: ASYNC refused at 140 bytes, taken at 148
    # (the model's core reads 0: refused, ENODEV, but the size is taken)
    r, dd = ioctl(mod, f, req2d, struct.pack("<II", 1, 128) + b"\0" * 132)
    check(r == -22, "(0.27) ASYNC in a 140-byte request: EINVAL (%d)" % r)
    req2d148 = 3 << 30 | 148 << 16 | ord('R') << 8 | 0x20
    r, dd = ioctl(mod, f, req2d148, b"\0" * 148)
    check(r == 0, "(0.27) INFO in a 148-byte request: 0 (%d)" % r)
    # (0.27) reason 13 with the setting off: no YUV formats
    CAPS = SCRATCH + 0x7E00
    o, v, _ = m.call(d["entry"], {0: 13, 1: f, 2: CAPS, 3: 64, 12: d["r12"]})
    check(not v and o[0] == 0 and not m.word(CAPS + 8) & 0x60 and not m.word(CAPS + 12) & 2,
          "(0.27) caps, the 2D core off: no I420/NV12, no SCALE (&%X &%X)" % (m.word(CAPS + 8), m.word(CAPS + 12)))
    check(o[2] == 44 and not m.word(CAPS + 32) & 512 and m.word(CAPS + 40) == 0,
          "(0.29) caps: 44 bytes; no CONVERT, no convert_layouts with the 2D core off (%d)" % o[2])
    # (0.29) reason 16, RISC3D_Convert: a 92-byte block; the 2D core off:
    # -ENODEV; a short block, or full range: -EINVAL
    CV = SCRATCH + 0x7C00
    blk = struct.pack("<23I", 92, 1, 0x32315559, 0, 256, 256 * 64, 256 * 64 + 128 * 32, 128,
                      0, 0, 256, 64, 1, 0, 1024, 0x34325258, 0, 256, 64, 16, 0, 0, 0)
    m.uc.mem_write(CV, blk)
    o, v, _ = m.call(d["entry"], {0: 16, 1: f, 2: CV, 12: d["r12"]})
    check(not v and o[0] == (1 << 32) - 19, "(0.29) reason 16, the 2D core off: -ENODEV (%d)" % (o[0] - (1 << 32)))
    m.uc.mem_write(CV, struct.pack("<I", 40))
    o, v, _ = m.call(d["entry"], {0: 16, 1: f, 2: CV, 12: d["r12"]})
    check(not v and o[0] == (1 << 32) - 22, "(0.29) ... a short block: -EINVAL")
    m.uc.mem_write(CV, blk[:76] + struct.pack("<I", 16 | 128) + blk[80:])
    o, v, _ = m.call(d["entry"], {0: 16, 1: f, 2: CV, 12: d["r12"]})
    check(not v and o[0] == (1 << 32) - 22, "(0.29) ... full range: -EINVAL")
    o, v, _ = m.call(d["entry"], {0: 16, 1: 999, 2: CV, 12: d["r12"]})
    check(not v and o[0] == (1 << 32) - 22, "(0.29) ... not a file: -EINVAL")
    # (0.25) reason 15, RISC3D_CPURead: r1 file, r2 address, r3 length
    n0 = len(m.cache_ranges)
    o, v, _ = m.call(d["entry"], {0: 15, 1: f, 2: SCRATCH + 0x4000, 3: 4096, 12: d["r12"]})
    check(not v and o[0] == 0 and (SCRATCH + 0x4000, SCRATCH + 0x5000) in m.cache_ranges[n0:],
          "(0.25) reason 15: the range cleaned and invalidated by address (%s)" % (m.cache_ranges[n0:],))
    o, v, _ = m.call(d["entry"], {0: 15, 1: f, 2: 0x90000000, 3: 4096, 12: d["r12"]})
    check(not v and o[0] == (1 << 32) - 14, "(0.25) ... memory that isn't there: -EFAULT")
    o, v, _ = m.call(d["entry"], {0: 15, 1: f, 2: 0x90000000, 3: 0, 12: d["r12"]})
    check(not v and o[0] == 0, "(0.25) ... nothing to read: 0")
    o, v, _ = m.call(d["entry"], {0: 15, 1: 999, 2: SCRATCH, 3: 64, 12: d["r12"]})
    check(not v and o[0] == (1 << 32) - 22, "(0.25) ... not a file: -EINVAL")

    # (0.15) reason 10: RISC3D_Reserve, r2 bytes, r3 flags (1 now)
    o, v, _ = m.call(d["entry"], {0: 10, 1: f, 2: 2 << 20, 3: 1, 12: d["r12"]})
    check(not v and o[0] == 0 and o[1] >= 2048, "reason 10: 2 MB reserved now (%d, %d KB)" % (o[0], o[1]))
    o, v, _ = m.call(d["entry"], {0: 10, 1: f, 2: 0, 3: 8, 12: d["r12"]})
    check(not v and o[0] == (1 << 32) - 22, "... an unknown flag: -EINVAL")
    o, v, _ = m.call(d["entry"], {0: 10, 1: 999, 2: 0, 3: 0, 12: d["r12"]})
    check(not v and o[0] == (1 << 32) - 22, "... not a file: -EINVAL")
    # (0.15) reason 8: settings
    names = []
    for k in range(5):
        o, v, _ = m.call(d["entry"], {0: 8, 1: 0, 2: k, 12: d["r12"]})
        check(not v, "reason 8 describe %d" % k)
        if not o[0]:
            break
        names.append((m.cstr(o[0]), m.cstr(o[1]), m.cstr(o[2]), o[3], o[4], o[5], o[6]))
    check([n[0] for n in names] == ["keep", "ahead", "sleep", "video2d"], "(0.27) four settings: %s" % names)
    check(names[3][1] == "Use the 2D core for video" and names[3][4] == 1 and names[3][6] == 0,
          "(0.27) video2d: a tick box, off by default (%s)" % (names[3:],))
    check(names[0][2] == "MB" and names[0][4] == 256 and names[0][5] == 0xFFFFFFFF and names[0][6] == 32,
          "keep: MB, up to the area, not set, 32 by default on 2 GB (%s)" % (names[0],))
    check(names[2][4] == 1 and names[2][6] == 0, "sleep: a tick box, off")
    KEY = SCRATCH + 0x7F00
    m.uc.mem_write(KEY, b"keep\0")
    o, v, _ = m.call(d["entry"], {0: 8, 1: 1, 2: KEY, 3: 4, 12: d["r12"]})
    check(not v and o[0] == 4, "set keep 4 MB")
    o, v, _ = m.call(d["entry"], {0: 8, 1: 1, 2: KEY, 3: 999, 12: d["r12"]})
    check(v and m.word(o[0]) == 0x824011, "keep 999 MB: out of range ((0.20) &824011, its own error)")
    m.uc.mem_write(KEY, b"frogs\0")
    o, v, _ = m.call(d["entry"], {0: 8, 1: 1, 2: KEY, 3: 1, 12: d["r12"]})
    check(v and m.word(o[0]) == 0x824010, "an unknown key: an error ((0.20) &824010, its own)")
    m.uc.mem_write(KEY, b"sleep\0")
    o, v, _ = m.call(d["entry"], {0: 8, 1: 1, 2: KEY, 3: 1, 12: d["r12"]})
    check(not v and o[0] == 1, "set sleep on")

    # (0.15) a wait that isn't done makes OS_UpCall 6, marked "V3DR";
    # claimed with sleep on: -EINTR, then done once the job is
    m.upcalls = []
    m.upcall_claim = True
    m.fe_freeze = True                  # (the job stays on the GPU until let go)
    r, fence = submit(mod, f, [NOP, 0])
    rw = wait_fence(mod, f, fence, 50)
    m.fe_freeze = False
    check(r == 0 and rw == -4, "a claimed wait, sleep on: -EINTR (%d)" % rw)
    check(m.upcalls and m.upcalls[0][1] == 0x52443356 and m.upcalls[0][2] == 1,
          "... OS_UpCall 6 with V3DRender's mark, ending the request (%s)" % m.upcalls[:1])
    word = m.upcalls[0][0] if m.upcalls else 0
    check(word and m.word(word) == 0, "... its poll word clear")
    sc = m.setcallbacks
    m.gpu_irq()
    check(m.word(word) == 1 and m.setcallbacks > sc, "the job's interrupt sets it and asks for a callback")
    check(wait_fence(mod, f, fence, 50) == 0, "asked again: done")
    # (0.18) *EtnaRender upcalls off: a wait that isn't done polls, with
    # no OS_UpCall 6, and the job's interrupt asks for no callback
    m.output = ""
    mod.command("EtnaRender", "upcalls off", 2)
    mod.command("EtnaRender")
    check("upcalls OFF (waits poll)" in m.output, "(0.18) *EtnaRender shows upcalls off")
    m.upcalls = []
    sc = m.setcallbacks
    m.fe_freeze = True
    r, fence = submit(mod, f, [NOP, 0])
    rw = wait_fence(mod, f, fence, 3)
    check(r == 0 and rw == -110 and not m.upcalls,
          "... a wait that isn't done times out with no OS_UpCall 6 (%d, %s)" % (rw, m.upcalls[:1]))
    m.fe_freeze = False
    m.gpu_irq()
    check(m.setcallbacks == sc, "... and the job's interrupt makes no OS_SetCallBack (%d, %d)" % (m.setcallbacks, sc))
    check(wait_fence(mod, f, fence, 50) == 0, "... done")
    mod.command("EtnaRender", "upcalls on", 2)
    m.output = ""
    mod.command("EtnaRender", "irqack off", 2)
    mod.command("EtnaRender")
    check("upcalls on, irqack off, " in m.output, "(0.18) upcalls back on; irqack off shown")
    mod.command("EtnaRender", "irqack on", 2)
    m.upcall_claim = False
    m.uc.mem_write(KEY, b"sleep\0")
    m.call(d["entry"], {0: 8, 1: 1, 2: KEY, 3: 0xFFFFFFFF, 12: d["r12"]})
    # (0.15) published fences ('R' 6): the area, the last finished job,
    # the file's BO entries by handle
    a = struct.pack("<QIIIIIIII", 0, 0, 0, 0, 0, 0, 0, 0, 0)
    rr, dd = ioctl(mod, f, 3 << 30 | len(a) << 16 | ord("R") << 8 | 6, a)
    pbase, done_off, so, sc, bo_off, bo_count, stride, ver, _ = struct.unpack("<QIIIIIIII", dd)
    fa = [a2 for a2 in m.areas.values() if a2["name"] == "EtnaRender fences"]
    check(rr == 0 and fa and pbase == fa[0]["base"] and done_off == 64 and sc == 0 and stride == 8
          and bo_count == 4096 and ver == 1, "FENCES: the area made, its layout (%d)" % rr)
    r, fence = submit(mod, f, [NOP, 0], bos=[(2, h)])
    m.gpu_irq()
    check(r == 0 and wait_fence(mod, f, fence, 50) == 0, "a job using a BO")
    check(m.word(pbase + done_off) == fence, "... done published (%d, %d)" % (m.word(pbase + done_off), fence))
    check(m.word(pbase + bo_off + (h - 1) * 8) == fence and m.word(pbase + bo_off + (h - 1) * 8 + 4) == fence,
          "... the BO's entry: its last job, its last writer")

    # (0.15) claiming ahead: the ticker asks for a callback once no
    # program has called for 5 cs, and the callback claims a chunk
    m.uc.mem_write(KEY, b"ahead\0")
    m.call(d["entry"], {0: 8, 1: 1, 2: KEY, 3: 64, 12: d["r12"]})
    bufs = [a for a in m.areas.values() if a["name"] == "EtnaRender buffers"][0]
    m.run_callbacks()                   # (any asked for earlier)
    m.time += 10
    m.ticker()
    check(len(m.callbacks) == 1, "the ticker asks for a callback to claim ahead (%s)" % m.callbacks)
    claimed = len(bufs["claimed"])
    m.run_callbacks()
    check(len(bufs["claimed"]) > claimed, "... which claims a chunk (%d -> %d)" % (claimed, len(bufs["claimed"])))
    # (0.33) the EventV claimant: the VSync event (4) goes into the module
    # (nothing waiting: nothing started), other events pass straight on;
    # registers, modes and stacks as they were
    ev = os.environ.get("EVENT_ENTRY")
    if ev:
        at = mod.base + int(ev, 0)
        check(m.event(at, m.pw, 4), "(0.33) the VSync event, in IRQ mode: back through lr, all kept")
        check(m.event(at, m.pw, 4, 0x93), "(0.33) ... and in SVC mode")
        check(m.event(at, m.pw, 9), "(0.33) another event: passed straight on")
    m.output = ""
    mod.command("EtnaRender")
    check("Memory kept:" in m.output and "Waits:                 upcalls on, irqack on, sleep off: " in m.output, "*EtnaRender: memory and waits")
    # (0.16) the submits' steps, timed by the HAL's counter
    check(m.counter_reads > 0, "(0.16) the HAL's counter is read")
    check("Submits timed:         " in m.output and "  us each:             " in m.output
          and " + copy in " in m.output and " + check " in m.output,
          "*EtnaRender: the submits' times (%s)" % [l for l in m.output.splitlines() if "ubmit" in l or "us each" in l])
    timed = [l for l in m.output.splitlines() if l.startswith("Submits timed:")][0]
    check(int(timed.split(":")[1].split(",")[0]) > 0, "... some submits timed (%s)" % timed)
    check(mod.command("EtnaRender", "memory 8 4", 3) is None and "kept for programs: 8 MB; claimed ahead: 4 MB" in m.output,
          "*EtnaRender memory 8 4")
    check(mod.command("EtnaRender", "sleep on", 2) is None, "*EtnaRender sleep on")
    check(mod.command("EtnaRender", "sleep sideways", 2) is not None, "*EtnaRender sleep sideways: syntax")

    # (0.15) GEM_USERPTR: the program's memory, its own pages in the
    # GPU's page table; RISC OS moving one (Service_PagesUnsafe/Safe)
    # holds the jobs and the table follows
    pt = [a2 for a2 in m.areas.values() if a2["name"] == "EtnaRender page table"][0]
    USER = SCRATCH + 0x80000
    a = struct.pack("<QQII", USER, 3 * 4096, 3, 0)
    rr, dd = ioctl(mod, f, ioc(3, 8, len(a)), a)
    uh = struct.unpack("<QQII", dd)[3]
    check(rr == 0 and uh, "GEM_USERPTR: 3 pages taken, handle %d (%d)" % (uh, rr))
    r2, d2 = ioctl(mod, f, ioc(3, 3, 16), struct.pack("<IIQ", uh, 0, 0))
    check(r2 == 0 and struct.unpack("<IIQ", d2)[2] == USER, "... GEM_INFO gives the program's own address")
    o, v, _ = m.call(d["entry"], {0: 11, 1: f, 2: USER, 3: 4096, 4: 1, 12: d["r12"]})
    iova = o[2]
    check(not v and o[0] == 0 and o[1] and iova >= 0x80000000, "reason 11: RISC3D_Import (%d, %d, &%X)" % (o[0], o[1], iova))
    ent = pt["base"] + ((iova - 0x80000000) >> 12) * 4
    check(m.word(ent) == 0x38000000, "... the GPU's page table points at its page (&%X)" % m.word(ent))
    o, v, _ = m.call(d["entry"], {0: 11, 1: f, 2: USER + 2, 3: 4096, 4: 0, 12: d["r12"]})
    check(not v and o[0] == (1 << 32) - 22, "... not page-aligned: -EINVAL")
    # (0.23) reason 14: RISC3D_Release, the import's handle given back
    o, v, _ = m.call(d["entry"], {0: 11, 1: f, 2: USER + 8192, 3: 4096, 4: 1, 12: d["r12"]})
    rh = o[1]
    o, v, _ = m.call(d["entry"], {0: 14, 1: f, 2: rh, 12: d["r12"]})
    check(not v and rh and o[0] == 0, "(0.23) reason 14: an import released (handle %d)" % rh)
    o, v, _ = m.call(d["entry"], {0: 14, 1: f, 2: rh, 12: d["r12"]})
    check(not v and o[0] != 0, "(0.23) ... and not twice (%d)" % (o[0] - (1 << 32)))
    blk = SCRATCH + 0x7E00
    m.uc.mem_write(blk, struct.pack("<3I", 0, USER, 0x38000000))
    m.call(mod.base + mod.service, {0: 0, 1: 0x8E, 2: blk, 3: 1, 12: m.pw})
    after = SCRATCH + 0x7E40
    m.uc.mem_write(after, struct.pack("<3I", 0, USER, 0x3A000000))
    m.user_moved[0] = 0x3A000000
    m.call(mod.base + mod.service, {0: 0, 1: 0x8F, 2: 1, 3: blk, 4: after, 12: m.pw})
    check(m.word(ent) == 0x3A000000, "a page moved: the table follows (&%X)" % m.word(ent))
    m.output = ""
    mod.command("EtnaRender")
    check("Imports:               3 taken; RISC OS moved their pages 1 times (2 pages)" in m.output,  # (0.23: one more, released)
          "*EtnaRender: the imports\n" + "".join(l + "\n" for l in m.output.splitlines() if "Imports" in l))

    # (0.40) RISC OS never says they're safe: after 3 s the ticker asks
    # for a callback, which gives the move up once the call it was in has
    # gone (the SVC stack shallower)
    ent = pt["base"] + ((iova - 0x80000000) >> 12) * 4
    m.uc.mem_write(blk, struct.pack("<3I", 0, USER, 0x3A000000))
    m.svc_depth = 512
    m.call(mod.base + mod.service, {0: 0, 1: 0x8E, 2: blk, 3: 1, 12: m.pw})
    m.svc_depth = 0
    m.run_callbacks()
    m.ticker()
    m.run_callbacks()
    check(m.word(ent) == 0x3A000000, "(0.40) not given up at once")
    m.time += 400
    m.ticker()
    check(len(m.callbacks) == 1, "(0.40) after 3 s a callback is asked for (%s)" % m.callbacks)
    m.svc_depth = 1024
    m.run_callbacks()
    check(m.word(ent) == 0x3A000000, "(0.40) still inside the call that moves them: left alone")
    m.svc_depth = 0
    m.ticker()
    m.run_callbacks()
    check(m.word(ent) != 0x3A000000, "(0.40) the call gone: the GPU goes on without the page (&%X)" % m.word(ent))
    m.output = ""
    mod.command("EtnaRender")
    check("page moves RISC OS never finished: 1 " in m.output, "(0.40) *EtnaRender says so\n" + m.output)
    check("of RISC OS's memory" in m.output and "imported now" in m.output, "(0.40) refusals and imports shown")

    # the status
    m.output = ""
    mod.command("EtnaRender")
    check("Presents:" in m.output and "copied by the GPU:" in m.output, "*EtnaRender: the presents")
    check(not m.gpu_errors, "the GPU saw nothing wrong: %s" % m.gpu_errors[:3])
    check(mod.finalise() is None, "goes")


try:
    main()
except (EmuError, UcError) as e:
    failures += 1
    print("FAIL: stopped:", e)
print("module in the emulator: %d checks, %d failed" % (checks, failures))
sys.exit(1 if failures else 0)
