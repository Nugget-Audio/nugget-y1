#!/usr/bin/env bash
set -euo pipefail
EMUDIR="/mnt/c/Users/dakirb/Documents/rom/!nugget/main/y2_qemu"
REPACK="/mnt/c/Users/dakirb/Documents/rom/!nugget/main/y2_repack/unpacked/Y2Linux-1.0.0-beta.9.3.55-first-install"

websockify --web=/usr/share/novnc 6080 127.0.0.1:5900 >/dev/null 2>&1 &
WS_PID=$!
trap 'kill $WS_PID 2>/dev/null || true' EXIT INT TERM

echo "=========================================================="
echo " Open in browser: http://localhost:6080/vnc.html?autoconnect=true"
echo "=========================================================="

qemu-system-arm \
  -M virt,highmem=off -cpu cortex-a7 -smp 4 -m 512M \
  -kernel "$EMUDIR/vmlinuz" \
  -initrd "$EMUDIR/y2_initrd.gz" \
  -drive file="$REPACK/Y2ROOT.img",format=raw,if=virtio \
  -drive file="$REPACK/Y2DATA.img",format=raw,if=virtio \
  -drive file="$EMUDIR/y2_sdcard.img",format=raw,if=virtio \
  -device virtio-gpu-pci,xres=480,yres=360 \
  -device virtio-keyboard-pci \
  -vnc 127.0.0.1:0 \
  -serial stdio \
  -append 'root=/dev/vda rw console=ttyAMA0,115200'
