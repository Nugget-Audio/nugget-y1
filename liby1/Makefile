# Standalone Makefile for liby1 (Cross-Device Nugget Hardware Layer)
# Usage: make DEVICE=y1   (default: y1; supports y2, y3 via src/platform/<device>/)
DEVICE        ?= y1
DEVICE_UPPER  := $(shell echo $(DEVICE) | tr a-z A-Z)
CROSS_COMPILE ?= arm-linux-gnueabihf-
CC            := $(CROSS_COMPILE)gcc
AR            := $(CROSS_COMPILE)ar
STRIP         := $(CROSS_COMPILE)strip

FDK_AAC_DIR := third_party/fdk-aac
CFLAGS  ?= -O2 -Wall -Wextra -fPIC -D_FILE_OFFSET_BITS=64 -D_TIME_BITS=64 -Iinclude -Isrc -Isrc/sbc -I$(FDK_AAC_DIR)/include
CFLAGS  += -DY1_DEVICE_NAME=\"$(DEVICE)\" -DY1_DEVICE_$(DEVICE_UPPER)=1
LDFLAGS ?= $(FDK_AAC_DIR)/lib/libfdk-aac.a -lpthread -lm

BUILD_DIR := build

# Resolve hardware backends from src/platform/$(DEVICE)/ when present, else src/
HW_MODS := y1_display.c y1_cpu.c y1_input.c y1_audio.c y1_tuner.c y1_usb.c y1_bt.c y1_wifi.c
HW_SRCS := $(foreach f,$(HW_MODS),$(if $(wildcard src/platform/$(DEVICE)/$(f)),src/platform/$(DEVICE)/$(f),src/$(f)))

COMMON_SRCS := src/y1_core.c \
               src/y1_ipod_sync.c \
               src/y1_modules.c \
               src/y1_a11y.c \
               src/y1_kbd.c \
               src/sbc/sbc.c \
               src/sbc/sbc_primitives.c \
               src/sbc/sbc_primitives_armv6.c

SRCS      := $(COMMON_SRCS) $(HW_SRCS)

OBJS      := $(patsubst src/%.c,$(BUILD_DIR)/%.o,$(SRCS))
STATIC_LIB := $(BUILD_DIR)/liby1.a
SHARED_LIB := $(BUILD_DIR)/liby1.so

.PHONY: all clean examples

all: $(STATIC_LIB) $(SHARED_LIB)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%.o: src/%.c include/liby1.h | $(BUILD_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(STATIC_LIB): $(OBJS)
	$(AR) rcs $@ $^

$(SHARED_LIB): $(OBJS)
	$(CC) -shared $(CFLAGS) $^ -o $@ $(LDFLAGS)
	$(STRIP) --strip-unneeded $@

examples: $(STATIC_LIB)
	$(CC) $(CFLAGS) examples/hello_y1.c $(STATIC_LIB) -lm -o $(BUILD_DIR)/hello_y1
	$(STRIP) $(BUILD_DIR)/hello_y1

clean:
	rm -rf $(BUILD_DIR)

