CROSS_COMPILE ?= arm-linux-gnueabihf-
CC            := $(CROSS_COMPILE)gcc
STRIP         := $(CROSS_COMPILE)strip

LIBY1_DIR     := ../liby1
STAGE_DIR     ?= ../dist/rockbox_sdcard
WPE_SYSROOT   ?= third_party/wpe_arm

# Set USE_WPE=1 once third_party/wpe_arm is populated by buildroot/build_wpe.sh
USE_WPE       ?= 0

CFLAGS        := -O2 -Wall -Wextra -D_FILE_OFFSET_BITS=64 -D_TIME_BITS=64 \
                 -I$(LIBY1_DIR)/include -Ithird_party -Isrc
LDFLAGS       := $(LIBY1_DIR)/build/liby1.a $(LIBY1_DIR)/third_party/fdk-aac/lib/libfdk-aac.a \
                 -lpthread -lm -ldl

ifeq ($(USE_WPE),1)
CFLAGS        += -DHAVE_WPE_WEBKIT=1 \
                 -I$(WPE_SYSROOT)/include/wpe-webkit-2.0 \
                 -I$(WPE_SYSROOT)/include/wpe-1.0 \
                 -I$(WPE_SYSROOT)/include/glib-2.0 \
                 -I$(WPE_SYSROOT)/lib/glib-2.0/include \
                 -I$(WPE_SYSROOT)/include/libsoup-3.0
LDFLAGS       += -L$(WPE_SYSROOT)/lib -Wl,-rpath,'$$ORIGIN/lib' \
                 -Wl,-rpath-link,$(WPE_SYSROOT)/lib \
                 -lWPEWebKit-2.0 -lwpe-1.0 -lgobject-2.0 -lglib-2.0 -lgio-2.0
endif

TARGET        := build/browser
SRCS          := src/main.c src/ui_gfx.c src/wpe_host.c src/wpe_backend_y1.c
OBJS          := $(patsubst src/%.c,build/%.o,$(SRCS))

.PHONY: all clean stage

all: $(TARGET)

build:
	mkdir -p build

$(LIBY1_DIR)/build/liby1.a:
	$(MAKE) -C $(LIBY1_DIR) CROSS_COMPILE=$(CROSS_COMPILE)

build/%.o: src/%.c src/ui_gfx.h src/hangul_ime.h src/wpe_host.h src/wpe_backend_y1.h $(LIBY1_DIR)/include/liby1.h Makefile | build
	$(CC) $(CFLAGS) -c $< -o $@

$(TARGET): $(OBJS) $(LIBY1_DIR)/build/liby1.a Makefile
	$(CC) $(OBJS) -o $@ $(LDFLAGS)
	$(STRIP) --strip-unneeded $@

stage: $(TARGET)
	mkdir -p $(STAGE_DIR)/.browser/fonts
	mkdir -p $(STAGE_DIR)/.browser/icons
	cp $(TARGET) $(STAGE_DIR)/.browser/browser
	cp assets/fonts/*.ttf $(STAGE_DIR)/.browser/fonts/
	cp assets/icons/*.svg $(STAGE_DIR)/.browser/icons/
ifeq ($(USE_WPE),1)
	mkdir -p $(STAGE_DIR)/.browser/lib
	mkdir -p $(STAGE_DIR)/.browser/libexec
	mkdir -p $(STAGE_DIR)/.browser/certs
	cp -a $(WPE_SYSROOT)/lib/*.so* $(STAGE_DIR)/.browser/lib/
	if [ -d $(WPE_SYSROOT)/libexec/wpe-webkit-2.0 ]; then \
		cp -a $(WPE_SYSROOT)/libexec/wpe-webkit-2.0 $(STAGE_DIR)/.browser/libexec/; \
	fi
	if [ -f $(WPE_SYSROOT)/certs/ca-certificates.crt ]; then \
		cp $(WPE_SYSROOT)/certs/ca-certificates.crt $(STAGE_DIR)/.browser/certs/ca-certificates.crt; \
	fi
endif

clean:
	rm -rf build
