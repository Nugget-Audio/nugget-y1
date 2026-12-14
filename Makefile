# Top-level Makefile for Nugget Y1 Userspace & SDK
CROSS_COMPILE ?= arm-linux-gnueabihf-
STAGE_DIR     ?= $(CURDIR)/dist/rockbox_sdcard
JOBS          ?= $(shell nproc 2>/dev/null || echo 4)

.PHONY: all stage clean check liby1 configapp meui browser modules applets

all: liby1 configapp meui browser modules applets

liby1:
	$(MAKE) -C liby1 -j$(JOBS) CROSS_COMPILE=$(CROSS_COMPILE)

configapp: liby1
	$(MAKE) -C configapp -j$(JOBS) CROSS_COMPILE=$(CROSS_COMPILE) STAGE_DIR=$(STAGE_DIR)

meui: liby1
	$(MAKE) -C meui -j$(JOBS) CROSS_COMPILE=$(CROSS_COMPILE) STAGE_DIR=$(STAGE_DIR)

browser: liby1
	$(MAKE) -C browser -j$(JOBS) CROSS_COMPILE=$(CROSS_COMPILE) STAGE_DIR=$(STAGE_DIR)

modules:
	$(MAKE) -C modules -j$(JOBS) CROSS_COMPILE=$(CROSS_COMPILE) STAGE_DIR=$(STAGE_DIR)

applets: liby1
	@for d in applets/*; do \
		if [ -f "$$d/Makefile" ]; then \
			$(MAKE) -C "$$d" -j$(JOBS) CROSS_COMPILE=$(CROSS_COMPILE) STAGE_DIR=$(STAGE_DIR) || exit 1; \
		fi; \
	done

stage: liby1
	$(MAKE) -C configapp -j$(JOBS) CROSS_COMPILE=$(CROSS_COMPILE) STAGE_DIR=$(STAGE_DIR) stage
	$(MAKE) -C meui      -j$(JOBS) CROSS_COMPILE=$(CROSS_COMPILE) STAGE_DIR=$(STAGE_DIR) stage
	$(MAKE) -C browser   -j$(JOBS) CROSS_COMPILE=$(CROSS_COMPILE) STAGE_DIR=$(STAGE_DIR) stage
	$(MAKE) -C modules   -j$(JOBS) CROSS_COMPILE=$(CROSS_COMPILE) STAGE_DIR=$(STAGE_DIR) stage
	@for d in applets/*; do \
		if [ -f "$$d/Makefile" ]; then \
			$(MAKE) -C "$$d" -j$(JOBS) CROSS_COMPILE=$(CROSS_COMPILE) STAGE_DIR=$(STAGE_DIR) stage || exit 1; \
		fi; \
	done

clean:
	$(MAKE) -C liby1 clean
	$(MAKE) -C configapp clean
	$(MAKE) -C meui clean
	$(MAKE) -C browser clean
	$(MAKE) -C modules clean
	@for d in applets/*; do \
		if [ -f "$$d/Makefile" ]; then $(MAKE) -C "$$d" clean; fi; \
	done

check:
	@echo "[*] Checking shell script syntax..."
	@bash -n build.sh
	@bash -n tools/qemu_emu/run_emu.sh
	@echo "[*] Checking built-in Module manifests..."
	@for d in modules/builtins/*; do \
		test -f "$$d/MODULE_MANIFEST.NUG" || { echo "Missing manifest in $$d"; exit 1; }; \
		test -f "$$d/main.lua" || { echo "Missing main.lua in $$d"; exit 1; }; \
	done
	@if command -v luac >/dev/null 2>&1; then \
		for f in modules/builtins/*/main.lua; do luac -p "$$f" || exit 1; done; \
	fi
	@echo "[OK] All repository checks passed."
