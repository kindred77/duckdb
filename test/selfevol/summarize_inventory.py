"""Summarize YihuDB inventory logs. Input is one complete plan run and one or more sampled runs."""

import csv
import hashlib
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
                "AUDIT|COLUMN_DATA_SCAN",
                "AUDIT|ORDER_BY",
                "AUDIT|WINDOW",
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


def opportunities(plans, directory, output, samples, prior=None):
    """Rank measured nodes by worker time and unmeasured nodes by structural reuse."""
    nodes, shapes, counts, _, keys = coverage(plans, directory)
    times = defaultdict(list)
    cardinalities = defaultdict(list)
    scanned = defaultdict(Counter)
    scan_ms = defaultdict(Counter)
    outputs = defaultdict(Counter)
    for sample in samples:
        for q, run, _, path, op, _, _, returned, rows, ms in measure(sample, nodes, shapes):
            times[q, path].append(float(ms))
            cardinalities[q, path].append(int(returned))
            if op == "TABLE_SCAN":
                scanned[q][sample, run] += int(rows)
                scan_ms[q][sample, run] += float(ms)
                outputs[q][sample, run] += int(returned)
    compiled = defaultdict(list)
    peers = defaultdict(set)
    lines = Path(plans).read_text().splitlines()

    def receipts(prefix, operator):
        rows = [line[len(prefix) :] for line in lines if line.startswith(prefix)]
        nodes = set(rows)
        covered = {
            line[6:] for line in lines if line.startswith("COVER|") and line.endswith("|" + operator + "|compiled")
        }
        if len(rows) != len(nodes) or not nodes <= covered:
            raise ValueError("Missing or duplicate " + operator + " receipt")
        return nodes

    literals = receipts("LITERALS|", "PROJECTION")
    heads = receipts("HEADS|", "HASH_JOIN")
    string_ids = receipts("STRING|", "PROJECTION")
    keyed = receipts("KEYED|", "HASH_GROUP_BY")
    ranked_nodes = receipts("RANK|", "TOP_N")
    for line in lines:
        if not line.startswith("COVER|") or not line.endswith("|compiled"):
            continue
        _, q, path, op, _ = line.split("|")
        key = q, path
        if op == "PROJECTION" and line[6:] in literals:
            op = "LITERAL_PROJECT"
        if op == "TOP_N" and line[6:] in ranked_nodes:
            op = "TOP_KEYS"
        if op == "HASH_GROUP_BY" and line[6:] in keyed:
            op = "KEYED_GROUP"
        if op == "HASH_JOIN" and line[6:] in heads:
            op = "JOIN_PROBE"
        if (
            op == "PROJECTION"
            and line[6:] not in string_ids
            and any(
                shape.startswith("CASE_EXPR(")
                and re.search(r";ref\d+:VARCHAR;VALUE_CONSTANT:VARCHAR\):VARCHAR$", shape)
                for role, shape in shapes[key]
            )
        ):
            op = "CASE_MASK"
        signature = op, tuple(keys[key])
        peers[signature].add(q)
        compiled[q].append((path, signature))
    ranked = []
    complete = {"COLUMN_DATA_SCAN", "LITERAL_PROJECT", "ORDER_BY", "WINDOW", "FILTER", "PROJECTION", "UNGROUPED_AGGREGATE", "TOP_KEYS", "KEYED_GROUP", "JOIN_PROBE"}
    plan_paths = defaultdict(list)
    for query, path in nodes:
        plan_paths[query].append(path)
    for q, ops in counts.items():
        candidates = compiled[q]
        kinds = {sig[0] for _, sig in candidates}
        if kinds & complete:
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
    for item in ranked:
        query = item[0]
        paths = {path: op for path, (op, _) in compiled[query]}
        stages = Counter()
        costs = Counter()
        emitted = Counter()
        for path in plan_paths[query]:
            op = paths.get(path)
            stage = "host" if op is None else "scan" if op == "TABLE_SCAN" else "node" if op in complete else "partial"
            stages[stage] += 1
            if times[query, path]:
                costs[stage] += median(times[query, path])
                emitted[stage] += median(cardinalities[query, path])
        total = sum(costs.values())
        item.extend([sum(stages.values()), stages["node"], stages["scan"], stages["partial"]])
        item.extend(
            [
                round(total, 4),
                round(costs["node"], 4),
                round(costs["scan"], 4),
                round(costs["partial"], 4),
                round((costs["node"] + costs["scan"]) / total, 6) if total else "",
            ]
            if costs
            else [""] * 5
        )
        item.extend(
            [sum(emitted.values()), emitted["node"], emitted["scan"], emitted["partial"]]
            if emitted
            else [""] * 4
        )
    if prior:
        with Path(prior).open(encoding="utf-8") as stream:
            old = list(csv.reader(stream))[1:]
        by_id = {r[0]: r for r in old}
        if len(by_id) != len(old) or set(by_id) != set(counts):
            raise ValueError("Mismatched previous workload")
        added = []
        for j, row in enumerate(ranked):
            original = by_id[row[0]]
            if len(row) != len(original) or any(str(row[i]) != original[i] for i in (1, 6, 7, 14, 15, 16, 17)):
                raise ValueError(("Changed structural coverage", row[0]))
            if row[18] == "":
                ranked[j] = original
            elif original[18] != "":
                raise ValueError(("Duplicate profiling sample", row[0]))
            else:
                added.append(row[0])
        if not added:
            raise ValueError("No new samples")
        print("added samples", sorted(added))
        ranked.sort(key=lambda r: (-float(r[5] or 0), -int(r[4] or 0), int(r[0][1:])))
    print(Counter(r[7] for r in ranked))
    print(Counter((r[7], r[1]) for r in ranked))
    write(
        output,
        "query scope operator path peers worker_ms compiled_nodes source scan_runs min_scanned max_scanned scan_worker_ms min_scan_output max_scan_output "
        "plan_nodes full_nodes scan_nodes partial_nodes total_worker_ms full_worker_ms scan_predicate_node_ms partial_worker_ms covered_time_fraction "
        "total_output_rows full_output_rows scan_output_rows partial_output_rows",
        ranked,
    )
    print(Counter(r[1] for r in ranked))


