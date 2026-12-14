CROSS_COMPILE ?= arm-linux-gnueabihf-
CC            := $(CROSS_COMPILE)gcc
STRIP         := $(CROSS_COMPILE)strip

SDK_DIR       := ../sdk
STAGE_DIR     ?= ../../dist/rockbox_sdcard

CFLAGS  := -O2 -Wall -Wextra -fPIC -D_FILE_OFFSET_BITS=64 -D_TIME_BITS=64 -I$(SDK_DIR)
LDFLAGS := -shared -lpthread

TARGET  := build/wifi_transfer.so

.PHONY: all clean stage

all: $(TARGET)

build:
	mkdir -p build

$(TARGET): src/main.c $(SDK_DIR)/simple_applet.h | build
	$(CC) $(CFLAGS) src/main.c -o $@ $(LDFLAGS)
	$(STRIP) --strip-unneeded $@

stage: $(TARGET)
	mkdir -p $(STAGE_DIR)/.applet/wifi_transfer
	rm -f $(STAGE_DIR)/.applet/wifi_transfer/wifi_transfer
	cp $(TARGET) $(STAGE_DIR)/.applet/wifi_transfer/wifi_transfer.so
	cp assets/APPLET_MANIFEST.NUG $(STAGE_DIR)/.applet/wifi_transfer/APPLET_MANIFEST.NUG
	cp assets/APPLET_ICN.PNG $(STAGE_DIR)/.applet/wifi_transfer/APPLET_ICN.PNG

clean:
	rm -rf build
