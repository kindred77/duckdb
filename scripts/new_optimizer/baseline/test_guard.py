import io
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

from . import guard


class GuardTest(unittest.TestCase):
    def setUp(self):
        self.base = dict(
            temps={"core": 42000},
            MemAvailable=26 * 1024**2,
            free=150 * 1024**3,
            pswpin=7,
            pswpout=5,
        )

    def test_limits(self):
        guard.check(self.base, None, 0)
        hot = dict(self.base, temps={"core": 90000})
        guard.check(hot, self.base, 1)
        with self.assertRaises(RuntimeError):
            guard.check(hot, None, 0)
        for sample in (
            hot,
            dict(self.base, VmHWM=22 * 1024**2),
            dict(self.base, MemAvailable=1),
            dict(self.base, free=1),
            dict(self.base, pswpin=8),
            dict(self.base, VmSwap=4),
        ):
            with self.assertRaises(RuntimeError):
                guard.check(sample, self.base, 5)

    def test_abort_reaps_child(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            schedule = root / "schedule"
            schedule.touch()
            log = io.StringIO()
            with patch.object(
                guard, "snapshot", side_effect=[self.base, dict(self.base, pswpout=6)]
            ):
                with self.assertRaisesRegex(RuntimeError, "Swap activity"):
                    guard.run(
                        root,
                        [sys.executable, "-c", "import time; time.sleep(10)"],
                        schedule,
                        log,
                        idle=0,
                    )
            self.assertIn('"exit": -9', log.getvalue())

    def test_direct_only_isolates_host_activity(self):
        guard.check(dict(self.base, pswpout=6), self.base, 0, isolate_host_swap=True)
        with self.assertRaises(RuntimeError):
            guard.check(dict(self.base, VmSwap=1), self.base, 0, isolate_host_swap=True)
