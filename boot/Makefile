# make: pack the boot kernel into boot.img, for the recovery partition
# Needs ../kernel to be built, and the packages busybox-static, kexec-tools,
# cpio and device-tree-compiler.

BUILD     ?= $(CURDIR)/../build
MKBOOTIMG := $(BUILD)/mkbootimg
ROOT      := $(BUILD)/initramfs

# Leave the bootloader's display, clocks and power alone, and never idle deeply.
CMDLINE := maxcpus=1 cpuidle.off=1 clk_ignore_unused pd_ignore_unused regulator_ignore_unused

$(BUILD)/boot.img: init recovery.dts $(BUILD)/boot/arch/arm64/boot/Image.gz $(BUILD)/air4c/arch/arm64/boot/dts/qcom/air4c.dtb | $(MKBOOTIMG)
	rm -rf $(ROOT)
	mkdir -p $(addprefix $(ROOT)/,bin dev mnt proc sbin sys)
	cp init $(ROOT)/
	cp /bin/busybox $(ROOT)/bin/
	cp /sbin/kexec $(ROOT)/sbin/
	ldd /sbin/kexec | grep -o '/lib[^ ]*' | xargs cp -L --parents -t $(ROOT)
	cd $(ROOT) && find . | cpio -o -H newc -R 0:0 | gzip -9 > ../initramfs.gz
	dtc -@ -O dtb -o $(BUILD)/recovery.dtbo recovery.dts
	python3 dtbo-table.py $(BUILD)/recovery.dtbo > $(BUILD)/recovery.img
	python3 $(MKBOOTIMG)/mkbootimg.py --header_version 2 --pagesize 4096 \
		--os_version 11.0.0 --os_patch_level 2025-10 \
		--base 0 --kernel_offset 0x8000 --ramdisk_offset 0x1000000 \
		--tags_offset 0x100 --dtb_offset 0x1f00000 --cmdline "$(CMDLINE)" \
		--kernel $(word 3,$^) --ramdisk $(BUILD)/initramfs.gz --dtb $(word 4,$^) \
		--recovery_dtbo $(BUILD)/recovery.img -o $@

# Ubuntu's mkbootimg package is broken (a Python module is missing).
$(MKBOOTIMG):
	git clone https://android.googlesource.com/platform/system/tools/mkbootimg $@
	git -C $@ checkout -q d2bb0af5ba6d3198a3e99529c97eda1be0b5a093
