# SPDX-License-Identifier: GPL-2.0

KDIR      ?= /lib/modules/$(shell uname -r)/build
SRC_DIR   := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
BUILD_DIR ?= $(abspath $(SRC_DIR)/../build/driver)

.PHONY: all modules modules_install clean

all: modules

modules:
	mkdir -p $(BUILD_DIR)
	$(MAKE) -C $(KDIR) M=$(SRC_DIR) MO=$(BUILD_DIR) modules

modules_install:
	$(MAKE) -C $(KDIR) M=$(SRC_DIR) MO=$(BUILD_DIR) modules_install

clean:
	@if [ -d "$(BUILD_DIR)" ]; then \
		$(MAKE) -C $(KDIR) M=$(SRC_DIR) MO=$(BUILD_DIR) clean; \
	fi
	rm -rf $(BUILD_DIR)
