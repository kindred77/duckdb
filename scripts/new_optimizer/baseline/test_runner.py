"""Checks for the S0 evidence collector; no DuckDB executable is required."""

import importlib.util
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location("run_baseline", Path(__file__).with_name("run_baseline.py"))
collector = importlib.util.module_from_spec(spec)
spec.loader.exec_module(collector)
expected_rows = collector.expected_rows
metric = collector.metric
parse_json_stream = collector.parse_json_stream
verify_results = collector.verify_results


class CollectorTests(unittest.TestCase):
    def test_multiple_cli_json_results(self):
        self.assertEqual(parse_json_stream('[]\n[{"answer":42}]\n'), [[], [{"answer": 42}]])

    def test_cli_error_is_not_ignored(self):
        with self.assertRaises(ValueError):
            parse_json_stream('Error: failed\n[{"answer":42}]')

    def test_missing_metric_is_not_zero(self):
        with self.assertRaises(KeyError):
            metric({"query": {"total_time": 0.01}}, "optimizer.total_time")

    def test_nested_and_flat_profile_metrics(self):
        self.assertEqual(metric({"query": {"total_time": 0.01}}, "query.total_time"), 0.01)
        self.assertEqual(metric({"query.total_time": 0.02}, "query.total_time"), 0.02)

    def test_wrong_result_and_missing_run_fail(self):
        expected = [{"answer": 42}]
        with self.assertRaises(ValueError):
            verify_results([[{"answer": 41}]], expected, 1)
        with self.assertRaises(ValueError):
            verify_results([[{"answer": 42}]], expected, 2)

    def test_success_call_does_not_count_as_query(self):
        verify_results([[{"Success": True}], [{"answer": 42}]], [{"answer": 42}], 1)

    def test_hugeint_json_string_is_compared_as_exact_integer(self):
        verify_results([[{"total": "100610"}]], [{"total": 100610}], 1, {"total"})

    def test_integer_string_conversion_is_not_applied_to_other_columns(self):
        with self.assertRaises(ValueError):
            verify_results([[{"total": "100610"}]], [{"total": 100610}], 1)
        for value in ("1.0", "01", "1e3"):
            with self.assertRaises(ValueError):
                verify_results([[{"total": value}]], [{"total": 1}], 1, {"total"})

    def test_native_schema_must_match_before_integer_conversion(self):
        rows = [{"column_name": "total", "column_type": "HUGEINT"}]
        self.assertEqual(collector.verify_schema(rows, {"total": "HUGEINT"}), {"total"})
        with self.assertRaises(ValueError):
            collector.verify_schema(rows, {"total": "VARCHAR"})

    def test_arithmetic_oracles(self):
        self.assertEqual(expected_rows("filter"), [{"n": 2000, "total": 100610}])
        self.assertEqual(expected_rows("small_range"), [{"n": 496}])
        self.assertEqual(expected_rows("interval"), [{"n": 4994}])
        self.assertEqual(expected_rows("cte"), [{"n": 1000, "total": 19998380}])

    def test_profiling_command_avoids_deprecated_mode_and_quotes_path(self):
        command = collector.profiling_command("a'b.json")
        self.assertNotIn("mode=", command)
        self.assertIn("save_location='a''b.json'", command)

    def test_cli_does_not_load_user_init(self):
        result = subprocess.CompletedProcess([], 0, stdout="[]", stderr="")
        with tempfile.TemporaryDirectory() as directory:
            with patch.object(collector.subprocess, "run", return_value=result) as run:
                collector.run_cli(Path("duckdb.exe"), Path("db"), "SELECT 1;", Path(directory) / "run")
            self.assertIn("-no-init", run.call_args.args[0])
            self.assertIn("-no-agent", run.call_args.args[0])

    def test_timeout_preserves_partial_output(self):
        error = subprocess.TimeoutExpired("duckdb", 120, output=b"partial stdout", stderr=b"partial stderr")
        with tempfile.TemporaryDirectory() as directory:
            prefix = Path(directory) / "run"
            with patch.object(collector.subprocess, "run", side_effect=error):
                with self.assertRaises(RuntimeError):
                    collector.run_cli(Path("duckdb.exe"), Path("db"), "SELECT 1;", prefix)
            self.assertEqual(prefix.with_suffix(".stdout.json").read_text(), "partial stdout")
            self.assertEqual(prefix.with_suffix(".stderr.txt").read_text(), "partial stderr")


if __name__ == "__main__":
    unittest.main()
