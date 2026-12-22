#!/bin/bash
# rootfs.sh disk: in the container from ../Dockerfile, with --privileged -v /dev:/dev: puts
#   build/rootfs.img on a disk like the tablet's, with a test inside.
# rootfs.sh run: on Linux or macOS with qemu-system-aarch64, after "run.sh unpack":
#   starts it with the boot kernel, shows the result, and saves a picture of the screen in build/test.
# ACCEL and TIMEOUT (seconds) are for computers that can only emulate, like GitHub's.
set -euo pipefail
cd "$(dirname "$0")/../build"
mkdir -p test

case $1 in
disk)
	disk=/tmp/disk.img
	truncate -s 10G $disk
	sfdisk -q $disk <<-EOF
		label: gpt
		size=2M, name=modemst1
		size=2M, name=modemst2
		size=2M, name=fsg
		name=rawdump
	EOF
	start=$(sfdisk -J $disk | jq '.partitiontable.partitions[3].start * 512')
	dd if=rootfs.img of=$disk bs=4M seek="$start" oflag=seek_bytes conv=notrunc,sparse status=none
	mount -o loop,offset="$start",subvol=@ $disk /mnt
	btrfs filesystem df -b /mnt | sed -n 's/^Data.*total=\(.*\), used=\(.*\)/\1 \2/p' | {
		read -r total used
		echo "info  image: $(($(stat -c %s rootfs.img) >> 20)) MiB, files fill $((used * 100 / total))% of their space"
		[ $((used * 100 / total)) -ge 98 ] || { echo "FAIL  image: badly packed"; exit 1; }
	}
	sed -i 's/$/ console=ttyAMA0/' /mnt/boot/cmdline
	install -m755 ../test/rootfs-inside.sh /mnt/usr/local/bin/air4c-test
	cat > /mnt/etc/systemd/system/air4c-test.service <<-EOF
		[Unit]
		After=graphical.target air4c-started.service pacman-keyring.service
		[Service]
		Type=oneshot
		Environment=TIMEOUT=${TIMEOUT:-60}
		ExecStart=/usr/local/bin/air4c-test
		StandardOutput=file:/dev/ttyAMA0
		StandardError=inherit
	EOF
	ln -s ../air4c-test.service /mnt/etc/systemd/system/graphical.target.wants/
	if [ -n "${TIMEOUT:-}" ]; then
		for manager in system user; do
			install -Dm644 /dev/stdin /mnt/etc/systemd/$manager.conf.d/test.conf <<-EOF
				[Manager]
				DefaultTimeoutStartSec=$TIMEOUT
				DefaultDeviceTimeoutSec=$TIMEOUT
			EOF
		done
	fi
	# The login prompt would cut off the test's messages.
	ln -s /dev/null /mnt/etc/systemd/system/serial-getty@ttyAMA0.service
	umount /mnt
	cp --sparse=always $disk test/disk.img
	;;
run)
	rm -f test/screen.png test/rootfs.log
	timeout=${TIMEOUT:-120}
	{
		trap '' PIPE # QEMU is gone if the system turned itself off
		# Wait for the test to finish, then take the picture and stop.
		for _ in $(seq "$timeout"); do
			! grep -q '^done' test/rootfs.log 2> /dev/null || break
			sleep 1
		done
		echo "screendump test/screen.png -f png"
		# It turns itself off after 5 seconds.
		for _ in $(seq "${TIMEOUT:-15}"); do
			! grep -q 'reboot: Power down' test/rootfs.log || break
			sleep 1
		done
		echo quit 2> /dev/null || true
	} | qemu-system-aarch64 -machine virt,gic-version=3,its=off,dtb-randomness=off \
		${ACCEL:--accel kvm -accel hvf -cpu host} -smp 4 -m 3G -nodefaults -display none -monitor stdio -serial file:test/rootfs.log \
		-device virtio-gpu-device,xres=1860,yres=2480 -device virtio-tablet-device \
		-drive if=none,id=disk,format=raw,file=test/disk.img,snapshot=on -device virtio-blk-device,drive=disk \
		-global virtio-mmio.force-legacy=false \
		-kernel test/Image -initrd test/ramdisk \
		-append "$(sed -n 's/^command line args: //p' test/info)" > /dev/null
	log=$(tr -d '\r' < test/rootfs.log | grep -aE '^(ok|FAIL|info|done|      [^ ])' || true)
	echo "$log"
	# Emulated, GNOME's session needs some seconds to stop. Any other wait is a fault.
	fine='^$'
	[ -z "${TIMEOUT:-}" ] || fine='User Mana.*UID [0-9]+ \([0-9]+s'
	waits=$(grep -a 'A stop job is running' test/rootfs.log | grep -vE "$fine" || true)
	if [ -z "$waits" ] && grep -q 'reboot: Power down' test/rootfs.log; then
		echo "ok    shuts down without waiting"
	else
		echo "FAIL  shuts down without waiting"
		tail -n 60 test/rootfs.log
		tail -n 1 <<< "$waits"
		exit 1
	fi
	grep -q '^done' <<< "$log" && ! grep -q '^FAIL' <<< "$log"
	;;
esac
