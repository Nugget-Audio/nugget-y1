#!/usr/bin/env bash
# make_dist.sh - Package Innioasis Y1 GitHub Release Distribution
# Assembles boot_nugget.img, rockbox_sdcard.zip, liby1-sdk.zip, and sha256sums.txt.

set -Eeuo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DIST_DIR="$SCRIPT_DIR/dist"

echo "=========================================================="
echo " Preparing Innioasis Y1 GitHub Release Distribution"
echo "=========================================================="

# 1. Clean and recreate dist directory
rm -rf "$DIST_DIR"
mkdir -p "$DIST_DIR"

# 2. Verify or build primary distribution artifacts
if [[ "${BUILD_BOOTIMG:-1}" -eq 1 && ! -s "$SCRIPT_DIR/boot_nugget.img" ]]; then
    echo "[!] Error: Missing flashable boot image: $SCRIPT_DIR/boot_nugget.img"
    exit 1
fi

# 3. Stage boot_nugget.img and SD card archives
echo "[*] Copying core release artifacts to dist/..."
if [[ "${BUILD_BOOTIMG:-1}" -eq 1 && -f "$SCRIPT_DIR/boot_nugget.img" ]]; then
    cp "$SCRIPT_DIR/boot_nugget.img" "$DIST_DIR/"
fi
if [[ "${DIST_INCLUDE_LOGO:-1}" -eq 1 && -f "$SCRIPT_DIR/logo.bin" ]]; then
    cp "$SCRIPT_DIR/logo.bin" "$DIST_DIR/"
fi
if [[ "${PACKAGE_SDCARD:-1}" -eq 1 ]]; then
    for pkg in allsdcard.zip nugget_system.zip meui_pkg.zip rockbox_pkg.zip; do
        if [[ -f "$SCRIPT_DIR/$pkg" ]]; then
            cp "$SCRIPT_DIR/$pkg" "$DIST_DIR/"
        fi
    done
fi

# 3b. Build Nugget Modules (nugget-modd + built-in Lua modules) and ensure they are in SD card zips
if [[ "${BUILD_MODULES:-1}" -eq 1 && -f "$SCRIPT_DIR/modules/Makefile" ]]; then
    echo "[*] Building Nugget Modules (nugget-modd & built-ins)..."
    MOD_STAGE="$(mktemp -d "$DIST_DIR/.mod-stage.XXXXXX")"
    make -C "$SCRIPT_DIR/modules" -j"${JOBS:-$(nproc)}" STAGE_DIR="$MOD_STAGE" stage
    if [[ "${PACKAGE_SDCARD:-1}" -eq 1 ]]; then
        for sd_zip in "$DIST_DIR/allsdcard.zip" "$DIST_DIR/nugget_system.zip"; do
            if [[ -f "$sd_zip" ]]; then
                (
                    cd "$MOD_STAGE"
                    zip -u -q -r "$sd_zip" .system/nugget-modd .modules
                )
            fi
        done
    fi
    rm -rf "$MOD_STAGE"
fi

# 3c. Build & package Pear (pear_pkg.zip) and MyLunch (mylunch_pkg.zip) if present
PEAR_DIR="${PEAR_DIR:-$SCRIPT_DIR/../../!Pear}"
if [[ "${BUILD_PEAR:-1}" -eq 1 && -f "$PEAR_DIR/build.sh" ]]; then
    echo "[*] Building & packaging Pear (pear_pkg.zip)..."
    bash "$PEAR_DIR/build.sh"
    if [[ -f "$PEAR_DIR/build/pear" ]]; then
        PEAR_STAGE="$(mktemp -d "$DIST_DIR/.pear-stage.XXXXXX")"
        mkdir -p "$PEAR_STAGE/.pear"
        cp -f "$PEAR_DIR/build/pear" "$PEAR_STAGE/.pear/pear"
        chmod +x "$PEAR_STAGE/.pear/pear"
        [[ -d "$PEAR_DIR/assets" ]] && cp -a "$PEAR_DIR/assets/." "$PEAR_STAGE/.pear/"
        (
            cd "$PEAR_STAGE"
            zip -q -r "$DIST_DIR/pear_pkg.zip" .pear
        )
        rm -rf "$PEAR_STAGE"
        echo "[+] Packaged $DIST_DIR/pear_pkg.zip"
    fi
