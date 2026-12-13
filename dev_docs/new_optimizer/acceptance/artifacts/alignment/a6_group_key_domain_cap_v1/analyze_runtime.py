from collections import defaultdict
from itertools import product
from pathlib import Path
import argparse
import json

parser = argparse.ArgumentParser()
parser.add_argument("log", type=Path)
args = parser.parse_args()

observations = {}
sketches = {}
for line in args.log.read_text().splitlines():
    if line.startswith("SKETCH "):
        fields = dict(field.split("=", 1) for field in line.split()[1:])
        layout = fields.pop("layout")
        assert layout not in sketches
        sketches[layout] = {key: int(value) for key, value in fields.items()}
        continue
    if not line.startswith("OBSERVED "):
        continue
    values = dict(field.split("=", 1) for field in line.split()[1:])
    table = values.pop("table")
    setting = tuple(int(values.pop(key)) for key in ("threads", "external", "repeat"))
    key = (table, *setting)
    assert key not in observations, key
    observations[key] = {key: float(value) for key, value in values.items()}

tables = ("interleaved", "clustered")
assert observations.keys() == set(product(tables, (1, 2), (0, 1), range(3)))
report = defaultdict(list)
for (table, threads, external, repeat), row in observations.items():
    assert row["in_rows"] == 655360
    assert row["observed_count_finalize"] == 4096
    assert row["modeled_finalize"] == row["modeled_init"] == 2 * row["out_rows"]
    assert row["modeled_combine"] == 0

    duplicates = row["observed_count_combine"]
    if threads == 1:
        assert duplicates == 0
    elif table == "interleaved":
        assert duplicates == 4096
    else:
        assert 0 < duplicates < 4096

    # Each final key takes the first local state by row copy and combines the others.
    source_states = 4096 + duplicates
    extra_inits = row["observed_count_init"] - source_states
    assert extra_inits == (source_states if external else 0)
    report[table].append({"threads": threads, "forced_external": bool(external), "repeat": repeat,
                          **{key: int(value) for key, value in row.items()},
                          "inferred_source_states": int(source_states),
                          "inferred_restore_initializations": int(extra_inits)})
assert sketches.keys() == {"interleaved", "clustered", "phase_rotated"}
assert len({(x["rows"], x["groups"], x["samples"], x["full_estimate"]) for x in sketches.values()}) == 1
assert sketches["clustered"] == sketches["phase_rotated"]
assert sketches["interleaved"]["sampled_estimate"] < sketches["interleaved"]["groups"] / 2
for table in tables:
    assert all(row["out_rows"] == min(sketches[table]["sampled_estimate"], sketches[table]["groups"]) for row in report[table])
print(json.dumps({"execution_assertions_passed": len(observations), "observations": report,
                  "independent_storage_sketches": sketches}, indent=2))
