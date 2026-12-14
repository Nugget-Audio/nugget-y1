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

# Note: Buildroot parallelizes each package internally (BR2_JLEVEL=0);
# top-level -jN is unsupported and causes race conditions between packages.
make -C "$BR_DIR" \
    HOSTCC="$BR_WORK_ROOT/host-gcc" \
    HOSTCXX="$BR_WORK_ROOT/host-g++" \
    wpewebkit glib-networking ca-certificates

echo "[*] Exporting staging headers, runtime libs, and CA certificates to $OUT_SYSROOT..."
SYSROOT="$BR_DIR/output/host/arm-buildroot-linux-gnueabihf/sysroot"
rm -rf "$OUT_SYSROOT"
mkdir -p "$OUT_SYSROOT/include" "$OUT_SYSROOT/lib" "$OUT_SYSROOT/libexec" "$OUT_SYSROOT/certs"
for hdr in wpe-webkit-2.0 wpe-1.0 wpe-fdo-1.0 glib-2.0 libsoup-3.0 cairo epoxy EGL GLES2 KHR; do
    if [ -d "$SYSROOT/usr/include/$hdr" ]; then
        cp -a "$SYSROOT/usr/include/$hdr" "$OUT_SYSROOT/include/"
    fi
done
cp -a "$SYSROOT/usr/include/wayland-"*.h "$OUT_SYSROOT/include/" 2>/dev/null || true
cp -a "$SYSROOT/usr/lib/"*.so* "$OUT_SYSROOT/lib/"
# Remove glibc linker scripts so host arm-linux-gnueabihf-gcc uses its own sysroot libc/libm
rm -f "$OUT_SYSROOT/lib/libc.so" "$OUT_SYSROOT/lib/libc.so."* \
      "$OUT_SYSROOT/lib/libm.so" "$OUT_SYSROOT/lib/libm.so."* \
      "$OUT_SYSROOT/lib/libpthread.so" "$OUT_SYSROOT/lib/libpthread.so."* \
      "$OUT_SYSROOT/lib/libdl.so" "$OUT_SYSROOT/lib/libdl.so."* \
      "$OUT_SYSROOT/lib/librt.so" "$OUT_SYSROOT/lib/librt.so."* \
      "$OUT_SYSROOT/lib/ld-linux-armhf.so."*
if [ -d "$SYSROOT/usr/lib/glib-2.0" ]; then
    cp -a "$SYSROOT/usr/lib/glib-2.0" "$OUT_SYSROOT/lib/"
fi
if [ -d "$BR_DIR/output/target/usr/lib/gio/modules" ]; then
    mkdir -p "$OUT_SYSROOT/lib/gio/modules"
    cp -a "$BR_DIR/output/target/usr/lib/gio/modules/"*.so* "$OUT_SYSROOT/lib/gio/modules/" 2>/dev/null || true
fi
if [ -d "$BR_DIR/output/target/usr/libexec/wpe-webkit-2.0" ]; then
    cp -a "$BR_DIR/output/target/usr/libexec/wpe-webkit-2.0" "$OUT_SYSROOT/libexec/"
fi
if [ -f "$BR_DIR/output/target/etc/ssl/certs/ca-certificates.crt" ]; then
    cp -L "$BR_DIR/output/target/etc/ssl/certs/ca-certificates.crt" "$OUT_SYSROOT/certs/ca-certificates.crt"
elif [ -d "$BR_DIR/output/target/usr/share/ca-certificates/mozilla" ]; then
    cat "$BR_DIR/output/target/usr/share/ca-certificates/mozilla/"*.crt > "$OUT_SYSROOT/certs/ca-certificates.crt"
fi

echo "[+] Done! Buildroot WPE WebKit sysroot ready at $OUT_SYSROOT"
