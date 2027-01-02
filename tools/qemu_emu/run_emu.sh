#!/usr/bin/env bash
# =============================================================================
# Nugget OS Full-System QEMU Emulator (Innioasis Y1 & Y2 — Nugget 6.18.56)
#
# Boots the full Nugget OS system (Nugget 6.18.56 Linux kernel + PID 1 init +
# MicroSD/eMMC storage + /dev/fb0 + /dev/input/event0 + ALSA) under
# qemu-system-arm (-M virt) with a live Y1 <-> Y2 switcher in the web UI.
# =============================================================================
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
EMU_DIR="${NUGGET_EMU_DIR:-/tmp/nugget_emu}"

DEVICE="y1"
PLAYER=""
SD_ARG=""
Y1_SD_ARG=""
Y2_SD_ARG=""
INITRD_ARG=""
Y1_KERNEL_ARG=""
Y2_KERNEL_ARG=""
PORT="${NUGGET_EMU_PORT:-8765}"
VNC_DISPLAY="${NUGGET_EMU_VNC:-7}"
AUDIO="${NUGGET_EMU_AUDIO:-wav}"
REBUILD_SD=0
EMPTY_SD=0
BUILD_KERNELS=0
AUTO_BUILD_KERNEL=1

usage() {
    cat <<EOF
Usage: $(basename "$0") [y1|y2] [OPTIONS]

Full-system QEMU emulator for Nugget OS (Innioasis Y1 & Y2, Linux 6.18.56).

Options:
  --device, -d <y1|y2>   Initial target device (default: y1; switchable live in UI)
  --player <name>        Set .system/default_player in staged SD (rockbox, meui, configapp, pear, mylunch)
  --sd <dir|img>         SD card directory or raw .img for the active device
  --y1-sd <dir|img>      SD card directory or raw .img for Y1
  --y2-sd <dir|img>      SD card directory or raw .img for Y2
  --initrd <path>        Initramfs image (default: ramdisk_nugget.img; MTK header stripped automatically)
  --kernel <path>        Override Nugget QEMU kernel zImage for the active device
  --y1-kernel <path>     Override Y1 QEMU kernel zImage
  --y2-kernel <path>     Override Y2 QEMU kernel zImage
  --build-kernels        Build both Y1 and Y2 Nugget 6.18.56 QEMU kernels before launching
  --no-build-kernel      Do not auto-build missing QEMU kernel
  --rebuild-sd           Force rebuild of staged SD card image(s)
  --empty-sd             Boot with a blank SD card image (for testing FTU / recovery)
  --port <port>          Web UI port (default: 8765)
  --audio <driver>       QEMU audio backend: wav (browser audio), none, pa, alsa (default: wav)
  -h, --help             Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        y1|y2)
            DEVICE="$1"
            shift
            ;;
        --device|-d)
            DEVICE="${2:-}"
            shift 2
            ;;
        --player)
            PLAYER="${2:-}"
            shift 2
            ;;
        --sd)
            SD_ARG="${2:-}"
            shift 2
            ;;
        --y1-sd)
            Y1_SD_ARG="${2:-}"
            shift 2
            ;;
        --y2-sd)
            Y2_SD_ARG="${2:-}"
            shift 2
            ;;
        --initrd)
            INITRD_ARG="${2:-}"
            shift 2
            ;;
        --kernel)
            if [[ "$DEVICE" == "y2" ]]; then
                Y2_KERNEL_ARG="${2:-}"
            else
                Y1_KERNEL_ARG="${2:-}"
            fi
            shift 2
            ;;
        --y1-kernel)
            Y1_KERNEL_ARG="${2:-}"
            shift 2
            ;;
        --y2-kernel)
            Y2_KERNEL_ARG="${2:-}"
            shift 2
            ;;
        --build-kernels)
            BUILD_KERNELS=1
            shift
            ;;
        --no-build-kernel)
            AUTO_BUILD_KERNEL=0
            shift
            ;;
        --rebuild-sd)
            REBUILD_SD=1
            shift
            ;;
        --empty-sd)
            EMPTY_SD=1
            REBUILD_SD=1
            shift
            ;;
        --port)
            PORT="${2:-8765}"
            shift 2
            ;;
        --audio)
            AUDIO="${2:-none}"
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            usage
            exit 1
            ;;
    esac
