CROSS_COMPILE ?= arm-linux-gnueabihf-
CC            := $(CROSS_COMPILE)gcc
STRIP         := $(CROSS_COMPILE)strip

INNILIB_DIR := ../innilib
STAGE_DIR   ?= ../dist/rockbox_sdcard
CFLAGS      := -O2 -Wall -Wextra -D_FILE_OFFSET_BITS=64 -D_TIME_BITS=64 -I$(INNILIB_DIR)/include -Ithird_party -I../applets/sdk
LDFLAGS     := $(INNILIB_DIR)/build/libinni.a $(INNILIB_DIR)/third_party/fdk-aac/lib/libfdk-aac.a -lpthread -lm -ldl

TARGET      := build/configapp
SRCS        := src/main.c src/ui_gfx.c src/modules_ui.c
OBJS        := $(patsubst src/%.c,build/%.o,$(SRCS))

.PHONY: all clean stage

all: $(TARGET)

build:
	mkdir -p build

$(INNILIB_DIR)/build/libinni.a:
	$(MAKE) -C $(INNILIB_DIR) CROSS_COMPILE=$(CROSS_COMPILE)

build/%.o: src/%.c src/ui_gfx.h src/cfg_registry.h src/modules_ui.h src/hangul_ime.h src/lang.h src/zmodem.h $(INNILIB_DIR)/include/innilib.h | build
	$(CC) $(CFLAGS) -c $< -o $@

$(TARGET): $(OBJS) $(INNILIB_DIR)/build/libinni.a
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
