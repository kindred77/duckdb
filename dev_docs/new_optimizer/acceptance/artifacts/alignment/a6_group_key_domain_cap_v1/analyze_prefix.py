from pathlib import Path
import json
import sys

text = Path(sys.argv[1]).read_text()
decoder = json.JSONDecoder()
plans = []
while text.strip():
    text = text.lstrip()
    plan, end = decoder.raw_decode(text)
    plans.append(plan)
    text = text[end:]
assert len(plans) == 3, len(plans)

def walk(node):
    yield node
    for child in node.get("children", []):
        yield from walk(child)

summary = {}
for name, expected_limit, plan in zip(("periodic_regression", "periodic_holdout", "clustered_skew"), (5, 7, 5), plans):
    nodes = [node for root in plan["operator"] for node in walk(root)]
    limit = next(n for n in nodes if n.get("type") == "STREAMING_LIMIT")
    sink = next(n for n in nodes if n.get("type") == "LIMITED_DISTINCT")
    sources = [n for n in walk(sink) if not n.get("children")]
    assert len(sources) == 1
    source = sources[0]
    assert limit["intermediate_rows"] == expected_limit
    summary[name] = {
        "returned": limit["intermediate_rows"],
        "groups_produced_by_sink": sink["intermediate_rows"],
        "source": source["name"],
        "rows_delivered_by_source": source["intermediate_rows"],
        "operator_rows_scanned": source.get("rows_scanned"),
    }
assert summary["periodic_regression"]["rows_delivered_by_source"] <= 2048
assert summary["periodic_holdout"]["rows_delivered_by_source"] <= 2048
assert summary["clustered_skew"]["rows_delivered_by_source"] > 180000
print(json.dumps(summary, indent=2))
