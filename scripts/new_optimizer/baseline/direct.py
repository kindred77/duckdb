"""Freeze a family-balanced direct pass and turn paired TSV into offline screening rows."""

from collections import defaultdict
import hashlib
import random
import re


# Coarse workload labels only. Quoted text and comments must not supply keywords.
TEXT = re.compile(r"""'(?:''|[^'])*'|"(?:""|[^"])*"|--[^\n]*|/\*.*?\*/""", re.S)
FAMILIES = (
    ("window", r"\bover\s*\("),
    ("set", r"\b(union|except|intersect)\b"),
    ("subquery", r"\bexists\s*\(|\bin\s*\(\s*select\b"),
    ("outer", r"\b(left|right|full|semi|anti)\s+(outer\s+)?join\b"),
    ("join", r"\bjoin\b"),
    ("distinct", r"\bdistinct\b"),
    ("group", r"\bgroup\s+by\b"),
    ("aggregate", r"\b(count|sum|avg|min|max)\s*\("),
    ("top", r"\blimit\b"),
    ("sort", r"\border\s+by\b"),
)


def family(sql):
    text = TEXT.sub(" ", sql).lower()
    return next(
        (name for name, pattern in FAMILIES if re.search(pattern, text)), "other"
    )


def manifest(folder, seed):
    files = sorted(folder.glob("*.sql"))
    expected = {f"Q{i:02}" for i in range(1, 811) if i not in {60, 61, 62, 63, 64, 99}}
    if {p.stem for p in files} != expected:
        raise ValueError("Unexpected SQL corpus")
    rng = random.Random(seed)
    groups = defaultdict(list)
    for path in files:
        data = path.read_bytes()
        name = family(data.decode())
        groups[name].append(
            dict(id=path.stem, family=name, sha256=hashlib.sha256(data).hexdigest())
        )
    # Shuffle adjacent pairs together to alternate the first arm within every family.
    pairs, singles = [], []
    for group in groups.values():
        rng.shuffle(group)
        if len(group) % 2:
            singles.append(group.pop())
        pairs.extend(zip(group[::2], group[1::2]))
    rng.shuffle(pairs)
    rng.shuffle(singles)
    rows = [row for pair in pairs for row in pair] + singles
    for index, row in enumerate(rows):
        row["order"] = "AB" if index % 2 == 0 else "BA"
    return rows


# SearchOutcome entries with an executable winner, excluding COMPLETED.
LIMITED_WINNERS = {
    2: "budget",
    4: "stage_limit",
    6: "cost_threshold",
    7: "stage_timeout",
}


def read_direct(lines, schedule, invalid=()):
    stream = iter(lines)
    rows = []
    for query in schedule:
        key, order = query["id"], query["order"]
        if order not in ("AB", "BA"):
            raise ValueError("Bad schedule")
        arms = {}
        errors = []
        risks = []
        reference = False
        for side in order:
            fields = next(stream, "").split()
            if len(fields) != 9 or fields[:2] != [key, side]:
                raise ValueError(f"Missing or out-of-order record {key} {side}")
            e, p, x, path, outcome, count = map(int, fields[2:8])
            verdict = fields[-1]
            if verdict == "error":
                errors.append(side + ":error")
            elif verdict != ("equal" if reference else "first"):
                errors.append(side + ":" + verdict)
            reference |= verdict != "error"
            if path != (1 if side == "A" else 2):
                errors.append(side + ":path=" + str(path))
            elif side == "B":
                if outcome in LIMITED_WINNERS:
                    risks.append(LIMITED_WINNERS[outcome])
                elif outcome != 0:
                    errors.append("B:outcome=" + str(outcome))
            if e <= 0 or (p, x) != (-1, -1) and (min(p, x) < 0 or p + x > e):
                raise ValueError(f"Invalid timing {key} {side}")
            arms[side] = (e, p, x, count, path)
        if arms["A"][3] != arms["B"][3] or arms["A"][3] < 0:
            errors.append("count")
        times = {
            w: [arms[s][i] for s in "AB"]
            for i, w in enumerate("EPX")
            if all(arms[s][i] >= 0 for s in "AB")
        }
        rows.append(
            dict(
                id=key,
                order=order,
                family=query["family"],
                times=times,
                risks=risks,
                status=",".join(errors) or "ok",
                path={1: "native", 2: "cbo"}.get(arms["B"][4], "unknown"),
            )
        )
        if key in invalid:
            rows[-1]["contaminated"] = True
            if not errors:
                rows[-1].update(status="invalid", reason="host swap interval")
    if next(stream, None) is not None:
        raise ValueError("Extra records")
    return rows


def invalid_pairs(raw, events):
    """Map guarded byte intervals to complete or in-flight paired submissions."""
    ranges = [e["invalid_bytes"] for e in events if "invalid_bytes" in e]
    invalid = set()
    offset = 0
    for line in raw.splitlines(keepends=True):
        end = offset + len(line)
        if any(left <= end and right >= offset for left, right in ranges):
            invalid.add(line.split()[0].decode())
        offset = end
    return invalid
