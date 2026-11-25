import hashlib
import importlib.util
from pathlib import Path
import struct
import unittest

spec = importlib.util.spec_from_file_location("inspect_firmware", Path(__file__).parents[1] / "tools/inspect_firmware.py")
fw = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fw)


class InventoryTest(unittest.TestCase):
    def image(self):
        data = bytearray(1024)
        struct.pack_into("<II", data, 0, 0x24050000, 0x08020201)
        return bytes(data)

    def test_exact_target_and_changed_image(self):
        data = self.image()
        evidence = {"target": {"load_address": "0x08020000", "plaintext_size": len(data),
                               "plaintext_sha256": hashlib.sha256(data).hexdigest()}}
        self.assertTrue(fw.inspect_image(data, evidence)["exact_evidence_match"])
        changed = data[:-1] + b"\x01"
        with self.assertRaisesRegex(ValueError, "exact evidence"):
            fw.inspect_image(changed, evidence)

    def test_rejects_x6100_and_malformed_vectors(self):
        for stack, reset in [(0x20003000, 0x08020201), (0x24050001, 0x08020201),
                             (0x24050000, 0x08020200), (0x24050000, 0x08090001)]:
            with self.subTest(stack=stack, reset=reset):
                data = bytearray(self.image())
                struct.pack_into("<II", data, 0, stack, reset)
                with self.assertRaises(ValueError):
                    fw.inspect_image(data)
        with self.assertRaisesRegex(ValueError, "truncated"):
            fw.inspect_image(b"\0" * 511)

    def test_reports_but_never_authorizes_a_plausible_image(self):
        data = bytearray(self.image())
        struct.pack_into("<I", data, 12, 0xFFFFFFFF)
        data[600:610] = b"X6200 TEST"
        report = fw.inspect_image(bytes(data))
        self.assertEqual(report["unusual_vector_indices"], [3])
        self.assertEqual(report["identifying_strings"][0]["text"], "X6200 TEST")
        self.assertFalse(report["exact_evidence_match"])
        self.assertFalse(report["installable"])

    def test_observations_are_independently_verified(self):
        data = self.image()
        good = {"observations": [{"address": "0x08020200", "expected_bytes": "00000000"}]}
        self.assertEqual(fw.verify_observations(data, good), ["0x8020200"])
        for addr, expected in [("0x08020200", "01000000"),
                               ("0x0801ffff", "00"), ("0x08020400", "00"),
                               ("0x08020200", "")]:
            with self.subTest(addr=addr, expected=expected):
                with self.assertRaises(ValueError):
                    fw.verify_observations(data, {"observations": [{"address": addr, "expected_bytes": expected}]})


if __name__ == "__main__":
    unittest.main()
