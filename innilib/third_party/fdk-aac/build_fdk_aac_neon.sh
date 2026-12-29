#!/usr/bin/env bash
# Build NEON/Cortex-A7-tuned libfdk-aac.a for Innioasis Y1 (MT6572 ARMv7-A)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${BUILD_DIR:-/tmp/fdk-aac-neon-build}"
CROSS="${CROSS:-arm-linux-gnueabihf}"

rm -rf "$BUILD_DIR"
mkdir -p "$BUILD_DIR"
git clone --depth 1 https://github.com/mstorsjo/fdk-aac.git "$BUILD_DIR/src"
cd "$BUILD_DIR/src"

autoreconf -fiv
./configure \
  --host="$CROSS" \
  --prefix="$SCRIPT_DIR" \
  --enable-static \
  --disable-shared \
  CC="${CROSS}-gcc" \
  CXX="${CROSS}-g++" \
  AR="${CROSS}-ar" \
  RANLIB="${CROSS}-ranlib" \
  CFLAGS="-O3 -mcpu=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=hard -ffast-math -fomit-frame-pointer" \
  CXXFLAGS="-O3 -mcpu=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=hard -ffast-math -fomit-frame-pointer"

make -j"$(nproc)"
make install
touch "$SCRIPT_DIR/lib/.neon_built"
echo "Installed NEON-tuned libfdk-aac.a into $SCRIPT_DIR/lib/"
