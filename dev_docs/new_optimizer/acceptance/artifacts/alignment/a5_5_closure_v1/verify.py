import argparse
import hashlib
import json
from pathlib import Path
import re


def digest(path):
    value = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(chunk)
    return value.hexdigest()


def read_json(path):
    return json.loads(path.read_text())


def main():
    parser = argparse.ArgumentParser(
        description="Verify A5.5 closure evidence identity, not rerun behavior tests."
    )
    parser.add_argument("--workspace", type=Path, required=True)
    parser.add_argument("--reference-root", type=Path, required=True)
    args = parser.parse_args()
    directory = Path(__file__).resolve().parent
    root = directory.parents[5]
    evidence = read_json(directory / "result.json")
    identity = read_json(directory / evidence["identity"])
    for kind, expected in [("source", 159), ("runtime", 7), ("reference", 21)]:
        assert len(identity[kind]) == expected, kind
        base = args.reference_root if kind == "reference" else root
        for entry in identity[kind]:
            assert digest(base / entry["path"]) == entry["sha256"], entry["path"]
    preserved = read_json(args.workspace / "preservation.json")
    assert len(preserved) == identity["original_paths_preserved"] == 43
    for name, expected in preserved.items():
        assert digest(root / name) == expected, name
    full = read_json(directory / evidence["runtime_evidence"])["full_cbo"]
    result = read_json(args.workspace / "stage_time_full/tests_result.json")
    assert {key: full[key] for key in result} == result
    assert result["returncode"] == 0 and not result["thermal_abort"]
    assert result["command"] == [
        "build/reldebug/test/unittest",
        "--workers",
        "1",
        "--max-retries",
        "0",
        "--max-threads",
        "2",
        "[cbo]",
    ]
    log = args.workspace / "stage_time_full/tests.log"
    assert digest(log) == full["tests_log_sha256"]
    assert "ran tests: 612 passed, 0 skipped in 134s" in log.read_text()
    sources = [
        root / "test/optimizer" / name
        for name in [
            "cbo_search_engine.cpp",
            "cbo_scheduler.cpp",
            "cbo_optimizer.cpp",
            "cbo_plan_selection.cpp",
        ]
    ]
    registered = {}
    for source in sources:
        for name, tags in re.findall(
            r'TEST_CASE\(\s*"([^"]+)",\s*"([^"]+)"\)', source.read_text()
        ):
            assert name not in registered, name
            registered[name] = tags
    for row in evidence["requirements"]:
        assert row["status"] == "verified"
        for name in row["tests"]:
            assert name in registered and "[cbo]" in registered[name], name
    for red in evidence["historical_red_evidence"]:
        saved = read_json(directory / red["artifact"])
        log = args.workspace / red["workspace"] / "tests.log"
        assert saved["red"]["returncode"] != 0 and not saved["red"]["thermal_abort"]
        assert saved["red_failed_tests"] == red["failed_tests"]
        assert saved["red_failed_checks"] == red["failed_checks"]
        assert digest(log) == saved["red"]["tests_log_sha256"]
        text = log.read_text()
        assert f"Catch exit code {red['failed_checks']}" in text
        assert f"{red['failed_tests']} failed" in text
    header = (root / "src/include/duckdb/optimizer/cbo/search_engine.hpp").read_text()
    assert not re.search(r"OptimizeStages\([^;]*vector<SearchStageId>", header)
    assert (
        "bool stopped"
        not in (
            root / "src/include/duckdb/optimizer/cbo/search_scheduler.hpp"
        ).read_text()
    )
    print(
        "Identity159/7/21 and43 preserved paths match; current full612 result and five functional RED logs verified."
    )
    print(
        f"{len(evidence['requirements'])} documented audit rows reference registered CBO tests; no behavior tests rerun."
    )


if __name__ == "__main__":
    main()
