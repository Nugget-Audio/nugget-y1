# Top-level Makefile for Nugget OS Userspace & InniLib SDK (Y1, Y2 & Future)
DEVICE        ?= y1
CROSS_COMPILE ?= arm-linux-gnueabihf-
STAGE_DIR     ?= $(CURDIR)/dist/rockbox_sdcard
JOBS          ?= $(shell nproc 2>/dev/null || echo 4)

.PHONY: all stage clean check innilib liby1 kernel-y1 kernel-y2 configapp meui browser modules applets

all: innilib configapp meui browser modules applets

innilib:
	$(MAKE) -C innilib -j$(JOBS) DEVICE=$(DEVICE) CROSS_COMPILE=$(CROSS_COMPILE)

liby1: innilib
	$(MAKE) -C liby1 -j$(JOBS) DEVICE=$(DEVICE) CROSS_COMPILE=$(CROSS_COMPILE)

kernel-y1:
	bash kernels/build_kernel.sh --device y1 --nugget-trim -j $(JOBS)

kernel-y2:
	bash kernels/build_kernel.sh --device y2 --nugget-trim -j $(JOBS)

configapp: innilib
	$(MAKE) -C configapp -j$(JOBS) CROSS_COMPILE=$(CROSS_COMPILE) STAGE_DIR=$(STAGE_DIR)

meui: innilib
	$(MAKE) -C meui -j$(JOBS) CROSS_COMPILE=$(CROSS_COMPILE) STAGE_DIR=$(STAGE_DIR)

browser: innilib
	$(MAKE) -C browser -j$(JOBS) CROSS_COMPILE=$(CROSS_COMPILE) STAGE_DIR=$(STAGE_DIR)

modules:
	$(MAKE) -C modules -j$(JOBS) CROSS_COMPILE=$(CROSS_COMPILE) STAGE_DIR=$(STAGE_DIR)

applets: innilib
	@for d in applets/*; do \
		if [ -f "$$d/Makefile" ]; then \
			$(MAKE) -C "$$d" -j$(JOBS) CROSS_COMPILE=$(CROSS_COMPILE) STAGE_DIR=$(STAGE_DIR) || exit 1; \
		fi; \
	done

stage: innilib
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
	$(MAKE) -C innilib clean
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
	@bash -n kernels/build_kernel.sh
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
