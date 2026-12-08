"""Check captured segment metadata against independently generated key values."""

import json
from pathlib import Path

ROOT = Path(__file__).resolve().parent
rows = json.loads((ROOT / "stdout.json").read_text())
summary = {}
for name in ("ascending", "descending", "permuted"):
    segments = sorted(
        (row for row in rows if row["distribution"] == name),
        key=lambda row: (row["row_group_id"], row["start"]),
    )
    groups = []
    global_start = 0
    for group_id in sorted({row["row_group_id"] for row in segments}):
        group = [row for row in segments if row["row_group_id"] == group_id]
        local_start = 0
        for row in group:
            assert row["start"] == local_start
            assert not row["has_updates"] and not row["persistent"]
            indices = range(global_start + local_start, global_start + local_start + row["count"])
            if name == "ascending":
                values = [i // 5 for i in indices]
            elif name == "descending":
                values = [59999 - i // 5 for i in indices]
            else:
                values = [(i * 37) % 60000 for i in indices]
            assert row["stats"]["min"] == min(values)
            assert row["stats"]["max"] == max(values)
            assert row["stats"]["has_no_null"] and not row["stats"]["has_null"]
            local_start += row["count"]
        groups.append(
            {
                "row_group_id": group_id,
                "fixture_offset": global_start,
                "rows": local_start,
                "min": min(row["stats"]["min"] for row in group),
                "max": max(row["stats"]["max"] for row in group),
            }
        )
        global_start += local_start
    assert global_start == 300000
    summary[name] = {"segments": len(segments), "groups": groups}
assert len(rows) == 84
assert all(a["max"] <= b["min"] for a, b in zip(summary["ascending"]["groups"], summary["ascending"]["groups"][1:]))
assert all(a["min"] >= b["max"] for a, b in zip(summary["descending"]["groups"], summary["descending"]["groups"][1:]))
permuted_groups = summary["permuted"]["groups"]
assert max(group["min"] for group in permuted_groups) < min(group["max"] for group in permuted_groups)
print(json.dumps(summary, indent=2))
