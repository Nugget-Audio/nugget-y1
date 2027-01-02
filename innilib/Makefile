# Standalone Makefile for InniLib (Unified Innioasis Hardware Abstraction Layer)
# Supports Innioasis Y1, Y2, and future Linux DAP models via runtime + compile-time backends.
# Usage: make [DEVICE=y1|y2]
DEVICE        ?= y1
DEVICE_UPPER  := $(shell echo $(DEVICE) | tr a-z A-Z)
CROSS_COMPILE ?= arm-linux-gnueabihf-
CC            := $(CROSS_COMPILE)gcc
AR            := $(CROSS_COMPILE)ar
STRIP         := $(CROSS_COMPILE)strip

FDK_AAC_DIR := third_party/fdk-aac
CFLAGS  ?= -O2 -Wall -Wextra -fPIC -D_FILE_OFFSET_BITS=64 -D_TIME_BITS=64 -Iinclude -Isrc -Isrc/sbc -I$(FDK_AAC_DIR)/include
CFLAGS  += -DINNI_DEVICE_NAME=\"$(DEVICE)\" -DINNI_DEVICE_$(DEVICE_UPPER)=1
CFLAGS  += -DY1_DEVICE_NAME=\"$(DEVICE)\" -DY1_DEVICE_$(DEVICE_UPPER)=1
LDFLAGS ?= $(FDK_AAC_DIR)/lib/libfdk-aac.a -lpthread -lm

BUILD_DIR := build

BACKEND_SRCS := src/backends/inni_backend.c \
                src/backends/backend_y1.c \
                src/backends/backend_y2.c \
                src/backends/backend_generic.c

HW_MODS := inni_display.c inni_cpu.c inni_input.c inni_audio.c inni_tuner.c inni_usb.c inni_bt.c inni_wifi.c
HW_SRCS := $(foreach f,$(HW_MODS),$(if $(wildcard src/platform/$(DEVICE)/$(f)),src/platform/$(DEVICE)/$(f),src/$(f)))

VIDEO_SRCS := src/inni_video.c \
              src/inni_video_y1.c \
              src/inni_video_y2.c \
              src/inni_video_y2_h264.c

COMMON_SRCS := src/inni_core.c \
               $(VIDEO_SRCS) \
               src/inni_ipod_sync.c \
               src/inni_modules.c \
               src/inni_a11y.c \
               src/inni_kbd.c \
               src/inni_compat_y1.c \
               src/sbc/sbc.c \
               src/sbc/sbc_primitives.c \
               src/sbc/sbc_primitives_armv6.c

SRCS       := $(BACKEND_SRCS) $(COMMON_SRCS) $(HW_SRCS)
OBJS       := $(patsubst src/%.c,$(BUILD_DIR)/%.o,$(SRCS))

STATIC_LIB := $(BUILD_DIR)/libinni.a
SHARED_LIB := $(BUILD_DIR)/libinni.so
COMPAT_A   := $(BUILD_DIR)/liby1.a
COMPAT_SO  := $(BUILD_DIR)/liby1.so

.PHONY: all clean examples

all: $(STATIC_LIB) $(SHARED_LIB) $(COMPAT_A) $(COMPAT_SO)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%.o: src/%.c include/innilib.h include/inni_backend.h | $(BUILD_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(STATIC_LIB): $(OBJS)
	$(AR) rcs $@ $^

$(SHARED_LIB): $(OBJS)
	$(CC) -shared $(CFLAGS) $^ -o $@ $(LDFLAGS)
	$(STRIP) --strip-unneeded $@

$(COMPAT_A): $(STATIC_LIB)
	cp -f $< $@

$(COMPAT_SO): $(SHARED_LIB)
	cp -f $< $@

examples: $(STATIC_LIB)
	$(CC) $(CFLAGS) examples/hello_inni.c $(STATIC_LIB) $(LDFLAGS) -o $(BUILD_DIR)/hello_inni
	$(STRIP) $(BUILD_DIR)/hello_inni

clean:
	rm -rf $(BUILD_DIR)
