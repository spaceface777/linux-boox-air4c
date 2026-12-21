# make: build the real kernel (air4c.config) and the boot kernel (boot.config)

VERSION := 7.4
SHA256  := 59e4a4492710120c2bbbb4308a230137d40e5c3addfda656ef443153f02c5db6

BUILD   ?= $(CURDIR)/../build
TREE    := $(BUILD)/linux-$(VERSION)
TARBALL := $(TREE).tar.xz
KMAKE    = $(MAKE) -C $(TREE) ARCH=arm64 LLVM=1 KCFLAGS=-mcpu=cortex-a77

all: air4c boot

air4c: $(TREE)/.patched
	mkdir -p $(BUILD)/air4c
	cp air4c.config $(BUILD)/air4c/.config
	+$(KMAKE) O=$(BUILD)/air4c olddefconfig
	+$(KMAKE) O=$(BUILD)/air4c DTC_FLAGS=-@ Image modules qcom/air4c.dtb

boot: $(TREE)/.patched
	+$(KMAKE) O=$(BUILD)/boot KCONFIG_ALLCONFIG=$(CURDIR)/boot.config allnoconfig
	+$(KMAKE) O=$(BUILD)/boot Image.gz

$(TREE)/.patched: air4c.dts $(wildcard patches/*) $(shell find sources -type f) | $(TARBALL)
	rm -rf $(TREE)
	tar -C $(BUILD) -xf $(TARBALL)
	cat patches/*.patch | patch -d $(TREE) -p1
	cp -r sources/. $(TREE)
	cp air4c.dts $(TREE)/arch/arm64/boot/dts/qcom/
	touch $@

$(TARBALL):
	mkdir -p $(BUILD)
	curl -fL -o $@.tmp https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-$(VERSION).tar.xz
	echo "$(SHA256)  $@.tmp" | sha256sum -c
	mv $@.tmp $@

.PHONY: all air4c boot
