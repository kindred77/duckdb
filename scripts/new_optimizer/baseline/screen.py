"""Offline screening of one direct-pass configuration. All durations use the same unit."""

import argparse
import json
import math
import random
from collections import defaultdict
from statistics import median


def duration(value):
    return type(value) in (int, float) and math.isfinite(value) and value >= 0


def screen(rows, expected, bands, resolution, seed):
    """Each window has ascending [exclusive upper bound, noise] tiers ending in null."""
    ids = {r["id"] for r in rows}
    if (
        not ids
        or ids != set(expected)
        or len(ids) != len(rows)
        or len(ids) != len(expected)
    ):
        raise ValueError("Missing, duplicate or unexpected query ID")
    if not duration(resolution) or resolution == 0:
        raise ValueError("Invalid timer resolution")
    for window in "EPX":
        previous = 0
        for limit, noise in bands[window]:
            if not duration(noise) or noise < resolution:
                raise ValueError("Invalid noise")
            if previous is None or (
                limit is not None and (not duration(limit) or limit <= previous)
            ):
                raise ValueError("Invalid duration tiers")
            previous = limit
        if previous is not None:
            raise ValueError("Missing final duration tier")

    hot = defaultdict(set)
    blocked, invalid, missing = {}, {}, {}
    tiers, families, controls = defaultdict(list), defaultdict(list), defaultdict(list)
    for r in sorted(rows, key=lambda r: r["id"]):
        key, status = r["id"], r["status"]
        if status == "invalid":
            invalid[key] = r.get("reason", status)
            continue
        if status != "ok" or r.get("path") != "cbo":
            blocked[key] = status if status != "ok" else "not verified CBO"
            continue
        order = r["order"]
        if order not in ("AB", "BA"):
            raise ValueError("Bad execution order")
        risks = r.get("risks", [])
        if risks:
            hot[key].update(risks)
        for window in "EPX":
            pair = r["times"].get(window)
            if not pair or len(pair) != 2 or not all(map(duration, pair)):
                missing.setdefault(key, []).append(window)
                continue
            a, b = pair
            for tier, (limit, noise) in enumerate(bands[window]):
                if limit is None or a < limit:
                    break
            delta = b - a
            if delta > noise:
                hot[key].add(window + ":gap")
            if delta > 0:
                tiers[window, tier].append(
                    (delta, b / a if a >= resolution else None, key)
                )
            families[window, r["family"]].append((delta, order, key))
            if window == "E":
                controls[tier, order].append(key)

    for (window, _), positives in tiers.items():
        hot[max(positives, key=lambda x: x[0])[2]].add(window + ":absolute")
        ratios = [x for x in positives if x[1] is not None]
        if ratios:
            hot[max(ratios, key=lambda x: x[1])[2]].add(window + ":ratio")
    for (window, _), group in families.items():
        if all(
            sum(d for d, order, _ in group if order == side) > 0
            for side in ("AB", "BA")
        ):
            center = median(d for d, _, _ in group)
            hot[max(group)[2]].add(window + ":family")
            hot[min(group, key=lambda x: abs(x[0] - center))[2]].add(window + ":family")
        if window in "EX" and min(group)[0] < 0:
            hot[min(group)[2]].add(window + ":leader")
    rng = random.Random(seed)
    for group in controls.values():
        remaining = [k for k in group if k not in hot and k not in missing]
        if remaining:
            hot[rng.choice(remaining)].add("control")
    return {
        "hot": {k: sorted(v) for k, v in hot.items()},
        "blocked": blocked,
        "invalid": invalid,
        "missing": missing,
        "direct_only": sorted(ids.difference(hot, blocked, invalid, missing)),
    }


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", type=argparse.FileType("r", encoding="utf-8"))
    args = parser.parse_args()
    print(json.dumps(screen(**json.load(args.report)), sort_keys=True, indent=2))
