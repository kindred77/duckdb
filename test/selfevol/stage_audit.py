"""Reconcile the frozen business corpus and weight mutually exclusive native plan paths."""

import csv
import sys
from collections import defaultdict
from decimal import Decimal
from pathlib import Path

from summarize_inventory import write


def read(root, name):
    with (root / (name + ".csv")).open(encoding="utf8") as stream:
        return list(csv.DictReader(stream))


def index(root, name, ids):
    rows = read(root, name)
    result = {r["query"]: r for r in rows}
    if len(result) != len(ids) or set(result) != ids:
        raise ValueError("Duplicate or missing query in " + name)
    return result


def weighted(root, plans, status):
    groups = defaultdict(list)
    for q, plan in plans.items():
        row = status[q]
        if any(row[key] != plan[key] for key in ("source", "scope", "operator")):
            raise ValueError(q)
        groups["all"].append(plan)
        groups[row["admission"]].append(plan)
        if row["paired_hit"] == "1":
            groups["paired"].append(plan)
    report = []
    for group, rows in sorted(groups.items()):
        sampled = [r for r in rows if r["total_worker_ms"]]
        total, full, scan, partial = [
            sum((Decimal(r[key]) for r in sampled), Decimal(0))
            for key in ("total_worker_ms", "full_worker_ms", "scan_predicate_node_ms", "partial_worker_ms")
        ]
        report.append([
            group, len(rows), len(rows) - len(sampled), sum(Decimal(r["total_worker_ms"]) == 0 for r in sampled),
            sum(int(r["plan_nodes"]) for r in rows), sum(int(r["plan_nodes"]) for r in sampled),
            total, full, scan, partial, round(full / total, 6) if total else "",
            round((full + scan) / total, 6) if total else "",
        ])
    write(root / "weighted_coverage.csv",
          "group queries missing zero_ms paths sampled_paths total_ms full_ms scan_ms partial_ms full_fraction upper_with_scan", report)


if __name__ == "__main__":
    directory = Path(sys.argv[1])
    corpus = {p.stem for p in Path(sys.argv[2]).glob("Q*.sql")}
    if len(corpus) != 778:
        raise ValueError("Expected 778 SQL files")
    inventory = index(directory, "opportunities", corpus)
    states = index(directory, "query_status", corpus)
    weighted(directory, inventory, states)
