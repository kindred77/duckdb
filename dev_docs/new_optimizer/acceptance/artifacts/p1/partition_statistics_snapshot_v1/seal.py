"""Verify the completed metadata tests and publish a small evidence capsule."""

import hashlib
import json
from pathlib import Path
import re
import shutil

ROOT = Path.cwd()
WORK = ROOT / "build/cbo-progress/top_key_capture_v1"
OUT = ROOT / "dev_docs/new_optimizer/acceptance/artifacts/p1/partition_statistics_snapshot_v1"
FLAGS = (
    "sources_unchanged",
    "runtimes_unchanged",
    "driver_unchanged",
    "affinity_unchanged",
    "all_planned_checks_completed",
)


def digest(path):
    checksum = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            checksum.update(block)
    return checksum.hexdigest()


def read(name):
    return json.loads((WORK / name / "summary.json").read_text())


red = read("partition_snapshot_red")
first = read("partition_snapshot_green")
green = read("partition_snapshot_green2")
assert all(red[key] and green[key] for key in FLAGS)
assert red["checks"]["snapshot"]["exit_code"] == 1
assert "0 passed, 5 failed, 0 skipped" in red["checks"]["snapshot"]["summaries"][0]
assert green["status"] == "passed"
assert all(check["exit_code"] == 0 for check in green["checks"].values())
counts = {"snapshot": 5, "partition_filter": 6, "cbo_statistics": 13}
for name, count in counts.items():
    assert f"{count} passed, 0 skipped" in green["checks"][name]["summaries"][0]
source_delta = sorted(
    path
    for path in set(red["sources"]) | set(green["sources"])
    if red["sources"].get(path) != green["sources"].get(path)
)
assert source_delta == [
    "src/optimizer/partition_statistics_snapshot.cpp",
    "test/optimizer/partition_filter_statistics.cpp",
]
fixture_delta = sorted(
    path
    for path in set(first["sources"]) | set(green["sources"])
    if first["sources"].get(path) != green["sources"].get(path)
)
assert fixture_delta == ["test/optimizer/partition_filter_statistics.cpp"]
assert first["checks"]["snapshot"]["exit_code"] == 1
assert "4 passed, 1 failed" in first["checks"]["snapshot"]["summaries"][0]
assert (
    digest(WORK / "partition_snapshot_red/stub.cpp")
    == red["sources"]["src/optimizer/partition_statistics_snapshot.cpp"]
)

# Verify fresh loader evidence for each command, not just the cumulative union.
previous_traces = set()
loads = {}
for name, check in green["checks"].items():
    fresh = set(check["loader_trace_sha256"]) - previous_traces
    assert fresh
    loaded = set()
    for filename in fresh:
        path = WORK / "partition_snapshot_green2" / filename
        assert digest(path) == check["loader_trace_sha256"][filename]
        for match in re.finditer(r"calling init:\s*(\S+)", path.read_text(errors="replace")):
            target = Path(match.group(1))
            if target.is_absolute() and str(target).startswith(str(ROOT / "build/reldebug") + "/"):
                loaded.add(str(target.resolve().relative_to(ROOT)))
    assert loaded <= set(green["runtimes"])
    assert "build/reldebug/extension/test/test.duckdb_extension" in loaded
    assert "build/reldebug/test/extension/duckdb_tests.duckdb_extension" in loaded
    loads[name] = sorted(loaded)
    previous_traces.update(fresh)

products = [
    "src/include/duckdb/optimizer/partition_statistics_snapshot.hpp",
    "src/optimizer/partition_statistics_snapshot.cpp",
    "src/optimizer/CMakeLists.txt",
    "test/optimizer/partition_filter_statistics.cpp",
]
for name in products:
    assert digest(ROOT / name) == green["sources"][name]
for name in ("partition_snapshot_red.py", "partition_snapshot_green2.py"):
    expected = red if name.endswith("red.py") else green
    assert digest(WORK / name) == expected["driver_sha256"]

