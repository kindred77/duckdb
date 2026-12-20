"""Reconcile the frozen business corpus and weight mutually exclusive native plan paths."""

import csv
import sys
from collections import defaultdict
from decimal import Decimal
from pathlib import Path

from summarize_inventory import benefits, write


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


def account(root, plans, status):
    windows = defaultdict(lambda: defaultdict(dict))
    for r in read(root, "benefit_admission"):
        q, family, label = r["query"], r["family"], r["window"]
        pair = windows[q][family]
        if q not in plans or not family or label in pair:
            raise ValueError(("Unexpected receipt", q, family, label))
        pair[label] = r

    rows = []
    for q in sorted(plans, key=lambda x: int(x[1:])):
        plan, state = plans[q], status[q]
        admitted, hits, losses, details = [], [], [], []
        for family, pair in sorted(windows[q].items()):
            if set(pair) != {"a", "b"} or pair["a"]["work_unit"] != pair["b"]["work_unit"]:
                raise ValueError(("Unpaired receipt", q, family))
            net, margin, work = [], [], []
            for label in "ab":
                r = pair[label]
                cost = sum(int(r[k]) for k in ("observation_us", "maintenance_us", "retirement_us"))
                saving = int(r["native_us"]) - int(r["candidate_us"]) - cost
                if saving != int(r["standalone_net_us"]) or int(r["pairs"]) < 2 or int(r["hit_work"]) < 0:
                    raise ValueError(("Invalid receipt", q, family, label))
                net.append(saving)
                margin.append(saving - abs(int(r["control_delta_us"])))
                work.append(int(r["hit_work"]))
                if saving < 0:
                    losses.append(f"{family}/{label}")
            if min(work):
                hits.append(family)
            if min(margin) > 0:
                if not min(work):
                    raise ValueError(("Positive without hits", q, family))
                admitted.append(family)
            details.append("/".join(map(str, [family, pair["a"]["work_unit"], *work, *net, *margin])))

        outcome, gap = state["admission"], state["gap"]
        if details:
            expected = ("admitted", "") if admitted else ("rejected", "cost" if hits else "missing_hit")
        elif q in {"Q324", "Q554", "Q611", "Q639"}:
            expected = ("historical", "")
        elif outcome == "screened" and gap in {"tiny_input", "cost", "build_cost"}:
            expected = (outcome, gap)
        elif outcome == "zero_work":
            expected = ("zero_work", "no_input")
        else:
            expected = ("no_entry", "no_entry")
        complete = plan["scope"] in {"node", "scan"}
        if (
            (outcome, gap) != expected
            or str(int(bool(hits))) != state["paired_hit"]
            or str(int(complete)) != state["complete"]
        ):
            raise ValueError(("Inconsistent status", q, state))
        rows.append([
            q, plan["source"], plan["scope"], int(complete), plan["operator"], plan["path"],
            plan["total_worker_ms"], int(bool(details)), int(bool(hits)), outcome, gap,
            " ".join(admitted), " ".join(losses), " ".join(details),
        ])
    write(root / "stage_account.csv",
          "query source scope complete hotspot path worker_total_ms measured paired_hit admission gap "
          "passed_families loss_windows family_unit_workAB_netAB_marginAB_us", rows)


if __name__ == "__main__":
    directory = Path(sys.argv[1])
    corpus = {p.stem for p in Path(sys.argv[2]).glob("*.sql")}
    if len(corpus) != 778:
        raise ValueError("Expected 778 SQL files")
    inventory = index(directory, "opportunities", corpus)
    benefits(
        directory / "benefit_admission.csv",
        directory / "benefit_totals.csv",
        directory / "opportunities.csv",
        directory / "benefit_shared.csv",
        sys.argv[2],
        ("Q324", "Q554", "Q611", "Q639"),
        directory / "query_status.csv",
        directory / "paired_screens.csv",
        directory / "no_scan_receipts.csv",
        directory / "fixed_screens.csv",
        directory / "reuse_estimates.csv",
    )
    states = index(directory, "query_status", corpus)
    account(directory, inventory, states)
    weighted(directory, inventory, states)
