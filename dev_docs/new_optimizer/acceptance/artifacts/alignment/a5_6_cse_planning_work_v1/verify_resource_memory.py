"""Compare CSE analysis with the same build configuration and resource probe."""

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
