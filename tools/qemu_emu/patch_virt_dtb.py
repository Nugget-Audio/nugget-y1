#!/usr/bin/env python3
"""
Patch a QEMU ARM 'virt' Flattened Device Tree (.dtb) so the booted Nugget 6.18.56
kernel exposes Innioasis Y1 or Y2 identity in /proc/device-tree/{model,compatible}.

InniLib (innilib/src/backends/inni_backend.c) reads /proc/device-tree/compatible
and /proc/device-tree/model to select the y1-nugget vs y2-nugget HAL backend
automatically without any LD_PRELOAD shim.

Pure Python — no dtc or fdtput required.
"""

import struct
import sys
from pathlib import Path

FDT_MAGIC = 0xD00DFEED
FDT_BEGIN_NODE = 0x00000001
FDT_END_NODE = 0x00000002
FDT_PROP = 0x00000003
FDT_NOP = 0x00000004
FDT_END = 0x00000009

DEVICE_IDENTITIES = {
    "y1": {
        "model": b"Innioasis Y1 (Nugget QEMU)\0",
        "compatible": b"innioasis,y1\0linux,dummy-virt\0",
    },
    "y2": {
        "model": b"Innioasis Y2 (Nugget QEMU)\0",
        "compatible": b"innioasis,y2\0linux,dummy-virt\0",
    },
}


def align4(n: int) -> int:
    return (n + 3) & ~3


def read_cstr(buf: bytes, off: int) -> str:
    end = buf.index(b"\0", off)
    return buf[off:end].decode("ascii", errors="replace")


def ensure_string(strings: bytearray, name: str) -> int:
    needle = name.encode("ascii") + b"\0"
    idx = strings.find(needle)
    if idx != -1:
        return idx
    off = len(strings)
    strings.extend(needle)
    return off


def emit_prop(out: bytearray, nameoff: int, val: bytes) -> None:
    out.extend(struct.pack(">III", FDT_PROP, len(val), nameoff))
    out.extend(val)
    pad = (-len(val)) % 4
    if pad:
        out.extend(b"\0" * pad)


def patch_dtb(dtb_bytes: bytes, device: str) -> bytes:
    if device not in DEVICE_IDENTITIES:
        raise ValueError(f"Unsupported device '{device}' (expected y1 or y2)")

    if len(dtb_bytes) < 40:
        raise ValueError("Input DTB is too small")

    (
        magic,
        totalsize,
        off_dt_struct,
        off_dt_strings,
        off_mem_rsvmap,
        version,
        last_comp_version,
        boot_cpuid_phys,
        size_dt_strings,
        size_dt_struct,
    ) = struct.unpack_from(">10I", dtb_bytes, 0)

    if magic != FDT_MAGIC:
        raise ValueError(f"Invalid DTB magic: 0x{magic:08x}")

    rsvmap_end = off_mem_rsvmap
    while rsvmap_end + 16 <= len(dtb_bytes):
        addr, size = struct.unpack_from(">QQ", dtb_bytes, rsvmap_end)
        rsvmap_end += 16
        if addr == 0 and size == 0:
            break
    mem_rsvmap = dtb_bytes[off_mem_rsvmap:rsvmap_end]

    dt_struct = dtb_bytes[off_dt_struct : off_dt_struct + size_dt_struct]
    dt_strings = bytearray(dtb_bytes[off_dt_strings : off_dt_strings + size_dt_strings])

    ident = DEVICE_IDENTITIES[device]
    seen_model = False
    seen_compat = False
    injected_missing = False

    out_struct = bytearray()
    pos = 0
    depth = 0

    def inject_missing_root_props() -> None:
        nonlocal seen_model, seen_compat, injected_missing
        if injected_missing:
            return
        injected_missing = True
        if not seen_model:
            emit_prop(out_struct, ensure_string(dt_strings, "model"), ident["model"])
            seen_model = True
        if not seen_compat:
            emit_prop(out_struct, ensure_string(dt_strings, "compatible"), ident["compatible"])
            seen_compat = True

    while pos < len(dt_struct):
        (token,) = struct.unpack_from(">I", dt_struct, pos)
        pos += 4

        if token == FDT_BEGIN_NODE:
            if depth == 1:
                inject_missing_root_props()
            nul = dt_struct.index(b"\0", pos)
            name_raw = dt_struct[pos : nul + 1]
            pos = align4(nul + 1)
            out_struct.extend(struct.pack(">I", FDT_BEGIN_NODE))
            out_struct.extend(name_raw)
            pad = (-len(name_raw)) % 4
            if pad:
                out_struct.extend(b"\0" * pad)
            depth += 1

        elif token == FDT_END_NODE:
            if depth == 1:
                inject_missing_root_props()
            out_struct.extend(struct.pack(">I", FDT_END_NODE))
            depth -= 1

        elif token == FDT_PROP:
            prop_len, nameoff = struct.unpack_from(">II", dt_struct, pos)
            pos += 8
            val = dt_struct[pos : pos + prop_len]
            pos = align4(pos + prop_len)
            prop_name = read_cstr(dt_strings, nameoff)

            if depth == 1 and prop_name == "model":
                emit_prop(out_struct, nameoff, ident["model"])
                seen_model = True
            elif depth == 1 and prop_name == "compatible":
                emit_prop(out_struct, nameoff, ident["compatible"])
                seen_compat = True
            else:
                emit_prop(out_struct, nameoff, val)

        elif token == FDT_NOP:
            out_struct.extend(struct.pack(">I", FDT_NOP))

        elif token == FDT_END:
            out_struct.extend(struct.pack(">I", FDT_END))
            break

        else:
            raise ValueError(f"Unknown FDT token 0x{token:08x} at offset {pos - 4}")

    new_off_rsv = 40
    # 8-byte align mem_rsvmap (40 is already 8-byte aligned)
    new_off_struct = align4(new_off_rsv + len(mem_rsvmap))
    pad_after_rsv = new_off_struct - (new_off_rsv + len(mem_rsvmap))
    new_size_struct = len(out_struct)
    new_off_strings = new_off_struct + new_size_struct
    new_size_strings = len(dt_strings)
    new_totalsize = align4(new_off_strings + new_size_strings)
    pad_end = new_totalsize - (new_off_strings + new_size_strings)

    header = struct.pack(
        ">10I",
        FDT_MAGIC,
        new_totalsize,
        new_off_struct,
        new_off_strings,
        new_off_rsv,
        version,
        last_comp_version,
        boot_cpuid_phys,
        new_size_strings,
        new_size_struct,
    )

    return (
        header
        + mem_rsvmap
        + (b"\0" * pad_after_rsv)
        + bytes(out_struct)
        + bytes(dt_strings)
        + (b"\0" * pad_end)
    )


def main() -> int:
    if len(sys.argv) != 4:
        print(f"Usage: {sys.argv[0]} <in.dtb> <out.dtb> <y1|y2>", file=sys.stderr)
        return 1
    in_path, out_path, device = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3].lower()
    patched = patch_dtb(in_path.read_bytes(), device)
    out_path.write_bytes(patched)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
