#!/usr/bin/env bash
# =============================================================================
# Nugget Kernel Builder (Linux 6.18.56 — Innioasis Y1 & Y2)
#
# Builds the custom Nugget Linux kernel tuned for stability and battery life:
#   - Y1 (MT6572 + MT6323 + MT6627): kernels/y1/ (derived from Y1Linux)
#   - Y2 (MT6582 + MT6323 + MT6627 + CS43131): kernels/y2/ (derived from Y2Linux)
#
# Usage:
#   ./kernels/build_kernel.sh --device y1 [--initramfs <cpio.gz>] [--out <dir>]
#   ./kernels/build_kernel.sh --device y2 [--initramfs <cpio.gz>] [--out <dir>]
#   ./kernels/build_kernel.sh --device all
#
# Options:
#   --device <y1|y2|all>  Target device (default: y1)
#   --qemu                Build QEMU -M virt compatible Nugget kernel (kernels/out/<dev>-qemu)
#   --initramfs <path>    Embed external initramfs cpio/cpio.gz into kernel
#   --out <dir>           Output directory (default: kernels/out/<dev>)
#   --git                 Clone upstream Linux v6.18.56 via git instead of tarball
#   --clean               Wipe cached build directory for target device
#   -j, --jobs <N>        Parallel make jobs (default: nproc)
# =============================================================================

set -Eeuo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

LINUX_VER="6.18.56"
LINUX_TARBALL_URL="https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-${LINUX_VER}.tar.xz"
LINUX_TARBALL_SHA256="4633bbda2ab95eaf2a7af4041236451d6759c72e6946265531af4b3aacefbf89"
LINUX_GIT_URL="https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git"

CACHE_DIR="${NUGGET_KERNEL_CACHE:-$HOME/.cache/nugget-kernels}"
CROSS_COMPILE="${CROSS_COMPILE:-arm-linux-gnueabihf-}"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"

DEVICE="y1"
EXT_INITRAMFS=""
OUT_DIR=""
USE_GIT=0
CLEAN=0
NUGGET_TRIM=0
QEMU_MODE=0

usage() {
    sed -n '2,22p' "$0" | sed 's/^# \{0,1\}//'
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --device|-d)
            DEVICE="${2:-}"
            shift 2
            ;;
        --initramfs)
            EXT_INITRAMFS="${2:-}"
            shift 2
            ;;
        --out|-o)
            OUT_DIR="${2:-}"
            shift 2
            ;;
        --git)
            USE_GIT=1
            shift
            ;;
        --clean)
            CLEAN=1
            shift
            ;;
        --nugget-trim)
            NUGGET_TRIM=1
            shift
            ;;
        --qemu)
            QEMU_MODE=1
            shift
            ;;
        -j|--jobs)
            JOBS="${2:-4}"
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

fetch_upstream_linux() {
    local target_src="$1"
    mkdir -p "$CACHE_DIR"

    if [[ -d "$target_src" ]]; then
        return 0
    fi

    if [[ "$USE_GIT" -eq 1 ]]; then
        echo "[*] Cloning upstream Linux v${LINUX_VER}..."
        git clone --depth 1 --branch "v${LINUX_VER}" "$LINUX_GIT_URL" "$target_src"
        return 0
    fi

    local tarball="$CACHE_DIR/linux-${LINUX_VER}.tar.xz"
    if [[ ! -f "$tarball" ]]; then
        echo "[*] Downloading Linux ${LINUX_VER} tarball..."
        curl -fL --progress-bar -o "${tarball}.part" "$LINUX_TARBALL_URL"
        mv "${tarball}.part" "$tarball"
    fi

    if command -v sha256sum >/dev/null 2>&1; then
        echo "${LINUX_TARBALL_SHA256}  ${tarball}" | sha256sum -c - >/dev/null
    fi

    echo "[*] Extracting Linux ${LINUX_VER} into ${target_src}..."
    mkdir -p "$target_src"
    tar -xf "$tarball" -C "$target_src" --strip-components=1
}

