#!/usr/bin/env python3
"""Fetch X6200 baseband dependencies from vendor ZIPs without fetching OS images.

The server must honor byte ranges. ZIP members are CRC-checked by zipfile and
SHA-256 hashes are recorded in the inventory. No vendor bytes belong in Git.
"""
import argparse
import hashlib
import io
import json
import re
from pathlib import Path, PurePosixPath
import urllib.request
import zipfile

ROOT = Path(__file__).resolve().parents[1]
CATALOG = ROOT / "firmware/vendor-releases.json"


class RangeReader(io.RawIOBase):
    """Seekable, bounded HTTP range reader with a small block cache."""

    def __init__(self, url, opener=urllib.request.urlopen, block_size=65536):
        self.url = url
        self.opener = opener
        self.block_size = block_size
        self.position = 0
        self.cache = {}
        self.transferred = 0
        with opener(urllib.request.Request(url, method="HEAD"), timeout=60) as r:
            self.length = int(r.headers["Content-Length"])
            self.etag = r.headers.get("ETag")
            self.last_modified = r.headers.get("Last-Modified")
        if self.length < 22:
            raise ValueError("Archive too small to contain a ZIP directory")

    def readable(self):
        return True

    def seekable(self):
        return True

    def tell(self):
        return self.position

    def seek(self, offset, whence=0):
        position = offset + (self.position if whence == 1 else self.length if whence == 2 else 0)
        if whence not in (0, 1, 2) or position < 0:
            raise ValueError("Invalid seek")
        self.position = position
        return position

    def _block(self, index):
        if index in self.cache:
            return self.cache[index]
        start = index * self.block_size
        end = min(self.length, start + self.block_size) - 1
        headers = {"Range": f"bytes={start}-{end}", "Accept-Encoding": "identity"}
        if self.etag:
            headers["If-Match"] = self.etag
        with self.opener(urllib.request.Request(self.url, headers=headers), timeout=60) as r:
            expected = f"bytes {start}-{end}/{self.length}"
            if r.status != 206 or r.headers.get("Content-Range") != expected:
                raise ValueError("Server did not honor the exact requested byte range")
            data = r.read(end - start + 2)
            if len(data) != end - start + 1:
                raise ValueError("Truncated or oversized HTTP range response")
        self.transferred += len(data)
        if len(self.cache) >= 16:
            self.cache.pop(next(iter(self.cache)))
        self.cache[index] = data
        return data

    def read(self, size=-1):
        size = max(0, self.length - self.position) if size is None or size < 0 else size
        end = min(self.length, self.position + size)
        chunks = []
        while self.position < end:
            index, offset = divmod(self.position, self.block_size)
            data = self._block(index)
            chunk = data[offset:min(len(data), offset + end - self.position)]
            chunks.append(chunk)
            self.position += len(chunk)
        return b"".join(chunks)


def safe_basename(name):
    normalized = name.replace("\\", "/")
    path = PurePosixPath(normalized)
    if path.is_absolute() or ".." in path.parts or ":" in normalized or "\x00" in normalized:
        raise ValueError(f"Unsafe archive member: {name!r}")
    return path.name


def wanted_member(info):
    if info.is_dir() or "__MACOSX" in info.filename:
        return False
    name = safe_basename(info.filename).lower()
    if name.startswith("._"):
        return False
    return name == "readme.1st" or name.endswith(".xgf") or (
        name.endswith((".txt", ".pdf"))
        and bool(re.search(r"release|readme|update|firmware|note", name))
    )


