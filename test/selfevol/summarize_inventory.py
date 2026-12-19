"""Summarize YihuDB inventory logs. Input is one complete plan run and one or more sampled runs."""

import csv
import re
import sys
from collections import Counter, defaultdict
from pathlib import Path
from statistics import median


def records(log):
    with Path(log).open(encoding="utf-8") as lines:
        for line in lines:
            if line.startswith(("INV|", "WALL|", "MEASURE|", "FAIL_PLAN|")):
                yield line.rstrip("\r\n").split("|", 5 if line.startswith("INV|") else -1)


def write(path, header, rows):
    with path.open("w", encoding="utf-8", newline="") as stream:
        writer = csv.writer(stream, lineterminator="\n")
        writer.writerow(header.split())
        writer.writerows(rows)


def inventory(plans, expected_ids=None):
    nodes = {}
    shapes = defaultdict(list)
    counts = defaultdict(Counter)
    signatures = defaultdict(Counter)
    shape_keys = defaultdict(list)
    for tag, query, path, op, role, shape in records(plans):
        key = query, path
        if tag != "INV":
            raise ValueError(tag)
        if role == "node":
            if key in nodes:
                raise ValueError(key)
            nodes[key] = op
            counts[query][op] += 1
        else:
            if nodes[key] != op:
                raise ValueError(key)
            counts[query]["window_expr" if role == "window" else role] += 1
            shapes[key].append((role, shape))
            slots = {}
            normalized = re.sub(r"ref(\d+):", lambda m: f"ref{slots.setdefault(m[1], len(slots))}:", shape)
            signatures[op, role, normalized][query] += 1
            shape_keys[key].append((op, role, normalized))
    if expected_ids is not None:
        if set(counts) != expected_ids or any((q, "0") not in nodes for q in expected_ids):
            raise ValueError("Plan IDs do not match the SQL manifest")
    elif len(counts) != 804:
        raise ValueError("Expected all 804 plans")
    return nodes, shapes, counts, signatures, shape_keys


def measure(sample, nodes, shapes):
    wall = {}
    measured = {}
    observed = defaultdict(list)
    planned = set()
    for tag, query, *data in records(sample):
        if tag == "INV":
            path, op, role, shape = data
            if nodes[query, path] != op:
                raise ValueError((query, path))
            if role == "node":
                planned.add((query, path))
            else:
                observed[query, path].append((role, shape))
        elif tag == "WALL":
            run, ms = data
            if (query, run) in wall:
                raise ValueError("Duplicate run")
            wall[query, run] = ms
        elif tag == "MEASURE":
            run, path, op, rows, scanned, ms = data
            if nodes[query, path] != op or (query, run, path) in measured:
                raise ValueError((query, run, path, op))
            measured[query, run, path] = rows, scanned, ms
        else:
            raise ValueError(tag)
    ids = {q for q, _ in wall}
    if not ids or set(wall) != {(q, r) for q in ids for r in ("1", "2")}:
        raise ValueError("Expected two runs per sampled query")
    expected = {(q, p) for q, p in nodes if q in ids}
    if planned != expected or set(measured) != {(q, r, p) for q, p in expected for r in ("1", "2")}:
        raise ValueError("Missing or unexpected plan/profile node")
    rows = []
    for (q, path), op in nodes.items():
        if q not in ids:
            continue
        if observed[q, path] != shapes[q, path]:
            raise ValueError((q, path, "changed expressions"))
        for run in ("1", "2"):
            returned, scanned, ms = measured[q, run, path]
            left = measured.get((q, run, path + ".0"), ("",))[0]
            right = measured.get((q, run, path + ".1"), ("",))[0]
            rows.append([q, run, wall[q, run] if path == "0" else "", path, op, left, right, returned, scanned, ms])
    return rows


