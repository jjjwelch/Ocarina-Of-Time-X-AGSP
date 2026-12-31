#!/bin/bash
# mixer_test.sh -- builds mixer_test.c three times over (the plain mixer, the console's, the comparison) and runs it under qemu-arm
cd "$(dirname "$0")" || exit 1; o=../../../build-arm/test; mkdir -p $o
cc="python3 -m ziglang cc -target arm-linux-gnueabihf.2.29 -mcpu=cortex_a7 -mfpu=neon-vfpv4 -O2 -w -DLUS_XBOX -fno-sanitize=undefined -fsigned-char -I ../../../arm/include -I ../../../Shipwright/soh -I ../../../Shipwright/soh/include -I ../../../Shipwright/soh/soh -I ../../../libultraship/include"
$cc -U__ARM_NEON -DSIDE=ref -c mixer_test.c -o $o/mt_ref.o && $cc -DLUS_ARM -DSIDE=neon -c mixer_test.c -o $o/mt_neon.o && $cc mixer_test.c $o/mt_ref.o $o/mt_neon.o -o $o/mixer_test && QEMU_LD_PREFIX=${QEMU_LD_PREFIX:-/root/arm/root} qemu-arm $o/mixer_test
