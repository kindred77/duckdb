"""Check the workload and report median durations without a machine-specific timing threshold."""

import csv
import sys
from pathlib import Path
from statistics import median


def read(path):
    groups = {}
    with path.open() as source:
        for row in csv.DictReader(source, delimiter="\t"):
            width = int(row["width"])
            limit = int(row["slice"])
            key = row["shape"], width, limit
            expected = 1 if not limit else (width + limit) // limit
            if int(row["work"]) != width + 1 or int(row["stages"]) != expected:
                raise ValueError(f"{key}: unexpected work or stage count")
            samples = groups.setdefault(key, [])
            if int(row["round"]) != len(samples):
                raise ValueError(f"{key}: duplicate or missing round")
            samples.append((int(row["tail_ns"]), int(row["total_ns"])))
    return groups


def compare(before, after):
    if len(before) != 18 or before.keys() != after.keys():
        raise ValueError("Expected the same 18 configurations")
    print(
        "shape width slice before_tail_ns after_tail_ns before_total_ns after_total_ns"
    )
    for key in before:
        if len(before[key]) != 3 or len(after[key]) != 3:
            raise ValueError(f"{key}: expected three rounds")
        print(
            *key,
            *(
                median(row[i] for row in data[key])
                for i in (0, 1)
                for data in (before, after)
            ),
        )


if __name__ == "__main__":
    root = Path(__file__).resolve().parent
    compare(
        read(root / "before.tsv"),
        read(Path(sys.argv[1]) if len(sys.argv) > 1 else root / "after.tsv"),
    )
