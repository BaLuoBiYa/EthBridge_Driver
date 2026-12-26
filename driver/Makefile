# SPDX-License-Identifier: GPL-2.0

KDIR      ?= /lib/modules/$(shell uname -r)/build
SRC_DIR   := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
BUILD_DIR ?= $(abspath $(SRC_DIR)/../build/driver)

# Kbuild MO= (separate output directory for external modules) was added in Linux 6.13.
HAS_MO := $(shell grep -q 'KBUILD_EXTMOD_OUTPUT' "$(KDIR)/Makefile" "$(KDIR)/source/Makefile" 2>/dev/null && echo 1)

.PHONY: all modules modules_install clean

all: modules

ifeq ($(HAS_MO),1)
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
else
modules:
	$(MAKE) -C $(KDIR) M=$(SRC_DIR) modules

modules_install:
	$(MAKE) -C $(KDIR) M=$(SRC_DIR) modules_install

clean:
	$(MAKE) -C $(KDIR) M=$(SRC_DIR) clean
	rm -rf $(BUILD_DIR)
endif
