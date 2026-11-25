#!/usr/bin/env python3
"""Read embedded /usr/firmware/*.xgf from an X6200 SD-card image.

No mount, elevated privileges, or block-device access is used. Only the Linux
partition is copied to a temporary regular file for read-only debugfs queries.
"""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile


def linux_partition(image):
    with image.open("rb") as incoming:
        mbr = incoming.read(512)
    if len(mbr) != 512 or mbr[510:] != b"\x55\xaa":
        raise ValueError("Expected DOS partition table")
    partitions = []
    for index in range(4):
        entry = mbr[446 + index * 16:462 + index * 16]
        if entry[4] == 0x83:
            start, sectors = struct.unpack_from("<II", entry, 8)
            partitions.append((start * 512, sectors * 512))
    if len(partitions) != 1:
        raise ValueError("Expected exactly one Linux partition")
    start, size = partitions[0]
    if start < 512 or size == 0 or start + size > image.stat().st_size:
        raise ValueError("Linux partition is outside the image")
    return start, size


def extract(image, destination, expected_hashes=None):
    image, destination = Path(image), Path(destination)
    if shutil.which("debugfs") is None:
        raise RuntimeError("debugfs from e2fsprogs is required")
    start, size = linux_partition(image)
    destination.mkdir(parents=True, exist_ok=True)
    files = []
    with tempfile.TemporaryDirectory(prefix="x6200-ext4-", dir=destination) as temporary:
        temporary = Path(temporary)
        partition = temporary / "rootfs.ext4"
        with image.open("rb") as incoming, partition.open("wb") as output:
            incoming.seek(start)
            remaining = size
            while remaining:
                chunk = incoming.read(min(remaining, 1024 * 1024))
                if not chunk:
                    raise ValueError("Truncated Linux partition")
                output.write(chunk)
                remaining -= len(chunk)
        # No -w: debugfs opens the temporary filesystem in read-only mode.
        listing = subprocess.run(["debugfs", "-R", "ls -p /usr/firmware", str(partition)],
                                 check=True, capture_output=True, text=True)
        for line in listing.stdout.splitlines():
            parts = line.split("/")
            if len(parts) < 7:
                continue
            name = parts[5]
            if not name.endswith(".xgf"):
                continue
            if any(c not in "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-" for c in name):
                raise ValueError(f"Unexpected baseband filename: {name!r}")
            staged = temporary / name
            quoted = '"' + str(staged).replace("\\", "\\\\").replace('"', '\\"') + '"'
            dumped = subprocess.run(["debugfs", "-R", f"dump /usr/firmware/{name} {quoted}", str(partition)],
                                    check=True, capture_output=True, text=True)
            if not staged.is_file():
                raise ValueError(f"debugfs failed to extract {name}: {dumped.stderr}")
            data = staged.read_bytes()
            if len(data) != int(parts[6]):
                raise ValueError(f"Extracted size mismatch: {name}")
            digest = hashlib.sha256(data).hexdigest()
            expected = (expected_hashes or {}).get(name)
            if expected and digest != expected:
                raise ValueError(f"SHA-256 mismatch: {name}")
            target = destination / name
            staged.replace(target)
            files.append({"name": name, "bytes": len(data), "sha256": digest,
                          "local_path": str(target), "image_path": "/usr/firmware/" + name})
    if not files:
        raise ValueError("No baseband .xgf found in /usr/firmware")
    return {"image": str(image), "linux_partition_offset": start,
            "linux_partition_bytes": size, "baseband": files}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--destination", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    report = extract(args.image, args.destination or args.image.parent)
    serialized = json.dumps(report, indent=2) + "\n"
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(serialized)
    print(serialized, end="")


if __name__ == "__main__":
    main()
