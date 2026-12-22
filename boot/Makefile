# make: build the boot kernel and pack it into ../build/boot.img, for the
# recovery partition. Runs in the container from ../Dockerfile.

# Linux needs a file system that tells upper and lower case apart.
BUILD   ?= /tmp/boot
KERNEL  := $(BUILD)/boot/arch/arm64/boot
ROOT    := $(BUILD)/initramfs

# Leave the bootloader's display, clocks and power alone, and never idle deeply.
CMDLINE := maxcpus=1 cpuidle.off=1 clk_ignore_unused pd_ignore_unused regulator_ignore_unused

../build/boot.img: init recovery.dts kernel
	rm -rf $(ROOT)
	mkdir -p $(addprefix $(ROOT)/,bin dev mnt proc sbin sys)
	cp init $(ROOT)/
	cp /usr/bin/busybox $(ROOT)/bin/
	cp /usr/bin/kexec $(ROOT)/sbin/
	ldd /usr/bin/kexec | grep -o '/[^ ]*lib[^ ]*' | xargs cp -L --parents -t $(ROOT)
	cd $(ROOT) && find . | cpio -o -H newc -R 0:0 | gzip -9 > ../initramfs.gz
	dtc -@ -O dtb -o $(BUILD)/recovery.dtbo recovery.dts
	python3 dtbo-table.py $(BUILD)/recovery.dtbo > $(BUILD)/recovery.img
	mkbootimg --header_version 2 --pagesize 4096 \
		--os_version 11.0.0 --os_patch_level 2025-10 \
		--base 0 --kernel_offset 0x8000 --ramdisk_offset 0x1000000 \
		--tags_offset 0x100 --dtb_offset 0x1f00000 --cmdline "$(CMDLINE)" \
		--kernel $(KERNEL)/Image.gz --ramdisk $(BUILD)/initramfs.gz \
		--dtb $(KERNEL)/dts/qcom/air4c.dtb --recovery_dtbo $(BUILD)/recovery.img -o $@

kernel:
	+$(MAKE) -C ../kernel BUILD=$(BUILD) boot

.PHONY: kernel
