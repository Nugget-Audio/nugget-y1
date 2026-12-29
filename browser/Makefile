# Set USE_WPE=1 once third_party/wpe_arm is populated by buildroot/build_wpe.sh
USE_WPE       ?= 0
CROSS_COMPILE ?= arm-linux-gnueabihf-
BR_HOST_BIN   ?= $(HOME)/.cache/y1_wpe_buildroot/buildroot-2024.02.9/output/host/bin
ifeq ($(USE_WPE),1)
ifneq ($(wildcard $(BR_HOST_BIN)/arm-buildroot-linux-gnueabihf-gcc),)
CROSS_COMPILE := $(BR_HOST_BIN)/arm-buildroot-linux-gnueabihf-
endif
endif
CC            := $(CROSS_COMPILE)gcc
STRIP         := $(CROSS_COMPILE)strip

INNILIB_DIR   := ../innilib
STAGE_DIR     ?= ../dist/rockbox_sdcard
WPE_SYSROOT   ?= third_party/wpe_arm

CFLAGS        := -O2 -Wall -Wextra -D_FILE_OFFSET_BITS=64 -D_TIME_BITS=64 \
                 -I$(INNILIB_DIR)/include -Ithird_party -Isrc
LDFLAGS       := $(INNILIB_DIR)/build/libinni.a $(INNILIB_DIR)/third_party/fdk-aac/lib/libfdk-aac.a \
                 -lpthread -lm -ldl

ifeq ($(USE_WPE),1)
CFLAGS        += -DHAVE_WPE_WEBKIT=1 \
                 -I$(WPE_SYSROOT)/include \
                 -I$(WPE_SYSROOT)/include/wpe-webkit-2.0 \
                 -I$(WPE_SYSROOT)/include/wpe-1.0 \
                 -I$(WPE_SYSROOT)/include/wpe-fdo-1.0 \
                 -I$(WPE_SYSROOT)/include/glib-2.0 \
                 -I$(WPE_SYSROOT)/lib/glib-2.0/include \
                 -I$(WPE_SYSROOT)/include/libsoup-3.0
LDFLAGS       += -L$(WPE_SYSROOT)/lib -Wl,--disable-new-dtags -Wl,-rpath,'$$ORIGIN/lib' \
                 -Wl,-rpath-link,$(WPE_SYSROOT)/lib \
                 -Wl,--dynamic-linker=/mnt/sdcard/.applet/browser/lib/ld-linux-armhf.so.3 \
                 -lWPEWebKit-2.0 -lWPEBackend-fdo-1.0 -lwpe-1.0 -lwayland-server \
                 -lsoup-3.0 -lgobject-2.0 -lglib-2.0 -lgio-2.0
endif

TARGET        := build/browser
LAUNCH_TARGET := build/launch
COMPAT_TARGET := build/liby1_compat.so
SRCS          := src/main.c src/ui_gfx.c src/wpe_host.c src/wpe_backend_y1.c
OBJS          := $(patsubst src/%.c,build/%.o,$(SRCS))

.PHONY: all clean stage

all: $(TARGET) $(LAUNCH_TARGET) $(COMPAT_TARGET)

build:
	mkdir -p build

$(INNILIB_DIR)/build/libinni.a:
	$(MAKE) -C $(INNILIB_DIR) CROSS_COMPILE=$(CROSS_COMPILE)

build/%.o: src/%.c src/ui_gfx.h src/hangul_ime.h src/wpe_host.h src/wpe_backend_y1.h $(INNILIB_DIR)/include/innilib.h Makefile | build
	$(CC) $(CFLAGS) -c $< -o $@

$(TARGET): $(OBJS) $(INNILIB_DIR)/build/libinni.a Makefile
	$(CC) $(OBJS) -o $@ $(LDFLAGS)
	$(STRIP) --strip-unneeded $@

$(LAUNCH_TARGET): src/launch.c | build
	$(CC) -O2 -static src/launch.c -o $@
	$(STRIP) --strip-unneeded $@

$(COMPAT_TARGET): src/y1_compat.c | build
	$(CC) -O2 -shared -fPIC src/y1_compat.c -o $@
	$(STRIP) --strip-unneeded $@

