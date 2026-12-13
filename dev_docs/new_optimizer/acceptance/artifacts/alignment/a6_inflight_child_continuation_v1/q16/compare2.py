import collections, functools, hashlib, json, re, gzip
from pathlib import Path

out = Path(__file__).resolve().parent
texts = [
    gzip.decompress((out / "diagnostic_baseline.log.gz").read_bytes()).decode(),
    gzip.decompress((out / "diagnostic_closure/tests.log.gz").read_bytes()).decode(),
]


def digest(v):
    return hashlib.sha256(json.dumps(v, sort_keys=True).encode()).hexdigest()


def normalize_operator(op):
    content = " ".join(
        line.split("│")[1].strip() for line in op.splitlines() if "│" in line
    )
    parts = re.split(r"('(?:''|[^'])*'|\"(?:\"\"|[^\"])*\")", content)
    return "".join(
        value if i % 2 else re.sub(r"\s+", " ", re.sub(r"#\[\d+\.", "#[T.", value))
        for i, value in enumerate(parts)
    ).strip()


def extract(text):
    groups = collections.defaultdict(list)
    expressions = {}
    bindings = {}
    for match in re.finditer(
        r"^LOGICAL group=(\d+) expression=(\d+) type=(\d+) rule=(\d+) source=(\d+) children=([^\n]*)\n(.*?)(?=^LOGICAL |^TRIGGER )",
        text,
        re.M | re.S,
    ):
        g, e, t, rule, source, children, op = match.groups()
        bindings[int(e)] = re.findall(r"#\[(\d+)\.\d+\]", op)
        item = (
            int(t),
            normalize_operator(op),
            tuple(int(x.split(":")[1]) for x in children.split(",") if x),
        )
        expressions[int(e)] = item
        groups[int(g)].append(item)

    @functools.lru_cache(None)
    def group(g):
        return digest(sorted(expr(x) for x in groups[g]))

    def expr(item):
        return digest([item[0], item[1], [group(g) for g in item[2]]])

    costs = {}
    cost_contexts = {}
    for line in text.splitlines():
        if not line.startswith("COST "):
            continue
        m = re.match(
            r"COST id=(\d+) context=(\d+) group=(\d+) stage=(\d+) expression=(\d+) (.*?) children=([^ ]*) (.*)",
            line,
        )
        assert m, line
        i, ctx, g, stage, e, body, ch, tail = m.groups()
        cost_contexts[int(i)] = int(ctx)
        costs[int(i)] = (
            int(g),
            int(stage),
            int(e),
            body,
            tuple(int(x) for x in ch.split(",") if x),
            tail,
        )

    @functools.lru_cache(None)
    def cost(i):
        g, stage, e, body, children, tail = costs[i]
        return digest(
            [
                group(g),
                stage,
                expr(expressions[e]),
                body,
                [cost(c) for c in children],
                tail,
            ]
        )

    def local_cost(i):
        g, stage, e, body, children, tail = costs[i]
        return digest([group(g), stage, expr(expressions[e]), body, tail])

    return {
        "binding_nodes": [(expr(v), bindings[e]) for e, v in expressions.items()],
        "logical_groups": collections.Counter(group(g) for g in groups),
        "logical_expressions": collections.Counter(
            expr(v) for v in expressions.values()
        ),
        "local_cost_records": collections.Counter(
            digest([group(g), stage, expr(expressions[e]), body, tail])
            for g, stage, e, body, children, tail in costs.values()
        ),
        "cost_dag": collections.Counter(cost(i) for i in costs),
        "cost_edges": [
            {"id": i, "local_signature": local_cost(i), "dag_signature": cost(i),
             "context": cost_contexts[i], "group": g, "stage": stage,
             "expression": e, "metrics": body, "metadata": tail,
             "children": [{"id": c, "metrics": costs[c][3], "expression": costs[c][2],
                           "context": cost_contexts[c], "group": costs[c][0], "stage": costs[c][1],
                           "operator": expressions[costs[c][2]][1], "metadata": costs[c][-1],
                           "dag_signature": cost(c), "local_signature": local_cost(c)} for c in children]}
            for i, (g, stage, e, body, children, tail) in costs.items()
        ],
        "trigger_totals": collections.Counter(
            re.sub(r" expression=\d+ version=\d+", "", l)
            for l in text.splitlines()
            if l.startswith("TRIGGER ")
        ),
        "root_plans": re.findall(r"ROOT_PLAN .*?\n.*?\nEND_ROOT_PLAN", text, re.S),
        "selected": text.split("SELECTED\n")[1].split("\nPROFILE ")[0].rstrip(),
        "space": [l for l in text.splitlines() if l.startswith("SPACE ")],
    }