extract_initramfs_cpio() {
    local src="$1"
    local dst="$2"
    python3 - "$src" "$dst" <<'EOF_RD'
import gzip, struct, sys
src, dst = sys.argv[1], sys.argv[2]
data = open(src, 'rb').read()
# Strip MTK 512-byte header if present
if len(data) > 512 and struct.unpack_from('<I', data, 0)[0] == 0x58881688:
    data = data[512:]
if data[:2] == b'\x1f\x8b':
    data = gzip.decompress(data)
assert data[:6] in (b'070701', b'070702'), f"Not a valid newc cpio (magic={data[:6]!r})"
open(dst, 'wb').write(data)
print(f"[+] Extracted cpio initramfs ({len(data)} bytes) -> {dst}")
EOF_RD
}

build_y1_kernel() {
    local kdir="$SCRIPT_DIR/y1"
    local src_dir="$CACHE_DIR/src-y1-${LINUX_VER}"
    if [[ "$QEMU_MODE" -eq 1 ]]; then
        local qsrc="$CACHE_DIR/src-qemu-${LINUX_VER}"
        local bld_dir="$CACHE_DIR/build-y1-qemu-${LINUX_VER}"
        local out_dir="${OUT_DIR:-$SCRIPT_DIR/out/y1-qemu}"
        mkdir -p "$out_dir" "$bld_dir"
        if [[ "$CLEAN" -eq 1 ]]; then
            rm -rf "$bld_dir"
            mkdir -p "$bld_dir"
        fi
        fetch_upstream_linux "$qsrc"
        local cfg_frag="$bld_dir/nugget-y1-qemu.allconfig"
        cp -f "$kdir/config/nugget-y1.config" "$cfg_frag"
        cat "$SCRIPT_DIR/common/nugget-qemu.config" >> "$cfg_frag"
        echo "[*] Configuring & compiling Nugget Y1 QEMU Kernel (${LINUX_VER})..."
        make -C "$qsrc" O="$bld_dir" ARCH=arm CROSS_COMPILE="$CROSS_COMPILE" \
            KCONFIG_ALLCONFIG="$cfg_frag" allnoconfig
        make -C "$qsrc" O="$bld_dir" ARCH=arm CROSS_COMPILE="$CROSS_COMPILE" \
            -j"$JOBS" zImage
        cp -f "$bld_dir/arch/arm/boot/zImage" "$out_dir/zImage"
        echo "[+] Built Nugget Y1 QEMU kernel: $out_dir/zImage"
        return 0
    fi
    local bld_dir="$CACHE_DIR/build-y1-${LINUX_VER}"
    local out_dir="${OUT_DIR:-$SCRIPT_DIR/out/y1}"
    local stamp="$src_dir/.nugget_y1_patched"

    mkdir -p "$out_dir" "$bld_dir"
    if [[ "$CLEAN" -eq 1 ]]; then
        rm -rf "$bld_dir"
        mkdir -p "$bld_dir"
    fi

    fetch_upstream_linux "$src_dir"

    local patch_hash
    patch_hash="$(cat "$kdir"/patches/*.patch 2>/dev/null | sha256sum | awk '{print $1}')"
    if [[ ! -f "$stamp" ]] || [[ "$(cat "$stamp" 2>/dev/null)" != "$patch_hash" ]]; then
        if [[ -d "$src_dir" ]]; then
            echo "[*] Preparing clean Linux ${LINUX_VER} tree for patching..."
            rm -rf "$src_dir"
            fetch_upstream_linux "$src_dir"
        fi
        echo "[*] Applying Nugget Y1 kernel patches..."
        for p in "$kdir"/patches/*.patch; do
            echo "    - $(basename "$p")"
            patch -d "$src_dir" -p1 < "$p"
        done
        echo "$patch_hash" > "$stamp"
    fi

    echo "[*] Syncing Nugget Y1 platform drivers & DTS..."
    rm -rf "$src_dir/drivers/y1"
    cp -a "$kdir/platform" "$src_dir/drivers/y1"

    if ! grep -q 'drivers/y1/Kconfig' "$src_dir/drivers/Kconfig"; then
        sed -i '$i source "drivers/y1/Kconfig"' "$src_dir/drivers/Kconfig"
    fi
    if ! grep -q 'y1/' "$src_dir/drivers/Makefile"; then
        echo 'obj-$(CONFIG_Y1_PLATFORM) += y1/' >> "$src_dir/drivers/Makefile"
    fi

    cp -f "$kdir/platform/y1_clocks.h" "$src_dir/arch/arm/boot/dts/mediatek/y1_clocks.h"
    cp -f "$kdir/dts/innioasis-y1.dts" "$src_dir/arch/arm/boot/dts/mediatek/innioasis-y1.dts"
    if ! grep -q "innioasis-y1.dtb" "$src_dir/arch/arm/boot/dts/mediatek/Makefile"; then
        sed -i 's/mt6572-lenovo-a369i.dtb/mt6572-lenovo-a369i.dtb \\\n\tinnioasis-y1.dtb/' \
            "$src_dir/arch/arm/boot/dts/mediatek/Makefile"
    fi

    local cfg_frag="$bld_dir/nugget-y1.allconfig"
    cp -f "$kdir/config/nugget-y1.config" "$cfg_frag"
    if [[ "$NUGGET_TRIM" -eq 1 ]]; then
        echo "[*] Applying Nugget Y1 battery trim profile (strip DRM/Lima, unused gadgets/FS, disable mmc0 eMMC)..."
        if [[ -f "$SCRIPT_DIR/common/nugget-battery.config" ]]; then
            cat "$SCRIPT_DIR/common/nugget-battery.config" >> "$cfg_frag"
        fi
        {
            echo "CONFIG_DRM=n"
            echo "CONFIG_CPU_FREQ_DEFAULT_GOV_ONDEMAND=n"
            echo "CONFIG_CPU_FREQ_DEFAULT_GOV_CONSERVATIVE=y"
        } >> "$cfg_frag"
        # Disable internal eMMC (mmc0) & Mali GPU node in staged DTS only (base DTS stays untouched)
        cat >> "$src_dir/arch/arm/boot/dts/mediatek/innioasis-y1.dts" <<'EOF_Y1TRIM'

&mmc0 {
	status = "disabled";
};

&gpu {
	status = "disabled";
};
EOF_Y1TRIM
    fi
    if [[ -n "$EXT_INITRAMFS" ]]; then
        local cpio_path="$bld_dir/initramfs.cpio"
        extract_initramfs_cpio "$EXT_INITRAMFS" "$cpio_path"
        echo "CONFIG_INITRAMFS_SOURCE=\"${cpio_path}\"" >> "$cfg_frag"
    fi

    echo "[*] Configuring & compiling Nugget Y1 Kernel (${LINUX_VER})..."
    make -C "$src_dir" O="$bld_dir" ARCH=arm CROSS_COMPILE="$CROSS_COMPILE" \
        KCONFIG_ALLCONFIG="$cfg_frag" allnoconfig
    make -C "$src_dir" O="$bld_dir" ARCH=arm CROSS_COMPILE="$CROSS_COMPILE" \
        -j"$JOBS" zImage mediatek/innioasis-y1.dtb

    local zimage="$bld_dir/arch/arm/boot/zImage"
    local dtb="$bld_dir/arch/arm/boot/dts/mediatek/innioasis-y1.dtb"
    local zimage_dtb="$out_dir/zImage-dtb"
    cp -f "$zimage" "$out_dir/zImage"
    cp -f "$dtb" "$out_dir/innioasis-y1.dtb"
    cat "$zimage" "$dtb" > "$zimage_dtb"

    if [[ -f "$REPO_ROOT/tools/mkbootimg_mtk.py" ]]; then
        # When EXT_INITRAMFS is set, it is already embedded into zImage via
        # CONFIG_INITRAMFS_SOURCE; always pack a tiny dummy ramdisk in boot.img
        # so the initramfs is never stored twice (saves ~2 MiB on Y1's 6 MiB bootimg).
        local rd_arg="$bld_dir/dummy_rd.cpio.gz"
        printf '' | gzip -9 > "$rd_arg"
        python3 "$REPO_ROOT/tools/mkbootimg_mtk.py" pack \
            -k "$zimage_dtb" \
            -r "$rd_arg" \
            -o "$out_dir/boot_nugget_y1.img"
        echo "[+] Built Nugget Y1 boot image: $out_dir/boot_nugget_y1.img"
    fi
}

build_y2_kernel() {
    local kdir="$SCRIPT_DIR/y2"
    local src_dir="$CACHE_DIR/src-y2-${LINUX_VER}"
    if [[ "$QEMU_MODE" -eq 1 ]]; then
        local qsrc="$CACHE_DIR/src-qemu-${LINUX_VER}"
        local bld_dir="$CACHE_DIR/build-y2-qemu-${LINUX_VER}"
        local out_dir="${OUT_DIR:-$SCRIPT_DIR/out/y2-qemu}"
        mkdir -p "$out_dir" "$bld_dir"
        if [[ "$CLEAN" -eq 1 ]]; then
            rm -rf "$bld_dir"
            mkdir -p "$bld_dir"
        fi
        fetch_upstream_linux "$qsrc"
        local cfg_frag="$bld_dir/nugget-y2-qemu.allconfig"
        cp -f "$kdir/config/nugget-y2.config" "$cfg_frag"
        cat "$SCRIPT_DIR/common/nugget-qemu.config" >> "$cfg_frag"
        echo "[*] Configuring & compiling Nugget Y2 QEMU Kernel (${LINUX_VER})..."
        make -C "$qsrc" O="$bld_dir" ARCH=arm CROSS_COMPILE="$CROSS_COMPILE" \
            KCONFIG_ALLCONFIG="$cfg_frag" allnoconfig
        make -C "$qsrc" O="$bld_dir" ARCH=arm CROSS_COMPILE="$CROSS_COMPILE" \
            -j"$JOBS" zImage
        cp -f "$bld_dir/arch/arm/boot/zImage" "$out_dir/zImage"
        echo "[+] Built Nugget Y2 QEMU kernel: $out_dir/zImage"
        return 0
    fi
    local bld_dir="$CACHE_DIR/build-y2-${LINUX_VER}"
    local out_dir="${OUT_DIR:-$SCRIPT_DIR/out/y2}"
    local stamp="$src_dir/.nugget_y2_patched"

    mkdir -p "$out_dir" "$bld_dir"
    if [[ "$CLEAN" -eq 1 ]]; then
        rm -rf "$bld_dir"
        mkdir -p "$bld_dir"
    fi

    fetch_upstream_linux "$src_dir"

    local patch_hash
    patch_hash="$(cat "$kdir"/patches/*.patch "$kdir/patches/manifest.json" 2>/dev/null | sha256sum | awk '{print $1}')"
    if [[ ! -f "$stamp" ]] || [[ "$(cat "$stamp" 2>/dev/null)" != "$patch_hash" ]]; then
        if [[ -d "$src_dir" ]]; then
            echo "[*] Preparing clean Linux ${LINUX_VER} tree for Y2 patching..."
            rm -rf "$src_dir"
            fetch_upstream_linux "$src_dir"
        fi
        echo "[*] Applying Nugget Y2 kernel patches from manifest..."
        python3 - "$kdir/patches/manifest.json" "$kdir/patches" "$src_dir" <<'EOF_Y2PATCH'
import json, subprocess, sys
from pathlib import Path

manifest = json.loads(Path(sys.argv[1]).read_text())
pdir = Path(sys.argv[2])
sdir = Path(sys.argv[3])

for spec in manifest["overlays"]:
    target = sdir / spec["path"]
    patch_file = pdir / spec["patch"]
    print(f"    - {spec['patch']} -> {spec['path']}")
    subprocess.run(
        ["patch", "--batch", "--fuzz=0", str(target)],
        input=patch_file.read_bytes(),
        check=True,
    )
EOF_Y2PATCH
        for p in "$SCRIPT_DIR"/common/patches/*.patch; do
            if [[ -f "$p" ]]; then
                echo "    - common/$(basename "$p")"
                patch -d "$src_dir" -p1 -N < "$p" || true
            fi
        done
        echo "$patch_hash" > "$stamp"
    fi

    echo "[*] Syncing Nugget Y2 platform, audio, gpio & usb drivers..."
    rm -rf "$src_dir/drivers/y2" "$src_dir/sound/soc/mediatek/mt6582"
    cp -a "$kdir/platform" "$src_dir/drivers/y2"
    cp -a "$kdir/audio" "$src_dir/sound/soc/mediatek/mt6582"
    if [[ -d "$kdir/usb" ]]; then
        mkdir -p "$src_dir/drivers/y2/usb"
        cp -a "$kdir/usb/." "$src_dir/drivers/y2/usb/"
    fi
    if [[ -d "$kdir/gpio" ]]; then
        mkdir -p "$src_dir/drivers/y2/gpio"
        cp -a "$kdir/gpio/." "$src_dir/drivers/y2/gpio/"
    fi
    if [[ -d "$kdir/diagnostic" ]]; then
        mkdir -p "$src_dir/drivers/y2/diagnostic"
        cp -a "$kdir/diagnostic/." "$src_dir/drivers/y2/diagnostic/"
    fi

    local cfg_frag="$bld_dir/nugget-y2.allconfig"
    cp -f "$kdir/config/nugget-y2.config" "$cfg_frag"
    if [[ "$NUGGET_TRIM" -eq 1 ]]; then
        echo "[*] Applying Nugget Y2 battery trim profile (strip Lima GPU, unused gadgets/FS)..."
        if [[ -f "$SCRIPT_DIR/common/nugget-battery.config" ]]; then
            cat "$SCRIPT_DIR/common/nugget-battery.config" >> "$cfg_frag"
        fi
    fi
    echo "[*] Configuring & compiling Nugget Y2 Kernel (${LINUX_VER})..."
    make -C "$src_dir" O="$bld_dir" ARCH=arm CROSS_COMPILE="$CROSS_COMPILE" \
        KCONFIG_ALLCONFIG="$cfg_frag" allnoconfig
    make -C "$src_dir" O="$bld_dir" ARCH=arm CROSS_COMPILE="$CROSS_COMPILE" \
        KCFLAGS="-I$src_dir/drivers" \
        -j"$JOBS" zImage modules scripts_dtc

    local mod_path="$bld_dir/drivers/gpu/drm/mediatek/mediatek-drm.ko"
    if [[ ! -f "$mod_path" ]]; then
        echo "[!] Y2 display module was not built: $mod_path" >&2
        exit 1
    fi

    echo "[*] Preparing Y2 initramfs with display module and DTB initrd size..."
    local y2_ramdisk="$bld_dir/initramfs-y2.img"
    local initrd_hdr="$bld_dir/initrd-size.h"
    python3 - "$EXT_INITRAMFS" "$mod_path" "$y2_ramdisk" "$initrd_hdr" <<'EOF_Y2INITRD'
import gzip, io, struct, sys
from pathlib import Path

src, module_path, img_out, header_out = sys.argv[1:5]
MTK_MAGIC = 0x58881688
INITRD_START = 0x84000000

def align4(n):
    return (n + 3) & ~3

def parse_cpio(data):
    entries = []
    i = 0
    while i + 110 <= len(data):
        hdr = data[i:i + 110]
        if hdr[:6] not in (b"070701", b"070702"):
            raise SystemExit(f"bad cpio header at offset {i}")
        fields = [int(hdr[6 + j * 8:14 + j * 8], 16) for j in range(13)]
        mode, filesize, namesize = fields[1], fields[6], fields[11]
        name_start = i + 110
        name = data[name_start:name_start + namesize - 1].decode("utf-8")
        data_start = align4(name_start + namesize)
        content = data[data_start:data_start + filesize]
        i = align4(data_start + filesize)
        if name == "TRAILER!!!":
            break
        entries.append((name, mode, content))
    return entries

def make_entry(name, mode, content, ino):
    name_b = name.encode("utf-8") + b"\0"
    values = (ino, mode, 0, 0, 1, 0, len(content), 0, 0, 0, 0, len(name_b), 0)
    hdr = b"070701" + b"".join(f"{v:08x}".encode("ascii") for v in values)
    out = hdr + name_b
    out += b"\0" * (-len(out) % 4)
    out += content
    out += b"\0" * (-len(out) % 4)
    return out

if src:
    data = Path(src).read_bytes()
    if len(data) >= 512 and struct.unpack_from("<I", data, 0)[0] == MTK_MAGIC:
        data = data[512:]
    if data[:2] == b"\x1f\x8b":
        data = gzip.decompress(data)
    if data[:6] not in (b"070701", b"070702"):
        raise SystemExit("initramfs is neither gzip nor newc cpio")
    entries = parse_cpio(data)
else:
    entries = [(".", 0o040755, b""), ("lib", 0o040755, b""), ("lib/modules", 0o040755, b"")]

names = {e[0] for e in entries}
missing_dirs = []
for d in ("lib", "lib/modules"):
    if d not in names:
        missing_dirs.append((d, 0o040755, b""))
if missing_dirs:
    if entries and entries[0][0] == ".":
        entries = entries[:1] + missing_dirs + entries[1:]
    else:
        entries = missing_dirs + entries
entries = [e for e in entries if e[0] != "lib/modules/mediatek-drm.ko"]
module = Path(module_path).read_bytes()
entries.append(("lib/modules/mediatek-drm.ko", 0o100644, module))

raw = bytearray()
for ino, (name, mode, content) in enumerate(entries, 1):
    raw += make_entry(name, mode, content, ino)
raw += make_entry("TRAILER!!!", 0, b"", len(entries) + 1)
raw += b"\0" * (-len(raw) % 512)

buf = io.BytesIO()
with gzip.GzipFile(fileobj=buf, mode="wb", compresslevel=9, mtime=0) as gz:
    gz.write(raw)
packed = buf.getvalue()
mtk_header = struct.pack("<II32s", MTK_MAGIC, len(packed), b"ROOTFS".ljust(32, b"\0")) + b"\xff" * 472
Path(img_out).write_bytes(mtk_header + packed)
Path(header_out).write_text(f"#define Y2_INITRD_END 0x{INITRD_START + len(packed):08x}\n")
print(f"[+] Y2 initramfs: {len(raw)} bytes cpio, {len(packed)} bytes gzip, module {len(module)} bytes")
EOF_Y2INITRD

    echo "[*] Compiling Nugget Y2 Device Tree..."
    local dts_in="$kdir/dts/innioasis-y2-production.dts"
    local dts_staged="$bld_dir/innioasis-y2.staged.dts"
    local dts_pp="$bld_dir/innioasis-y2.preprocessed.dts"
    local dtb="$out_dir/innioasis-y2.dtb"
    cp -f "$dts_in" "$dts_staged"
    if [[ "$NUGGET_TRIM" -eq 1 ]]; then
        cat >> "$dts_staged" <<'EOF_Y2TRIM'

&gpu {
	status = "disabled";
};
EOF_Y2TRIM
    fi
    "${CROSS_COMPILE}gcc" -E -nostdinc -undef -D__DTS__ -x assembler-with-cpp \
        -I "$src_dir/include" -I "$kdir/dts" -I "$src_dir/drivers" -I "$bld_dir" \
        "$dts_staged" -o "$dts_pp"
    "$bld_dir/scripts/dtc/dtc" -I dts -O dtb -o "$dtb" "$dts_pp"

    local zimage="$bld_dir/arch/arm/boot/zImage"
    local zimage_dtb="$out_dir/zImage-dtb"
    cp -f "$zimage" "$out_dir/zImage"
    cat "$zimage" "$dtb" > "$zimage_dtb"

    if [[ -f "$REPO_ROOT/tools/mkbootimg_mtk.py" ]]; then
        python3 "$REPO_ROOT/tools/mkbootimg_mtk.py" pack \
            -k "$zimage_dtb" \
            -r "$y2_ramdisk" \
            -o "$out_dir/boot_nugget_y2.img"
        echo "[+] Built Nugget Y2 boot image: $out_dir/boot_nugget_y2.img"
    fi
}

case "$DEVICE" in
    y1)
        build_y1_kernel
        ;;
    y2)
        build_y2_kernel
        ;;
    all)
        OUT_DIR=""
        build_y1_kernel
        build_y2_kernel
        ;;
    *)
        echo "Unsupported device: $DEVICE (expected y1, y2, or all)" >&2
        exit 1
        ;;
esac