def fixed_screens(logs, output):
    """Reduce two opposite-order processes per batch, including unsuccessful operator binding."""
    result = []
    seen = set()
    kinds = {}
    graphs_seen = {}
    markers = {"SCAN_WORK": "TABLE_SCAN", "FILTER_WORK": "FILTER", "REDUCTION_WORK": "UNGROUPED_AGGREGATE",
               "PROJECTION_WORK": "PROJECTION"}
    if not logs or len(logs) % 2:
        raise ValueError("Expected pairs of fixed logs")
    for index, log in enumerate(logs):
        reverse = index % 2
        work = defaultdict(list)
        times = defaultdict(list)
        builds = {}
        finished = False
        with Path(log).open(encoding="utf-8") as stream:
            for row in csv.reader(stream):
                if row == ["state_database", "test_count"]:
                    finished = True
                if not row or (row[0] not in markers and row[0] not in ("PROJECT_GRAPH", "FIXED_BUILD", "FIXED_TIME")):
                    continue
                tag, q, *values = row
                values = list(map(int, values))
                if tag == "PROJECT_GRAPH":
                    if (q, reverse) in graphs_seen:
                        raise ValueError(("Duplicate projection graph", q))
                    graphs_seen[q, reverse], = values
                elif tag in markers:
                    if kinds.setdefault(q, markers[tag]) != markers[tag]:
                        raise ValueError(("Mixed operators", q))
                    work[q].append(values)
                elif tag == "FIXED_TIME":
                    times[q].append(values)
                else:
                    if q in builds or len(values) != 3 or min(values) <= 0:
                        raise ValueError(("Invalid build", q))
                    builds[q] = values[0]
        if not finished or not work or (times.keys() | builds.keys()) - work.keys():
            raise ValueError(("Incomplete fixed window", log))
        if not reverse:
            if seen.intersection(work):
                raise ValueError(("Repeated fixed batch", log))
            batch = set(work)
            seen.update(batch)
        elif set(work) != batch:
            raise ValueError(("Mismatched fixed batch", log))
        for q, traces in work.items():
            graphs, binds, rows, fallback = traces[0]
            if kinds[q] == "PROJECTION" and ((q, reverse) not in graphs_seen or
                    graphs_seen[q, reverse] != graphs_seen.get((q, 0))):
                raise ValueError(("Different projection graphs", q))
            if len(traces) != (5 if rows else 1) or len(times[q]) != 2 * (len(traces) - 1):
                raise ValueError(("Missing fixed execution", q))
            if bool(graphs) != (q in builds) or any(min(t) < 0 or t[0] != graphs for t in traces):
                raise ValueError(("Invalid fixed counters", q))
            if any(n and not (g and b) for g, b, n, _ in traces):
                raise ValueError(("Unbound fixed work", q))
            native = fixed = 0
            for i, (pair, pos, arm, us) in enumerate(times[q]):
                if pair != i // 2 or pos != i % 2 or arm != (reverse ^ pos ^ (pair in (1, 2))) or us <= 0:
                    raise ValueError(("Invalid fixed order", q))
                if arm:
                    fixed += us
                else:
                    native += us
            result.append([q, "ab"[reverse], kinds[q], graphs_seen.get((q, reverse), 0), graphs, min(t[1] for t in traces), min(t[2] for t in traces),
                           max(t[2] for t in traces), sum(t[3] for t in traces), len(traces) - 1, native, fixed,
                           builds.get(q, 0)])
    write(output, "query window operator fingerprint graphs min_binds min_rows max_rows fallback pairs native_us fixed_us build_us", result)


def screening_gap(work, windows):
    """Account for binding, gross margins and the build before requesting a full-cost window."""
    if not work:
        return "no_input"
    if work <= 2:
        return "tiny_input"
    if any(native <= fixed for native, fixed, _ in windows):
        return "cost"
    if any(native - fixed <= build for native, fixed, build in windows):
        return "build_cost"
    return "review_screen"


