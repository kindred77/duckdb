#!/usr/bin/env python3
"""Record source-bound validation for the current S5 coverage increment."""

import json
import os
from pathlib import Path
import subprocess
import sys
import time


VALIDATION = Path(__file__).resolve().parents[4] / "validation"
sys.path.insert(0, str(VALIDATION))
from source_identity import (
    digest,
    source_fingerprints,
    source_paths as collect_source_paths,
)
from runtime_identity import runtime_fingerprints


ROOT = Path(__file__).resolve().parents[5]
OUTPUT = ROOT / "build/new_optimizer/s5"
CONFIG = Path(__file__).with_name("cbo_enabled.json")
PREFIX = sys.argv[1] if len(sys.argv) > 1 else "setops"
SUMMARY = OUTPUT / f"{PREFIX}_verification.json"


def git(*args):
    return subprocess.check_output(["git", *args], cwd=ROOT, text=True).splitlines()


def source_paths():
    return collect_source_paths(ROOT)


def main():
    OUTPUT.mkdir(parents=True, exist_ok=True)
    if SUMMARY.exists():
        raise SystemExit(
            f"Preserving existing evidence: {SUMMARY}; choose a new prefix"
        )
    validation_workers = int(os.environ.get("CBO_VALIDATION_WORKERS", "1"))
    if validation_workers not in (1, 2):
        raise ValueError("CBO_VALIDATION_WORKERS must be 1 or 2 on this host")
    p0_regressions = os.environ.get("CBO_P0_REGRESSIONS", "0")
    if p0_regressions not in ("0", "1"):
        raise ValueError("CBO_P0_REGRESSIONS must be 0 or 1")
    p0_regressions = p0_regressions == "1"
    execution_affinity = None
    if hasattr(os, "sched_getaffinity"):
        execution_affinity = sorted(os.sched_getaffinity(0))[:2]
        os.sched_setaffinity(0, execution_affinity)
    paths = source_paths()
    binary = ROOT / "build/reldebug/test/unittest"
    format_files = OUTPUT / f"{PREFIX}_format_files.txt"
    format_files.write_text(
        "\n".join(
            path
            for path in paths
            if (ROOT / path).is_file()
            and path.startswith(
                (
                    "src/",
                    "test/optimizer/",
                    "extension/",
                    "test/api/test_shared_transaction_concurrency.cpp",
                )
            )
            and path.endswith((".cpp", ".hpp", ".test"))
        )
        + "\n"
    )
    record = {
        "status": "running",
        "base": git("rev-parse", "HEAD")[0],
        "execution_affinity": execution_affinity,
        "validation_workers": validation_workers,
        "p0_regressions": p0_regressions,
        "source_manifest": "all tracked and non-ignored additions outside dev_docs; deleted inputs are null",
        "sources": source_fingerprints(ROOT),
        "source_collector_sha256": digest(
            VALIDATION / "source_identity.py"
        ),
        "binary_sha256": digest(binary),
        "runtimes": runtime_fingerprints(ROOT),
        "runtime_collector_sha256": digest(
            VALIDATION / "runtime_identity.py"
        ),
        "verifier_sha256": digest(Path(__file__).resolve()),
        "validation_config_sha256": digest(CONFIG),
        "checks": {},
    }
    environment = os.environ.copy()
    for name in (
        "http_proxy",
        "HTTP_PROXY",
        "https_proxy",
        "HTTPS_PROXY",
        "all_proxy",
        "ALL_PROXY",
    ):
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
    runner = [
        str(binary),
        "--workers",
        str(validation_workers),
        "--max-retries",
        "0",
        "--max-test-threads",
        "2",
    ]
    limited_runner = [*runner, "--max-threads", "2"]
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
        (
            "diff",
            [
                "git",
                "diff",
                "--check",
                "--",
                ".",
            ],
        ),
        ("cbo", [*limited_runner, "[cbo]"]),
        (
            "warnings",
            [
                *limited_runner,
                "test/optimizer/cbo/*",
                "--test-config",
                "test/configs/warnings_as_errors.json",
            ],
        ),
        (
            "disabled",
            [
                *limited_runner,
                "test/optimizer/cbo/*",
                "--test-config",
                "test/configs/disable_optimizer.json",
            ],
        ),
        (
            "native_enabled",
            [
                *limited_runner,
                *native_files,
                "--test-config",
                str(CONFIG),
            ],
        ),
        (
            "default",
            [
                *runner,
                "--batch-size",
                "10",
                "--batch-timeout",
                "600",
                "--timeout-policy",
                "fail",
            ],
        ),
    ]
    if p0_regressions:
        critical = [
            ("p0_drop_version", [*runner, "[shared_replace_drop]"]),
            ("p0_late_drop", [*runner, "[shared_transaction_late_drop]"]),
            (
                "p0_transactions",
                [*runner, "[transaction]", "test/sql/transactions/*.test"],
            ),
            (
                "p0_catalog",
                [
                    *runner,
                    "test/sql/catalog/*.test",
                    "test/sql/alter/*.test",
                    "test/sql/constraints/foreignkey/*.test",
                ],
            ),
        ]
        critical.extend(
            (
                f"p0_concurrent_{index}",
                [*runner, "Concurrent writes on a shared transaction"],
            )
            for index in range(3)
        )
        commands = [*commands[:2], *critical, *commands[2:]]
    record["planned_checks"] = [name for name, _ in commands]
    for name, command in commands:
        SUMMARY.write_text(json.dumps(record, indent=2) + "\n")
        start = time.monotonic()
        log = OUTPUT / f"{PREFIX}_{name}.log"
        with log.open("w") as stream:
            result = subprocess.run(
                command,
                cwd=ROOT,
                env=environment,
                stdout=stream,
                stderr=subprocess.STDOUT,
            )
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
        if result.returncode and (name.startswith("p0_") or name in ("format", "diff")):
            record["stopped_after_failed_check"] = name
            break
    record["sources_unchanged"] = source_fingerprints(ROOT) == record["sources"]
    record["execution_affinity_unchanged"] = (
        execution_affinity is None
        or sorted(os.sched_getaffinity(0)) == execution_affinity
    )
    record["verifier_unchanged"] = (
        digest(Path(__file__).resolve()) == record["verifier_sha256"]
    )
    record["source_collector_unchanged"] = (
        digest(VALIDATION / "source_identity.py")
        == record["source_collector_sha256"]
    )
    record["validation_config_unchanged"] = (
        digest(CONFIG) == record["validation_config_sha256"]
    )
    record["binary_unchanged"] = digest(binary) == record["binary_sha256"]
    try:
        record["runtimes_unchanged"] = runtime_fingerprints(ROOT) == record["runtimes"]
    except OSError as error:
        record["runtimes_unchanged"] = False
        record["runtime_identity_error"] = str(error)
    record["runtime_collector_unchanged"] = (
        digest(VALIDATION / "runtime_identity.py")
        == record["runtime_collector_sha256"]
    )
    record["all_planned_checks_completed"] = len(record["checks"]) == len(commands)
    passed = record["all_planned_checks_completed"] and all(
        check["exit_code"] == 0 for check in record["checks"].values()
    )
    passed = passed and all(
        record[key]
        for key in (
            "sources_unchanged",
            "execution_affinity_unchanged",
            "binary_unchanged",
            "runtimes_unchanged",
            "verifier_unchanged",
            "source_collector_unchanged",
            "validation_config_unchanged",
            "runtime_collector_unchanged",
        )
    )
    record["status"] = "passed" if passed else "failed"
    SUMMARY.write_text(json.dumps(record, indent=2) + "\n")
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
