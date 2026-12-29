CROSS_COMPILE ?= arm-linux-gnueabihf-
CC            := $(CROSS_COMPILE)gcc
STRIP         := $(CROSS_COMPILE)strip

INNILIB_DIR := ../innilib
STAGE_DIR   ?= ../dist/rockbox_sdcard
FFMPEG_DIR  := third_party/ffmpeg_arm_static
CFLAGS      := -O2 -Wall -Wextra -D_FILE_OFFSET_BITS=64 -D_TIME_BITS=64 -I$(INNILIB_DIR)/include -I../video/include -Ithird_party -I$(FFMPEG_DIR)/include
LDFLAGS     := $(INNILIB_DIR)/build/libinni.a $(INNILIB_DIR)/third_party/fdk-aac/lib/libfdk-aac.a $(FFMPEG_DIR)/lib/libavformat.a $(FFMPEG_DIR)/lib/libavcodec.a $(FFMPEG_DIR)/lib/libswresample.a $(FFMPEG_DIR)/lib/libavutil.a -lpthread -lm -ldl

TARGET      := build/meui
SRCS        := src/main.c src/ui_gfx.c src/ipod_db.c src/audio_player.c src/album_art.c src/photos.c src/video_player.c src/lyrics.c
OBJS        := $(patsubst src/%.c,build/%.o,$(SRCS))

.PHONY: all clean stage

all: $(TARGET)

build:
	mkdir -p build

$(INNILIB_DIR)/build/libinni.a:
	$(MAKE) -C $(INNILIB_DIR) CROSS_COMPILE=$(CROSS_COMPILE)

build/%.o: src/%.c src/ui_gfx.h src/ipod_db.h src/audio_player.h src/album_art.h src/photos.h src/lyrics.h src/lang.h $(INNILIB_DIR)/include/innilib.h | build
	$(CC) $(CFLAGS) -c $< -o $@

$(TARGET): $(OBJS) $(INNILIB_DIR)/build/libinni.a Makefile
	$(CC) $(OBJS) -o $@ $(LDFLAGS)
	$(STRIP) --strip-unneeded $@

stage: $(TARGET)
	mkdir -p $(STAGE_DIR)/.meui/fonts
	mkdir -p $(STAGE_DIR)/.meui/icons
	rm -rf $(STAGE_DIR)/.meui/lib
	cp $(TARGET) $(STAGE_DIR)/.meui/meui
	cp assets/fonts/*.ttf $(STAGE_DIR)/.meui/fonts/
	cp assets/icons/*.svg $(STAGE_DIR)/.meui/icons/
	cp assets/APP_MANIFEST.NUG $(STAGE_DIR)/.meui/APP_MANIFEST.NUG
	cp assets/APP_ICN.PNG $(STAGE_DIR)/.meui/APP_ICN.PNG

clean:
	rm -rf build
