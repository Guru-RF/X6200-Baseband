#!/usr/bin/env python3
"""Inventory an X6200 application image without modifying or flashing it.

Optional AES decoding uses a caller-provided key file; no key is bundled.
Vector plausibility is an error check, not authentication. Use --evidence for
exact version acceptance before reviewing any version-specific addresses.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import struct

LOAD_ADDRESS = 0x08020000
RAM_START = 0x24000000
RAM_END = 0x24080000


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def decode_image(data, key):
    if len(key) != 32:
        raise ValueError("AES-256 requires a 32-byte key")
    if not data or len(data) % 16:
        raise ValueError("XGF input must contain complete 16-byte AES blocks")
    try:
        from Crypto.Cipher import AES
    except ImportError as exc:
        raise ValueError("AES decoding requires optional pycryptodome") from exc
    return AES.new(key, AES.MODE_ECB).decrypt(data)


def load_key(path):
    data = Path(path).read_bytes()
    if len(data) == 32:
        return data
    try:
        key = bytes.fromhex(data.decode("ascii").strip())
    except (ValueError, UnicodeError) as exc:
        raise ValueError("key file must contain 32 raw bytes or 64 hex digits") from exc
    if len(key) != 32:
        raise ValueError("key file must contain 32 raw bytes or 64 hex digits")
    return key


def verify_observations(data, evidence):
    checked = []
    for item in evidence.get("observations", []):
        if "expected_bytes" not in item:
            continue
        address = int(item["address"], 0)
        expected = bytes.fromhex(item["expected_bytes"])
        offset = address - LOAD_ADDRESS
        if not expected or offset < 0 or offset + len(expected) > len(data):
            raise ValueError(f"invalid evidence span at {address:#x}")
        if data[offset:offset + len(expected)] != expected:
            raise ValueError(f"instruction/data evidence differs at {address:#x}")
        checked.append(hex(address))
    return checked


def inspect_image(data, evidence=None):
    if len(data) < 0x200 or len(data) % 4:
        raise ValueError("application image is truncated or not word aligned")
    stack, reset = struct.unpack_from("<II", data)
    if not RAM_START < stack <= RAM_END or stack % 8:
        raise ValueError("initial stack is outside the X6200 AXI RAM range")
    if not reset & 1 or not LOAD_ADDRESS + 0x200 <= (reset & ~1) < LOAD_ADDRESS + len(data):
        raise ValueError("reset vector is not a Thumb entry inside the application")
    if evidence is not None:
        target = evidence["target"]
        if (len(data) != target["plaintext_size"] or
                sha256(data) != target["plaintext_sha256"] or
                int(target["load_address"], 0) != LOAD_ADDRESS):
            raise ValueError("image does not match the exact evidence target")
    checked = verify_observations(data, evidence) if evidence is not None else []
    vectors = struct.unpack_from("<128I", data)
    # Cortex-M reserved vectors are zero. Report unusual entries rather than
    # guessing a vendor-specific interrupt count from a raw application.
    invalid = [i for i, word in enumerate(vectors[1:], 1) if word and
               (not word & 1 or not LOAD_ADDRESS <= (word & ~1) < LOAD_ADDRESS + len(data))]
    texts = [{"address": hex(LOAD_ADDRESS + m.start()),
              "text": m.group().decode("ascii")}
             for m in re.finditer(rb"[\x20-\x7e]{8,}", data)]
    identifying = [s for s in texts if re.search(
        r"X6200|STM32|[Vv]1\.[0-9]|20[0-9]{2}|[JFMASOND][a-z]{2} [ 0-9][0-9]", s["text"])]
    trailing_ff = len(data) - len(data.rstrip(b"\xff"))
    return {
        "schema_version": 1,
        "status": "read-only application inventory; no firmware generated",
        "load_address": hex(LOAD_ADDRESS),
        "plaintext_size": len(data),
        "plaintext_sha256": sha256(data),
        "initial_stack": hex(stack),
        "reset_handler": hex(reset & ~1),
        "image_end_exclusive": hex(LOAD_ADDRESS + len(data)),
        "trailing_ff_bytes": trailing_ff,
        "vectors": [hex(v) for v in vectors],
        "unusual_vector_indices": invalid,
        "identifying_strings": identifying,
        "exact_evidence_match": evidence is not None,
        "verified_observation_addresses": checked,
        "installable": False,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--key-file", type=Path, help="decode XGF with an external AES-256 key")
    parser.add_argument("--plaintext-output", type=Path, help="optional local decoded analysis dependency")
    parser.add_argument("--evidence", type=Path, help="require an exact target SHA-256/size match")
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    try:
        original = args.image.read_bytes()
        data = decode_image(original, load_key(args.key_file)) if args.key_file else original
        evidence = json.loads(args.evidence.read_text()) if args.evidence else None
        report = inspect_image(data, evidence)
        report["input_sha256"] = sha256(original)
        report["decoded"] = args.key_file is not None
        if args.plaintext_output:
            if not args.key_file:
                raise ValueError("--plaintext-output requires --key-file")
            if args.plaintext_output.resolve() == args.image.resolve():
                raise ValueError("input must not be overwritten")
            # Exclusive create makes accidental replacement impossible.
            with args.plaintext_output.open("xb") as handle:
                handle.write(data)
        rendered = json.dumps(report, indent=2) + "\n"
        if args.output:
            if args.output.resolve() == args.image.resolve():
                raise ValueError("report must not overwrite input")
            if args.plaintext_output and args.output.resolve() == args.plaintext_output.resolve():
                raise ValueError("report and plaintext output must differ")
            args.output.parent.mkdir(parents=True, exist_ok=True)
            args.output.write_text(rendered)
        else:
            print(rendered, end="")
    except (ValueError, OSError, KeyError) as exc:
        parser.exit(1, f"error: {exc}\n")


if __name__ == "__main__":
    main()
