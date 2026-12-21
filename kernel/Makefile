VERSION := 7.4
SHA256  := 59e4a4492710120c2bbbb4308a230137d40e5c3addfda656ef443153f02c5db6

BUILD ?= build
TREE  := $(BUILD)/linux-$(VERSION)
KMAKE  = $(MAKE) -C $(TREE) ARCH=arm64 LLVM=1 KCFLAGS=-mcpu=cortex-a77

all: $(TREE)/.config
	+$(KMAKE) Image.gz modules qcom/air4c.dtb

$(TREE)/.config: air4c.config air4c.dts $(wildcard patches/*) $(shell find sources -type f) | $(BUILD)/linux-$(VERSION).tar.xz
	rm -rf $(TREE)
	tar -C $(BUILD) -xf $(BUILD)/linux-$(VERSION).tar.xz
	cat patches/*.patch | patch -d $(TREE) -p1
	cp -r sources/. $(TREE)
	cp air4c.dts $(TREE)/arch/arm64/boot/dts/qcom/
	cp air4c.config $@
	+$(KMAKE) olddefconfig

$(BUILD)/linux-$(VERSION).tar.xz:
	mkdir -p $(BUILD)
	curl -fL -o $@.tmp https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-$(VERSION).tar.xz
	echo "$(SHA256)  $@.tmp" | sha256sum -c
	mv $@.tmp $@

clean:
	rm -rf $(BUILD)

.PHONY: all clean
