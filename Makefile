# EthBridge DKMS driver & host CLI top-level Makefile

PACKAGE_NAME    := ethbridge
PACKAGE_VERSION := 0.1.0

ROOT_DIR  := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
BUILD_DIR ?= $(ROOT_DIR)/build
DRV_BUILD := $(BUILD_DIR)/driver

KDIR ?= /home/luo/Project/linux
GO   ?= /opt/go/latest/bin/go

DKMS_SRC := /usr/src/$(PACKAGE_NAME)-$(PACKAGE_VERSION)

.PHONY: all driver modules host ebctl compile_commands clean dkms-install dkms-uninstall

all: driver host

driver modules:
	$(MAKE) -C driver KDIR=$(KDIR) BUILD_DIR=$(DRV_BUILD) modules
	@$(MAKE) --no-print-directory compile_commands

compile_commands:
	@if [ -f "$(KDIR)/scripts/clang-tools/gen_compile_commands.py" ] && [ -d "$(DRV_BUILD)" ]; then \
		python3 "$(KDIR)/scripts/clang-tools/gen_compile_commands.py" \
			-d "$(DRV_BUILD)" -o "$(ROOT_DIR)/compile_commands.json"; \
		ln -sf "$(ROOT_DIR)/compile_commands.json" "$(BUILD_DIR)/compile_commands.json"; \
	fi

host ebctl:
	mkdir -p $(BUILD_DIR)
	cd host && CGO_ENABLED=0 $(GO) build -o $(BUILD_DIR)/ebctl .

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