def read_fixed_screens(path, plans):
    index = {p["query"]: p for p in plans}
    windows = defaultdict(dict)
    with Path(path).open(encoding="utf-8") as stream:
        for row in csv.DictReader(stream):
            q, label = row.pop("query"), row.pop("window")
            op = row.pop("operator", "TABLE_SCAN")
            if q not in index or label in windows[q]:
                raise ValueError(("Unexpected screen", q, label))
            if op == "TABLE_SCAN":
                if not int(index[q]["scan_nodes"]):
                    raise ValueError(("Missing scan", q))
            elif op not in ("FILTER", "PROJECTION", "UNGROUPED_AGGREGATE") or op != index[q]["operator"].replace("LITERAL_PROJECT", "PROJECTION"):
                raise ValueError(("Unexpected operator", q, op))
            v = {k: int(x) for k, x in row.items()}
            if min(v.values()) < 0 or v["min_rows"] > v["max_rows"] or bool(v["graphs"]) != bool(v["build_us"]):
                raise ValueError(("Invalid fixed work", q))
            if v["pairs"] != (4 if v["max_rows"] else 0) or (v["min_rows"] and not v["min_binds"]):
                raise ValueError(("Invalid fixed pairs", q))
            if any(bool(v[k]) != bool(v["pairs"]) for k in ("native_us", "fixed_us")):
                raise ValueError(("Invalid fixed costs", q))
            if (v["max_rows"] or v["min_binds"]) and not v["graphs"]:
                raise ValueError(("Missing fixed binding", q))
            if (op == "PROJECTION") != bool(v.get("fingerprint", 0)):
                raise ValueError(("Invalid projection fingerprint", q))
            v["operator"] = op
            windows[q][label] = v
    result = {}
    for q, pair in windows.items():
        if pair.keys() != {"a", "b"}:
            raise ValueError(("Missing fixed window", q))
        if len({(v["operator"], v.get("fingerprint")) for v in pair.values()}) != 1:
            raise ValueError(("Unpaired operator", q))
        if not all(v["min_rows"] for v in pair.values()):
            result[q] = "missing_hit"
        elif any(v["fallback"] for v in pair.values()):
            result[q] = "fallback"
        else:
            result[q] = screening_gap(
                max(v["max_rows"] for v in pair.values()),
                [(v["native_us"], v["fixed_us"], v["build_us"]) for v in pair.values()],
            )
    return result


def no_scan(plans, sample, directory, output):
    nodes, shapes, *_ = coverage(plans, directory)
    compiled = set()
    with Path(plans).open(encoding="utf-8") as stream:
        for line in stream:
            if line.startswith("COVER|") and line.rstrip().endswith("|compiled"):
                compiled.add(tuple(line.split("|")[1:3]))
    rows = []
    for q, run, wall, path, op, left, right, returned, scanned, ms in measure(sample, nodes, shapes):
        if op == "TABLE_SCAN" or int(scanned):
            raise ValueError(("Unexpected scan", q))
        rows.append([q, run, path, op, int((q, path) in compiled), returned, scanned, ms, wall])
    write(output, "query run path operator compiled returned scanned worker_ms wall_ms", rows)


def read_no_scan(path, plans):
    sources = {"DUMMY_SCAN": "dummy", "COLUMN_DATA_SCAN": "column_data", "EMPTY_RESULT": "empty"}
    trees = defaultdict(dict)
    with Path(path).open(encoding="utf-8") as stream:
        for row in csv.DictReader(stream):
            q, run, node = row["query"], row["run"], row["path"]
            tree = trees[q, run]
            if run not in ("1", "2") or node in tree or row["compiled"] not in ("0", "1"):
                raise ValueError(("Invalid profile", q, run, node))
            if int(row["scanned"]) or int(row["returned"]) < 0 or row["operator"] == "TABLE_SCAN":
                raise ValueError(("Invalid cardinality", q))
            if node == "0" and not float(row["wall_ms"]) > 0:
                raise ValueError(("Missing wall time", q))
            tree[node] = row["operator"], int(row["compiled"]), int(row["returned"])
    index = {p["query"]: p for p in plans}
    result = {}
    for q in {q for q, _ in trees}:
        tree = trees[q, "1"]
        if q not in index or tree != trees[q, "2"] or "0" not in tree:
            raise ValueError(("Missing or inconsistent profile", q))
        plan = index[q]
        if len(tree) != int(plan["plan_nodes"]) or sum(v[1] for v in tree.values()) != int(plan["full_nodes"]):
            raise ValueError(("Plan mismatch", q))
        work = 0
        for node, (op, compiled, returned) in tree.items():
            if node != "0" and node.rpartition(".")[0] not in tree:
                raise ValueError(("Disconnected profile", q))
            child = node + ".0"
            if op in sources:
                if child in tree or sources[op] != plan["source"] or returned != int(op != "EMPTY_RESULT"):
                    raise ValueError(("Unexpected source", q))
                if compiled:
                    if op != "COLUMN_DATA_SCAN":
                        raise ValueError(("Unsupported compiled source", q))
                    work += returned
            elif child not in tree:
                raise ValueError(("Missing input", q))
            elif compiled:
                if op not in ("PROJECTION", "UNGROUPED_AGGREGATE", "TOP_N"):
                    raise ValueError(("Unexpected candidate", q))
                # UNION can report zero operator rows while forwarding both branches.
                work += returned if op == "PROJECTION" else tree[child][2]
        result[q] = "no_entry" if not int(plan["full_nodes"]) else "tiny_input" if work else "zero_work"
    return result


