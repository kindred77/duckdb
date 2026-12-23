"""Compare the native CBO client with its common_subexpressions rule disabled and enabled."""

import argparse
import ctypes as c
import json
import os
from pathlib import Path
import platform
from statistics import median
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / "baseline"))
from run_baseline import metric, profiling_command, sha256


SETTINGS = [
    "SET threads=1",
    "SET memory_limit='256MB'",
    "SET autoload_known_extensions=false",
    "SET autoinstall_known_extensions=false",
    "SET enable_logging=true",
    "SET warnings_as_errors=true",
    "SET debug_enable_cbo=true",
]
FIXTURE = [
    """CREATE TABLE fact AS SELECT i, repeat('AbCd', 256) || lpad(i::VARCHAR, 10, '0') AS s
       FROM range(32768) t(i)""",
    """CREATE TABLE holdout AS SELECT i, repeat('ȿ', 495) || lpad(i::VARCHAR, 10, '0') AS s
       FROM range(8192) t(i)""",
    "CREATE TABLE tiny AS SELECT 0::BIGINT AS i, 'AbCd' AS s",
    "ANALYZE",
]
SWITCH = {"A": "SET disabled_optimizers='common_subexpressions'", "B": "RESET disabled_optimizers"}
BIGINT = 5
VARCHAR = 17
PROJECTION = [("x", VARCHAR), ("y", VARCHAR), ("i", BIGINT)]
AGGREGATE = [("a", BIGINT), ("b", BIGINT)]
PLANNING_METRICS = ("planner.total_time", "physical_planner.total_time")
PROFILE_COUNTERS = (
    "query.total_rows_scanned",
    "query.total_row_groups_scanned",
    "system.peak_buffer_memory",
    "system.peak_temp_dir_size",
    "system.total_bytes_spilled",
)
PROFILE_METRICS = (*PLANNING_METRICS, "query.total_time", "query.cpu_time", *PROFILE_COUNTERS)


def projection_oracle(indices, prefix):
    rows = []
    for index in indices:
        value = f"{prefix}{index:010}"
        rows.append((value, value, str(index)))
    return rows


def cases():
    projection = "SELECT lower(s) AS x, lower(s) AS y, i FROM "
    aggregate = "SELECT sum(length(lower(s)))::BIGINT AS a, max(length({}(s))+1) AS b FROM fact"
    return [
        ("wide_projection", projection + "fact WHERE i<4097", PROJECTION, projection_oracle(range(4097), "abcd" * 256)),
        ("wide_aggregate", aggregate.format("lower"), AGGREGATE, [(str(32768 * 1034), "1035")]),
        ("cheap", projection + "tiny", PROJECTION, [("abcd", "abcd", "0")]),
        ("no_repeat", aggregate.format("upper"), AGGREGATE, [(str(32768 * 1034), "1035")]),
        ("selective", projection + "fact WHERE i=7", PROJECTION, projection_oracle([7], "abcd" * 256)),
        (
            "unicode_holdout",
            """SELECT sum(octet_length(encode(upper(s))))::BIGINT AS a,
                                  max(octet_length(encode(upper(s)))+1) AS b FROM holdout""",
            AGGREGATE,
            [(str(8192 * 1495), "1496")],
        ),
    ]


class Result(c.Structure):
    # Public duckdb_result ABI in duckdb.h.
    _fields_ = [
        ("deprecated_column_count", c.c_uint64),
        ("deprecated_row_count", c.c_uint64),
        ("deprecated_rows_changed", c.c_uint64),
        ("deprecated_columns", c.c_void_p),
        ("deprecated_error_message", c.c_void_p),
        ("internal_data", c.c_void_p),
    ]


class Client:
    def __init__(self, library):
        self.api = c.CDLL(str(library))
        handle, size, result, string = c.c_void_p, c.c_uint64, c.POINTER(Result), c.c_char_p
        signatures = {
            "open": (c.c_int, string, c.POINTER(handle)),
            "connect": (c.c_int, handle, c.POINTER(handle)),
            "close": (None, c.POINTER(handle)),
            "disconnect": (None, c.POINTER(handle)),
            "query": (c.c_int, handle, string, result),
            "destroy_result": (None, result),
            "result_error": (string, result),
            "library_version": (string,),
            "column_count": (size, result),
            "row_count": (size, result),
            "column_name": (string, result, size),
            "column_type": (c.c_int, result, size),
            "value_varchar": (handle, result, size, size),
            "free": (None, handle),
        }
        for name, (returns, *arguments) in signatures.items():
            function = getattr(self.api, f"duckdb_{name}")
            function.restype = returns
            function.argtypes = arguments
        self.database, self.connection = handle(), handle()
        if self.api.duckdb_open(None, c.byref(self.database)):
            raise RuntimeError("duckdb_open failed")
        if self.api.duckdb_connect(self.database, c.byref(self.connection)):
            self.api.duckdb_close(c.byref(self.database))
            raise RuntimeError("duckdb_connect failed")

    def close(self):
        self.api.duckdb_disconnect(c.byref(self.connection))
        self.api.duckdb_close(c.byref(self.database))

    def query(self, sql, schema=None, expected=None):
        result = c.byref(Result())
        query = sql.encode()
        try:
            started_wall, started_cpu = time.perf_counter_ns(), time.process_time_ns()
            status = self.api.duckdb_query(self.connection, query, result)
            cpu, wall = time.process_time_ns() - started_cpu, time.perf_counter_ns() - started_wall
            if status:
                error = self.api.duckdb_result_error(result)
                raise RuntimeError(f"{sql}: {error.decode() if error else 'duckdb_query failed'}")
            if schema is not None:
                self.verify(result, schema, expected)
            return {"wall_ms": wall / 1e6, "process_cpu_ms": cpu / 1e6}
        finally:
            self.api.duckdb_destroy_result(result)

    def value(self, result, col, row):
        pointer = self.api.duckdb_value_varchar(result, col, row)
        if not pointer:
            return None
        try:
            return c.string_at(pointer).decode()
        finally:
            self.api.duckdb_free(pointer)

    def verify(self, result, schema, expected):
        columns = range(self.api.duckdb_column_count(result))
        actual = [
            (self.api.duckdb_column_name(result, col).decode(), self.api.duckdb_column_type(result, col))
            for col in columns
        ]
        if actual != schema:
            raise ValueError(f"Result schema mismatch: {actual}, expected {schema}")
        rows = [
            tuple(self.value(result, col, row) for col in columns) for row in range(self.api.duckdb_row_count(result))
        ]
        if len(rows) != len(expected) or any(None in row for row in rows) or sorted(rows) != sorted(expected):
            raise ValueError(f"Result mismatch, expected {len(expected)} rows: {rows[:1]}")


