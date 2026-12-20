"""Provenance of src/tx_cessb_bbfw_bank.h without needing the upstream input.

The import tool pins the digest of every coefficient token and the row table
of x6200_bb_fw v1.1.1 App/SDR/sdr_cessb_filters.h. The committed header must
carry exactly those tokens in the generated layout (no hand edits). Standard
library only, so this always runs.
"""
import importlib.util
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('import_cessb_bank',
                                              ROOT / 'tools' / 'import_cessb_bank.py')
tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tool)
HEADER = ROOT / 'src' / 'tx_cessb_bbfw_bank.h'


class CessbBankProvenance(unittest.TestCase):
    def setUp(self):
        self.text = HEADER.read_text(encoding='utf-8')

    def test_header_has_pinned_upstream_tokens(self):
        self.assertEqual(tool.verify_rendered(self.text), [])
        for value in tool.UPSTREAM.values():
            if value != tool.UPSTREAM['coefficients_sha256']:
                self.assertIn(value, self.text)  # url, tag, commit, path, blob, sha256

    def test_bank_dimensions(self):
        metrics, rows = tool.parse_rendered(self.text)
        self.assertEqual(len(metrics), 21)
        self.assertEqual({len(row) for row in rows}, {129})

    def test_any_token_change_is_detected(self):
        first = '-0.000681008794f'
        self.assertIn(first, self.text)
        mutated = self.text.replace(first, '-0.000681008795f', 1)
        self.assertIn('tokens differ', ' '.join(tool.verify_rendered(mutated)))
        relaid = self.text.replace(first + ', ', first + ',  ', 1)
        self.assertIn('canonical', ' '.join(tool.verify_rendered(relaid)))

    def test_only_the_pinned_upstream_bytes_convert(self):
        with self.assertRaises(ValueError):
            tool.convert(self.text.encode('utf-8'))


if __name__ == '__main__':
    unittest.main()
