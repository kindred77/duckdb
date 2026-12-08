#!/usr/bin/env python3
"""Record source-bound validation for the current S5 coverage increment."""

import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import time


sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from source_identity import source_fingerprints, source_paths as collect_source_paths
from runtime_identity import runtime_fingerprints

ROOT = Path(__file__).resolve().parents[5]
OUTPUT = Path(__file__).resolve().parent
PREFIX = sys.argv[1] if len(sys.argv) > 1 else "setops"
SUMMARY = OUTPUT / f"{PREFIX}_verification.json"


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def git(*args):
    return subprocess.check_output(["git", *args], cwd=ROOT, text=True).splitlines()


def source_paths():
    return collect_source_paths(ROOT)


def main():
    if SUMMARY.exists():
        raise SystemExit(f"Preserving existing evidence: {SUMMARY}; choose a new prefix")
    if hasattr(os, "sched_getaffinity"):
        os.sched_setaffinity(0, sorted(os.sched_getaffinity(0))[:2])
    paths = source_paths()
    binary = ROOT / "build/reldebug/test/unittest"
    format_files = OUTPUT / f"{PREFIX}_format_files.txt"
    format_files.write_text(
        "\n".join(
            path
            for path in paths
            if (ROOT / path).is_file()
            and path.startswith(("src/", "test/optimizer/", "extension/"))
            and path.endswith((".cpp", ".hpp", ".test"))
        )
        + "\n"
    )
    record = {
        "status": "running",
        "base": git("rev-parse", "HEAD")[0],
        "sources": source_fingerprints(ROOT),
        "binary_sha256": digest(binary),
        "runtimes": runtime_fingerprints(ROOT),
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
    runner = [str(binary), "--workers", "1", "--max-retries", "0", "--max-threads", "2"]
    commands = [
        (
            "format",
            [
                str(ROOT / ".cache/prepare-venv/bin/python"),
                "scripts/format.py",
                "--noconfirm",
                "--skip-typos",
                "-j1",
                "--files-from",
                str(format_files),
            ],
        ),
        ("diff", ["git", "diff", "--check", "--", ".", ":!dev_docs/new_optimizer/acceptance/artifacts"]),
        ("cbo", [*runner, "[cbo]"]),
        ("warnings", [*runner, "test/optimizer/cbo/*", "--test-config", "test/configs/warnings_as_errors.json"]),
        ("disabled", [*runner, "test/optimizer/cbo/*", "--test-config", "test/configs/disable_optimizer.json"]),
        ("native_enabled", [*runner, ",".join(native_files), "--test-config", str(OUTPUT / "cbo_enabled.json")]),
        ("default", runner),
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
    record["sources_unchanged"] = source_fingerprints(ROOT) == record["sources"]
    record["binary_unchanged"] = digest(binary) == record["binary_sha256"]
    record["runtimes_unchanged"] = runtime_fingerprints(ROOT) == record["runtimes"]
    passed = all(check["exit_code"] == 0 for check in record["checks"].values())
    passed = passed and record["sources_unchanged"] and record["binary_unchanged"] and record["runtimes_unchanged"]
    record["status"] = "passed" if passed else "failed"
    SUMMARY.write_text(json.dumps(record, indent=2) + "\n")
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