def conversion(plans, tested, active, positive, sql_dir, prior, report=None, screens=None, profiles=None, scans=None):
    """Compare plan eligibility with paired runs. Historical IDs carry no new timing evidence."""
    manifest = {p.stem: p for p in Path(sql_dir).glob("*.sql")}
    scopes = {r["query"]: r["scope"] for r in plans}
    if scopes.keys() != manifest.keys() or any(not re.fullmatch(r"Q[0-9]+", q) for q in manifest):
        raise ValueError("Plan inventory and SQL manifest differ")
    valid = {"node", "scan", "partial", "remaining", "metadata", "empty", "no_scan"}
    if set(scopes.values()) - valid or not positive <= active <= tested <= scopes.keys():
        raise ValueError("Inconsistent execution evidence or scope")
    previous = set(prior)
    if len(previous) != len(prior) or not previous <= scopes.keys():
        raise ValueError("Duplicate or unknown historical query")
    accepted = positive | previous
    complete = {q for q, scope in scopes.items() if scope in {"node", "scan"}}
    texts = set()
    for q in accepted:
        # Keep literal case and whitespace intact. Only trim outside the SQL statement.
        sql = manifest[q].read_text(encoding="utf-8").strip()
        if not sql:
            raise ValueError(("Empty admitted SQL", q))
        texts.add(sql)
    print(
        f"complete={len(complete)}/{len(manifest)} tested_complete={len(complete & tested)} hit_twice_complete={len(complete & active)} "
        f"admitted={len(complete & accepted)} without_full_cost={len(complete - tested - previous)} "
        f"tested_without_pass={len((complete & tested) - accepted)}"
    )
    print(
        f"historical_only={len(previous - positive)} cumulative={len(accepted)} "
        f"distinct_sql={len(texts)} outside_complete={len(accepted - complete)}"
    )


    if not report:
        return
    fixed_results = read_fixed_screens(scans, plans) if scans else {}
    audited = read_no_scan(profiles, plans) if profiles else {}
    seen = set()
    screened = {}
    if screens:
        with Path(screens).open(encoding="utf-8") as stream:
            for row in csv.DictReader(stream):
                q = row["query"]
                key = (q, row["family"])
                if q not in scopes or key in seen:
                    raise ValueError(("Unknown or repeated screen", q))
                seen.add(key)
                rows = int(row["rows"])
                if rows < 0:
                    raise ValueError(("Invalid work", q))
                costs = []
                for label in ("a", "b"):
                    native, fixed, build = (int(row[f"{key}_{label}_us"]) for key in ("native", "fixed", "build"))
                    if build <= 0 or min(native, fixed) < 0 or bool(native) != bool(rows) or bool(fixed) != bool(rows):
                        raise ValueError(("Invalid screening costs", q))
                    costs.append((native, fixed, build))
                if q in audited and (audited[q] != "tiny_input" or not rows):
                    raise ValueError(("Contradictory screen", q))
                # Retain the most promising measured alternative across multiple candidate graphs.
                priority = ("no_input", "tiny_input", "cost", "build_cost", "review_screen")
                gap = screening_gap(rows, costs)
                if q not in screened or priority.index(gap) > priority.index(screened[q]):
                    screened[q] = gap
    result = []
    for plan in sorted(plans, key=lambda r: int(r["query"][1:])):
        q = plan["query"]
        source = plan["source"]
        if q in positive:
            status, gap = "admitted", ""
        elif q in previous:
            status, gap = "historical", ""
        elif q in tested:
            status, gap = "rejected", "cost" if q in active else "missing_hit"
        elif q in fixed_results:
            status, gap = "screened", fixed_results[q]
        elif q in screened:
            gap = screened[q]
            status = "zero_work" if gap == "no_input" else "screened"
        elif q in audited:
            status = audited[q]
            gap = "no_input" if status == "zero_work" else status
        elif q not in complete:
            status, gap = "unmeasured", "no_entry"
        elif source in ("empty", "column_data", "dummy"):
            status, gap = "unmeasured", "check_cardinality"
        else:
            status, gap = "unmeasured", "measure"
        result.append([q, source, scopes[q], plan["operator"], int(q in complete), int(q in active), status, gap])
    write(report, "query source scope operator complete paired_hit admission gap", result)
    print(Counter(r[-2] for r in result))


def guard_gain(predicted, peers, work, executions, cost, observations):
    """Independent corroboration may veto but never promote a losing prediction."""
    if not peers or not work:
        return min(predicted, 0.0)
    peer = median(peers) * work * executions - cost
    guarded = min(predicted, (predicted * observations + peer) / (observations + 1))
    return guarded if peer > 0 else min(guarded, 0.0)


