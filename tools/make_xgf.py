#!/usr/bin/env python3
"""Package an X6200 base application (.bin from x6200_bb_fw's build) as an .xgf for Xiegu's bootloader.

    make_xgf.py --key-file KEY IN.bin OUT.xgf [--check-against RELEASE.xgf]

The .xgf is the application image as it is (vector table first, linked at 0x08020000), zero-padded to a whole
16-byte block and encrypted with AES-256-ECB under Xiegu's public bootloader key; there is no header or trailer
(checked against gdyuldin's x6200_bb_fw 1.2.4 release, which decrypts to a vector table directly). The key is not
bundled: pass it as a file of 32 raw bytes or 64 hex digits (the same convention as tools/inspect_firmware.py).

Refuses an image that is not one: the stack pointer must point into RAM (0x2000xxxx DTCM or 0x24xxxxxx AXI SRAM),
the reset vector must be a Thumb address inside the application area 0x08020000..0x080FFFFF, and the image must fit
the 896 KiB above the bootloader. After writing, it decrypts the result again and compares it with the input.
--check-against decrypts a known-good release with the same key and applies the same vector-table checks to it,
so a wrong key file is caught before anything is written.
"""
import argparse
import hashlib
import struct
import sys
from pathlib import Path

APP_BASE = 0x08020000
APP_MAX = 896 * 1024


def load_key(path):
    data = Path(path).read_bytes()
    if len(data) == 32:
        return data
    try:
        key = bytes.fromhex(data.decode("ascii").strip())
    except (UnicodeDecodeError, ValueError) as exc:
        raise ValueError("key file must contain 32 raw bytes or 64 hex digits") from exc
    if len(key) != 32:
        raise ValueError("key file must contain 32 raw bytes or 64 hex digits")
    return key


def check_image(img, what):
    if len(img) < 64:
        raise ValueError(f"{what}: {len(img)} bytes is too small for an application")
    if len(img) > APP_MAX:
        raise ValueError(f"{what}: {len(img)} bytes is over the {APP_MAX}-byte application area")
    sp, pc = struct.unpack("<II", img[:8])
    if not ((sp & 0xFFF00000) == 0x20000000 or (sp & 0xFFF00000) == 0x24000000):
        raise ValueError(f"{what}: stack pointer {sp:#010x} is not in RAM")
    if not (pc & 1) or not (APP_BASE <= (pc & ~1) < APP_BASE + APP_MAX):
        raise ValueError(f"{what}: reset vector {pc:#010x} is not a Thumb address in the application area")
    return sp, pc


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--key-file", required=True, type=Path)
    ap.add_argument("--check-against", type=Path, help="a released .xgf the key must decrypt to a valid image")
    ap.add_argument("bin", type=Path)
    ap.add_argument("xgf", type=Path)
    a = ap.parse_args()
    try:
        from Crypto.Cipher import AES
    except ImportError:
        sys.exit("needs pycryptodome (uv run --with pycryptodome ...)")
    key = load_key(a.key_file)
    try:
        if a.check_against:
            rel = AES.new(key, AES.MODE_ECB).decrypt(a.check_against.read_bytes())
            sp, pc = check_image(rel, str(a.check_against))
            print(f"key ok: {a.check_against.name} decrypts to SP {sp:#010x}, reset {pc:#010x}")
        img = a.bin.read_bytes()
        sp, pc = check_image(img, str(a.bin))
    except ValueError as exc:
        sys.exit(f"refused: {exc}")
    padded = img + b"\x00" * (-len(img) % 16)
    out = AES.new(key, AES.MODE_ECB).encrypt(padded)
    if AES.new(key, AES.MODE_ECB).decrypt(out) != padded:
        sys.exit("refused: round trip failed")
    a.xgf.write_bytes(out)
    print(f"{a.xgf}: {len(out)} bytes (image {len(img)}, SP {sp:#010x}, reset {pc:#010x}), "
          f"sha256 {hashlib.sha256(out).hexdigest()}")


if __name__ == "__main__":
    main()