fi

MYLUNCH_DIR="${MYLUNCH_DIR:-$SCRIPT_DIR/../../!mylunchport}"
if [[ "${BUILD_MYLUNCH:-1}" -eq 1 && -f "$MYLUNCH_DIR/build.sh" ]]; then
    echo "[*] Building & packaging MyLunch (mylunch_pkg.zip)..."
    bash "$MYLUNCH_DIR/build.sh"
    if [[ -f "$MYLUNCH_DIR/build/mylunch" ]]; then
        ML_STAGE="$(mktemp -d "$DIST_DIR/.mylunch-stage.XXXXXX")"
        mkdir -p "$ML_STAGE/.mylunch"
        cp -f "$MYLUNCH_DIR/build/mylunch" "$ML_STAGE/.mylunch/mylunch"
        chmod +x "$ML_STAGE/.mylunch/mylunch"
        [[ -d "$MYLUNCH_DIR/assets" ]] && cp -a "$MYLUNCH_DIR/assets/." "$ML_STAGE/.mylunch/"
        [[ -d "$MYLUNCH_DIR/InnioasisTheme" ]] && cp -a "$MYLUNCH_DIR/InnioasisTheme" "$ML_STAGE/.mylunch/"
        (
            cd "$ML_STAGE"
            zip -q -r "$DIST_DIR/mylunch_pkg.zip" .mylunch
        )
        rm -rf "$ML_STAGE"
        echo "[+] Packaged $DIST_DIR/mylunch_pkg.zip"
    fi
fi

VPOD_DIR="${VPOD_DIR:-$SCRIPT_DIR/../../y2linux-vpod}"
if [[ "${BUILD_VPOD:-1}" -eq 1 && -f "$VPOD_DIR/tools/package-nugget-y1.sh" ]]; then
    echo "[*] Building & packaging vPod (vpod_pkg.zip)..."
    sh "$VPOD_DIR/tools/package-nugget-y1.sh" --nugget-dir "$SCRIPT_DIR" --copy-to-nugget
fi

# 4. Package standalone InniLib (+ liby1 compat) SDK archive
if [[ "${DIST_INCLUDE_SDK:-1}" -eq 1 ]]; then
    echo "[*] Assembling innilib-sdk.zip (and liby1-sdk.zip compat) for developers..."
    SDK_STAGE="$(mktemp -d "$DIST_DIR/.sdk-stage.XXXXXX")"
    mkdir -p "$SDK_STAGE/innilib/include" "$SDK_STAGE/innilib/lib" "$SDK_STAGE/innilib/examples"

    cp "$SCRIPT_DIR/innilib/include/innilib.h" "$SDK_STAGE/innilib/include/"
    cp "$SCRIPT_DIR/innilib/include/liby1.h" "$SDK_STAGE/innilib/include/"
    cp "$SCRIPT_DIR/docs/INNILIB_GUIDE.md" "$SDK_STAGE/innilib/README.md" 2>/dev/null || true
    cp "$SCRIPT_DIR/docs/kr/INNILIB_GUIDE.md" "$SDK_STAGE/innilib/krREADME.md" 2>/dev/null || true
    cp "$SCRIPT_DIR/innilib/Makefile" "$SDK_STAGE/innilib/"
    cp "$SCRIPT_DIR/innilib/examples/hello_inni.c" "$SDK_STAGE/innilib/examples/" 2>/dev/null || true

    if [[ -f "$SCRIPT_DIR/innilib/build/libinni.a" ]]; then
        cp "$SCRIPT_DIR/innilib/build/libinni.a" "$SDK_STAGE/innilib/lib/libinni.a"
        cp "$SCRIPT_DIR/innilib/build/libinni.a" "$SDK_STAGE/innilib/lib/liby1.a"
    fi
    if [[ -f "$SCRIPT_DIR/innilib/build/libinni.so" ]]; then
        cp "$SCRIPT_DIR/innilib/build/libinni.so" "$SDK_STAGE/innilib/lib/libinni.so"
        cp "$SCRIPT_DIR/innilib/build/libinni.so" "$SDK_STAGE/innilib/lib/liby1.so"
    fi

    (
        cd "$SDK_STAGE"
        zip -q -r "$DIST_DIR/innilib-sdk.zip" innilib
        cp -f "$DIST_DIR/innilib-sdk.zip" "$DIST_DIR/liby1-sdk.zip"
    )
    rm -rf "$SDK_STAGE"