done

if [[ "$DEVICE" != "y1" && "$DEVICE" != "y2" ]]; then
    echo "ERROR: Invalid device '$DEVICE' (expected y1 or y2)." >&2
    exit 1
fi

for cmd in qemu-system-arm python3; do
    if ! command -v "$cmd" >/dev/null 2>&1; then
        echo "ERROR: '$cmd' not found." >&2
        echo "Install in WSL with: sudo apt update && sudo apt install -y qemu-system-arm python3 e2fsprogs" >&2
        exit 1
    fi
done

MKFS_EXT4="$(command -v mkfs.ext4 || command -v /usr/sbin/mkfs.ext4 || true)"
if [[ -z "$MKFS_EXT4" ]]; then
    echo "ERROR: mkfs.ext4 not found. Install e2fsprogs: sudo apt install -y e2fsprogs" >&2
    exit 1
fi

mkdir -p "$EMU_DIR"

# 1. Build Nugget 6.18.56 QEMU kernel(s) if requested or missing for active device
if [[ "$BUILD_KERNELS" -eq 1 ]]; then
    echo "[*] Building Nugget 6.18.56 QEMU kernels for Y1 and Y2..."
    "$ROOT_DIR/kernels/build_kernel.sh" --device all --qemu
else
    active_k="$ROOT_DIR/kernels/out/${DEVICE}-qemu/zImage"
    [[ "$DEVICE" == "y1" && -n "$Y1_KERNEL_ARG" ]] && active_k="$Y1_KERNEL_ARG"
    [[ "$DEVICE" == "y2" && -n "$Y2_KERNEL_ARG" ]] && active_k="$Y2_KERNEL_ARG"
    if [[ ! -f "$active_k" ]]; then
        if [[ "$AUTO_BUILD_KERNEL" -eq 1 ]]; then
            echo "[*] Nugget ${DEVICE^^} QEMU kernel not found; building via kernels/build_kernel.sh --device $DEVICE --qemu..."
            "$ROOT_DIR/kernels/build_kernel.sh" --device "$DEVICE" --qemu
        else
            echo "WARNING: Kernel not found: $active_k"
            echo "Build it with: ./kernels/build_kernel.sh --device $DEVICE --qemu"
        fi
    fi
fi

# 2. Prepare clean gzip-compressed cpio initramfs (strip 512-byte MTK header if present)
RAW_INITRD="${INITRD_ARG:-$ROOT_DIR/ramdisk_nugget.img}"
if [[ ! -f "$RAW_INITRD" ]]; then
    echo "ERROR: Initramfs not found at $RAW_INITRD" >&2
    echo "Build the rootfs/initramfs first (e.g. ./build.sh --only-rootfs) or pass --initrd <path>." >&2
    exit 1
fi

CLEAN_INITRD="$EMU_DIR/initrd_nugget.cpio.gz"
python3 - "$RAW_INITRD" "$CLEAN_INITRD" <<'EOF_INITRD'
import gzip, struct, sys
from pathlib import Path

src, dst = Path(sys.argv[1]), Path(sys.argv[2])
data = src.read_bytes()
# Strip 512-byte MediaTek ramdisk header (magic 0x58881688) if present
if len(data) > 512 and struct.unpack_from("<I", data, 0)[0] == 0x58881688:
    data = data[512:]
# If uncompressed newc cpio, gzip it for QEMU -initrd
if data[:6] in (b"070701", b"070702"):
    data = gzip.compress(data, compresslevel=6)
dst.write_bytes(data)
EOF_INITRD