a, b = map(extract, texts)
x_edges, y_edges = a.pop("cost_edges"), b.pop("cost_edges")
x = a.pop("binding_nodes")
y = b.pop("binding_nodes")
# Find one consistent bijection for every printed table binding, preserving expression membership.
choices = collections.defaultdict(list)
for i, (signature, refs) in enumerate(y):
    choices[signature].append((i, refs))
ordered = sorted(x, key=lambda v: len(choices[v[0]]))


def match(index, forward, reverse, used):
    if index == len(ordered):
        return forward
    signature, left = ordered[index]
    for node, right in choices[signature]:
        if node in used or len(left) != len(right):
            continue
        f = forward.copy()
        r = reverse.copy()
        valid = True
        for l, v in zip(left, right):
            if (l in f and f[l] != v) or (v in r and r[v] != l):
                valid = False
                break
            f[l] = v
            r[v] = l
        if valid:
            result = match(index + 1, f, r, used | {node})
            if result is not None:
                return result
    return None


bijection = match(0, {}, {}, set())
result = {k: a[k] == b[k] for k in a}
result["referenced_binding_bijection"] = bijection is not None
result["binding_map"] = bijection
result["cost_dag_differences"] = {
    "before_only": sum((a["cost_dag"] - b["cost_dag"]).values()),
    "after_only": sum((b["cost_dag"] - a["cost_dag"]).values()),
}
pairings = []
only_x = a["cost_dag"] - b["cost_dag"]
only_y = b["cost_dag"] - a["cost_dag"]
for edge in x_edges:
    key = edge["dag_signature"]
    if not only_x[key]:
        continue
    only_x[key] -= 1
    matches = [
        other for other in y_edges if other["local_signature"] == edge["local_signature"]
        and only_y[other["dag_signature"]]
    ]
    assert len(matches) == 1, (edge, matches)
    other = matches[0]
    only_y[other["dag_signature"]] -= 1
    pairings.append({"before": edge, "after": other})
assert not any(only_x.values()) and not any(only_y.values())
shared_dag = a["cost_dag"] & b["cost_dag"]
changed_ancestors = {(p["before"]["dag_signature"], p["after"]["dag_signature"]) for p in pairings}
child_swaps = []
for pair in pairings:
    assert len(pair["before"]["children"]) == len(pair["after"]["children"])
    for before, after in zip(pair["before"]["children"], pair["after"]["children"]):
        if before["dag_signature"] == after["dag_signature"]:
            continue
        if (before["dag_signature"], after["dag_signature"]) in changed_ancestors:
            continue
        assert before["dag_signature"] in shared_dag and after["dag_signature"] in shared_dag
        assert all(before[k] == after[k] for k in ["context", "group", "stage", "metrics", "metadata"])
        child_swaps.append((pair["before"]["id"], before["id"], after["id"]))
assert len(pairings) == 3
assert sorted(child_swaps) == [(1500, 1112, 1101), (1545, 1112, 1101)], child_swaps
detail = {"pairs": pairings, "shared_child_swaps": child_swaps, "allocation_space": [a["space"], b["space"]]}
(out / "cost_dag_differences.json").write_text(json.dumps(detail, indent=2) + "\n")
result["comparison_scope"] = (
    "Active logical graph with one global printed-binding bijection; printed local cost records, trigger totals, root plans and selection. Raw allocated slots and selected-child cost DAG are reported separately; no unrecorded property equivalence is claimed."
)

result["active_space"] = [
    {
        "groups": sum(v["logical_groups"].values()),
        "expressions": sum(v["logical_expressions"].values()),
    }
    for v in [a, b]
]
result["work"] = [
    [l for l in t.splitlines() if l.startswith(("WORK ", "TRACE "))] for t in texts
]
(out / "comparison.json").write_text(json.dumps(result, indent=2) + "\n")
print(json.dumps(result, indent=2))
assert (
    all(result[k] for k in a if k not in ["space", "cost_dag"])
    and result["referenced_binding_bijection"]
)