def review_pages(windows, output):
    """Freeze a decision from process A before scoring the independent process B."""
    rows = []
    for (family, query), pair in windows.items():
        source = pair["a"]
        if source[7] != "page_byte":
            continue
        n, _, gain, _, _, work, fee, unit = source
        peers = [p["a"][2] / (p["a"][0] * p["a"][5])
                 for (other, sql), p in windows.items()
                 if other == family and sql != query and p["a"][7] == unit and p["a"][5]]
        prediction = guard_gain(gain - fee, peers, work, n, fee, n)
        publish = prediction > 0 and work > 0
        target = pair["b"]
        if target[0] != n or target[7] != unit:
            raise ValueError(("Inconsistent page window", family, query))
        actual = target[3] > 0 and target[5] > 0
        label = "keep" if publish and actual else "reject" if not publish and not actual else (
            "false_publish" if publish else "false_reject")
        rows.append([family, query, len(peers), round(prediction, 3), target[3], label])
    if rows:
        write(output, "family query peers predicted_us observed_us decision", rows)
        print("Forward data page holdouts", Counter(r[-1] for r in rows))


def review_windows(ledger, baseline, hot_path, forecast_path, pages=None, first_family=None):
    """Backtest both temporal directions. Never infer production traffic from a replay."""
    windows = defaultdict(dict)
    with Path(ledger).open(encoding="utf-8") as stream:
        for row in csv.DictReader(stream):
            key = row["family"], row["query"]
            label = row["window"]
            if label not in ("a", "b") or label in windows[key]:
                raise ValueError(("Invalid window", key, label))
            n, native, fixed, net, noise, hits = (
                int(row[k]) for k in ("pairs", "native_us", "candidate_us", "standalone_net_us", "control_delta_us", "hit_work")
            )
            gross = native - fixed
            charge = gross - net
            if n < 2 or n % 2 or min(native, fixed, hits, charge) < 0 or charge != sum(
                int(row[k]) for k in ("observation_us", "maintenance_us", "retirement_us")
            ):
                raise ValueError(("Invalid charge", key))
            margin = net - abs(noise)
            runs = (charge + abs(noise)) * n // gross + 1 if gross > 0 and hits else None
            windows[key][label] = (n, native, gross, margin, runs, hits, charge + abs(noise), row["work_unit"])
    hot = []
    for (family, query), pair in windows.items():
        if set(pair) != {"a", "b"}:
            raise ValueError(("Missing reverse receipt", family, query))
        a, b = pair["a"], pair["b"]
        if a[7] != b[7]:
            raise ValueError(("Different work units", family, query))
        count, native = a[0] + b[0], a[1] + b[1]
        low, high = sorted((a[3], b[3]))
        if not min(a[5], b[5]):
            action = "no_work"
        elif low > 0:
            action = "profitable"
        elif high > 0:
            action = "unstable"
        elif a[4] and b[4]:
            action = "below_break_even"
        else:
            action = "retain_native"
        hot.append([family, query, count, native, round(native / count, 3), a[2], b[2], low, high, a[7], min(a[5], b[5]), max(a[5], b[5]), action])
    hot.sort(key=lambda r: (-r[3], r[1], r[0]))
    write(hot_path, "family query replay_count native_us mean_native_us gross_a_us gross_b_us low_margin_us high_margin_us work_unit min_work max_work action", hot)
    checks = []
    seen = set()
    with Path(baseline).open(encoding="utf-8") as stream:
        for row in csv.DictReader(stream):
            key = row["family"], row["query"]
            if key in seen or key not in windows:
                raise ValueError(("Invalid baseline", key))
            seen.add(key)
            pair = windows[key]
            runs = [pair[k][4] for k in "ab"]
            if not all(runs) or runs + [max(runs)] != [int(row[k]) for k in ("runs_a", "runs_b", "required_runs")]:
                raise ValueError(("Break-even drift", key))
            for origin, target in ("ab", "ba"):
                a, b = pair[origin], pair[target]
                scaled = a[2] * b[0] - a[6] * a[0]
                predicted = scaled / a[0]
                # Use only the source window. Peers can cap an optimistic gain but cannot promote a loss.
                peers = [
                    w[2] / (w[0] * w[5])
                    for (family, query), observations in windows.items()
                    if family == key[0] and query != key[1]
                    for w in (observations[origin],)
                    if w[7] == a[7] and w[5]
                ]
                capped = min(predicted, median(peers) * a[5] * b[0] - a[6]) if peers else predicted
                guarded = guard_gain(predicted, peers, a[5], b[0], a[6], a[0])
                checks.append([*key, origin, target, a[0], b[0], a[4], b[4], a[4] - b[4],
                               round(predicted, 3), b[3], round(predicted - b[3], 3), int((scaled > 0) == (b[3] > 0)),
                               len(peers), round(capped, 3), round(capped - b[3], 3), int((capped > 0) == (b[3] > 0)),
                               round(guarded, 3), round(guarded - b[3], 3), int((guarded > 0) == (b[3] > 0))])
    write(forecast_path, "family query source target observed_pairs target_pairs predicted_runs target_implied_runs runs_error predicted_margin_us observed_margin_us error_us sign_correct peers capped_margin_us capped_error_us capped_sign_correct guarded_margin_us guarded_error_us guarded_sign_correct", checks)
    if pages:
        review_pages(windows, pages)
        prior_queries = {query for _, query in seen}
        holdouts = {key: pair for key, pair in windows.items() if key[1] not in prior_queries}
        review_pages(holdouts, pages.with_name(pages.stem + "_unseen.csv"))
        if first_family:
            fresh = {}
            excluded = set(prior_queries)
            started = False
            for key, pair in windows.items():
                if pair["a"][7] != "page_byte":
                    continue
                started |= key[0] == first_family
                if started and key[1] not in excluded:
                    fresh[key] = pair
                excluded.add(key[1])
            if not fresh:
                raise ValueError("Missing independent page windows")
            review_pages(fresh, pages.with_name(pages.stem + "_fresh.csv"))
    print(Counter(r[-1] for r in hot))
    if checks:
        print("ids", len({r[1] for r in checks}), "forecasts", len(checks), "median_abs_error_us",
              median(abs(r[11]) for r in checks), "median_abs_runs", median(abs(r[8]) for r in checks),
              "sign_correct", sum(r[12] for r in checks), "peers_available", sum(bool(r[13]) for r in checks),
              "capped_median_abs_error_us", median(abs(r[15]) for r in checks),
              "capped_sign_correct", sum(r[16] for r in checks),
              "guarded_median_abs_error_us", median(abs(r[-2]) for r in checks),
              "guarded_sign_correct", sum(r[-1] for r in checks))


