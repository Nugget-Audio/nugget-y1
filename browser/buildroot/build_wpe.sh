#!/usr/bin/env bash
# Cross-compile WPE WebKit + runtime libs + CA certs for Innioasis Y1 (MT6572 / Linux 3.4.67)
set -euo pipefail

# Strip Windows PATH entries with spaces (e.g. "Program Files") so Buildroot accepts PATH
export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BROWSER_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
BR_VERSION="${BR_VERSION:-2024.02.9}"
# Build on native Linux filesystem (~/.cache) instead of slow WSL /mnt/c (10x+ faster I/O)
BR_WORK_ROOT="${BR_WORK_ROOT:-$HOME/.cache/y1_wpe_buildroot}"
BR_DIR="${BR_DIR:-$BR_WORK_ROOT/buildroot-$BR_VERSION}"
OUT_SYSROOT="$BROWSER_DIR/third_party/wpe_arm"

mkdir -p "$BR_WORK_ROOT"
if [ ! -d "$BR_DIR" ]; then
    echo "[*] Downloading Buildroot $BR_VERSION to $BR_DIR..."
    curl -L "https://buildroot.org/downloads/buildroot-${BR_VERSION}.tar.xz" | tar -xJ -C "$BR_WORK_ROOT"
fi

cp "$SCRIPT_DIR/y1_wpe_defconfig" "$BR_DIR/configs/y1_wpe_defconfig"
make -C "$BR_DIR" y1_wpe_defconfig

# Wrapper scripts so CMake sees a single executable path while keeping GCC 15 compatibility flags
cat << 'EOF' > "$BR_WORK_ROOT/host-gcc"
#!/bin/sh
exec /usr/bin/gcc -std=gnu17 "$@"
EOF
cat << 'EOF' > "$BR_WORK_ROOT/host-g++"
#!/bin/sh
exec /usr/bin/g++ -include cstdint "$@"
EOF
chmod +x "$BR_WORK_ROOT/host-gcc" "$BR_WORK_ROOT/host-g++"

make -C "$BR_DIR" \
    HOSTCC="$BR_WORK_ROOT/host-gcc" \
    HOSTCXX="$BR_WORK_ROOT/host-g++" \
    -j"$(nproc)" wpewebkit ca-certificates

echo "[*] Exporting staging headers, runtime libs, and CA certificates to $OUT_SYSROOT..."
mkdir -p "$OUT_SYSROOT/include" "$OUT_SYSROOT/lib" "$OUT_SYSROOT/libexec" "$OUT_SYSROOT/certs"
cp -a "$BR_DIR/output/staging/usr/include/"* "$OUT_SYSROOT/include/"
cp -a "$BR_DIR/output/target/usr/lib/"*.so* "$OUT_SYSROOT/lib/"
if [ -d "$BR_DIR/output/target/usr/libexec/wpe-webkit-2.0" ]; then
    cp -a "$BR_DIR/output/target/usr/libexec/wpe-webkit-2.0" "$OUT_SYSROOT/libexec/"
fi
if [ -f "$BR_DIR/output/target/etc/ssl/certs/ca-certificates.crt" ]; then
    cp -L "$BR_DIR/output/target/etc/ssl/certs/ca-certificates.crt" "$OUT_SYSROOT/certs/ca-certificates.crt"
fi

echo "[+] Done! Buildroot WPE WebKit sysroot ready at $OUT_SYSROOT"
