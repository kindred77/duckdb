import unittest

from .direct import family, read_direct


class DirectTest(unittest.TestCase):
    def test_family(self):
        self.assertEqual(family("select 'join' from t /* union */ group by 1"), "group")
        self.assertEqual(family("select * from a LEFT OUTER JOIN b using(i)"), "outer")

    def read(self, a, b):
        return read_direct(
            ["Q01 B " + b, "Q01 A " + a], [dict(id="Q01", order="BA", family="top")]
        )[0]

    def test_order_and_budget(self):
        row = self.read("10 4 3 1 -1 2 equal", "16 9 5 2 2 2 first")
        self.assertEqual(row["times"], {"E": [10, 16], "P": [4, 9], "X": [3, 5]})
        self.assertEqual(row["risks"], ["budget"])
        self.assertEqual(row["status"], "ok")

    def test_fallback_and_failure(self):
        for b in (
            "16 9 5 1 -1 2 first",
            "16 -1 -1 0 -1 -1 error",
            "16 9 5 2 1 2 first",
        ):
            self.assertNotEqual(self.read("10 4 3 1 -1 2 equal", b)["status"], "ok")
        self.assertNotEqual(
            self.read("10 4 3 1 -1 2 check_values", "16 9 5 2 0 2 first")["status"],
            "ok",
        )

    def test_partial_timing(self):
        row = self.read("10 -1 -1 1 -1 2 equal", "16 9 5 2 0 2 first")
        self.assertEqual(row["times"], {"E": [10, 16]})
        with self.assertRaises(ValueError):
            self.read("10 9 3 1 -1 2 equal", "16 9 5 2 0 2 first")

    def test_swap_interval(self):
        from .direct import invalid_pairs

        raw = b"Q1 A\nQ1 B\nQ2 B\nQ2 A\nQ3 A\nQ3 B\n"
        self.assertEqual(invalid_pairs(raw, [{"invalid_bytes": [13, 13]}]), {"Q2"})
        self.assertEqual(invalid_pairs(raw, [{"invalid_bytes": [9, 17]}]), {"Q1", "Q2"})

    def test_limited_winners(self):
        for code, risk in (
            (4, "stage_limit"),
            (6, "cost_threshold"),
            (7, "stage_timeout"),
        ):
            row = self.read("10 4 3 1 -1 2 equal", f"16 9 5 2 {code} 2 first")
            self.assertEqual(row["status"], "ok")
            self.assertEqual(row["risks"], [risk])

    def test_swap_does_not_hide_failure(self):
        row = read_direct(
            ["Q01 B 16 9 5 2 2 -1 error", "Q01 A 10 4 3 1 -1 2 first"],
            [dict(id="Q01", order="BA", family="top")],
            {"Q01"},
        )[0]
        self.assertTrue(row["contaminated"])
        self.assertIn("B:error", row["status"])
