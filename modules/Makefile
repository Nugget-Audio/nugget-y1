BR_CROSS  ?= $(HOME)/.cache/y1_wpe_buildroot/buildroot-2024.02.9/output/host/bin/arm-buildroot-linux-gnueabihf-
ifneq ($(wildcard $(BR_CROSS)gcc),)
  CC    := $(BR_CROSS)gcc
  STRIP := $(BR_CROSS)strip
else
  CROSS_COMPILE ?= arm-linux-gnueabihf-
  CC    := $(CROSS_COMPILE)gcc
  STRIP := $(CROSS_COMPILE)strip
endif

LUA_VER   := 5.4.7
LUA_DIR   := third_party/lua-$(LUA_VER)/src
LUA_TAR   := third_party/lua-$(LUA_VER).tar.gz
STAGE_DIR ?= ../dist/rockbox_sdcard

CFLAGS := -O2 -Wall -Wextra -DLUA_USE_POSIX -D_FILE_OFFSET_BITS=64 -D_TIME_BITS=64 \
          -I$(LUA_DIR) -Isrc -I../configapp/third_party
LDFLAGS := -Wl,-Bstatic -lssl -lcrypto -Wl,-Bdynamic -lpthread -lm -ldl

LUA_SRCS := $(filter-out $(LUA_DIR)/lua.c $(LUA_DIR)/luac.c, $(wildcard $(LUA_DIR)/*.c))
MODD_SRCS := src/modd_main.c src/modd_http.c src/modd_json.c src/modd_takeover.c

LUA_OBJS  := $(patsubst $(LUA_DIR)/%.c,build/lua/%.o,$(LUA_SRCS))
MODD_OBJS := $(patsubst src/%.c,build/%.o,$(MODD_SRCS))

TARGET := build/nugget-modd

.PHONY: all clean stage lua

all: $(TARGET)

lua: $(LUA_DIR)/lua.h

$(LUA_DIR)/lua.h:
	@mkdir -p third_party
	@if [ ! -f "$(LUA_TAR)" ]; then \
		echo "[*] Downloading Lua $(LUA_VER)..."; \
		curl -fsSL "https://www.lua.org/ftp/lua-$(LUA_VER).tar.gz" -o "$(LUA_TAR)"; \
	fi
	@tar -xzf "$(LUA_TAR)" -C third_party

build/lua/%.o: $(LUA_DIR)/%.c $(LUA_DIR)/lua.h
	@mkdir -p build/lua
	$(CC) -O2 -DLUA_USE_POSIX -D_FILE_OFFSET_BITS=64 -D_TIME_BITS=64 -I$(LUA_DIR) -c $< -o $@

build/%.o: src/%.c src/modd.h $(LUA_DIR)/lua.h
	@mkdir -p build
	$(CC) $(CFLAGS) -c $< -o $@

$(TARGET): $(MODD_OBJS) $(LUA_OBJS)
	$(CC) $(MODD_OBJS) $(LUA_OBJS) -o $@ $(LDFLAGS)
	$(STRIP) --strip-unneeded $@

stage: $(TARGET)
	mkdir -p $(STAGE_DIR)/.system
	mkdir -p $(STAGE_DIR)/.modules
	cp $(TARGET) $(STAGE_DIR)/.system/nugget-modd
	chmod +x $(STAGE_DIR)/.system/nugget-modd
	if [ -d builtins ]; then cp -r builtins/* $(STAGE_DIR)/.modules/; fi

clean:
	rm -rf build
