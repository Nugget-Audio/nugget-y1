CROSS_COMPILE ?= arm-linux-gnueabihf-
CC            := $(CROSS_COMPILE)gcc
STRIP         := $(CROSS_COMPILE)strip

LIBY1_DIR := ../liby1
STAGE_DIR ?= ../dist/rockbox_sdcard
CFLAGS    := -O2 -Wall -Wextra -D_FILE_OFFSET_BITS=64 -D_TIME_BITS=64 -I$(LIBY1_DIR)/include -Ithird_party -I../applets/sdk
LDFLAGS   := $(LIBY1_DIR)/build/liby1.a $(LIBY1_DIR)/third_party/fdk-aac/lib/libfdk-aac.a -lpthread -lm -ldl

TARGET    := build/configapp
SRCS      := src/main.c src/ui_gfx.c src/modules_ui.c
OBJS      := $(patsubst src/%.c,build/%.o,$(SRCS))

.PHONY: all clean stage

all: $(TARGET)

build:
	mkdir -p build

$(LIBY1_DIR)/build/liby1.a:
	$(MAKE) -C $(LIBY1_DIR) CROSS_COMPILE=$(CROSS_COMPILE)

build/%.o: src/%.c src/ui_gfx.h src/cfg_registry.h src/modules_ui.h src/hangul_ime.h src/lang.h src/zmodem.h $(LIBY1_DIR)/include/liby1.h | build
	$(CC) $(CFLAGS) -c $< -o $@

$(TARGET): $(OBJS) $(LIBY1_DIR)/build/liby1.a
	$(CC) $(OBJS) -o $@ $(LDFLAGS)
	$(STRIP) --strip-unneeded $@

stage: $(TARGET)
	mkdir -p $(STAGE_DIR)/.system/configapp/fonts
	mkdir -p $(STAGE_DIR)/.system/configapp/icons
	mkdir -p $(STAGE_DIR)/.system/configapp/imgicn
	cp $(TARGET) $(STAGE_DIR)/.system/configapp/configapp
	cp assets/fonts/*.ttf $(STAGE_DIR)/.system/configapp/fonts/
	cp assets/icons/*.svg $(STAGE_DIR)/.system/configapp/icons/
	cp assets/imgicn/Android.png $(STAGE_DIR)/.system/configapp/imgicn/Android.png

clean:
	rm -rf build
