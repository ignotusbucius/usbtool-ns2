SHELL := /bin/bash
# usbfs2rw: the READ-WRITE variant of homebrew/usbfs2 (vendored from usbfs2 v1b, DIFF.md), for homebrew/usbcopy only:
# build/libusbfs2rw.a and the host test. Normally driven from homebrew/usbcopy/Makefile; standalone, from here:
#   test/mkimages.sh                       # once, ON THE BUILD MACHINE (dosfstools/mtools/exfatprogs/sfdisk/...)
#   podman run --rm --network=none -v "$PWD:/build/usbfs2rw:Z" -w /build/usbfs2rw ounce-devkit make lib
# Host test: homebrew/usbcopy/Makefile host-build (container) + host-check (build PC, fsck).
ifeq ($(strip $(DEVKITPRO)),)
DEVKITPRO := /opt/devkitpro
endif
BUILD := build
PREFIX := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-
-include $(DEVKITPRO)/libounce/switch2_cpu.mk
ARCH := $(SWITCH2_CPU) -mtp=soft -fPIE
INCLUDES := -Iinclude -Isource -Ithird_party/fatfs -I$(DEVKITPRO)/portlibs/switch2/include -I$(DEVKITPRO)/libounce/include
CFLAGS := $(ARCH) -std=gnu11 -O2 -Wall -Wextra -Werror -ffunction-sections -fdata-sections -D__SWITCH__ -D__SWITCH2__ \
    $(INCLUDES)
# Opt-in diagnostic. Use separate build trees (or clean) when changing compile options.
ifeq ($(USBFS2_STAGE_TIMING),1)
CFLAGS += -DUSBFS2_STAGE_TIMING
endif
# pure layers (also built for the host test) + console-only layers (usb:hs IPC, devoptab, orchestration)
PURE := bot blk part mountset vfs diskio ffsystem ulog
DEVICE := usbhs2 devoptab usbfs2
FATFS := ff ffunicode
LIB_OBJS := $(addprefix $(BUILD)/,$(addsuffix .o,$(PURE) $(DEVICE) $(FATFS)))
HDRS := $(wildcard source/*.h include/*.h third_party/fatfs/*.h)

lib: $(BUILD)/libusbfs2rw.a

$(BUILD):
	mkdir -p $@
$(BUILD)/%.o: source/%.c $(HDRS) | $(BUILD)
	$(PREFIX)gcc $(CFLAGS) -c $< -o $@
$(BUILD)/%.o: third_party/fatfs/%.c $(HDRS) | $(BUILD)
	$(PREFIX)gcc $(CFLAGS) -c $< -o $@
$(BUILD)/libusbfs2rw.a: $(LIB_OBJS)
	rm -f $@
	$(PREFIX)ar rcsD $@ $^

# The host test (test/host_test.c) is built and run from homebrew/usbcopy/Makefile (host-build / host-check).

clean:
	rm -rf $(BUILD)
.PHONY: lib clean