def decode_receipts(name, logs):
    """Rebuild two opposite complete SQL windows from scan decode receipts."""
    unit = None
    result = []
    queries = None
    for order, path in enumerate(logs):
        with Path(path).open(encoding="utf-8") as stream:
            records = list(csv.reader(stream))
        if ["state_database", "test_count"] not in records:
            raise ValueError("Incomplete decode experiment")
        markers = [r for r in records if r and r[0] == "DECODE_UNIT"]
        current = "page_byte" if markers == [["DECODE_UNIT", "page_byte"]] else "footer_byte"
        if (markers and current != "page_byte") or unit not in (None, current):
            raise ValueError("Invalid or inconsistent decode unit")
        unit = current
        pairs = defaultdict(list)
        for r in records:
            if r and r[0] == "DECODE_PAIR":
                pairs[r[1]].append(tuple(map(int, r[2:])))
        (prep,) = [r for r in records if r and r[0] == "DECODE_PREP"]
        published, observation, maintenance, forecast, reserved, rss = map(int, prep[1:])
        (net,) = [r for r in records if r and r[0] == "DECODE_NET"]
        balance, noise, retirement, held, duration = map(int, net[1:])
        if published != 1 or forecast <= observation + maintenance or reserved <= 0 or held != reserved:
            raise ValueError("Invalid publication")
        gross = 0
        ids = set(pairs) - {"training", "validation", "control"}
        if not ids or (queries is not None and ids != queries):
            raise ValueError("Unpaired decode queries")
        queries = ids
        if len(pairs["training"]) not in (8,12,16,20,40) or len(pairs["validation"]) != 2 or len(pairs["control"]) < 2:
            raise ValueError("Invalid calibration")
        for q, samples in pairs.items():
            n = len(samples)
            if n < 2 or n % 2 or any(
                arm != (order ^ int(i % 4 in (1, 2))) or min(a, b, work) < 0
                for i, (arm, a, b, work) in enumerate(samples)
            ):
                raise ValueError(("Invalid decode pair", q))
            native = sum(r[1] for r in samples)
            fixed = sum(r[2] for r in samples)
            work = min(r[3] for r in samples)
            if q in {"training", "control"}:
                if any(r[3] for r in samples) or (q == "control" and native - fixed != noise):
                    raise ValueError("Unexpected training or control work")
                if q == "training" and observation < max(0, fixed - native):
                    raise ValueError("Undercharged observation")
            elif q == "validation":
                if not work or forecast != len(pairs["training"]) * min(r[1] - r[2] for r in samples) or maintenance < native + fixed:
                    raise ValueError("Invalid prediction or charge")
            else:
                if not re.fullmatch(r"Q[0-9]+", q) or n != len(pairs["control"]) or (unit == "footer_byte" and not work):
                    raise ValueError(("Missing decode work", q))
                gross += native - fixed
                standalone = native - fixed - observation - maintenance - retirement
                result.append([name, "ab"[order], q, n, native, fixed, observation, maintenance, retirement,
                               standalone, balance, noise, unit, work])
        if gross - observation - maintenance - retirement != balance:
            raise ValueError("Invalid decode net")
    return result