def summarize(plans, samples, output):
    nodes, shapes, counts, signatures, shape_keys = inventory(plans)
    codes = {key: i for i, key in enumerate(sorted(signatures), 1)}
    rows = []
    timings = defaultdict(list)
    for batch, sample in enumerate(samples, 1):
        for row in measure(sample, nodes, shapes):
            rows.append([batch, *row])
            timings[row[0], row[3]].append(float(row[-1]))
    ranked = []
    for key, times in timings.items():
        # Charge a node once, even when several expressions share its execution time.
        labels = " ".join(str(codes[s]) for s in shape_keys[key])
        ranked.append([*key, nodes[key], labels, len(times), round(median(times), 6)])
    ranked.sort(key=lambda row: -row[-1])
    write(output / "m53f_hotspots.csv", "id path operator signatures runs median_worker_ms", ranked)
    cols = sorted(set().union(*counts.values()))
    write(
        output / "m53f_plans.csv",
        "id " + " ".join(cols),
        ([q] + [c[k] for k in cols] for q, c in counts.items()),
    )
    write(
        output / "m53f_signatures.csv",
        "signature operator role shape queries occurrences ids",
        ([codes[key], *key, len(c), sum(c.values()), " ".join(c)] for key, c in sorted(signatures.items())),
    )
    write(
        output / "m53f_sample.csv",
        "batch id run wall_ms path operator child0_rows child1_rows output_rows scanned_rows worker_ms",
        rows,
    )


def coverage(plans, directory, output=None):
    """Join plan-only binding receipts to complete operators, not isolated expression roots."""
    ids = {p.stem for p in directory.glob("*.sql")}
    if not ids or any(not re.fullmatch(r"Q[0-9]+", q) for q in ids):
        raise ValueError("Invalid SQL manifest")
    nodes, shapes, counts, signatures, shape_keys = inventory(plans, ids)
    operators = ["FILTER", "PROJECTION"]
    statuses = {}
    with Path(plans).open(encoding="utf-8") as stream:
        for line in stream:
            if line.rstrip() in (
                "AUDIT|UNGROUPED_AGGREGATE",
                "AUDIT|TABLE_SCAN",
                "AUDIT|TOP_N",
                "AUDIT|HASH_GROUP_BY",
                "AUDIT|HASH_JOIN",
            ):
                operators.append(line.rstrip().split("|")[1])
                continue
            if not line.startswith("COVER|"):
                continue
            _, query, path, op, status = line.rstrip().split("|")
            key = query, path
            if op not in operators or key in statuses or nodes.get(key) != op:
                raise ValueError(("Unexpected operator", key))
            if status not in ("bound", "compiled", "rejected"):
                raise ValueError(("Unknown status", status))
            statuses[key] = status
    expected = {key for key, op in nodes.items() if op in operators}
    if statuses.keys() != expected:
        raise ValueError("Incomplete coverage receipts")
    if output is None:
        return nodes, shapes, counts, signatures, shape_keys
    bound = {q for (q, _), status in statuses.items() if status != "rejected"}
    compiled = {q for (q, _), status in statuses.items() if status == "compiled"}
    groups = defaultdict(Counter)
    for key, status in statuses.items():
        roots = [re.split(r"[( :]", shape, 1)[0] for role, shape in shapes[key] if role != "pass"]
        # Preserve multiple outputs. A single supported child does not cover its parent.
        label = " ".join(sorted(roots)) or "pass"
        groups[nodes[key], status, label][key[0]] += 1
    rows = []
    for (op, status, label), queries in sorted(groups.items()):
        missing = set(queries) - bound
        rows.append(
            [
                op,
                status,
                label,
                len(queries),
                sum(queries.values()),
                len(missing),
                " ".join(queries),
            ]
        )
    write(output, "operator status roots queries nodes outside_bound ids", rows)
    print(
        f"plans={len(counts)} nodes={len(nodes)} signatures={len(signatures)} bound={len(bound)} compiled={len(compiled)}"
    )
    for op in operators:
        for stage in ("rejected", "bound", "compiled"):
            keys = [key for key, status in statuses.items() if nodes[key] == op and status == stage]
            print(op, stage, len(keys), len({q for q, _ in keys}))


