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
