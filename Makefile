# EthBridge DKMS driver & host CLI top-level Makefile

PACKAGE_NAME    := ethbridge
PACKAGE_VERSION := 0.1.0

ROOT_DIR    := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
BUILD_DIR   ?= $(ROOT_DIR)/build
DRV_BUILD   := $(BUILD_DIR)/driver
RELEASE_DIR ?= $(BUILD_DIR)/release
FW_DIR      ?= $(abspath $(ROOT_DIR)/../Firmware)
OBJCOPY     ?= arm-none-eabi-objcopy

KDIR ?= /lib/modules/$(shell uname -r)/build
GO   ?= $(shell command -v go 2>/dev/null || echo /opt/go/latest/bin/go)

TEST_IFACE ?= enp0s31f6
TEST_FLAGS ?=

DKMS_SRC := /usr/src/$(PACKAGE_NAME)-$(PACKAGE_VERSION)

.PHONY: all driver modules host ebctl ebtest test compile_commands clean dkms-install dkms-uninstall deb deb-amd64 deb-arm64 firmware-bin release

all: driver host

driver modules:
	$(MAKE) -C driver KDIR=$(KDIR) BUILD_DIR=$(DRV_BUILD) modules
	@$(MAKE) --no-print-directory compile_commands

compile_commands:
	@GEN_CC=""; \
	for p in "$(KDIR)/scripts/clang-tools/gen_compile_commands.py" \
	         "$(KDIR)/source/scripts/clang-tools/gen_compile_commands.py"; do \
		if [ -f "$$p" ]; then GEN_CC="$$p"; break; fi; \
	done; \
	if [ -n "$$GEN_CC" ] && [ -d "$(DRV_BUILD)" ]; then \
		python3 "$$GEN_CC" -d "$(DRV_BUILD)" -o "$(ROOT_DIR)/compile_commands.json"; \
		ln -sf "$(ROOT_DIR)/compile_commands.json" "$(BUILD_DIR)/compile_commands.json"; \
	fi

host ebctl:
	mkdir -p $(BUILD_DIR)
	cd host && CGO_ENABLED=0 $(GO) build -o $(BUILD_DIR)/ebctl .

ebtest:
	mkdir -p $(BUILD_DIR)
	cd tools/ebtest && CGO_ENABLED=0 $(GO) build -o $(BUILD_DIR)/ebtest .

test: ebctl ebtest
	$(BUILD_DIR)/ebtest -i $(TEST_IFACE) $(TEST_FLAGS)

clean:
	$(MAKE) -C driver KDIR=$(KDIR) BUILD_DIR=$(DRV_BUILD) clean
	rm -rf $(BUILD_DIR) $(ROOT_DIR)/compile_commands.json

dkms-install:
	install -d $(DKMS_SRC)/driver
	cp -a dkms.conf $(DKMS_SRC)/
	cp -a driver/. $(DKMS_SRC)/driver/
	dkms add -m $(PACKAGE_NAME) -v $(PACKAGE_VERSION)
	dkms build -m $(PACKAGE_NAME) -v $(PACKAGE_VERSION)
	dkms install -m $(PACKAGE_NAME) -v $(PACKAGE_VERSION)
	install -m 644 driver/99-ethbridge.rules /etc/udev/rules.d/99-ethbridge.rules
	udevadm control --reload-rules

dkms-uninstall:
	-dkms remove -m $(PACKAGE_NAME) -v $(PACKAGE_VERSION) --all
	rm -rf $(DKMS_SRC)
	rm -f /etc/udev/rules.d/99-ethbridge.rules
	-udevadm control --reload-rules

deb:
	DEB_ARCH="$(DEB_ARCH)" GO="$(GO)" bash $(ROOT_DIR)/tools/package_deb.sh "$(RELEASE_DIR)"

deb-amd64:
	DEB_ARCH=amd64 GO="$(GO)" bash $(ROOT_DIR)/tools/package_deb.sh "$(RELEASE_DIR)"

deb-arm64:
	DEB_ARCH=arm64 GO="$(GO)" bash $(ROOT_DIR)/tools/package_deb.sh "$(RELEASE_DIR)"

firmware-bin:
	mkdir -p $(RELEASE_DIR)
	cd $(FW_DIR) && cargo build -p Firmware --release --features standalone
	$(OBJCOPY) -O binary \
		$(FW_DIR)/target/thumbv8m.main-none-eabihf/release/Firmware \
		$(RELEASE_DIR)/$(PACKAGE_NAME)-firmware-v$(PACKAGE_VERSION)-standalone.bin

release: deb-amd64 deb-arm64 firmware-bin
	cd $(RELEASE_DIR) && sha256sum \
		$(PACKAGE_NAME)-dkms_$(PACKAGE_VERSION)_amd64.deb \
		$(PACKAGE_NAME)-dkms_$(PACKAGE_VERSION)_arm64.deb \
		$(PACKAGE_NAME)-firmware-v$(PACKAGE_VERSION)-standalone.bin > v$(PACKAGE_VERSION)-SHA256SUMS
	ls -lh $(RELEASE_DIR)