def benefits(ledger, output, workloads=None, shared_output=None, sql_dir=None, prior=(),
             report=None, screens=None, profiles=None, scans=None, reuse=None):
    """Verify shared costs before computing conservative per-query break-even estimates."""
    windows = defaultdict(dict)
    hits = defaultdict(dict)
    with Path(ledger).open(encoding="utf-8") as stream:
        for row in csv.DictReader(stream):
            name, label, query = (row.pop(key) for key in ("family", "window", "query"))
            window = windows[name, label]
            if query in window or label not in ("a", "b"):
                raise ValueError((name, label, query))
            if "work_unit" in row:
                unit = row.pop("work_unit")
                work = int(row.pop("hit_work"))
                if work < 0 or unit not in {"row", "predicate_input", "footer_byte", "page_byte"}:
                    raise ValueError(("Invalid workload receipt", name, query))
                hits[name, query][label] = (unit, work)
            window[query] = {k: int(v) for k, v in row.items()}
    if not windows:
        raise ValueError("Empty ledger")
    entries = defaultdict(list)
    cohorts = []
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
        pairs = sum(r["pairs"] for r in window.values())
        cost = sum(shared[0])
        noise = abs(shared[1])
        # Keep rejected workloads in the original mix. One training bill per process.
        cohorts.append(
            [
                name,
                label,
                " ".join(window),
                len(window),
                pairs,
                gross,
                cost,
                shared[2],
                noise,
                int(shared[2] > noise),
                (cost + noise) * pairs // gross + 1 if gross > 0 else "",
            ]
        )
    results = []
    for (name, query), samples in entries.items():
        accepted = all(r["standalone_net_us"] > abs(r["control_delta_us"]) for r, _ in samples)
        if hits:
            evidence = hits[name, query]
            if (
                evidence.keys() != {"a", "b"}
                or evidence["a"][0] != evidence["b"][0]
                or (accepted and not min(evidence[w][1] for w in "ab"))
            ):
                raise ValueError(("Missing paired work", name, query))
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
    # Prefer the last recorded passing version per query, not the largest observed speedup.
    unique = {}
    for row in results:
        if row[2]:
            unique[row[1]] = row
    native = sum(r[4] for r in unique.values())
    net = sum(r[5] for r in unique.values())
    if workloads:
        with Path(workloads).open(encoding="utf-8") as stream:
            plans = list(csv.DictReader(stream))
        eligible = {r["query"] for r in plans if r["scope"] in {"partial", "scan", "node"}}
        tested = {q for _, q in entries}
        active = {q for (_, q), pair in hits.items() if all(n > 0 for _, n in pair.values())}
        if not hits or not tested <= {r["query"] for r in plans} or len(plans) != len({r["query"] for r in plans}):
            raise ValueError("Need unique workload plans and paired receipts")
        print(
            f"eligible={len(eligible)}/{len(plans)} ({len(eligible)/len(plans):.2%}) "
            f"tested={len(tested)} hit_twice={len(active)} ({len(active)/len(tested):.2%}) "
            f"positive={len(unique)} ({len(unique)/len(tested):.2%})"
        )
        if sql_dir:
            conversion(plans, tested, active, set(unique), sql_dir, prior, report, screens, profiles, scans)
    write(output, "family query positive executions native_us standalone_net_us break_even_runs", results)
    if reuse:
        # Both windows must show work and a positive gross margin. This is a forecast only.
        opportunities = []
        for (name, query), pair in hits.items():
            if query in unique or query in prior or not all(work for _, work in pair.values()):
                continue
            counts = []
            for label in "ab":
                r = windows[name, label][query]
                gross = r["native_us"] - r["candidate_us"]
                if gross <= 0:
                    break
                cost = gross - r["standalone_net_us"] + abs(r["control_delta_us"])
                counts.append(cost * r["pairs"] // gross + 1)
            if len(counts) == 2:
                opportunities.append([name, query, *counts, max(counts)])
        opportunities.sort(key=lambda r: (r[-1], int(r[1][1:]), r[0]))
        write(reuse, "family query runs_a runs_b required_runs", opportunities)
    if shared_output:
        write(
            shared_output,
            "family window queries distinct_ids executions gross_us charges_us net_us noise_us positive break_even_runs",
            cohorts,
        )
    print(f"queries={len(unique)} native_us={native} net_us={net} weighted={net/native if native else 0:.4%}")


def automatic_windows(prefixes, output):
    """Reconcile CheckBusinessCycle logs with the ordered training and holdout SQL in each freeze."""
    result = []
    seen = set()
    for prefix in prefixes:
        name = Path(prefix).name
        inputs = []
        texts = set()
        for line in Path(prefix + ".freeze").read_text().splitlines():
            digest, filename = line.split(maxsplit=1)
            path = Path(filename)
            if path.parent.name != "queries_full" or path.suffix != ".sql":
                continue
            data = path.read_bytes()
            if hashlib.sha256(data).hexdigest() != digest or not data.strip():
                raise ValueError(("Invalid SQL input", path))
            inputs.append(path.stem)
            texts.add(data.strip())
        if len(inputs) != 3 or len(texts) != 3 or len(set(inputs)) != 3 or name in seen:
            raise ValueError(("Expected one training SQL and two distinct holdouts", prefix))
        seen.add(name)
        previous_pairs = None
        for process in (0, 1):
            log = f"{prefix}{process}.log"
            events = defaultdict(list)
            with Path(log).open(encoding="utf-8") as stream:
                for row in csv.reader(stream):
                    if row:
                        events[row[0]].append(row[1:])
            if events["state_database"] != [["test_count"]]:
                raise ValueError(("Incomplete test", log))
            (publication,) = events["ORDER_AUTO"]
            status, version, obs, prep, saving, validated, reserved, rss = map(int, publication)
            (work,) = events["TRAIN_WORK"]
            (cost,) = events["ORDER_NET"]
            net, noise, retire = map(int, cost)
            if (status != 7 or min(version, saving, validated, reserved, rss) <= 0
                    or min(obs, prep, retire) < 0 or reserved > 2**20 or rss > 2**31
                    or len(work) != 4 or min(map(int, work)) <= 0):
                raise ValueError(("Invalid publication", log))
            windows = events["ORDER_WINDOW"]
            pairs = len(windows) - 1
            order = inputs[1:][::1 - 2 * process] * (pairs // 2) + ["control"]
            if pairs < 2 or [w[0] for w in windows] != order:
                raise ValueError(("Invalid holdout order", log))
            if previous_pairs is not None and pairs != previous_pairs:
                raise ValueError(("Unbalanced holdouts", prefix))
            previous_pairs = pairs
            hits = events["BUSINESS_HITS"]
            if [q for q, _ in hits] != [q for q in order for _ in range(2)]:
                raise ValueError(("Missing paired hits", log))
            deltas = []
            for index, (query, rows, native, candidate, review) in enumerate(windows):
                control = query == "control"
                if review != ("3" if control else "2") or min(int(native), int(candidate)) <= 0:
                    raise ValueError(("Invalid review", log, query))
                for _, hit in hits[2 * index:2 * index + 2]:
                    valid = int(hit) == int(rows) == 0 if control else 0 < int(hit) <= int(rows)
                    if not valid:
                        raise ValueError(("Incorrect hit count", log, query))
                deltas.append(int(native) - int(candidate))
            gross = sum(deltas[:-1])
            if noise != deltas[-1] or net != gross - obs - prep - retire or net <= abs(noise):
                raise ValueError(("Invalid automatic net", log))
            result.append([name, process, *inputs, version, pairs, obs, prep, retire, gross, net, noise, reserved, rss])
    write(output, "run process training holdout_a holdout_b version pairs_per_holdout observation_ns "
          "preparation_ns retirement_ns gross_ns net_ns control_delta_ns reserved_bytes worker_rss_bytes", result)


if __name__ == "__main__":
    if sys.argv[1:2] == ["--review-windows"]:
        if len(sys.argv) not in (6, 7, 8):
            sys.exit("Usage: summarize_inventory.py --review-windows LEDGER BASELINE HOT_CSV FORECAST_CSV [PAGE_CSV [FIRST_FAMILY]]")
        review_windows(*map(Path, sys.argv[2:7]), first_family=sys.argv[7] if len(sys.argv) == 8 else None)
        sys.exit(0)
    if sys.argv[1:2] == ["--decode-receipts"]:
        if len(sys.argv) != 5:
            sys.exit("Usage: summarize_inventory.py --decode-receipts NAME LOG_A LOG_B")
        csv.writer(sys.stdout, lineterminator="\n").writerows(decode_receipts(sys.argv[2], sys.argv[3:]))
        sys.exit(0)
    if sys.argv[1:2] == ["--automatic-windows"]:
        if len(sys.argv) < 4:
            sys.exit("Usage: summarize_inventory.py --automatic-windows OUTPUT_CSV PREFIX [PREFIX ...]")
        automatic_windows(sys.argv[3:], Path(sys.argv[2]))
        sys.exit(0)
    if sys.argv[1:2] in (["--scan-screens"], ["--fixed-screens"]):
        if len(sys.argv) < 5:
            sys.exit("Usage: summarize_inventory.py --scan-screens OUTPUT_CSV LOG_A LOG_B [LOG_A LOG_B ...]")
        fixed_screens(sys.argv[3:], Path(sys.argv[2]))
        sys.exit(0)
    if sys.argv[1:2] == ["--no-scan"]:
        if len(sys.argv) != 6:
            sys.exit("Usage: summarize_inventory.py --no-scan PLAN_LOG SAMPLE_LOG SQL_DIR OUTPUT_CSV")
        no_scan(sys.argv[2], sys.argv[3], Path(sys.argv[4]), Path(sys.argv[5]))
        sys.exit(0)
    if sys.argv[1:2] == ["--benefits"]:
        if not 4 <= len(sys.argv) <= 13:
            sys.exit(
                "Usage: summarize_inventory.py --benefits LEDGER OUTPUT_CSV "
                "[OPPORTUNITIES [SHARED_CSV [SQL_DIR [PRIOR_IDS [REPORT [SCREENS [PROFILES [FIXED [REUSE]]]]]]]]]"
            )
        benefits(
            sys.argv[2],
            Path(sys.argv[3]),
            sys.argv[4] if len(sys.argv) >= 5 else None,
            Path(sys.argv[5]) if len(sys.argv) >= 6 else None,
            Path(sys.argv[6]) if len(sys.argv) >= 7 else None,
            sys.argv[7].split(",") if len(sys.argv) >= 8 else (),
            Path(sys.argv[8]) if len(sys.argv) >= 9 else None,
            Path(sys.argv[9]) if len(sys.argv) >= 10 else None,
            Path(sys.argv[10]) if len(sys.argv) >= 11 else None,
            Path(sys.argv[11]) if len(sys.argv) >= 12 else None,
            Path(sys.argv[12]) if len(sys.argv) == 13 else None,
        )
        sys.exit(0)
    if sys.argv[1:2] == ["--supplement-opportunities"]:
        if len(sys.argv) < 7:
            sys.exit("Usage: summarize_inventory.py --supplement-opportunities PLAN SQL_DIR PRIOR OUTPUT SAMPLE...")
        opportunities(sys.argv[2], Path(sys.argv[3]), Path(sys.argv[5]), sys.argv[6:], prior=sys.argv[4])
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
