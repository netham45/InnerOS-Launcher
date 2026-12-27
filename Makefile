# SPDX-License-Identifier: GPL-3.0-or-later
CC ?= cc
BUILD ?= build
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Werror -pthread
LAUNCHER_VERSION ?= unknown
CPPFLAGS += -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -Imanager/src '-DINNEROS_LAUNCHER_VERSION="$(LAUNCHER_VERSION)"'
HOST_DEPS ?=
ifneq ($(HOST_DEPS),)
CPPFLAGS += -I$(HOST_DEPS)/usr/include
LDFLAGS += -L$(HOST_DEPS)/usr/lib/x86_64-linux-gnu
endif
HOST_LIBS := -lyaml -ljson-c -lcrypto -larchive -lz -pthread
COMMON := $(wildcard manager/src/*.c)
HOST := manager/platform/host/platform.c
HEADERS := $(wildcard manager/src/*.h)
ASSETS := manager/web/assets.S manager/web/index.html manager/web/app.js manager/web/app.css manager/src/pin-helper.sh
PS5_PLATFORM := manager/platform/ps5
PS5_VENDOR := $(PS5_PLATFORM)/vendor
KERNEL ?= $(HOME)/lkl-kernel
STORM := $(KERNEL)/artifacts/ps5-loader-review/r4s4r20-evidence/9530-continuous-retry.log
.PHONY: all test-b7
all: $(BUILD)/host/inneros-manager
$(BUILD)/host/session-manager: CPPFLAGS += -DFW_DISCOVERY_TIMEOUT_MS=750
$(BUILD)/host/diagnostics-manager: CPPFLAGS += -DDIAG_TIMEOUT_MS=2000
$(BUILD)/host/usb-manager: CPPFLAGS += -DIO_USB_CONTROL_PORT=19663 -DUSB_PAGE_MS=1500 -DUSB_REPLY_MS=1000 -DUSB_HUNG_MS=3000 -DUSB_START_MS=1000
$(BUILD)/host/inneros-manager $(BUILD)/host/session-manager $(BUILD)/host/diagnostics-manager $(BUILD)/host/usb-manager: $(COMMON) $(HOST) $(HEADERS) $(ASSETS) Makefile
	mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) $(COMMON) $(HOST) manager/web/assets.S $(HOST_LIBS) -o $@

.PHONY: test-diagnostics
test-diagnostics: $(BUILD)/host/diagnostics-manager
	PYTHONDONTWRITEBYTECODE=1 python3 manager/tests/diagnostics.py $(BUILD)/host/diagnostics-manager

# USBIPD=<inneros-usbipd>/build/host/usbipd also runs the manager against its fake backend.
.PHONY: test-usb
USBIPD ?=
test-usb: $(BUILD)/host/usb-manager
	PYTHONDONTWRITEBYTECODE=1 python3 manager/tests/usb.py $(BUILD)/host/usb-manager
ifneq ($(USBIPD),)
	PYTHONDONTWRITEBYTECODE=1 python3 manager/tests/usb.py $(BUILD)/host/usb-manager $(USBIPD)
endif

# The disk images are made with mkfs.ext4 -d; the window sessions are stand-ins.
.PHONY: test-pins
test-pins: $(BUILD)/host/inneros-manager
	PYTHONDONTWRITEBYTECODE=1 python3 manager/tests/pins.py $(BUILD)/host/inneros-manager

.PHONY: test-diagnostics-kernel
test-diagnostics-kernel: $(BUILD)/host/diag-kernel-test
	@tmp=$$(mktemp -d); trap 'rm -rf "$$tmp"' EXIT; $(BUILD)/host/diag-kernel-test "$$tmp"

$(BUILD)/host/diag-kernel-test: manager/tests/diag_kernel_host.c manager/src/kernel_diag.c manager/src/kernel_diag.h
	mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) manager/tests/diag_kernel_host.c manager/src/kernel_diag.c -larchive -ljson-c -o $@

.PHONY: test-b8
test-b8: $(BUILD)/host/session-manager $(BUILD)/host/session-test
	@tmp=$$(mktemp -d); trap 'rm -rf "$$tmp"' EXIT; timeout 8 $(BUILD)/host/session-test pc-relay "$$tmp"
	PYTHONDONTWRITEBYTECODE=1 python3 manager/tests/sessions.py $(BUILD)/host/session-manager $(BUILD)/host/session-test "$(KERNEL)"

$(BUILD)/host/session-test: manager/tests/session_host.c $(filter-out manager/src/main.c,$(COMMON)) $(HOST) $(HEADERS) $(ASSETS) $(PS5_PLATFORM)/user.h
	mkdir -p $(@D)
	$(CC) $(CPPFLAGS) -DPC_RELAY_STALL_MS=1500 $(CFLAGS) $(LDFLAGS) -Wl,--wrap=send $(filter %.c,$^) manager/web/assets.S $(HOST_LIBS) -o $@

.PHONY: test-b11
IMAGES ?= $(HOME)/inneros/InnerOS-Images
test-b11: all $(BUILD)/host/install-test $(BUILD)/host/session-test
	PYTHONDONTWRITEBYTECODE=1 python3 manager/tests/installs.py $(BUILD)/host/inneros-manager $(BUILD)/host/install-test "$(IMAGES)" $(BUILD)/host/session-test

$(BUILD)/host/install-test: manager/tests/install_host.c $(filter-out manager/src/main.c,$(COMMON)) $(HOST) $(HEADERS) $(ASSETS)
	mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) $(filter %.c,$^) manager/web/assets.S $(HOST_LIBS) -o $@

test-b7: all $(BUILD)/host/ws-test $(BUILD)/host/log-test $(BUILD)/host/session-test $(BUILD)/host/ps5log-stall-test $(BUILD)/host/listener-test
	timeout 60 $(BUILD)/host/ps5log-stall-test
	@tmp=$$(mktemp -d); trap 'rm -rf "$$tmp"' EXIT; timeout 30 $(BUILD)/host/listener-test "$$tmp"
	python3 manager/tests/server.py $(BUILD)/host/inneros-manager $(BUILD)/host/session-test
	@tmp=$$(mktemp -d); trap 'rm -rf "$$tmp"' EXIT; timeout 4 $(BUILD)/host/ws-test "$$tmp"
	@tmp=$$(mktemp -d); trap 'rm -rf "$$tmp"' EXIT; \
	    if test -f "$(STORM)"; then set -- "$(STORM)"; else set --; fi; \
	    timeout 4 $(BUILD)/host/log-test "$$tmp" "$$@"

$(BUILD)/host/ps5log.o: $(PS5_VENDOR)/ps5log.c $(PS5_VENDOR)/ps5log.h
	mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(filter-out -Werror,$(CFLAGS)) -c $< -o $@

$(BUILD)/host/log-test: manager/tests/log_host.c manager/src/log.c manager/src/volume.c manager/src/hosterr.c manager/src/fd_census.c manager/src/common.c $(HEADERS) $(PS5_VENDOR)/ps5log.h $(BUILD)/host/ps5log.o
	mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -I$(PS5_VENDOR) -Wl,--wrap=write $(filter %.c %.o,$^) $(HOST_LIBS) -o $@

$(BUILD)/host/listener-test: manager/tests/listener_host.c $(filter-out manager/src/main.c,$(COMMON)) $(HOST) $(HEADERS) $(ASSETS) $(PS5_VENDOR)/ps5log.h $(BUILD)/host/ps5log.o
	mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -I$(PS5_VENDOR) $(filter %.c %.o,$^) manager/web/assets.S $(HOST_LIBS) -o $@

$(BUILD)/host/ps5log-stall-test: manager/tests/ps5log_stall.c $(PS5_VENDOR)/ps5log.c $(PS5_VENDOR)/ps5log.h
	mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(filter-out -Werror,$(CFLAGS)) $(LDFLAGS) -I$(PS5_VENDOR) $(filter %.c,$^) -pthread -Wl,--wrap=send,--wrap=sendmsg -o $@

.PHONY: test-reserve
test-reserve: $(BUILD)/host/reserve-test
	@tmp=$$(mktemp -d); trap 'rm -rf "$$tmp"' EXIT; $(BUILD)/host/reserve-test "$$tmp"

$(BUILD)/host/reserve-test: manager/tests/reserve_host.c $(filter-out manager/src/main.c,$(COMMON)) $(HOST) $(HEADERS) $(ASSETS)
	mkdir -p $(@D)
	$(CC) $(CPPFLAGS) -DIO_NO_FALLOCATE $(CFLAGS) $(LDFLAGS) $(filter %.c,$^) manager/web/assets.S $(HOST_LIBS) -o $@

.PHONY: test-bfs
test-bfs: $(BUILD)/host/bfs-write-test
	@tmp=$$(mktemp -d); trap 'rm -rf "$$tmp"' EXIT; $(BUILD)/host/bfs-write-test "$$tmp"

$(BUILD)/host/bfs-write-test: manager/tests/bfs_write_host.c manager/bundle/extract.c $(filter-out manager/src/main.c,$(COMMON)) $(HOST) $(HEADERS) $(ASSETS)
	mkdir -p $(@D)
	$(CC) $(CPPFLAGS) -DIO_NO_FALLOCATE -Imanager/bundle $(CFLAGS) $(LDFLAGS) $(filter %.c,$^) manager/web/assets.S $(HOST_LIBS) -o $@

$(BUILD)/host/ws-test: manager/tests/ws_host.c $(filter-out manager/src/main.c,$(COMMON)) $(HOST) $(HEADERS) $(ASSETS)
	mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) $(filter %.c,$^) manager/web/assets.S $(HOST_LIBS) -o $@

.PHONY: test-fds
test-fds: $(BUILD)/host/fd-census-test
	$(BUILD)/host/fd-census-test

$(BUILD)/host/fd-census-test: manager/tests/fd_census_host.c manager/src/fd_census.c manager/src/common.c $(HEADERS)
	mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) $(filter %.c,$^) $(HOST_LIBS) -o $@

.PHONY: test-forensics
test-forensics: $(BUILD)/host/boot-forensics-test
	@tmp=$$(mktemp -d); trap 'rm -rf "$$tmp"' EXIT; $(BUILD)/host/boot-forensics-test "$$tmp" manager/tests/fixtures/sceevent-1060.bin $(SCEEVENT_DUMP)

$(BUILD)/host/boot-forensics-test: manager/tests/boot_forensics_host.c manager/src/boot_forensics.c manager/src/common.c $(HEADERS)
	mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) $(filter %.c,$^) $(HOST_LIBS) -o $@

.PHONY: test-b12 ps5-manager ps5-bundle
test-b12: $(BUILD)/host/bundle-test $(BUILD)/host/upgrade-request-test
	@tmp=$$(mktemp -d); trap 'rm -rf "$$tmp"' EXIT; $(BUILD)/host/bundle-test "$$tmp"
	@$(BUILD)/host/upgrade-request-test

$(BUILD)/host/bundle-test: manager/tests/bundle_host.c manager/bundle/extract.c manager/src/common.c manager/bundle/bundle.h manager/src/digest.h $(HEADERS)
	mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -Imanager/bundle $(filter %.c,$^) $(HOST_LIBS) -o $@

$(BUILD)/host/upgrade-request-test: manager/tests/upgrade_request_host.c manager/bundle/upgrade_request.c manager/bundle/upgrade_request.h manager/src/common.c $(HEADERS)
	mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -Imanager/bundle $(filter %.c,$^) $(HOST_LIBS) -o $@

PS5_CC = $(PS5_PAYLOAD_SDK)/bin/prospero-clang
PS5_DEPS ?= $(abspath $(BUILD)/ps5-deps)
PS5_CPP = -DINNEROS_PS5 -D_FILE_OFFSET_BITS=64 -I$(PS5_DEPS)/include -Ipackage \
          -Imanager/src -Imanager/bundle -I$(PS5_PLATFORM) -I$(PS5_VENDOR) '-DMBEDTLS_CONFIG_FILE="mbed-config.h"' \
          '-DINNEROS_LAUNCHER_VERSION="$(LAUNCHER_VERSION)"'
PS5_FLAGS := -std=gnu11 -O2 -pthread -ffunction-sections -fdata-sections
PS5_RELEASE_FLAGS := $(PS5_FLAGS) -DNDEBUG
PS5_LINK := -Wl,--gc-sections -lkernel_sys
PS5_CLOSE_SPRX := -lSceSystemService -lSceUserService
PS5_MANAGER_LIBS = $(addprefix $(PS5_DEPS)/lib/,libyaml.a libjson-c.a libarchive.a libz.a libinneros-hash.a)
HBLDR := $(addprefix $(PS5_VENDOR)/,hbldr.c fs.c elfldr.c pt.c)
CONSOLE := $(PS5_PLATFORM)/console.c manager/src/common.c
PS5_MAIN := $(PS5_PLATFORM)/platform.c $(PS5_PLATFORM)/autoload.c $(PS5_PLATFORM)/console.c
PS5_HEADERS := $(wildcard $(PS5_PLATFORM)/*.h $(PS5_VENDOR)/*.h)
BUNDLE_TABLE ?= $(BUILD)/ps5/resources.c

ps5-manager: $(BUILD)/ps5/inneros-manager.elf $(BUILD)/ps5/close.elf
$(BUILD)/ps5/inneros-manager.elf: $(COMMON) $(HEADERS) $(ASSETS) $(PS5_MAIN) $(PS5_HEADERS) $(HBLDR) $(PS5_VENDOR)/ps5log.c $(PS5_MANAGER_LIBS) Makefile
	mkdir -p $(@D)
	$(PS5_CC) $(PS5_CPP) $(PS5_RELEASE_FLAGS) $(filter %.c %.S,$^) $(PS5_MANAGER_LIBS) $(PS5_LINK) -o $@

$(BUILD)/ps5/close.elf: $(PS5_PLATFORM)/close.c $(CONSOLE) $(PS5_VENDOR)/ps5log.c $(PS5_HEADERS) $(HEADERS) Makefile
	mkdir -p $(@D)
	$(PS5_CC) $(PS5_CPP) $(PS5_RELEASE_FLAGS) $(filter %.c,$^) $(PS5_LINK) $(PS5_CLOSE_SPRX) -o $@

ps5-bundle: $(BUILD)/ps5/inneros-launcher.elf
$(BUILD)/ps5/inneros-launcher.elf: $(BUNDLE_TABLE) manager/bundle/main.c manager/bundle/extract.c manager/bundle/upgrade_request.c manager/bundle/upgrade_request.h $(CONSOLE) $(PS5_VENDOR)/ps5log.c $(HEADERS) $(PS5_HEADERS) manager/bundle/bundle.h Makefile
	mkdir -p $(@D)
	$(PS5_CC) $(PS5_CPP) $(PS5_RELEASE_FLAGS) $(filter %.c %.S,$^) $(PS5_DEPS)/lib/libinneros-hash.a $(PS5_LINK) -o $@
