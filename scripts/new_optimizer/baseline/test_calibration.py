import unittest

from .calibration import calibrate, read_block, sequence


def records(index, delta, repeat=1):
    for i, side in enumerate(sequence(index, repeat)):
        e = 1000 if i < 2 else 100 + (delta if side == "B" else 0)
        yield f"Q1 {side} {e} 10 70 1 -1 3 {'equal' if i else 'first'}"


class CalibrationTest(unittest.TestCase):
    def test_balanced(self):
        self.assertEqual(sequence(1, 2), "BABBAAAABB")
        blocks = [
            read_block(records(i, d, 2), {"Q1": 2}, i) for i, d in enumerate([-4, 1, 3])
        ]
        result = calibrate(blocks, {w: [] for w in "EPX"}, 1)
        self.assertEqual(result["bands"]["E"], [[None, 6]])
        self.assertEqual(result["bands"]["P"], [[None, 1]])
        self.assertAlmostEqual(result["relative"], 0.06)

    def test_incomplete(self):
        block = read_block(records(0, 0), {"Q1": 1}, 0)
        with self.assertRaises(ValueError):
            calibrate([block] * 2, {w: [] for w in "EPX"}, 1)
        with self.assertRaises(ValueError):
            calibrate([block] * 3, {w: [100] for w in "EPX"}, 1)

    def test_reject_contamination(self):
        lines = list(records(0, 0))
        for bad in [
            lines[:-1],
            lines + lines,
            [r.replace("1 -1", "2 0") for r in lines],
            [r.replace("equal", "check_values") for r in lines],
            [r.replace("10 70", "40 70") for r in lines],
        ]:
            with self.assertRaises(ValueError):
                read_block(bad, {"Q1": 1}, 0)
