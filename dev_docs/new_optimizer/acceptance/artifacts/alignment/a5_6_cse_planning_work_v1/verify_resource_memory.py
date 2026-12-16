"""Compare CSE analysis and search with the same build configuration and resource probe."""

import csv
import sys
from pathlib import Path


def load(path):
    rows = {}
    with path.open() as stream:
        for row in csv.DictReader(stream, delimiter="\t"):
            key = (row["shape"], int(row["size"]), int(row["work_limit"]))
            if key in rows:
                raise ValueError(f"{path}: duplicate {key}")
            rows[key] = {k: int(v) for k, v in row.items() if k != "shape"}
    return rows


def verify(directory, current):
    original = load(directory / "resource_memory_after.tsv")
    links = load(directory / "resource_memory_links.tsv")
    compact = load(current)
    if (
        len(original) != 24
        or original.keys() != links.keys()
        or links.keys() != compact.keys()
    ):
        raise ValueError(
            "Expected the same 12 inputs with both direct and sliced analysis"
        )
    for key, row in compact.items():
        for metric in ("stages", "work", "classes", "result_bytes"):
            if row[metric] != links[key][metric]:
                raise ValueError(f"{key}: changed {metric}")
        if row["remaining_bytes"] or row["peak_bytes"] > min(
            links[key]["peak_bytes"], original[key]["peak_bytes"]
        ):
            raise ValueError(f"{key}: unreleased storage or peak regression")
        if row["allocations"] > links[key]["allocations"]:
            raise ValueError(f"{key}: allocation count regression")
    print(f"Verified {len(compact)} CSE analysis records")


def verify_search(directory, current):
    baseline = load(directory / "search_memory_before.tsv")
    search = load(current)
    if (
        baseline.keys() != load(directory / "resource_memory_compact.tsv").keys()
        or search.keys() != baseline.keys()
    ):
        raise ValueError(
            "Search must cover the same direct and sliced inputs as analysis"
        )
    for key, row in search.items():
        previous = baseline[key]
        for metric in ("stages", "work", "completed_bytes"):
            if row[metric] != previous[metric]:
                raise ValueError(f"{key}: changed search {metric}")
        for metric in ("peak_bytes", "suspended_peak", "allocations"):
            if row[metric] > previous[metric]:
                raise ValueError(f"{key}: search {metric} regression")
        if (
            row["remaining_bytes"]
            or not row["peak_bytes"]
            or bool(row["suspended_peak"]) != bool(key[2])
        ):
            raise ValueError(f"{key}: invalid search allocation accounting")
    for shape, size, metric in (
        ("columns", 2048, "suspended_peak"),
        ("depth", 256, "peak_bytes"),
        ("arguments", 512, "peak_bytes"),
    ):
        key = (shape, size, 64)
        if search[key][metric] >= baseline[key][metric]:
            raise ValueError(f"{key}: expected lower {metric}")
    print(f"Verified {len(search)} CSE search records")


if __name__ == "__main__":
    root = Path(__file__).resolve().parent
    verify(
        root,
        (
            Path(sys.argv[1])
            if len(sys.argv) > 1
            else root / "resource_memory_compact.tsv"
        ),
    )
    verify_search(
        root,
        Path(sys.argv[2]) if len(sys.argv) > 2 else root / "search_memory_after.tsv",
    )
