from collections import Counter
from pathlib import Path
import gzip
import json
import math
import re

workdir = Path(__file__).parent

def read(path):
    log = gzip.open(path, "rt").read()
    costs = {}
    state = {}
    for line in log.splitlines():
        if line.startswith("COST "):
            body, rest = line.split(" functions=", 1)
            fields = dict(field.split("=", 1) for field in body.split()[1:])
            costs[int(fields.pop("id"))] = fields, rest
        elif line.startswith("STATE_WORK "):
            fields = dict(field.split("=", 1) for field in line.split()[1:])
            state[int(fields.pop("id"))] = {key: float(value) for key, value in fields.items()}
    shape = re.sub(r"^ROOT_PLAN \d+ \S+", "ROOT_PLAN", log, flags=re.M)
    roots = re.findall(r"^ROOT_PLAN\n.*?\nEND_ROOT_PLAN", shape, re.M | re.S)
    selected = log.split("SELECTED\n")[1].split("\nPROFILE ")[0].rstrip()
    return costs, state, roots, selected

before, before_state, before_roots, before_selected = read(workdir / "diagnostic_baseline.log.gz")
after, after_state, after_roots, after_selected = read(workdir / "diagnostic_closure/tests.log.gz")
deltas = {i: float(after[i][0]["cpu"]) - float(before[i][0]["cpu"]) for i in before.keys() & after.keys()}
structural = []
unexpected_local = []
unexplained = []
unexplained_total = []
counted = Counter()
for i, delta in deltas.items():
    old, old_tail = before[i]
    new, new_tail = after[i]
    if (old_tail != new_tail or
            {k: v for k, v in old.items() if k not in ("cpu", "total")} !=
            {k: v for k, v in new.items() if k not in ("cpu", "total")}):
        structural.append(i)
        continue
    prev_work, new_work = before_state.get(i, {}), after_state.get(i, {})
    expected = prev_work.copy()
    if new["op"] == "AGGREGATE" and new["impl"] == "6" and prev_work:
        assert prev_work["initialize"] == 0
        expected["initialize"] = float(new["groups"]) * new_tail.split(" output_nulls=", 1)[0].count(";")
    if expected != new_work:
        unexpected_local.append(i)
    local = new_work.get("initialize", 0) - prev_work.get("initialize", 0)
    children = [int(c) for c in new["children"].split(",") if c]
    if any(child not in deltas for child in children):
        unexplained.append(i)
        continue
    if not math.isclose(delta, local + sum(deltas[child] for child in children), abs_tol=1e-9):
        unexplained.append(i)
    total_delta = float(new["total"]) - float(old["total"])
    if not math.isclose(total_delta, delta, abs_tol=1e-9):
        unexplained_total.append(i)
    if local:
        counted[new["op"]] += 1
    if delta:
        counted["nonzero_total_cpu_delta"] += 1
result = {
    "cost_counts": [len(before), len(after)],
    "equal_ids": before.keys() == after.keys(),
    "equal_state_work_ids": before_state.keys() == after_state.keys(),
    "equal_root_shapes": before_roots == after_roots,
    "equal_selected": before_selected == after_selected,
    "structural_differences_on_matched_ids": structural,
    "unexpected_local_state_work": unexpected_local,
    "unexplained_cpu_deltas": unexplained,
    "unexplained_total_deltas": unexplained_total,
    "nonzero_deltas": dict(counted),
}
(workdir / "initialize_comparison.json").write_text(json.dumps(result, indent=2) + "\n")
print(json.dumps(result, indent=2))
assert result["equal_ids"] and result["equal_state_work_ids"]
assert result["equal_root_shapes"] and result["equal_selected"]
assert not (structural or unexpected_local or unexplained or unexplained_total)
