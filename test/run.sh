#!/bin/sh
# Checks boot.img, on Linux or macOS. Needs qemu-system-aarch64 and dtc.
set -eu
cd "${BUILD:-$(dirname "$0")/../build}"
mkdir -p test
python3 mkbootimg/unpack_bootimg.py --boot_img boot.img --out test > test/info

echo "The recovery overlay has the label the bootloader needs"
tail -c +65 test/recovery_dtbo > test/recovery.dtbo
fdtget test/recovery.dtbo /__fixups__ chosen

echo "The boot kernel starts, and restarts if there is neither Linux nor USB"
gzip -dc test/kernel > test/Image
# Load it at the same unaligned address as the bootloader: text_offset = 0x80000
printf '\0\0\10' | dd of=test/Image bs=1 seek=8 conv=notrunc 2> /dev/null
qemu-system-aarch64 -machine virt,gic-version=3,its=off,dtb-randomness=off \
	-accel kvm -accel hvf -accel tcg -cpu max -smp 2 -m 1G \
	-nodefaults -nographic -serial stdio -no-reboot \
	-kernel test/Image -initrd test/ramdisk \
	-append "$(sed -n 's/^command line args: //p' test/info) panic=1" < /dev/null | tee test/log
grep -q "boot: no USB, restarting" test/log