def run_case(client, output, case, samples):
    name, sql, schema, expected = case
    for _ in range(2):
        for switch in SWITCH.values():
            client.query(switch)
            client.query(sql, schema, expected)

    for mode, sequence in (("plain", "AAAAAAA" * 2 + "ABBA" * 4), ("profile", "ABBA" * 4)):
        for index, variant in enumerate(sequence):
            client.query(SWITCH[variant])
            profile = output / f"{name}.{index:02}.{variant}.json"
            if mode == "profile":
                client.query(profiling_command(profile))
            row = client.query(sql, schema, expected)
            if mode == "profile":
                client.query("CALL disable_profiling()")
                data = json.loads(profile.read_text())
                if metric(data, "query.sql") != sql or "total_time" in data.get("optimizer", {}):
                    raise ValueError(f"Expected the CBO profile for {sql}: {profile}")
                row.update({key: metric(data, key) for key in PROFILE_METRICS})
                row["planning_ms"] = 1000 * sum(row[key] for key in PLANNING_METRICS)
            samples.write(json.dumps(dict(row, case=name, mode=mode, index=index, variant=variant)) + "\n")
            samples.flush()
    print(f"{name}: all rows and metadata verified", flush=True)


def compare(a, b, noise, relative, absolute):
    control, enabled = median(a), median(b)
    threshold = max(relative * control, absolute, 3 * noise)
    return {
        "A": control,
        "B": enabled,
        "noise": noise,
        "threshold": threshold,
        "regression": enabled - control > threshold,
        "improvement": control - enabled > threshold,
    }


def noise(a, b):
    center = median(a + b)
    return max(median(abs(value - center) for value in a + b), abs(median(a) - median(b)))


def summarize(rows, names):
    summary = {}
    for name in names:
        plain = [row for row in rows if row["case"] == name and row["mode"] == "plain"]
        profile = [row for row in rows if row["case"] == name and row["mode"] == "profile"]
        a = [row for row in plain[14:] if row["variant"] == "A"]
        b = [row for row in plain[14:] if row["variant"] == "B"]
        prof_a = [row for row in profile if row["variant"] == "A"]
        prof_b = [row for row in profile if row["variant"] == "B"]
        wall_noise = noise([row["wall_ms"] for row in plain[:7]], [row["wall_ms"] for row in plain[7:14]])
        plan_a = [row["planning_ms"] for row in prof_a]
        case = {
            "wall_ms": compare([row["wall_ms"] for row in a], [row["wall_ms"] for row in b], wall_noise, 0.1, 2),
            "process_cpu_ms": [median(row["process_cpu_ms"] for row in side) for side in (a, b)],
            "planning_ms": compare(
                plan_a, [row["planning_ms"] for row in prof_b], noise(plan_a[:4], plan_a[4:]), 0.2, 0.5
            ),
        }
        for key in PROFILE_COUNTERS:
            case[key] = [max(row[key] for row in side) for side in (prof_a, prof_b)]
        summary[name] = case
    return summary


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--library", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--idle-seconds", type=int, default=60)
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir()
    cpu = min(os.sched_getaffinity(0))
    os.sched_setaffinity(0, {cpu})
    library = args.library.resolve(strict=True)
    print("Hashing client library", flush=True)
    metadata = {
        "library_sha256": sha256(library),
        "runner_sha256": sha256(Path(__file__)),
        "host": platform.platform(),
        "cpu_affinity": cpu,
        "settings": SETTINGS,
        "fixture": FIXTURE,
        "idle_seconds": args.idle_seconds,
        "cases": {name: sql for name, sql, _, _ in cases()},
    }
    print("Starting idle window", flush=True)
    time.sleep(args.idle_seconds)
    client = Client(library)
    try:
        metadata["version"] = client.api.duckdb_library_version().decode()
        (output / "manifest.json").write_text(json.dumps(metadata, ensure_ascii=False, indent=2) + "\n")
        for sql in SETTINGS + FIXTURE:
            client.query(sql)
        with (output / "samples.jsonl").open("x") as samples:
            for case in cases():
                run_case(client, output, case, samples)
    finally:
        client.close()
    rows = [json.loads(line) for line in (output / "samples.jsonl").read_text().splitlines()]
    result = summarize(rows, [case[0] for case in cases()])
    (output / "summary.json").write_text(json.dumps(result, indent=2) + "\n")


if __name__ == "__main__":
    main()
