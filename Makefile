SHELL := /bin/bash
# USB Tool for Nintendo Switch 2. See README.md for build and test commands.
ifeq ($(strip $(DEVKITPRO)),)
DEVKITPRO := /opt/devkitpro
endif
TARGET := usbtool
BUILD := build
NRO ?= $(TARGET).nro
COPY_CFLAGS ?=
LIBDIR := usbfs2rw
PREFIX := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-
-include $(DEVKITPRO)/libounce/switch2_cpu.mk
ARCH := $(SWITCH2_CPU) -mtp=soft -fPIE
CFLAGS := $(ARCH) -std=gnu11 -O2 -Wall -Wextra -Werror -ffunction-sections -fdata-sections -D__SWITCH__ -D__SWITCH2__ \
    -Isource -I$(LIBDIR)/include -I$(DEVKITPRO)/portlibs/switch2/include -I$(DEVKITPRO)/libounce/include
LDFLAGS := $(ARCH) -specs=$(DEVKITPRO)/libounce/switch.specs -Wl,--gc-sections -Wl,-Map,$(BUILD)/$(TARGET).map
LIBS := $(LIBDIR)/build/libusbfs2rw.a -L$(DEVKITPRO)/portlibs/switch2/lib -L$(DEVKITPRO)/libounce/lib -lnx -lm
APP := main fsops copy paths shatest ui font osk
APP_OBJS := $(addprefix $(BUILD)/,$(addsuffix .o,$(APP)))
APP_HDRS := $(wildcard source/*.h $(LIBDIR)/include/*.h)
# 5.0.0: the UI font files (linked byte for byte by source/font.c) and stb_truetype
FONTS := fonts/NotoSans-Regular.ttf fonts/NotoSans-SemiBold.ttf
STB := third_party/stb/stb_truetype.h
MENU_ICON := assets/usbtool.jpg
HEADER_ICON := assets/usbtool-header.rgba

all: $(NRO)

$(BUILD):
	mkdir -p $@
$(LIBDIR)/build/libusbfs2rw.a: $(wildcard $(LIBDIR)/source/*.[ch] $(LIBDIR)/include/*.h $(LIBDIR)/third_party/fatfs/*.[ch])
	$(MAKE) -C $(LIBDIR) lib
$(BUILD)/%.o: source/%.c $(APP_HDRS) Makefile | $(BUILD)
	$(PREFIX)gcc $(CFLAGS) $(if $(filter copy.o,$(@F)),$(COPY_CFLAGS)) -c $< -o $@
$(BUILD)/font.o: source/font.c source/font.h $(FONTS) $(STB) | $(BUILD)
	$(PREFIX)gcc $(CFLAGS) -c $< -o $@
$(BUILD)/ui.o: $(HEADER_ICON)
$(BUILD)/$(TARGET).elf: $(APP_OBJS) $(LIBDIR)/build/libusbfs2rw.a
	$(PREFIX)gcc $(LDFLAGS) $(APP_OBJS) $(LIBS) -o $@
# hbmenu shows NACP's second field under the title; it has no separate description field.
$(BUILD)/$(TARGET).nacp: Makefile | $(BUILD)
	$(DEVKITPRO)/tools/bin/nacptool --create "USB Tool" "Copy and move files between microSD and USB / ignotusbucius" "5.4.0" $@
$(NRO): $(BUILD)/$(TARGET).elf $(BUILD)/$(TARGET).nacp $(MENU_ICON)
	$(DEVKITPRO)/tools/bin/elf2nro $< $@ --nacp=$(BUILD)/$(TARGET).nacp --icon=$(MENU_ICON)

# Static checks (devkit container): usbfs2rw/checks.py (the library: SCSI allow-list, domain form, BindBuffer once,
# FatFs function set, ...) and checks_app.py (the app: SD + umsN only, path gates, no NAND/BIS/save, ...).
check: $(NRO)
	@cd $(LIBDIR) && python3 -I checks.py $(PREFIX) build ../$(BUILD)/$(TARGET).elf
	@python3 -I checks_app.py $(PREFIX) $(BUILD)
	@echo "nro: $(NRO) sha256 $$(sha256sum $(NRO) | cut -d' ' -f1)"

# Two clean builds must give byte-identical outputs.
repro:
	@set -e; rm -rf $(BUILD) $(LIBDIR)/build $(NRO); $(MAKE) -s all >/dev/null; \
	  a="$$(sha256sum $(NRO) $(LIBDIR)/build/libusbfs2rw.a | cut -d' ' -f1 | paste -sd' ')"; \
	  rm -rf $(BUILD) $(LIBDIR)/build $(NRO); $(MAKE) -s all >/dev/null; \
	  b="$$(sha256sum $(NRO) $(LIBDIR)/build/libusbfs2rw.a | cut -d' ' -f1 | paste -sd' ')"; \
	  if [ "$$a" != "$$b" ]; then echo "repro FAILED: $$a != $$b"; exit 1; fi; \
	  echo "repro: two clean builds identical: $(NRO) libusbfs2rw.a = $$b"

# ---- host tests. The build PC has fsck.vfat / fsck.exfat but no ASan runtime; the devkit image has ASan but no fsck.
# So the host test binaries are built IN THE CONTAINER with the ASan/UBSan runtimes linked statically (`make host-build`)
# and run ON THE PC (`make host-check`), where they call the PC's checkers. Images: usbfs2rw/test/mkimages.sh (PC).
HOSTCC := gcc
HOSTCFLAGS := -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -static-libasan -static-libubsan -Isource -I$(LIBDIR)/include -I$(LIBDIR)/source -I$(LIBDIR)/third_party/fatfs \
    -I$(LIBDIR)/test
HOST_LIB := $(addprefix $(LIBDIR)/source/,bot.c blk.c part.c mountset.c vfs.c diskio.c ffsystem.c ulog.c) \
    $(LIBDIR)/third_party/fatfs/ff.c $(LIBDIR)/third_party/fatfs/ffunicode.c
HOST_HDRS := $(wildcard source/*.h $(LIBDIR)/source/*.h $(LIBDIR)/include/*.h $(LIBDIR)/test/*.h $(LIBDIR)/third_party/fatfs/*.h)
SD_WRITER_TEST := test/sd_writer_test.c source/copy.c source/paths.c
SD_PIPE_TEST_FLAGS := -DUSBCOPY_HOST_SD_WRITER -pthread -Wl,--wrap=pthread_create,--wrap=pthread_join,--wrap=malloc
$(BUILD)/host/sd_writer_test: $(SD_WRITER_TEST) $(HOST_HDRS) Makefile | $(BUILD)/host
	$(HOSTCC) $(HOSTCFLAGS) $(SD_PIPE_TEST_FLAGS) $(SD_WRITER_TEST) -o $@
$(BUILD)/host/sd_serial_test: $(SD_WRITER_TEST) $(HOST_HDRS) Makefile | $(BUILD)/host
	$(HOSTCC) $(HOSTCFLAGS) $(SD_PIPE_TEST_FLAGS) -DCOPY_FORCE_SERIAL $(SD_WRITER_TEST) -o $@
$(BUILD)/host:
	mkdir -p $@
$(BUILD)/host/host_test: $(LIBDIR)/test/host_test.c $(HOST_LIB) $(HOST_HDRS) | $(BUILD)/host
	$(HOSTCC) $(HOSTCFLAGS) $(LIBDIR)/test/host_test.c $(HOST_LIB) -o $@
$(BUILD)/host/app_test: test/app_test.c source/copy.c source/paths.c source/shatest.c $(HOST_LIB) $(HOST_HDRS) | $(BUILD)/host
	$(HOSTCC) $(HOSTCFLAGS) -Wl,--wrap=malloc test/app_test.c source/copy.c source/paths.c source/shatest.c $(HOST_LIB) -o $@
# The UI test: the real main.c / fsops.c / copy.c / paths.c against test/stub/switch.h and recording stubs.
$(BUILD)/host/ui_main.o: source/main.c $(HOST_HDRS) test/stub/switch.h | $(BUILD)/host
	$(HOSTCC) $(HOSTCFLAGS) -Itest/stub -Dmain=app_main -c source/main.c -o $@
# 5.0.0: + the real renderer (ui.c, font.c: every frame drawn under ASan + UBSan); statvfs wrapped for --preview only
$(BUILD)/host/ui_test: test/ui_test.c $(BUILD)/host/ui_main.o source/fsops.c source/copy.c source/paths.c source/shatest.c source/ui.c source/font.c $(FONTS) $(STB) $(HEADER_ICON) $(HOST_HDRS) | $(BUILD)/host
	$(HOSTCC) $(HOSTCFLAGS) -Itest/stub -Wl,--wrap=statvfs,--wrap=stat test/ui_test.c $(BUILD)/host/ui_main.o source/fsops.c source/copy.c source/paths.c source/shatest.c source/ui.c source/font.c -lm -o $@
# The hot-plug test: the real usbhs2.c / usbfs2.c (+ the pure layers, copy.c, paths.c) against test/hs/switch.h and the
# fake usb:hs server in usbfs2rw/test/hotplug_test.c.
HS_SRC := $(LIBDIR)/test/hotplug_test.c $(LIBDIR)/source/usbhs2.c $(LIBDIR)/source/usbfs2.c source/copy.c source/paths.c
$(BUILD)/host/hotplug_test: $(HS_SRC) $(HOST_LIB) $(HOST_HDRS) $(LIBDIR)/test/hs/switch.h $(LIBDIR)/test/hs/fake.h | $(BUILD)/host
	$(HOSTCC) $(HOSTCFLAGS) -I$(LIBDIR)/test/hs $(HS_SRC) $(HOST_LIB) -o $@
# The perf test: device commands per MiB of a 512 MiB sequential write / read-back vs file offset (exFAT, FAT32).
$(BUILD)/host/perf_test: $(LIBDIR)/test/perf_test.c $(HOST_LIB) $(HOST_HDRS) | $(BUILD)/host
	$(HOSTCC) $(HOSTCFLAGS) $(LIBDIR)/test/perf_test.c $(HOST_LIB) -o $@
host-build: $(BUILD)/host/host_test $(BUILD)/host/app_test $(BUILD)/host/ui_test $(BUILD)/host/hotplug_test $(BUILD)/host/perf_test $(BUILD)/host/sd_writer_test $(BUILD)/host/sd_serial_test

host-check:
	@test -x $(BUILD)/host/host_test -a -x $(BUILD)/host/app_test -a -x $(BUILD)/host/ui_test -a -x $(BUILD)/host/hotplug_test -a -x $(BUILD)/host/perf_test -a -x $(BUILD)/host/sd_writer_test -a -x $(BUILD)/host/sd_serial_test || { echo "run make host-build in the devkit container first"; exit 1; }
	@timeout 60 ./$(BUILD)/host/sd_writer_test
	@timeout 60 ./$(BUILD)/host/sd_serial_test
	@command -v fsck.vfat >/dev/null && command -v fsck.exfat >/dev/null || { echo "host-check needs fsck.vfat + fsck.exfat"; exit 1; }
	@out="$$(cd $(LIBDIR) && ../$(BUILD)/host/host_test test/images ../$(BUILD)/host/work)"; rc=$$?; \
	  if [ $$rc -ne 0 ] || ! grep -qE '^host_test: PASS [0-9]+ cases, 7 images, [0-9]+ fsck runs clean$$' <<<"$$out"; then \
	    echo "host-check FAILED (usbfs2rw host_test):"; grep -vE '^    \|' <<<"$$out" | tail -40; exit 1; fi; \
	  echo "host-check A: usbfs2rw host test (ASan+UBSan): $$(tail -1 <<<"$$out")"; \
	  grep -E '^(rw|fsck|fault|cut|write16)[ :]' <<<"$$out" | sed 's/^/    /'
	@out="$$(./$(BUILD)/host/app_test $(LIBDIR)/test/images $(BUILD)/host/work)"; rc=$$?; \
	  if [ $$rc -ne 0 ] || ! grep -qE '^app_test: PASS [0-9]+ cases, [0-9]+ fsck runs clean$$' <<<"$$out"; then \
	    echo "host-check FAILED (app_test):"; grep -vE '^    \|' <<<"$$out" | tail -40; exit 1; fi; \
	  echo "host-check B: usbcopy app test (ASan+UBSan): $$(tail -1 <<<"$$out")"; \
	  grep -E '^(paths|tree|refuse|review|cut|twin|faults|move|move-cut|move-faults|defer|write16)[: ]' <<<"$$out" | sed 's/^/    /'
	@out="$$(./$(BUILD)/host/perf_test $(BUILD)/host/work 512)"; rc=$$?; \
	  if [ $$rc -ne 0 ] || ! grep -qE '^perf_test: PASS [0-9]+ cases$$' <<<"$$out"; then \
	    echo "host-check FAILED (perf_test):"; grep -E '^(FAIL|perf)' <<<"$$out" | head -30; exit 1; fi; \
	  echo "host-check E: perf test (ASan+UBSan): $$(tail -1 <<<"$$out")"; grep -E '^perf [^ ]+: write' <<<"$$out" | sed 's/^/    /'
	@out="$$(./$(BUILD)/host/hotplug_test $(LIBDIR)/test/images $(BUILD)/host/work)"; rc=$$?; \
	  if [ $$rc -ne 0 ] || ! grep -qE '^hotplug_test: PASS [0-9]+ cases in [0-9]+ processes' <<<"$$out"; then \
	    echo "host-check FAILED (hotplug_test):"; grep -vE '^    \|' <<<"$$out" | tail -40; exit 1; fi; \
	  echo "host-check D: usb:hs hot-plug test (ASan+UBSan): $$(tail -1 <<<"$$out")"; \
	  grep -E '^(hotplug|    (basic|cut|fuzz|bound|empty|multi|multibad|multilen|wmulti|wmultibad|wmultilen|wcut):)' <<<"$$out" | sed 's/^/    /'
	@out="$$(./$(BUILD)/host/ui_test $(BUILD)/host/ui)"; rc=$$?; \
	  if [ $$rc -ne 0 ] || ! grep -qE '^ui_test: PASS [0-9]+ cases$$' <<<"$$out"; then \
	    echo "host-check FAILED (ui_test):"; tail -30 <<<"$$out"; exit 1; fi; \
	  echo "host-check C: usbcopy UI test (ASan+UBSan): $$(tail -1 <<<"$$out")"; grep -E '^ui ' <<<"$$out" | sed 's/^/    /'

# The UI preview for review (ON THE BUILD PC, after make host-build): the real main.c + ui.c in ui_test's scripted
# sessions, eight frames as PNG files in ui-preview/ (the RGB565 frames the console would show, expanded to 8 bits).
ui-preview:
	@test -x $(BUILD)/host/ui_test || { echo "run make host-build in the devkit container first"; exit 1; }
	@rm -rf $(BUILD)/host/ppm && mkdir -p $(BUILD)/host/ppm ui-preview
	@./$(BUILD)/host/ui_test $(BUILD)/host/ui --preview $(abspath $(BUILD)/host/ppm) | tail -1
	@python3 -I test/ppm2png.py $(BUILD)/host/ppm ui-preview
	@python3 -I test/footstrips.py ui-preview/footer-after.png ui-preview/main.png ui-preview/main-selected.png \
	    ui-preview/usb-empty.png ui-preview/copy-confirm.png ui-preview/delete-confirm.png

clean:
	rm -rf $(BUILD) $(NRO)
	$(MAKE) -C $(LIBDIR) clean
.PHONY: all check repro host-build host-check ui-preview clean
