#!/bin/bash
# run.sh unpack: in the container from ../Dockerfile: takes build/boot.img apart.
# run.sh run: on Linux or macOS with qemu-system-aarch64: starts the boot kernel.
#   ACCEL and TIMEOUT (seconds) are for computers that can only emulate, like GitHub's.
set -euo pipefail
cd "$(dirname "$0")/../build"
mkdir -p test

case $1 in
unpack)
	unpack_bootimg --boot_img boot.img --out test > test/info
	echo "The recovery overlay has the label the bootloader needs"
	tail -c +65 test/recovery_dtbo > test/recovery.dtbo
	fdtget test/recovery.dtbo /__fixups__ chosen
	gzip -dc test/kernel > test/Image
	# Load it at the same unaligned address as the bootloader: text_offset = 0x80000
	printf '\0\0\10' | dd of=test/Image bs=1 seek=8 conv=notrunc 2> /dev/null
	;;
run)
	echo "The boot kernel starts, and restarts if there is neither Linux nor USB"
	# A boot kernel that dies says nothing, and would run forever.
	timeout "${TIMEOUT:-60}" qemu-system-aarch64 -machine virt,gic-version=3,its=off,dtb-randomness=off \
		${ACCEL:--accel kvm -accel hvf -cpu host} -smp 2 -m 1G \
		-nodefaults -nographic -serial stdio -no-reboot \
		-kernel test/Image -initrd test/ramdisk \
		-append "$(sed -n 's/^command line args: //p' test/info) panic=1" < /dev/null | tee test/log
	grep -q "boot: no USB, restarting" test/log
	grep -q "reboot: Restarting system" test/log
	;;
esac