def fetch_release(release, destination, list_only=False, reader_factory=RangeReader, sdcard=False):
    source = reader_factory(release["url"])
    if release.get("archive_bytes", source.length) != source.length:
        source.close()
        raise ValueError("Archive size differs from the recorded release")
    if release.get("archive_etag", source.etag) != source.etag:
        source.close()
        raise ValueError("Archive ETag differs from the recorded release")
    result = {
        "release": release["version"], "url": release["url"],
        "archive_bytes": source.length, "etag": source.etag,
        "last_modified": source.last_modified, "members": [],
    }
    names = set()
    with source, zipfile.ZipFile(source) as archive:
        for info in archive.infolist():
            member = {"name": info.filename, "bytes": info.file_size,
                      "compressed_bytes": info.compress_size, "crc32": f"{info.CRC:08x}",
                      "compression": info.compress_type, "header_offset": info.header_offset}
            image = not info.is_dir() and safe_basename(info.filename) == "sdcard.img"
            selected = wanted_member(info) or (sdcard and image)
            member["selected"] = selected
            result["members"].append(member)
            if not selected or list_only:
                continue
            basename = safe_basename(info.filename)
            if basename in names:
                raise ValueError(f"Duplicate output basename: {basename}")
            names.add(basename)
            if info.file_size > (2 * 1024**3 if sdcard and image else 16 * 1024**2):
                raise ValueError(f"Unexpectedly large dependency: {info.filename}")
            target = destination / release["version"] / basename
            target.parent.mkdir(parents=True, exist_ok=True)
            temporary = target.with_name(target.name + ".part")
            digest = hashlib.sha256()
            try:
                # zipfile validates decompressed length and CRC at EOF. The OS
                # image is streamed to disk only when explicitly requested.
                with archive.open(info) as incoming, temporary.open("wb") as output:
                    while chunk := incoming.read(1024 * 1024):
                        digest.update(chunk)
                        output.write(chunk)
                member["sha256"] = digest.hexdigest()
                expected = release.get("sha256", {}).get(basename)
                if expected and member["sha256"] != expected:
                    raise ValueError(f"SHA-256 mismatch: {info.filename}")
                temporary.replace(target)
            except BaseException:
                temporary.unlink(missing_ok=True)
                raise
            member["local_path"] = str(target)
            print(f"{release['version']}: {basename} ({info.file_size} bytes)", flush=True)
    result["transferred_bytes"] = source.transferred
    declared = release.get("release_note_image_sha256")
    if declared:
        result["release_note_image_sha256"] = declared
        actual = next((m.get("sha256") for m in result["members"]
                       if safe_basename(m["name"]) == "sdcard.img"), None)
        result["release_note_image_sha256_matches"] = (actual == declared) if actual else None
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--release", action="append", help="Version to fetch; repeatable, default all")
    parser.add_argument("--list-only", action="store_true")
    parser.add_argument("--sdcard", action="store_true",
                        help="Also stream/decompress sdcard.img (~857 MB per release) into build/vendor")
    parser.add_argument("--extract-baseband", action="store_true",
                        help="Download sdcard.img and extract embedded .xgf using read-only debugfs")
    parser.add_argument("--discard-sdcard", action="store_true",
                        help="Remove downloaded sdcard.img after successful baseband extraction")
    parser.add_argument("--destination", type=Path, default=ROOT / "build/vendor")
    parser.add_argument("--output", type=Path, default=ROOT / "build/reports/vendor-inventory.json")
    args = parser.parse_args()
    if args.discard_sdcard and not args.extract_baseband:
        parser.error("--discard-sdcard requires --extract-baseband")
    args.sdcard = args.sdcard or args.extract_baseband
    catalog = json.loads(CATALOG.read_text())
    releases = [r for r in catalog["releases"] if not args.release or r["version"] in args.release]
    if args.release and set(args.release) - {r["version"] for r in releases}:
        parser.error("Unknown release")
    reports = []
    for release in releases:
        factory = (lambda url: RangeReader(url, block_size=8 * 1024**2)) if args.sdcard else RangeReader
        report = fetch_release(release, args.destination, args.list_only, factory, args.sdcard)
        if args.extract_baseband and not args.list_only:
            from extract_baseband import extract
            image = args.destination / release["version"] / "sdcard.img"
            report["embedded_firmware"] = extract(image, image.parent, release.get("baseband_sha256"))
            if args.discard_sdcard:
                image.unlink()
                report["sdcard_discarded"] = True
        reports.append(report)
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(json.dumps({"schema_version": 1, "releases": reports}, indent=2) + "\n")
    print(f"Inventory: {args.output}")


if __name__ == "__main__":
    main()