fi

if [[ "${BUILD_DIST_IUCE:-0}" -eq 1 ]]; then
    _DEV="${DEVICE:-y1}"
    _SCATTER_NAME="MT6572_Android_scatter.txt"
    if [[ -f "$SCRIPT_DIR/devices/${_DEV}/device.conf" ]]; then
        # shellcheck disable=SC1090
        source "$SCRIPT_DIR/devices/${_DEV}/device.conf"
        _SCATTER_NAME="${SCATTER_FILE:-$_SCATTER_NAME}"
    fi
    SCATTER_FILE="$SCRIPT_DIR/stock_rom/${_SCATTER_NAME}"
    if [[ ! -s "$SCATTER_FILE" && -s "$SCRIPT_DIR/devices/${_DEV}/${_SCATTER_NAME}" ]]; then
        SCATTER_FILE="$SCRIPT_DIR/devices/${_DEV}/${_SCATTER_NAME}"
    fi
    if [[ ! -s "$SCATTER_FILE" ]]; then
        echo "[!] Error: Missing scatter file for Innioasis Updater CE: $SCATTER_FILE"
        exit 1
    fi
    echo "[*] Packaging rom.zip (boot.img + MT6572_Android_scatter.txt) for Innioasis Updater CE..."
    IUCE_STAGE="$(mktemp -d "$DIST_DIR/.iuce-stage.XXXXXX")"
    cp "$SCRIPT_DIR/boot_nugget.img" "$IUCE_STAGE/boot.img"
    cp "$SCATTER_FILE" "$IUCE_STAGE/MT6572_Android_scatter.txt"
    if [[ -s "$SCRIPT_DIR/logo.bin" ]]; then
        cp "$SCRIPT_DIR/logo.bin" "$IUCE_STAGE/logo.bin"
    else
        echo "[!] Error: Missing logo.bin for Innioasis Updater CE: $SCRIPT_DIR/logo.bin"
        exit 1
    fi
    (
        cd "$IUCE_STAGE"
        zip -q "$DIST_DIR/rom.zip" boot.img logo.bin MT6572_Android_scatter.txt
    )
    rm -rf "$IUCE_STAGE"
fi

if [[ -n "${DIST_VERSION:-}" ]]; then
    printf '%s\n' "$DIST_VERSION" > "$DIST_DIR/VERSION.txt"
fi

# 5. Generate SHA-256 Checksums
if [[ "${DIST_SHA256:-1}" -eq 1 ]]; then
    echo "[*] Computing SHA-256 checksums..."
    (
        cd "$DIST_DIR"
        shopt -s nullglob
        SUM_FILES=(boot_nugget.img *.zip)
        if ((${#SUM_FILES[@]})); then
            sha256sum "${SUM_FILES[@]}" > sha256sums.txt
        fi
    )
fi

echo
echo "=========================================================="
echo " Distribution ready in dist/"
echo "=========================================================="
ls -lh "$DIST_DIR"
echo "=========================================================="

