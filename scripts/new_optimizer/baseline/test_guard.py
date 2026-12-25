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

    def test_wait_restarts_the_entire_idle_window(self):
        changed = dict(self.base, pswpin=8)
        with patch.object(guard.time, "sleep") as sleep:
            samples = iter([self.base, changed, changed, changed])
            self.assertEqual(guard.wait_for_idle(lambda: next(samples), 2, 3), changed)
            self.assertEqual(sleep.call_count, 3)

    def test_wait_stops_before_submission(self):
        with patch.object(guard.time, "sleep"):
            samples = iter([self.base, dict(self.base, pswpout=6), self.base])
            with self.assertRaisesRegex(RuntimeError, "Swap activity"):
                guard.wait_for_idle(lambda: next(samples), 2, 2)
            samples = iter([self.base, dict(self.base, temps={"core": 90000})])
            with self.assertRaisesRegex(RuntimeError, "temperature"):
                guard.wait_for_idle(lambda: next(samples), 2, 5)

    def test_idle_reads_are_bounded_and_excluded_from_execution(self):
        start = dict(self.base, pressure_us=100)
        end = dict(start, pswpin=71)
        with patch.object(guard.time, "sleep"), patch.object(
            guard.os, "sysconf", return_value=4096
        ):
            samples = iter([start, dict(start, pswpin=20), end])
            self.assertEqual(
                guard.wait_for_idle(lambda: next(samples), 2, 2, idle_reads=True), end
            )
            for bad in (
                dict(end, pswpin=72),
                dict(end, pswpout=6),
                dict(end, pressure_us=101),
            ):
                samples = iter([start, end, bad])
                with self.assertRaisesRegex(RuntimeError, "Swap activity"):
                    guard.wait_for_idle(lambda: next(samples), 2, 2, idle_reads=True)
            with self.assertRaisesRegex(RuntimeError, "Swap activity"):
                guard.check(dict(end, pswpin=72), end, 0)

    def test_diagnostic_reads_require_quiet_host_and_unswapped_child(self):
        start = dict(self.base, pressure_us=12)
        sample = dict(start, VmSwap=0, pswpin=71)
        with patch.object(guard.os, "sysconf", return_value=4096):
            self.assertTrue(guard.background_read(start, sample, 2))
            self.assertFalse(guard.background_read(start, sample, 3))
            for update in (
                dict(pswpin=72),
                dict(pswpout=6),
                dict(pressure_us=13),
                dict(VmSwap=4),
            ):
                self.assertFalse(
                    guard.background_read(start, dict(sample, **update), 1)
                )
            self.assertFalse(guard.background_read(start, dict(start, pswpin=8), 1))

    def test_diagnostic_batch_logs_reads_and_still_aborts_on_sustained_activity(self):
        for reads, abort in (([1, 1], False), ([1, 2, 3], True)):
            with self.subTest(reads=reads), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                schedule = root / "schedule"
                schedule.touch()
                samples = [self.base.copy()] + [
                    dict(self.base, pswpin=7 + n, VmSwap=0) for n in reads
                ]
                log = io.StringIO()
                with patch.object(guard, "snapshot", side_effect=samples), patch.object(
                    guard.subprocess, "Popen"
                ) as launch, patch.object(
                    Path, "read_text", return_value="some total=12"
                ):
                    child = launch.return_value
                    child.poll.side_effect = [None] * len(reads) + (
                        [None] if abort else [0, 0]
                    )
                    child.returncode = 0
                    if abort:
                        with self.assertRaisesRegex(RuntimeError, "Swap activity"):
                            guard.run(
                                root, [], schedule, log, idle=0, diagnostic_reads=True
                            )
                        child.kill.assert_called_once()
                    else:
                        self.assertEqual(
                            guard.run(
                                root, [], schedule, log, idle=0, diagnostic_reads=True
                            ),
                            0,
                        )
                        child.kill.assert_not_called()
                    self.assertEqual(
                        log.getvalue().count('"background_read_bytes"'),
                        2 if abort else 1,
                    )
