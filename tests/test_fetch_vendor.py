import hashlib
import importlib.util
import io
from pathlib import Path
import tempfile
import unittest
import zipfile

SPEC = importlib.util.spec_from_file_location("fetch_vendor", Path(__file__).resolve().parents[1] / "tools/fetch_vendor.py")
fetch = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(fetch)


class Response(io.BytesIO):
    def __init__(self, data, status, headers):
        super().__init__(data)
        self.status = status
        self.headers = headers


class Transport:
    def __init__(self, data, status=206, truncated=False):
        self.data = data
        self.status = status
        self.truncated = truncated
        self.requests = []

    def __call__(self, request, timeout):
        self.requests.append(request)
        if request.get_method() == "HEAD":
            return Response(b"", 200, {"Content-Length": str(len(self.data)), "ETag": '"fixture"'})
        start, end = map(int, request.headers["Range"].removeprefix("bytes=").split("-"))
        data = self.data[start:end + 1]
        if self.truncated:
            data = data[:-1]
        return Response(data, self.status, {"Content-Range": f"bytes {start}-{end}/{len(self.data)}"})


def fixture():
    data = io.BytesIO()
    with zipfile.ZipFile(data, "w") as archive:
        archive.writestr("large-OS-image.img", b"x" * (2 * 1024 * 1024))
        archive.writestr("包/x6200_mcu_test.xgf", b"firmware dependency")
        archive.writestr("Release Notes.txt", b"fixture notes")
    return data.getvalue()


class FetchVendorTest(unittest.TestCase):
    def test_seekable_zip_fetches_dependencies_and_records_hash(self):
        transport = Transport(fixture())
        reader = fetch.RangeReader("https://example.test/archive.zip", opener=transport)
        with tempfile.TemporaryDirectory() as directory:
            report = fetch.fetch_release({"version": "test", "url": reader.url}, Path(directory),
                                         reader_factory=lambda url: reader)
            self.assertEqual((Path(directory) / "test/x6200_mcu_test.xgf").read_bytes(), b"firmware dependency")
            self.assertFalse((Path(directory) / "test/large-OS-image.img").exists())
        firmware = next(m for m in report["members"] if m["name"].endswith(".xgf"))
        self.assertEqual(firmware["sha256"], hashlib.sha256(b"firmware dependency").hexdigest())
        self.assertLess(report["transferred_bytes"], len(transport.data) // 4)
        self.assertTrue(all(r.headers.get("If-match") == '"fixture"' for r in transport.requests[1:]))

    def test_wrong_hash_does_not_publish_firmware(self):
        transport = Transport(fixture())
        release = {"version": "test", "url": "https://example.test/a.zip",
                   "sha256": {"x6200_mcu_test.xgf": "0" * 64}}
        with tempfile.TemporaryDirectory() as directory:
            with self.assertRaisesRegex(ValueError, "SHA-256 mismatch"):
                fetch.fetch_release(release, Path(directory),
                                    reader_factory=lambda url: fetch.RangeReader(url, opener=transport))
            self.assertFalse((Path(directory) / "test/x6200_mcu_test.xgf").exists())

    def test_server_must_honor_ranges(self):
        for status, truncated in [(200, False), (206, True)]:
            with self.subTest(status=status, truncated=truncated):
                reader = fetch.RangeReader("https://example.test/a.zip", opener=Transport(fixture(), status, truncated))
                with self.assertRaises(ValueError):
                    reader.read(4)

    def test_archive_paths_are_validated(self):
        for name in ["../bad.xgf", "a/../../bad.xgf", "/bad.xgf", "C:\\bad.xgf", "a\\..\\bad.xgf"]:
            with self.subTest(name=name), self.assertRaises(ValueError):
                fetch.safe_basename(name)
        self.assertEqual(fetch.safe_basename("包/file.xgf"), "file.xgf")

    def test_zip_crc_is_checked(self):
        data = bytearray(fixture())
        start = data.index(b"firmware dependency")
        data[start] ^= 1
        with tempfile.TemporaryDirectory() as directory, self.assertRaises(zipfile.BadZipFile):
            fetch.fetch_release({"version": "test", "url": "https://example.test/a.zip"}, Path(directory),
                                reader_factory=lambda url: fetch.RangeReader(url, opener=Transport(bytes(data))))

    def test_sdcard_requires_opt_in_and_reports_note_hash_mismatch(self):
        data = io.BytesIO()
        with zipfile.ZipFile(data, "w") as archive:
            archive.writestr("sdcard.img", b"synthetic image")
        release = {"version": "test", "url": "https://example.test/a.zip",
                   "release_note_image_sha256": "0" * 64}
        for enabled in (False, True):
            with self.subTest(enabled=enabled), tempfile.TemporaryDirectory() as directory:
                report = fetch.fetch_release(release, Path(directory), sdcard=enabled,
                    reader_factory=lambda url: fetch.RangeReader(url, opener=Transport(data.getvalue())))
                self.assertEqual((Path(directory) / "test/sdcard.img").exists(), enabled)
                self.assertEqual(report["release_note_image_sha256_matches"], False if enabled else None)

    def test_recorded_archive_identity_is_enforced(self):
        for recorded in ({"archive_bytes": 1}, {"archive_etag": '"changed"'}):
            with self.subTest(recorded=recorded), tempfile.TemporaryDirectory() as directory, self.assertRaises(ValueError):
                fetch.fetch_release({"version": "test", "url": "https://example.test/a.zip", **recorded}, Path(directory),
                    reader_factory=lambda url: fetch.RangeReader(url, opener=Transport(fixture())))


if __name__ == "__main__":
    unittest.main()
