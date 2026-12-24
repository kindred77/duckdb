"""Reduce independent query_pair A/A blocks in nanoseconds. Never fit noise to A/B data."""

from statistics import mean, median

from .direct import LIMITED_WINNERS


def sequence(index, repeat):
    if type(repeat) is not int or repeat < 1:
        raise ValueError("Expected positive repetition count")
    order = "BAAB" if index % 2 else "ABBA"
    return order[:2] + "".join(side * repeat for side in order)


def read_block(lines, samples, index, mode="aa"):
    """Match the frozen schedule, discard warmups, average within each submission batch."""
    observed = {"aa": (1, 1), "native-toggle": (0, 1), "cbo-toggle": (0, 2)}[mode]
    stream = iter(lines)
    block = {}
    for key, repeat in samples.items():
        values = []
        count = None
        for pos, side in enumerate(sequence(index, repeat)):
            fields = next(stream, "").split()
            verdict = "equal" if pos else "first"
            if len(fields) != 9 or fields[:2] != [key, side] or fields[-1] != verdict:
                raise ValueError(f"Unexpected result for {key} at {pos}")
            e, p, x, path, outcome, rows = map(int, fields[2:-1])
            if path != observed[side == "B"] or outcome not in (
                (0, *LIMITED_WINNERS) if path == 2 else (-1,)
            ):
                raise ValueError(f"Unexpected path for {key}")
            if (
                e <= 0
                or (path and (min(p, x) < 0 or p + x > e))
                or (not path and (p, x) != (-1, -1))
            ):
                raise ValueError(f"Invalid clock for {key}")
            if rows < 0 or (pos and count != rows):
                raise ValueError(f"Invalid count for {key}")
            count = rows
            if pos >= 2:
                values.append((side, e, p, x))
        block[key] = {}
        for col, window in enumerate("EPX" if mode == "aa" else "E", 1):
            batches = [
                (values[i][0], mean(v[col] for v in values[i : i + repeat]))
                for i in range(0, len(values), repeat)
            ]
            block[key][window] = [
                median(t for arm, t in batches if arm == side) for side in "AB"
            ]
    if next(stream, None) is not None:
        raise ValueError("Extra records")
    return block


def noise(deltas, floor):
    center = median(deltas)
    return max(floor, 3 * max(abs(center), median(abs(d - center) for d in deltas)))


def calibrate(blocks, limits, resolution):
    """Limits are exclusive upper bounds in ns, excluding the final unbounded tier."""
    if (
        len(blocks) < 3
        or not blocks[0]
        or any(b.keys() != blocks[0].keys() for b in blocks)
    ):
        raise ValueError("Need three or more complete independent blocks")
    if type(resolution) is not int or resolution <= 0:
        raise ValueError("Invalid clock resolution")
    bands = {}
    for window in "EPX":
        bounds = limits[window]
        if bounds != sorted(set(bounds)) or any(
            type(n) is not int or n <= 0 for n in bounds
        ):
            raise ValueError("Invalid tier boundaries")
        groups = [[] for _ in range(len(bounds) + 1)]
        for key in blocks[0]:
            pairs = [b[key][window] for b in blocks]
            baseline = median(a for a, _ in pairs)
            groups[sum(baseline >= n for n in bounds)].extend(b - a for a, b in pairs)
        if not all(groups):
            raise ValueError(f"Unrepresented {window} tier")
        bands[window] = [
            [limit, noise(d, resolution)] for limit, d in zip(bounds + [None], groups)
        ]
    totals = [
        (sum(q["E"][0] for q in block.values()), sum(q["E"][1] for q in block.values()))
        for block in blocks
    ]
    relative = [(b - a) / a for a, b in totals]
    return {
        "bands": bands,
        "resolution": resolution,
        "relative": noise(relative, resolution / min(a for a, _ in totals)),
        "total_deltas": relative,
    }