def opportunities(plans, directory, output, samples):
    """Rank measured nodes by worker time and unmeasured nodes by structural reuse."""
    nodes, shapes, counts, _, keys = coverage(plans, directory)
    times = defaultdict(list)
    scanned = defaultdict(Counter)
    scan_ms = defaultdict(Counter)
    outputs = defaultdict(Counter)
    for sample in samples:
        for q, run, _, path, op, _, _, returned, rows, ms in measure(sample, nodes, shapes):
            times[q, path].append(float(ms))
            if op == "TABLE_SCAN":
                scanned[q][sample, run] += int(rows)
                scan_ms[q][sample, run] += float(ms)
                outputs[q][sample, run] += int(returned)
    compiled = defaultdict(list)
    peers = defaultdict(set)
    lines = Path(plans).read_text().splitlines()
    ranked_receipts = [line[5:] for line in lines if line.startswith("RANK|")]
    ranked_nodes = set(ranked_receipts)
    covered = {line[6:] for line in lines if line.startswith("COVER|") and line.endswith("|TOP_N|compiled")}
    if len(ranked_nodes) != len(ranked_receipts) or not ranked_nodes <= covered:
        raise ValueError("Missing or duplicate Top-N receipt")
    for line in lines:
        if not line.startswith("COVER|") or not line.endswith("|compiled"):
            continue
        _, q, path, op, _ = line.split("|")
        key = q, path
        if op == "TOP_N" and line[6:] in ranked_nodes:
            op = "TOP_KEYS"
        # Masked CASE still uses the host for string materialization.
        if op == "PROJECTION" and any(
            shape.startswith("CASE_EXPR(") and re.search(r";ref\d+:VARCHAR;VALUE_CONSTANT:VARCHAR\):VARCHAR$", shape)
            for role, shape in shapes[key]
        ):
            op = "CASE_MASK"
        signature = op, tuple(keys[key])
        peers[signature].add(q)
        compiled[q].append((path, signature))
    ranked = []
    for q, ops in counts.items():
        candidates = compiled[q]
        kinds = {sig[0] for _, sig in candidates}
        if kinds & {"FILTER", "PROJECTION", "UNGROUPED_AGGREGATE", "TOP_KEYS"}:
            scope = "node"
        elif "TABLE_SCAN" in kinds:
            scope = "scan"
        elif kinds:
            scope = "partial"
        elif ops["TABLE_SCAN"]:
            scope = "remaining"
        elif ops["EMPTY_RESULT"]:
            scope = "empty"
        elif ops["COLUMN_DATA_SCAN"]:
            scope = "metadata"
        else:
            scope = "no_scan"
        if not candidates:
            ranked.append([q, scope, "", "", "", "", ""])
            continue

        def priority(item):
            path, sig = item
            samples_ms = times.get((q, path))
            return (median(samples_ms) if samples_ms else -1, len(peers[sig]))

        path, sig = max(candidates, key=priority)
        ms, size = priority((path, sig))
        ranked.append(
            [
                q,
                scope,
                sig[0],
                path,
                size - 1,
                round(ms, 3) if ms >= 0 else "",
                len(candidates),
            ]
        )
    ranked.sort(key=lambda r: (-(r[5] or 0), -(r[4] or 0), int(r[0][1:])))
    # Keep static plan eligibility separate from the physical rows reported by the profiler.
    for item in ranked:
        q = item[0]
        ops = counts[q]
        if ops["TABLE_SCAN"]:
            source = "empty_side" if ops["EMPTY_RESULT"] else "table"
        elif ops["EMPTY_RESULT"]:
            source = "empty"
        elif ops["COLUMN_DATA_SCAN"]:
            source = "column_data"
        elif ops["DUMMY_SCAN"]:
            source = "dummy"
        else:
            raise ValueError((q, ops))
        runs = scanned[q]
        item.extend(
            [
                source,
                len(runs),
                min(runs.values(), default=""),
                max(runs.values(), default=""),
                round(median(scan_ms[q].values()), 3) if runs else "",
                min(outputs[q].values(), default=""),
                max(outputs[q].values(), default=""),
            ]
        )
    print(Counter(r[7] for r in ranked))
    print(Counter((r[7], r[1]) for r in ranked))
    write(
        output,
        "query scope operator path peers worker_ms compiled_nodes source scan_runs min_scanned max_scanned scan_worker_ms min_scan_output max_scan_output",
        ranked,
    )
    print(Counter(r[1] for r in ranked))


