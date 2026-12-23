# make: build the real kernel (air4c.config) and the boot kernel (boot.config)

VERSION := 7.4
SHA256  := 59e4a4492710120c2bbbb4308a230137d40e5c3addfda656ef443153f02c5db6

BUILD   ?= $(CURDIR)/../build
TREE    := $(BUILD)/linux-$(VERSION)
TARBALL := $(CURDIR)/../build/sources/linux-$(VERSION).tar.xz
KMAKE    = $(MAKE) -C $(TREE) ARCH=arm64 LLVM=1 KCFLAGS=-mcpu=cortex-a77
# Strict: stops if the kernel drops an option we ask for
MERGE    = cd $(TREE) && ARCH=arm64 LLVM=1 scripts/kconfig/merge_config.sh -s

all: air4c boot

air4c: $(TREE)/.patched
	mkdir -p $(BUILD)/air4c
	+$(MERGE) -O $(BUILD)/air4c $(CURDIR)/air4c.config
	+$(KMAKE) O=$(BUILD)/air4c DTC_FLAGS=-@ Image modules qcom/air4c.dtb

boot: $(TREE)/.patched
	mkdir -p $(BUILD)/boot
	+$(MERGE) -n -O $(BUILD)/boot $(CURDIR)/boot.config
	+$(KMAKE) O=$(BUILD)/boot DTC_FLAGS=-@ Image.gz qcom/air4c.dtb

# Used by packages/linux-air4c
install:
	+$(KMAKE) O=$(BUILD)/air4c INSTALL_MOD_PATH=$(DESTDIR)/usr DEPMOD=true modules_install
	install -Dm644 -t $(DESTDIR)/boot $(BUILD)/air4c/arch/arm64/boot/Image \
		$(BUILD)/air4c/arch/arm64/boot/dts/qcom/air4c.dtb

$(TREE)/.patched: air4c.dts $(wildcard patches/*) $(shell find sources -type f) | $(TARBALL)
	echo "$(SHA256)  $(TARBALL)" | sha256sum -c
	rm -rf $(TREE)
	mkdir -p $(BUILD)
	tar -C $(BUILD) -xf $(TARBALL)
	cat patches/*.patch | patch -d $(TREE) -p1
	cp -r sources/. $(TREE)
	cp air4c.dts $(TREE)/arch/arm64/boot/dts/qcom/
	touch $@

$(TARBALL):
	mkdir -p $(@D)
	curl -fL -o $@.tmp https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-$(VERSION).tar.xz
	mv $@.tmp $@

.PHONY: all air4c boot install
