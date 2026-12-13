from collections import Counter
from pathlib import Path
import gzip
import json
import re

work = Path(__file__).resolve().parent

def read(path):
    log = gzip.open(path, "rt").read()
    triggers = Counter((int(rule), int(legal), int(candidates))
                       for rule, legal, candidates in re.findall(
                           r"^TRIGGER rule=(\d+) expression=\d+ version=\d+ legal=(\d+) candidates=(\d+)$", log, re.M))
    counts = {int(kind): int(value) for kind, value in re.findall(r"^WORK kind=(\d+) value=(\d+)$", log, re.M)}
    mandatory = int(re.search(r"^MANDATORY value=(\d+)$", log, re.M).group(1))
    by_expression = Counter((int(rule), int(expr), int(legal), int(candidates))
                            for rule, expr, legal, candidates in re.findall(
                                r"^TRIGGER rule=(\d+) expression=(\d+) version=\d+ legal=(\d+) candidates=(\d+)$", log, re.M))
    return triggers, counts, mandatory, by_expression

baseline = work.parents[1] / "a6_group_key_domain_cap_v1" / "q16" / "diagnostic_closure" / "tests.log.gz"
old = read(baseline)
new = read(work / "diagnostic_closure" / "tests.log.gz")
changes = [{"rule": rule, "legal": legal, "candidates": candidates, "before": old[0][rule, legal, candidates],
            "after": new[0][rule, legal, candidates]}
           for rule, legal, candidates in sorted(old[0].keys() | new[0].keys())
           if old[0][rule, legal, candidates] != new[0][rule, legal, candidates]]
differing_bindings = []
for (rule, expression, legal, candidates), count in (old[3] - new[3]).items():
    assert rule == 15 and legal == 1 and candidates == 0 and count == 1
    assert (new[3] - old[3])[rule, expression, 0, candidates] == count
    differing_bindings.append(expression)
assert sum((new[3] - old[3]).values()) == len(differing_bindings)
comparison = json.loads((work / "comparison.json").read_text())
result = {
    "filtered_trigger_differences": changes,
    "skipped_binding_root_expressions": sorted(differing_bindings),
    "other_graph_comparisons": {key: value for key, value in comparison.items()
                                 if isinstance(value, bool) and key != "trigger_totals"},
    "work_before": old[1],
    "work_after": new[1],
    "work_reduction": sum(old[1].values()) - sum(new[1].values()),
    "mandatory_before": old[2],
    "mandatory_after": new[2],
}
print(json.dumps(result, indent=2))