def benefits(ledger, output):
    """Verify shared costs before computing conservative per-query break-even estimates."""
    windows = defaultdict(dict)
    with Path(ledger).open(encoding="utf-8") as stream:
        for row in csv.DictReader(stream):
            name, label, query = (row.pop(key) for key in ("family", "window", "query"))
            window = windows[name, label]
            if query in window or label not in ("a", "b"):
                raise ValueError((name, label, query))
            window[query] = {k: int(v) for k, v in row.items()}
    if not windows:
        raise ValueError("Empty ledger")
    entries = defaultdict(list)
    for (name, label), window in windows.items():
        if window.keys() != windows.get((name, "b" if label == "a" else "a"), {}).keys():
            raise ValueError(("Unpaired queries", name))
        shared = None
        gross = 0
        for query, row in window.items():
            costs = [row[key] for key in ("observation_us", "maintenance_us", "retirement_us")]
            pairs = row["pairs"]
            delta = row["native_us"] - row["candidate_us"]
            gross += delta
            net = delta - sum(costs)
            current = (costs, row["control_delta_us"], row["shared_window_net_us"])
            if shared is not None and shared != current:
                raise ValueError(("Inconsistent shared charges", name, label))
            shared = current
            if min(costs) < 0 or pairs <= 0 or pairs % 2 or net != row["standalone_net_us"]:
                raise ValueError(("Invalid cost or pair count", name, label, query))
            # Estimate runs to strictly exceed the cost assuming constant mean savings per execution.
            runs = sum(costs) * pairs // delta + 1 if delta > 0 else None
            entries[name, query].append((row, runs))
        if gross - sum(shared[0]) != shared[2]:
            raise ValueError(("Incorrect shared net", name, label))
    results = []
    for (name, query), samples in entries.items():
        accepted = all(r["standalone_net_us"] > abs(r["control_delta_us"]) for r, _ in samples)
        native = sum(r["native_us"] for r, _ in samples)
        net = sum(r["standalone_net_us"] for r, _ in samples)
        runs = [n for _, n in samples]
        results.append(
            [
                name,
                query,
                int(accepted),
                sum(r["pairs"] for r, _ in samples),
                native,
                net,
                max(runs) if all(runs) else "",
            ]
        )
    write(output, "family query positive executions native_us standalone_net_us break_even_runs", results)
    # Prefer the last recorded passing version per query, not the largest observed speedup.
    unique = {}
    for row in results:
        if row[2]:
            unique[row[1]] = row
    native = sum(r[4] for r in unique.values())
    net = sum(r[5] for r in unique.values())
    print(f"queries={len(unique)} native_us={native} net_us={net} weighted={net/native if native else 0:.4%}")


if __name__ == "__main__":
    if sys.argv[1:2] == ["--benefits"]:
        if len(sys.argv) != 4:
            sys.exit("Usage: summarize_inventory.py --benefits LEDGER OUTPUT_CSV")
        benefits(sys.argv[2], Path(sys.argv[3]))
        sys.exit(0)
    if sys.argv[1:2] == ["--opportunities"]:
        if len(sys.argv) < 5:
            sys.exit("Usage: summarize_inventory.py --opportunities PLAN_LOG SQL_DIR OUTPUT_CSV [SAMPLE_LOG ...]")
        opportunities(sys.argv[2], Path(sys.argv[3]), Path(sys.argv[4]), sys.argv[5:])
        sys.exit(0)
    if sys.argv[1:2] == ["--coverage"]:
        if len(sys.argv) != 5:
            sys.exit("Usage: summarize_inventory.py --coverage PLAN_LOG SQL_DIR OUTPUT_CSV")
        coverage(sys.argv[2], Path(sys.argv[3]), Path(sys.argv[4]))
        sys.exit(0)
    if len(sys.argv) < 4:
        sys.exit("Usage: summarize_inventory.py OUTPUT_DIR PLAN_LOG SAMPLE_LOG [REPEAT_LOG ...]")
    summarize(sys.argv[2], sys.argv[3:], Path(sys.argv[1]))
