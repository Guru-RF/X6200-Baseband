import hashlib
import importlib.util
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest

SPEC = importlib.util.spec_from_file_location("extract_baseband", Path(__file__).resolve().parents[1] / "tools/extract_baseband.py")
extractor = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(extractor)


def disk_image(partition):
    mbr = bytearray(512)
    mbr[450] = 0x83
    struct.pack_into("<II", mbr, 454, 1, len(partition) // 512)
    mbr[510:] = b"\x55\xaa"
    return mbr + partition


class PartitionTest(unittest.TestCase):
    def test_partition_bounds_and_signature(self):
        with tempfile.TemporaryDirectory() as directory:
            image = Path(directory) / "image.img"
            image.write_bytes(disk_image(bytes(4096)))
            self.assertEqual(extractor.linux_partition(image), (512, 4096))
            image.write_bytes(disk_image(bytes(4096))[:-1])
            with self.assertRaisesRegex(ValueError, "outside"):
                extractor.linux_partition(image)
            image.write_bytes(bytes(512))
            with self.assertRaisesRegex(ValueError, "partition table"):
                extractor.linux_partition(image)


@unittest.skipUnless(shutil.which("debugfs") and shutil.which("mke2fs"), "e2fsprogs unavailable")
class ExtractTest(unittest.TestCase):
    def test_readonly_ext4_extract_and_checksum(self):
        with tempfile.TemporaryDirectory(prefix="x6200 extract fixture ") as directory:
            directory = Path(directory)
            partition = directory / "filesystem.ext4"
            subprocess.run(["mke2fs", "-q", "-F", "-t", "ext4", "-b", "1024", str(partition), "4096"],
                           check=True, capture_output=True)
            payload = directory / "fixture.xgf"
            payload.write_bytes(b"synthetic baseband fixture")
            for command in ["mkdir /usr", "mkdir /usr/firmware", f'write "{payload}" /usr/firmware/x6200_fixture.xgf']:
                subprocess.run(["debugfs", "-w", "-R", command, str(partition)], check=True, capture_output=True)
            image = directory / "sdcard.img"
            image.write_bytes(disk_image(partition.read_bytes()))
            before = hashlib.sha256(image.read_bytes()).hexdigest()
            destination = directory / "output with spaces"
            report = extractor.extract(image, destination)
            self.assertEqual((destination / "x6200_fixture.xgf").read_bytes(), payload.read_bytes())
            self.assertEqual(report["baseband"][0]["sha256"], hashlib.sha256(payload.read_bytes()).hexdigest())
            self.assertEqual(hashlib.sha256(image.read_bytes()).hexdigest(), before)
            self.assertFalse(list(destination.glob("x6200-ext4-*")))
            bad_destination = directory / "bad checksum output"
            with self.assertRaisesRegex(ValueError, "SHA-256 mismatch"):
                extractor.extract(image, bad_destination, {"x6200_fixture.xgf": "0" * 64})
            self.assertFalse((bad_destination / "x6200_fixture.xgf").exists())


if __name__ == "__main__":
    unittest.main()