stage: $(TARGET) $(LAUNCH_TARGET) $(COMPAT_TARGET)
	mkdir -p $(STAGE_DIR)/.applet/browser/fonts
	mkdir -p $(STAGE_DIR)/.applet/browser/icons
	mkdir -p $(STAGE_DIR)/.applet/browser/lib
	cp $(TARGET) $(STAGE_DIR)/.applet/browser/browser
	cp $(LAUNCH_TARGET) $(STAGE_DIR)/.applet/browser/launch
	cp $(COMPAT_TARGET) $(STAGE_DIR)/.applet/browser/lib/liby1_compat.so
	chmod +x $(STAGE_DIR)/.applet/browser/launch $(STAGE_DIR)/.applet/browser/browser
	cp assets/fonts/*.ttf $(STAGE_DIR)/.applet/browser/fonts/
	cp assets/icons/*.svg $(STAGE_DIR)/.applet/browser/icons/
	cp assets/APPLET_MANIFEST.NUG $(STAGE_DIR)/.applet/browser/APPLET_MANIFEST.NUG
	cp assets/APPLET_ICN.PNG $(STAGE_DIR)/.applet/browser/APPLET_ICN.PNG
ifeq ($(USE_WPE),1)
	rm -rf $(STAGE_DIR)/.applet/browser/lib
	mkdir -p $(STAGE_DIR)/.applet/browser/lib
	cp $(COMPAT_TARGET) $(STAGE_DIR)/.applet/browser/lib/liby1_compat.so
	mkdir -p $(STAGE_DIR)/.applet/browser/libexec
	mkdir -p $(STAGE_DIR)/.applet/browser/certs
	# Dereference symlinks (-L) and skip dangling links so Windows Explorer / FAT32 SD cards can copy cleanly
	for f in $(WPE_SYSROOT)/lib/*.so*; do \
		if [ -f "$$f" ]; then cp -L "$$f" $(STAGE_DIR)/.applet/browser/lib/; fi; \
	done
	# Bundle Buildroot's matching glibc / dynamic linker / libatomic so the browser is 100% self-contained on Y1
	BR_SYSROOT="$(HOME)/.cache/y1_wpe_buildroot/buildroot-2024.02.9/output/host/arm-buildroot-linux-gnueabihf/sysroot"; \
	for f in "$$BR_SYSROOT"/lib/*.so* "$$BR_SYSROOT"/usr/lib/libatomic.so* "$$BR_SYSROOT"/usr/lib/libgcc_s.so* "$$BR_SYSROOT"/usr/lib/libstdc++.so*; do \
		if [ -f "$$f" ]; then cp -L "$$f" $(STAGE_DIR)/.applet/browser/lib/; fi; \
	done
	# Bundle GIO TLS modules (glib-networking / libgioopenssl.so) for HTTPS support
	if [ -d $(WPE_SYSROOT)/lib/gio/modules ]; then \
		mkdir -p $(STAGE_DIR)/.applet/browser/lib/gio/modules; \
		for f in $(WPE_SYSROOT)/lib/gio/modules/*.so*; do \
			if [ -f "$$f" ]; then cp -L "$$f" $(STAGE_DIR)/.applet/browser/lib/gio/modules/; fi; \
		done; \
	fi
	# Bundle Mesa3D swrast_dri.so for software EGL/GLES2 rendering in WPEWebProcess
	BR_TARGET="$(HOME)/.cache/y1_wpe_buildroot/buildroot-2024.02.9/output/target"; \
	if [ -d "$$BR_TARGET/usr/lib/dri" ]; then \
		mkdir -p $(STAGE_DIR)/.applet/browser/lib/dri; \
		for f in "$$BR_TARGET"/usr/lib/dri/*.so*; do \
			if [ -f "$$f" ]; then cp -L "$$f" $(STAGE_DIR)/.applet/browser/lib/dri/; fi; \
		done; \
	fi
	if [ -d $(WPE_SYSROOT)/libexec/wpe-webkit-2.0 ]; then \
		cp -rL $(WPE_SYSROOT)/libexec/wpe-webkit-2.0 $(STAGE_DIR)/.applet/browser/libexec/; \
	fi
	if [ -f $(WPE_SYSROOT)/certs/ca-certificates.crt ]; then \
		cp -L $(WPE_SYSROOT)/certs/ca-certificates.crt $(STAGE_DIR)/.applet/browser/certs/ca-certificates.crt; \
	fi
endif

clean:
	rm -rf build
