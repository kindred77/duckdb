"""Check the origin index allocation model and summarize per-process medians."""

import csv
from pathlib import Path
from statistics import median


def verify(path):
    with path.open() as source:
        rows = list(csv.DictReader(source, delimiter="\t"))
    order = [
        "vector",
        "linked",
        "linked",
        "vector",
        "linked",
        "vector",
        "vector",
        "linked",
    ]
    assert len(rows) == len(order) * 6
    for run, storage in enumerate(order, 1):
        batch = [r for r in rows if int(r["run"]) == run]
        assert len(batch) == 6
        assert all(
            r["storage"] == storage and max(float(r["start_c"]), float(r["end_c"])) < 89
            for r in batch
        )
    for width in (1, 48, 256):
        for variants in (1, 4):
            results = []
            for storage in ("vector", "linked"):
                group = [
                    r
                    for r in rows
                    if r["storage"] == storage
                    and int(r["origins"]) == width
                    and int(r["variants"]) == variants
                ]
                assert len(group) == 4 and len({r["run"] for r in group}) == 4
                counts = {
                    (int(r["allocations"]), int(r["live_bytes"]), int(r["peak_bytes"]))
                    for r in group
                }
                assert len(counts) == 1
                allocations, live, peak = counts.pop()
                assert 0 < live <= peak
                results.append((allocations, live, peak))
                times = [
                    median(float(r[key]) for r in group)
                    for key in ("scan_ns", "index_ns", "publish_walk_ns")
                ]
                print(
                    width,
                    variants,
                    storage,
                    allocations,
                    live,
                    peak,
                    *[round(t, 1) for t in times]
                )
            old, new = results
            assert old[0] - new[0] == width * variants.bit_length()
            assert (
                old[1] - new[1]
                == 16 * (1 + width * (1 + variants)) + 8 * width * variants
            )
            assert new[2] < old[2]


if __name__ == "__main__":
    verify(Path(__file__).with_name("measurement.tsv"))