# 3. Prepare SD card ext4 image(s) without requiring root/mount
build_sd_image() {
    local dev="$1"
    local src_override="$2"
    local out_img="$EMU_DIR/${dev}_sdcard.img"
    local stage_dir="$EMU_DIR/stage_${dev}"

    if [[ -n "$src_override" && -f "$src_override" ]]; then
        echo "$src_override"
        return 0
    fi

    if [[ "$REBUILD_SD" -eq 0 && -f "$out_img" && -z "$PLAYER" && -z "$src_override" ]]; then
        echo "$out_img"
        return 0
    fi

    rm -rf "$stage_dir"
    mkdir -p "$stage_dir"

    if [[ "$EMPTY_SD" -eq 0 ]]; then
        if [[ -n "$src_override" && -d "$src_override" ]]; then
            cp -a "$src_override/." "$stage_dir/"
        else
            local zip_cand=""
            if [[ "$dev" == "y2" ]]; then
                for z in "$ROOT_DIR/dist/y2/allsdcard_y2.zip" "$ROOT_DIR/dist/allsdcard_y2.zip" "$ROOT_DIR/dist/allsdcard.zip"; do
                    [[ -f "$z" ]] && { zip_cand="$z"; break; }
                done
            else
                for z in "$ROOT_DIR/dist/allsdcard.zip" "$ROOT_DIR/dist/y1/allsdcard.zip"; do
                    [[ -f "$z" ]] && { zip_cand="$z"; break; }
                done
            fi

            if [[ -n "$zip_cand" ]] && command -v unzip >/dev/null 2>&1; then
                echo "[*] Staging ${dev^^} SD card from $(basename "$zip_cand")..." >&2
                unzip -q -o "$zip_cand" -d "$stage_dir"
            elif [[ -d "$ROOT_DIR/dist/rockbox_sdcard" ]]; then
                echo "[*] Staging ${dev^^} SD card from dist/rockbox_sdcard..." >&2
                cp -a "$ROOT_DIR/dist/rockbox_sdcard/." "$stage_dir/"
            fi
        fi

        if [[ -n "$PLAYER" ]]; then
            mkdir -p "$stage_dir/.system"
            echo "$PLAYER" > "$stage_dir/.system/default_player"
        fi
    fi

    # QEMU sd-card requires image size to be a power of 2 (256M, 512M, 1024M, 2048M, ...)
    local used_mb
    used_mb="$(du -sm "$stage_dir" | awk '{print $1}')"
    local need_mb=$(( used_mb + 128 ))
    local img_mb=256
    while [[ "$img_mb" -lt "$need_mb" ]]; do
        img_mb=$(( img_mb * 2 ))
    done

    echo "[*] Packing ${dev^^} SD card image (${img_mb} MiB ext4) -> $out_img" >&2
    rm -f "$out_img"
    truncate -s "${img_mb}M" "$out_img"
    "$MKFS_EXT4" -F -q -L "NUGGET_${dev^^}" -d "$stage_dir" "$out_img" >/dev/null
    echo "$out_img"
}

if [[ -n "$SD_ARG" ]]; then
    if [[ "$DEVICE" == "y2" ]]; then
        Y2_SD_ARG="$SD_ARG"
    else
        Y1_SD_ARG="$SD_ARG"
    fi
fi

Y1_SD_IMG="$(build_sd_image y1 "$Y1_SD_ARG")"
if [[ -n "$Y2_SD_ARG" || -f "$ROOT_DIR/dist/y2/allsdcard_y2.zip" || -f "$ROOT_DIR/dist/allsdcard_y2.zip" ]]; then
    Y2_SD_IMG="$(build_sd_image y2 "$Y2_SD_ARG")"
else
    Y2_SD_IMG="$Y1_SD_IMG"
fi

echo "=========================================================="
echo " Nugget OS Full-System QEMU Emulator"
echo " Initial Device : ${DEVICE^^} (switchable live between Y1 & Y2)"
echo " Web UI         : http://127.0.0.1:${PORT}"
echo " Press Ctrl+C to stop."
echo "=========================================================="

CMD=(
    python3 "$SCRIPT_DIR/viewer.py"
    --root-dir "$ROOT_DIR"
    --emu-dir "$EMU_DIR"
    --device "$DEVICE"
    --initrd "$CLEAN_INITRD"
    --y1-sd "$Y1_SD_IMG"
    --y2-sd "$Y2_SD_IMG"
    --port "$PORT"
    --vnc-display "$VNC_DISPLAY"
    --audio "$AUDIO"
)
[[ -n "$Y1_KERNEL_ARG" ]] && CMD+=(--y1-kernel "$Y1_KERNEL_ARG")
[[ -n "$Y2_KERNEL_ARG" ]] && CMD+=(--y2-kernel "$Y2_KERNEL_ARG")

exec "${CMD[@]}"
