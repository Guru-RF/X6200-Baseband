"""Independent metric/reconstruction checks; numpy is optional."""
import importlib.util
import unittest

AVAILABLE = importlib.util.find_spec('numpy') is not None
if AVAILABLE:
    import numpy as np
    from cessb_metrics import THRESHOLD, metrics, reconstructed_peak


@unittest.skipUnless(AVAILABLE, 'optional numpy comparison dependency')
class CessbComparisonMetrics(unittest.TestCase):
    def test_threshold_and_papr_units(self):
        x = np.full(1024, THRESHOLD, dtype=complex)
        out = metrics(x)['settled']
        self.assertAlmostEqual(out['peak_above_threshold_db'], 0)
        self.assertAlmostEqual(out['papr_db'], 0)
        doubled = metrics(x * 2)['settled']
        self.assertAlmostEqual(doubled['peak_above_threshold_db'], 6.020599913279624)

    def test_reconstruction_preserves_dc_and_tone(self):
        self.assertAlmostEqual(reconstructed_peak(np.ones(1024), 128), 1, places=12)
        t = np.arange(4096) / 12500
        x = np.exp(2j * np.pi * 1500 * t)
        self.assertLess(abs(reconstructed_peak(x, 128) - 1), 1e-4)


if __name__ == '__main__':
    unittest.main()
