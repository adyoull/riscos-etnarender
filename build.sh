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
CORE="core/etna_hw.c core/etna_buffer.c core/etna_mmu.c core/etna_cmd.c core/etna_gem.c core/etna_submit.c core/etna_ioctl.c core/etna_present.c core/etna_pctr.c core/etna_2d.c"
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
grep -q "makes the first job loop for ever" out/obj/checkhost-hang.txt \
  && grep -q "passed: one timeout, one reset" out/obj/checkhost-hang.txt \
  || { cat out/obj/checkhost-hang.txt; echo "the hang test didn't use the looping job"; exit 1; }
tail -1 out/obj/checkhost-hang.txt
# (kit 6) the present test against the model screen: the GPU's copy,
# the CPU's (out of step, ragged edges), a tiled source, every step
# passed; and on a 16 bpp screen (the CPU converting)
# (kit 13: 10 rectangles at 32 bpp, the 3 split ones included; 7 at
# 16 bpp, where the split layout isn't presented straight; P5c each way)
for v in "" SIM_SCREEN16=1; do
  n=10; [ -n "$v" ] && n=7
  env $v out/checkhost present > out/obj/checkhost-present.txt || { cat out/obj/checkhost-present.txt; exit 1; }
  grep -q "^EtnaCheck present: [0-9]* passed, 0 failed" out/obj/checkhost-present.txt \
    && grep -q "the probe answered 0" out/obj/checkhost-present.txt \
    && [ "$(grep -c "passed: every pixel of the rectangle has the colour" out/obj/checkhost-present.txt)" = "$n" ] \
    && [ "$(grep -c "passed: the pixels just outside each edge unchanged" out/obj/checkhost-present.txt)" = "$n" ] \
    && { [ -n "$v" ] || grep -q "passed: every request's edges staged" out/obj/checkhost-present.txt; } \
    && grep -q "the CPU waiting (as before 0.13): the requests" out/obj/checkhost-present.txt \
    && grep -q "straight to the screen: 100 in" out/obj/checkhost-present.txt \
    && grep -q "through the staging buffer (as before 0.12): 100 in" out/obj/checkhost-present.txt \
    && grep -q "passed: the last one is on the screen" out/obj/checkhost-present.txt \
    || { cat out/obj/checkhost-present.txt; echo "the present test ($v): not as expected"; exit 1; }
  [ -n "$v" ] || grep -q "by the GPU: 1 rectangles; by the CPU: 0 pixels" out/obj/checkhost-present.txt \
    && grep -q "by the GPU: 0 rectangles; by the CPU: 32768 pixels" out/obj/checkhost-present.txt \
    || { cat out/obj/checkhost-present.txt; echo "the present test: GPU and CPU parts not as expected"; exit 1; }
  echo "$v $(tail -1 out/obj/checkhost-present.txt)"
done
# (kit 14) the extras on the model, sleep off and on
for v in extras extras-sleep; do
  SIM_WAITS=1 out/checkhost $v > out/obj/checkhost-$v.txt || { cat out/obj/checkhost-$v.txt; exit 1; }
  grep -q "^EtnaCheck extras: [0-9]* passed, 0 failed" out/obj/checkhost-$v.txt \
    || { cat out/obj/checkhost-$v.txt; echo "the extras ($v): not as expected"; exit 1; }
  echo "$v: $(tail -1 out/obj/checkhost-$v.txt)"
