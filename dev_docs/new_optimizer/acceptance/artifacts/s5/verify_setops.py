#!/usr/bin/env python3
"""Record source-bound validation for the current S5 coverage increment."""

import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import time


ROOT = Path(__file__).resolve().parents[5]
OUTPUT = Path(__file__).resolve().parent
PREFIX = sys.argv[1] if len(sys.argv) > 1 else "setops"
SUMMARY = OUTPUT / f"{PREFIX}_verification.json"


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def git(*args):
    return subprocess.check_output(["git", *args], cwd=ROOT, text=True).splitlines()


def source_paths():
    changed = git("diff", "--name-only")
    added = git("ls-files", "--others", "--exclude-standard", "src", "test/optimizer", "extension")
    return sorted({path for path in changed + added if path.startswith(("src/", "test/optimizer/", "extension/"))})


def main():
    if SUMMARY.exists():
        raise SystemExit(f"Preserving existing evidence: {SUMMARY}; choose a new prefix")
    paths = source_paths()
    binary = ROOT / "build/reldebug/test/unittest"
    format_files = OUTPUT / f"{PREFIX}_format_files.txt"
    format_files.write_text("\n".join(path for path in paths if path.endswith((".cpp", ".hpp", ".test"))) + "\n")
    record = {
        "status": "running",
        "base": git("rev-parse", "HEAD")[0],
        "sources": {path: digest(ROOT / path) for path in paths},
        "binary_sha256": digest(binary),
        "runtimes": {
            path: digest(ROOT / path) for path in ["build/reldebug/src/libduckdb.so", "build/reldebug/duckdb"]
        },
        "verifier_sha256": digest(Path(__file__).resolve()),
        "checks": {},
    }
    environment = os.environ.copy()
    for name in ("http_proxy", "HTTP_PROXY", "https_proxy", "HTTPS_PROXY", "all_proxy", "ALL_PROXY"):
        environment.pop(name, None)
    native_files = [
        "test/sql/setops/*",
        "test/optimizer/setop_all_aggregate.test",
        "test/optimizer/setop_all_aggregate_estimates.test",
        "test/optimizer/setop_all_aggregate_correlated_collation.test",
        "test/sql/filter/test_throwing_filter_pushdown.test",
        "[multi_file_metadata]",
        "[source_cardinality_bounds]",
        "Multi-file wrapping*",
        "Resolve partition columns for table functions without projection pushdown",
        "test/optimizer/partitioned_execution_coverage.test",
        "test/sql/copy/parquet/union_by_name_hive_partitioning.test",
        "test/sql/copy/parquet/parquet_hive.test",
        "test/sql/copy/parquet/parquet_hive_column_alias.test",
        "test/sql/copy/parquet/parquet_union_by_name.test",
        "test/sql/aggregate/aggregates/test_perfect_ht.test",
        "test/sql/aggregate/group/perfect_hash_max_values.test",
        "test/sql/aggregate/aggregates/test_order_by_aggregate.test",
        "test/sql/aggregate/aggregates/test_filter_clause_sharing.test",
        "test/sql/topn/test_top_n_lists.test",
        "test/sql/topn/test_top_n_nulls_small.test",
        "test/sql/types/list/recursive_unnest.test",
        "test/sql/types/list/unnest_array.test",
        "test/sql/types/list/unnest_null_empty.test",
        "test/sql/join/full_outer/test_full_outer_join.test",
        "test/sql/join/full_outer/test_full_outer_join_inequality.test",
    ]
    commands = [
        (
            "format",
            [
                str(ROOT / ".cache/prepare-venv/bin/python"),
                "scripts/format.py",
                "--noconfirm",
                "--skip-typos",
                "--files-from",
                str(format_files),
            ],
        ),
        ("diff", ["git", "diff", "--check", "--", ".", ":!dev_docs/new_optimizer/acceptance/artifacts"]),
        ("cbo", [str(binary), "[cbo]"]),
        ("warnings", [str(binary), "test/optimizer/cbo/*", "--test-config", "test/configs/warnings_as_errors.json"]),
        ("disabled", [str(binary), "test/optimizer/cbo/*", "--test-config", "test/configs/disable_optimizer.json"]),
        ("native_enabled", [str(binary), ",".join(native_files), "--test-config", str(OUTPUT / "cbo_enabled.json")]),
        (
            "default",
            [
                "python3",
                "scripts/ci/run_tests.py",
                "--workers",
                "8",
                "--batch-size",
                "10",
                "--batch-timeout",
                "600",
                "--timeout-policy",
                "fail",
                "--max-retries",
                "0",
                str(binary),
            ],
        ),
    ]
    for name, command in commands:
        SUMMARY.write_text(json.dumps(record, indent=2) + "\n")
        start = time.monotonic()
        log = OUTPUT / f"{PREFIX}_{name}.log"
        with log.open("w") as stream:
            result = subprocess.run(command, cwd=ROOT, env=environment, stdout=stream, stderr=subprocess.STDOUT)
        summaries = [
            line
            for line in log.read_text(errors="replace").splitlines()
            if "All tests passed" in line or "ran tests:" in line
        ]
        record["checks"][name] = {
            "command": command,
            "exit_code": result.returncode,
            "elapsed_seconds": round(time.monotonic() - start, 2),
            "summaries": summaries,
        }
        print(name, result.returncode, summaries, flush=True)
    record["sources_unchanged"] = paths == source_paths() and all(
        digest(ROOT / path) == expected for path, expected in record["sources"].items()
    )
    record["binary_unchanged"] = digest(binary) == record["binary_sha256"]
    record["runtimes_unchanged"] = all(digest(ROOT / path) == expected for path, expected in record["runtimes"].items())
    passed = all(check["exit_code"] == 0 for check in record["checks"].values())
    passed = passed and record["sources_unchanged"] and record["binary_unchanged"] and record["runtimes_unchanged"]
    record["status"] = "passed" if passed else "failed"
    SUMMARY.write_text(json.dumps(record, indent=2) + "\n")
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