assert not OUT.exists()
OUT.mkdir(parents=True)
copies = {
    WORK / "partition_snapshot_red.py": "red_driver.py",
    WORK / "partition_snapshot_green2.py": "green_driver.py",
    WORK / "partition_snapshot_red/stub.cpp": "red_stub.cpp",
    Path(__file__): "seal.py",
}
for path, name in copies.items():
    shutil.copyfile(path, OUT / name)
raw_paths = []
for name in ("partition_snapshot_red", "partition_snapshot_green", "partition_snapshot_green2"):
    raw_paths.extend(path for path in (WORK / name).iterdir() if path.is_file())
for name in (
    "partition_snapshot_red_build",
    "partition_snapshot_red_build2",
    "partition_snapshot_red_build3",
    "partition_snapshot_green_build",
    "partition_snapshot_green_build2",
):
    raw_paths.extend(path for path in (WORK / name).iterdir() if path.is_file())
result = {
    "status": "owned_partition_column_metadata_component_verified",
    "product_cost_or_ranking_changed": False,
    "full_p1_gate_closed": False,
    "scope": "Pure conversion of an already enumerated partition list into owned column metadata, preserving physical positions and provider qualifiers. Not source enumeration, execution arrival, or semantic pruning authority.",
    "counts": {**counts, "total_passed": sum(counts.values()), "expected_red_failures": 5},
    "identity": {key: green[key] for key in FLAGS},
    "actual_loaded_build_runtimes_per_command": loads,
    "runtime_sha256": green["runtimes"],
    "product_materials": {name: green["sources"][name] for name in products},
    "source_delta_from_red": source_delta,
    "source_manifest_digest": hashlib.sha256(
        json.dumps(green["sources"], sort_keys=True, separators=(",", ":")).encode()
    ).hexdigest(),
    "identity_provider_sha256": {
        path: green["sources"][path]
        for path in (
            "dev_docs/new_optimizer/acceptance/source_identity.py",
            "dev_docs/new_optimizer/acceptance/runtime_identity.py",
        )
    },
    "intermediate_failures": [
        "Two fixture compile failures: DuckDB exceptions require ExceptionMatches(std::exception, type/message), not REQUIRE_THROWS_AS; neither is behavioral RED.",
        "First GREEN: 4 passed/1 fixture failure; PartitionStatistics defaults row_start to known zero. Final fixture explicitly calls SetInvalid(), preserving its intended unknown-position input; implementation was unchanged.",
    ],
    "review": {
        "agent": "review_partition_snapshot",
        "blocking_findings": 0,
        "deferred_minor_coverage": [
            "Instrument qualifier accesses as well as GetColumnStatistics in the cap test.",
            "Require exactly one completed provider request before injected cancellation.",
            "Extend ownership to string/nested metadata and order coverage to two nonmonotonic known positions.",
        ],
        "post_review_change": "Only explicit unknown-position fixture initialization; product implementation unchanged.",
    },
    "limits": [
        "The cap bounds record conversion after enumeration, not the legacy provider's enumeration, callback duration, nested-statistics payload size, or total RSS.",
        "Exact/count/pending-write fields are provider reports, not an atomic transaction visibility certificate; unknown metadata remains unknown.",
        "No cost consumer, bounded source API, arrival model, ranking calibration, or semantic maximum cardinality/NDV/spill changes are included.",
        "Validation binds the existing dirty workspace and configured native runner; not a clean release checkout or all possible runtime carriers.",
        "No full CBO/default/slow/config/vector, sanitizer or new ABBA run; P0-P4 and complete family/platform/resource/release gates remain open.",
    ],
    "raw_materials_retained_outside_git": {
        str(path.relative_to(ROOT)): digest(path) for path in sorted(set(raw_paths))
    },
    "published_materials": {name: digest(OUT / name) for name in copies.values()},
}
(OUT / "result.json").write_text(json.dumps(result, indent=2) + "\n")
print("Verified 5 effective RED failures -> 24 passing focused checks; fresh loader proof for each command.")