done
# (0.05) the hang test against an older EtnaRender (no Debug 3): the
# STALL, which the simulated GPU hangs on, and which the real GC2000
# goes past (SIM_STALLPASSES): no failure either way
# (kit 9) the speed test runs through on the model (its clock stands
# still, so no figures), the cached picture kept right
out/checkhost speed > out/obj/checkhost-speed.txt || { cat out/obj/checkhost-speed.txt; exit 1; }
grep -q "^EtnaCheck speed: [0-9]* passed, 0 failed" out/obj/checkhost-speed.txt \
  && [ "$(grep -c "passed: the CPU sees the GPU's clear and keeps its own pixels" out/obj/checkhost-speed.txt)" = 2 ] \
  || { cat out/obj/checkhost-speed.txt; echo "the speed test: not as expected"; exit 1; }
echo "EtnaCheck speed: $(grep -c passed: out/obj/checkhost-speed.txt) passed on the model"
# (kits 23, 24) presents of a cached import with CLEAN_SRC, on the model (and one big rectangle)
out/checkhost presentclean > out/obj/checkhost-pclean.txt || true
grep -q "with CLEAN_SRC: 300 rounds, [0-9]* pixels, 0 wrong in 0 rounds; 0 refused" out/obj/checkhost-pclean.txt \
  && grep -q "passed: every pixel of the big rectangle reached the screen" out/obj/checkhost-pclean.txt \
  && grep -q "passed: every pixel of the other file's clear reached the screen" out/obj/checkhost-pclean.txt \
  || { cat out/obj/checkhost-pclean.txt; echo "the presentclean test: not as expected"; exit 1; }
# (kit 26) the 2D core on the model: every check passes
out/checkhost gc320 > out/obj/checkhost-gc320.txt || true
grep -q "^EtnaCheck: [0-9]* passed, 0 failed" out/obj/checkhost-gc320.txt \
  && grep -q "passed: the picture on the screen" out/obj/checkhost-gc320.txt \
  || { cat out/obj/checkhost-gc320.txt; echo "the gc320 test: not as expected"; exit 1; }
echo "EtnaCheck gc320: the 2D core's work right on the model"
# (kit 27) the queue, fences across the cores, the interrupt, bilinear and
# RISC3D's YUV presents; the same with the work run at once (the interrupt
# and the held 3D job can't be seen then), and with the interrupt not claimed
# (polled: only the interrupt check fails)
out/checkhost video > out/obj/checkhost-video.txt || true
grep -q "^EtnaCheck: [0-9]* passed, 0 failed" out/obj/checkhost-video.txt \
  && grep -q "passed: scaled, three pieces" out/obj/checkhost-video.txt \
  || { cat out/obj/checkhost-video.txt; echo "the video test: not as expected"; exit 1; }
SIM_2D_NOW=1 out/checkhost video > out/obj/checkhost-video-now.txt || true
grep -q "^EtnaCheck: [0-9]* passed, 2 failed" out/obj/checkhost-video-now.txt \
  && grep -q "FAILED: an interrupt for each" out/obj/checkhost-video-now.txt \
  && grep -q "FAILED: ... held in the queue" out/obj/checkhost-video-now.txt \
  || { cat out/obj/checkhost-video-now.txt; echo "the video test (run at once): not as expected"; exit 1; }
SIM_2D_NOCLAIM=1 out/checkhost video > out/obj/checkhost-video-poll.txt || true
grep -q "^EtnaCheck: [0-9]* passed, 1 failed" out/obj/checkhost-video-poll.txt \
  && grep -q "FAILED: an interrupt for each" out/obj/checkhost-video-poll.txt \
  || { cat out/obj/checkhost-video-poll.txt; echo "the video test (polled): not as expected"; exit 1; }
echo "EtnaCheck video: the 2D core's queue, fences and YUV presents right on the model"
# (kit 29) a frame laid out as the VPU's, imported uncached with no CPU
# access, presented 1:1 and scaled: as the 640x360 and 426x240 clips
for c in 640x360 426x240; do
  out/checkhost vpu self:$c > out/obj/checkhost-vpu-$c.txt || true
  grep -q "^EtnaCheck: [0-9]* passed, 0 failed" out/obj/checkhost-vpu-$c.txt \
    && grep -q "passed: the frame on the screen as the CPU converts it" out/obj/checkhost-vpu-$c.txt \
    || { cat out/obj/checkhost-vpu-$c.txt; echo "the vpu test ($c): not as expected"; exit 1; }
done
echo "EtnaCheck vpu: frames laid out as the VPU's right on the model"
# (kit 32) the 1080p scaling cases on the model (the experiments are the
# GC320's to answer)
out/checkhost scale > out/obj/checkhost-scale.txt || true
grep -q "^EtnaCheck: [0-9]* passed, 0 failed" out/obj/checkhost-scale.txt \
  || { cat out/obj/checkhost-scale.txt; echo "the scale test: not as expected"; exit 1; }
echo "EtnaCheck scale: 1080p scaled right on the model"
echo "EtnaCheck presentclean: every changed pixel presented on the model"
# (kit 22) the YUV tiler test on the model (its tiler as the kit supposes)
out/checkhost yuv > out/obj/checkhost-yuv.txt || { cat out/obj/checkhost-yuv.txt; exit 1; }
grep -q "^EtnaCheck yuv: [0-9]* passed, 0 failed" out/obj/checkhost-yuv.txt \
  || { cat out/obj/checkhost-yuv.txt; echo "the yuv test: not as expected"; exit 1; }
echo "EtnaCheck yuv: $(grep -c '1280x720' out/obj/checkhost-yuv.txt) 720p picture tiled on the model"
# (kit 18) the coherence soak test on the model: every word right; and
# with one clear leaving a word stale (SIM_STALE), the word is found
out/checkhost coherence 2 > out/obj/checkhost-coherence.txt || { cat out/obj/checkhost-coherence.txt; exit 1; }
grep -q "^EtnaCheck coherence: [0-9]* passed, 0 failed" out/obj/checkhost-coherence.txt \
  && grep -q "words wrong: 0 (write-combined 0, cached 0)" out/obj/checkhost-coherence.txt \
  || { cat out/obj/checkhost-coherence.txt; echo "the coherence test: not as expected"; exit 1; }
SIM_STALE=7 out/checkhost coherence 2 > out/obj/checkhost-coherence-stale.txt || true
grep -q "^EtnaCheck coherence: [0-9]* passed, 1 failed" out/obj/checkhost-coherence-stale.txt \
  && grep -q "FAILED: every word the CPU or the GPU last wrote" out/obj/checkhost-coherence-stale.txt \
  && grep -q "the GPU's band): " out/obj/checkhost-coherence-stale.txt \
  || { cat out/obj/checkhost-coherence-stale.txt; echo "the coherence test missed a stale word"; exit 1; }
echo "EtnaCheck coherence: $(grep -o "[0-9]* MB checked" out/obj/checkhost-coherence.txt | tail -1) on the model; a stale word found"
SIM_OLDMODULE=1 out/checkhost hang > out/obj/checkhost-hang-old.txt \
  && grep -q "passed: one timeout, one reset" out/obj/checkhost-hang-old.txt \
  || { cat out/obj/checkhost-hang-old.txt; echo "the hang test with an older module: not as expected"; exit 1; }
SIM_OLDMODULE=1 SIM_STALLPASSES=1 out/checkhost hang > out/obj/checkhost-hang-old2.txt \
  && grep -q "the STALL didn't hang the GPU" out/obj/checkhost-hang-old2.txt \
  || { cat out/obj/checkhost-hang-old2.txt; echo "the hang test, STALL not hanging: not as expected"; exit 1; }
echo "EtnaCheck hang with an older module: as expected (STALL hangs: reset; STALL passes: said so)"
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
for c in common/cmodule.c riscos/module.c riscos/plat_imx6.c riscos/imx6_sensors.c $CORE; do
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
  EVENT_ENTRY=0x$(${T}nm out/obj/EtnaRender.elf | awk '$3=="event_entry"{print $1}') \
  python3 -B test/riscos/test_module.py "out/EtnaRender,ffa" > out/obj/emulator.txt 2>&1 \
    || { grep -A2 "^FAIL\|^Traceback" out/obj/emulator.txt | head -60; tail -1 out/obj/emulator.txt; exit 1; }
  tail -1 out/obj/emulator.txt
else
  echo "(unicorn isn't installed: the module's emulator test was skipped)"
fi

# EtnaCheck for RISC OS, and the kit
AC="-std=gnu11 -O2 -mfpu=vfpv3 -mfloat-abi=hard -Wall -Wextra -Werror"
${T}gcc $AC -Iinclude -Icore -Ikit/src -static -o out/obj/etnacheck.elf kit/src/etnacheck.c kit/src/etnacheck_riscos.c
${T}strip out/obj/etnacheck.elf
"${RISCOS_TOOLCHAIN}/bin/elf2aif" -e out/obj/etnacheck.elf "out/obj/EtnaCheck,ff8" > /dev/null
cp "out/EtnaRender,ffa" out/obj/
# (kit 40) CoresTest's thread runs on MWC's cores: UnixLib 5.0.3.13 or later
N="${RISCOS_TOOLCHAIN_MWC:?a toolchain with UnixLib 5.0.3.13 or later (crossdev 1.19)}"
"$N/bin/arm-riscos-gnueabihf-gcc" $AC -Iinclude -static -o out/obj/corestest.elf kit/src/corestest.c -lpthread
"$N/bin/arm-riscos-gnueabihf-strip" out/obj/corestest.elf
"$N/bin/elf2aif" -e out/obj/corestest.elf "out/obj/CoresTest,ff8" > /dev/null
# The kit's files are what they should be. (Kit 3 went out with Check,
# CheckForce and HangTest EMPTY: a version edit had truncated them, and
# nothing looked. An empty Obey file runs without a word.)
ver=$(sed -n 's/^#define VERSION \([0-9]*\).*/\1/p' riscos/module.c)
vs=$(printf "0.%02d" "$ver")		# (0.10: two digits)
for f in kit/Check,feb kit/CheckForce,feb kit/HangTest,feb kit/Present,feb kit/Speed,feb kit/Split,feb kit/Extras,feb kit/Coherence,feb kit/YUV,feb kit/PClean,feb kit/GC320,feb kit/Video,feb kit/VPU,feb kit/Scale,feb kit/Waits,feb kit/Source,feb; do
  grep -q "EtnaCheck" "$f" && grep -q "RMEnsure EtnaRender $vs " "$f" \
    || { echo "kit: $f is empty or names another version than $vs"; exit 1; }
done
grep -q "(EtnaRender $vs," kit/ReadMe,fff || { echo "kit: the ReadMe names another version"; exit 1; }
grep -qF 'EtnaRender\t'"$vs"' (' riscos/header.s || { echo "the help string names another version"; exit 1; }
kit=$(sed -n '1s/^EtnaRender test kit \([0-9]*\) .*/\1/p' kit/ReadMe,fff)
grep -q "hardware test kit $kit)" kit/src/etnacheck.c || { echo "kit: EtnaCheck's banner names another kit than $kit"; exit 1; }
if grep -n "^| (0\.[0-9][0-9])" kit/*,feb | grep -v "($vs)"; then echo "kit: an Obey comment names an older version"; exit 1; fi
python3 tools/mkkit.py out/EtnaRenderTest.zip EtnaRenderTest kit/ReadMe,fff kit/Check,feb \
  kit/CheckForce,feb kit/HangTest,feb kit/Present,feb kit/Speed,feb kit/Split,feb kit/Extras,feb kit/Coherence,feb kit/YUV,feb kit/PClean,feb kit/GC320,feb kit/Video,feb kit/VPU,feb kit/Scale,feb kit/Waits,feb kit/Source,feb kit/Cores,feb "out/obj/CoresTest,ff8" "out/obj/EtnaCheck,ff8" "out/obj/EtnaRender,ffa"
python3 - out/EtnaRenderTest.zip <<'PY'
import sys, zipfile
z = zipfile.ZipFile(sys.argv[1])
empty = [i.filename for i in z.infolist() if not i.filename.endswith("/") and i.file_size < 100]
names = sorted(i.filename.split("/")[-1] for i in z.infolist() if not i.filename.endswith("/"))
if empty or names != ["Check", "CheckForce", "Coherence", "Cores", "CoresTest", "EtnaCheck", "EtnaRender", "Extras", "GC320", "HangTest", "PClean", "Present", "ReadMe", "Scale", "Source", "Speed", "Split", "VPU", "Video", "Waits", "YUV"]:
    sys.exit("kit: the zip isn't right: empty %s, files %s" % (empty, names))
print("kit: twenty-two files, none empty")
PY
ls -la "out/EtnaRender,ffa" out/EtnaRenderTest.zip
# (delivered kits are numbered at delivery)
