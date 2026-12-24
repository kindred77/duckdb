import unittest

if __package__:
    from .screen import screen
else:
    from screen import screen


def row(key, order="AB", delta=0, **updates):
    samples = {w: [100, 100 + delta] for w in "EPX"}
    return (
        dict(id=key, order=order, family="scan", status="ok", path="cbo", times=samples)
        | updates
    )


def run(rows):
    return screen(
        rows, [r["id"] for r in rows], {w: [[None, 10]] for w in "EPX"}, 1, 17
    )


class Screening(unittest.TestCase):
    def test_windows(self):
        r = row(
            "q", times={"E": [99, 99], "P": [2, 15], "X": [5, 16]}, risks=["limited"]
        )
        report = run([r])
        self.assertTrue({"P:gap", "X:gap", "limited"} <= set(report["hot"]["q"]))
        self.assertEqual(len(report["hot"]), 1)

    def test_blockers(self):
        report = run(
            [
                row("a", path="native"),
                row("b", status="timeout"),
                row("c", status="invalid"),
            ]
        )
        self.assertFalse(report["hot"])
        self.assertEqual(set(report["blocked"]), {"a", "b"})
        self.assertIn("c", report["invalid"])

    def test_family_and_leader(self):
        report = run(
            [row("a", delta=1), row("b", "BA", 4), row("c", delta=-8, family="join")]
        )
        self.assertIn("P:family", report["hot"]["b"])
        self.assertIn("X:leader", report["hot"]["c"])

    def test_missing_window(self):
        report = run([row("a", times={"E": [20, 40]})])
        self.assertIn("E:gap", report["hot"]["a"])
        self.assertEqual(report["missing"]["a"], ["P", "X"])

    def test_deterministic_controls(self):
        rows = [row(str(i)) for i in range(10)]
        report = run(rows)
        self.assertEqual(report, run(rows[::-1]))
        self.assertEqual(len(report["direct_only"]), 9)

    def test_bad_inventory(self):
        with self.assertRaises(ValueError):
            run([row("a"), row("a")])
        with self.assertRaises(ValueError):
            screen([], ["q"], {}, 1, 17)

    def test_tier_boundary(self):
        bands = {w: [[100, 3], [None, 10]] for w in "EPX"}
        r = row("a", times={"E": [100, 105], "P": [99, 104], "X": [0, 12]})
        reasons = screen([r], ["a"], bands, 1, 17)["hot"]["a"]
        self.assertNotIn("E:gap", reasons)
        self.assertIn("P:gap", reasons)
        self.assertNotIn("X:ratio", reasons)
        self.assertIn("X:gap", reasons)
        with self.assertRaises(ValueError):
            screen([r], ["a"], bands, 11, 17)
