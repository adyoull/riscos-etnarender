#!/bin/bash
# build.sh: builds EtnaRender into out/.
#   out/EtnaRender,ffa   the module (RISC OS 5, i.MX6)
#   out/sim              the core's host test, with a simulated GC2000 (run here)
#   out/EtnaRenderTest.zip  the hardware test kit
# RISCOS_TOOLCHAIN: riscos-crossdev's toolchain (1.12).
#
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (c) 2026 Andrew Youll
set -euo pipefail
cd "$(dirname "$0")"
mkdir -p out/obj
CORE="core/etna_hw.c core/etna_buffer.c core/etna_mmu.c core/etna_cmd.c core/etna_gem.c core/etna_submit.c core/etna_ioctl.c"
INC="-Iinclude -Icore"
HOSTC="gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined $INC"

# Linux's files that must stay exactly Linux's (compared when a Linux
# tree is given: LINUX=<dir>)
if [ -n "${LINUX:-}" ]; then
  for f in common.xml.h state.xml.h state_hi.xml.h state_3d.xml.h state_blt.xml.h cmdstream.xml.h; do
    cmp "$LINUX/drivers/gpu/drm/etnaviv/$f" core/linux/$f
  done
  cmp "$LINUX/include/uapi/drm/etnaviv_drm.h" include/drm/etnaviv_drm.h
  echo "Linux's headers: unchanged"
fi

# the host test, with the address and undefined-behaviour checkers
$HOSTC -o out/sim test/host/sim.c test/host/simgpu.c $CORE
out/sim

# the kit's EtnaCheck against the same simulated GPU
$HOSTC -Itest/host -Ikit/src -o out/checkhost kit/src/etnacheck.c test/host/checkhost.c test/host/simgpu.c $CORE
out/checkhost > out/obj/checkhost.txt || { cat out/obj/checkhost.txt; exit 1; }
tail -1 out/obj/checkhost.txt
out/checkhost hang > out/obj/checkhost-hang.txt || { cat out/obj/checkhost-hang.txt; exit 1; }
tail -1 out/obj/checkhost-hang.txt
# ... and with the GPU's interrupt never arriving: everything passes but
# "its interrupt arrived", and the kit says why
SIM_NOIRQ=1 out/checkhost > out/obj/checkhost-noirq.txt || true
grep -q "^EtnaCheck: 21 passed, 1 failed" out/obj/checkhost-noirq.txt \
  && grep -q "FAIL.*its interrupt arrived" out/obj/checkhost-noirq.txt \
  && grep -q "found it finished by looking" out/obj/checkhost-noirq.txt \
  || { cat out/obj/checkhost-noirq.txt; echo "the kit without the interrupt: not as expected"; exit 1; }
SIM_NOIRQ=1 out/checkhost hang > out/obj/checkhost-noirq-hang.txt || { cat out/obj/checkhost-noirq-hang.txt; exit 1; }
echo "EtnaCheck without the interrupt: as expected (21 passed, 1 failed: the interrupt; hang test passed)"

T=${RISCOS_TOOLCHAIN:?set RISCOS_TOOLCHAIN}/bin/arm-riscos-gnueabihf-
MC="-std=gnu11 -O2 -marm -march=armv7-a -mno-unaligned-access -fpie -fvisibility=hidden \
 -mgeneral-regs-only -ffreestanding -fno-common -fno-stack-protector \
 -fno-asynchronous-unwind-tables -fno-unwind-tables -fno-builtin \
 -nostdinc -isystem $(${T}gcc -print-file-name=include) -Wall -Wextra -Werror -Icommon -Iriscos $INC"
ML="-nostdlib -static -Wl,--no-dynamic-linker -Wl,-T,common/module.ld -Wl,--build-id=none -Wl,-z,norelro"
${T}as -I common -o out/obj/header.o riscos/header.s
objs="out/obj/header.o"
for c in common/cmodule.c riscos/module.c riscos/plat_imx6.c $CORE; do
  o=out/obj/$(basename "${c%.c}").o
  ${T}gcc $MC -c -o "$o" "$c"
  objs="$objs $o"
done
${T}gcc $MC $ML -o out/obj/EtnaRender.elf $objs -lgcc
# (the second link, 64 KB up, through a copy of the script with the base
# written in: this linker doesn't see a --defsym'd __link_base in the
# script's DEFINED(), and both links came out at 0, which check-pic
# then passed whatever the code held. It now refuses identical images.)
sed 's/DEFINED(__link_base) ? __link_base : 0/0x10000/' common/module.ld > out/obj/module-64k.ld
grep -q '^  \. = 0x10000;' out/obj/module-64k.ld
${T}gcc $MC ${ML/common\/module.ld/out\/obj\/module-64k.ld} -o out/obj/EtnaRender-64k.elf $objs -lgcc
${T}objcopy -O binary out/obj/EtnaRender.elf out/obj/EtnaRender-0.bin
${T}objcopy -O binary out/obj/EtnaRender-64k.elf out/obj/EtnaRender-1.bin
python3 -B common/check-pic.py out/obj/EtnaRender-0.bin out/obj/EtnaRender-1.bin 0x10000 \
  0x$(${T}nm out/obj/EtnaRender.elf | awk '$3=="__got_start"{print $1}') \
  0x$(${T}nm out/obj/EtnaRender.elf | awk '$3=="__got_end"{print $1}')
cp out/obj/EtnaRender-0.bin "out/EtnaRender,ffa"

# the module itself in Unicorn, with a stand-in i.MX6 (pip install unicorn)
if python3 -c "import unicorn" 2>/dev/null; then
  python3 -B test/riscos/test_module.py "out/EtnaRender,ffa" | tail -1
else
  echo "(unicorn isn't installed: the module's emulator test was skipped)"
fi

# EtnaCheck for RISC OS, and the kit
AC="-std=gnu11 -O2 -mfpu=vfpv3 -mfloat-abi=hard -Wall -Wextra -Werror"
${T}gcc $AC -Iinclude -Icore -Ikit/src -static -o out/obj/etnacheck.elf kit/src/etnacheck.c kit/src/etnacheck_riscos.c
${T}strip out/obj/etnacheck.elf
"${RISCOS_TOOLCHAIN}/bin/elf2aif" -e out/obj/etnacheck.elf "out/obj/EtnaCheck,ff8" > /dev/null
cp "out/EtnaRender,ffa" out/obj/
python3 tools/mkkit.py out/EtnaRenderTest.zip EtnaRenderTest kit/ReadMe,fff kit/Check,feb \
  kit/CheckForce,feb kit/HangTest,feb "out/obj/EtnaCheck,ff8" "out/obj/EtnaRender,ffa"
ls -la "out/EtnaRender,ffa" out/EtnaRenderTest.zip
# (delivered kits are numbered at delivery)
