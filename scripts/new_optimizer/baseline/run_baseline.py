"""Collect reproducible native CLI results/profiles for the S0 corpus."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import statistics
import subprocess
import time


HERE = Path(__file__).resolve().parent
METRICS = (
    "query.total_time",
    "planner.total_time",
    "optimizer.total_time",
    "physical_planner.total_time",
    "system.peak_buffer_memory",
    "system.peak_temp_dir_size",
)
SETTINGS = """SET threads=2;
SET memory_limit='1GB';
SET autoload_known_extensions=false;
SET autoinstall_known_extensions=false;
SET enable_logging=true;
SET warnings_as_errors=true;
SET max_execution_time=5000;
"""


def parse_json_stream(text):
    decoder = json.JSONDecoder()
    results = []
    rest = text.strip()
    while rest:
        value, end = decoder.raw_decode(rest)
        if not isinstance(value, list):
            raise ValueError("CLI output is not a JSON result array")
        results.append(value)
        rest = rest[end:].lstrip()
    return results


def metric(profile, name):
    if name in profile:
        return profile[name]
    value = profile
    for part in name.split("."):
        value = value[part]
    return value


def expected_rows(oracle):
    if oracle == "scalar":
        return [{"answer": 42}]
    if oracle == "filter":
        values = [i % 101 for i in range(200000) if i % 1000 < 10]
        return [{"n": len(values), "total": sum(values)}]
    if oracle in ("groups", "restricted_groups"):
        groups = [{"region": r, "n": 0, "total": 0} for r in range(10)]
        for i in range(200000):
            key = i % 1000
            if oracle == "restricted_groups" and key >= 100:
                continue
            groups[key % 10]["n"] += 1
            groups[key % 10]["total"] += i % 101
        return groups
    if oracle == "small_range":
        return [{"n": sum(a < b for a in range(32) for b in range(32))}]
    if oracle == "interval":
        return [{"n": sum(a * 3 < b * 3 + 7 and a * 3 + 7 > b * 3 for a in range(1000) for b in range(1000))}]
    if oracle == "topn":
        return [{"id": 100 + 101 * i, "v": 100} for i in range(10)]
    if oracle == "cte":
        return [{"n": 1000, "total": 2 * sum(i % 101 for i in range(200000))}]
    if oracle == "nested":
        return [{"field": 7, "list_total": 3}]
    if oracle == "table_function":
        return [{"n": 3}]
    raise ValueError(f"Unknown oracle: {oracle}")


def verify_schema(rows, expected_types):
    columns = [(row["column_name"], row["column_type"]) for row in rows]
    if columns != list(expected_types.items()):
        raise ValueError(f"Native result schema mismatch: {columns}")
    return {name for name, type_name in columns if type_name in ("HUGEINT", "UHUGEINT")}


def verify_results(results, expected, count, integer_string_columns=()):
    query_results = [rows for rows in results if rows and set(rows[0]) == set(expected[0])]
    normalized = []
    for rows in query_results:
        converted = []
        for row in rows:
            values = dict(row)
            for name in integer_string_columns:
                value = values[name]
                if isinstance(value, str):
                    if not re.fullmatch(r"-?(0|[1-9][0-9]*)", value):
                        raise ValueError(f"Invalid integer JSON string: {value}")
                    values[name] = int(value)
            converted.append(values)
        normalized.append(converted)
    if len(query_results) != count or any(rows != expected for rows in normalized):
        raise ValueError(f"Result oracle failed: expected {count} matching result sets, got {query_results}")


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def profiling_command(path):
    literal = Path(path).as_posix().replace("'", "''")
    return f"CALL enable_profiling(format='json', save_location='{literal}', metrics='*');\n"


def run_cli(shell, database, sql, prefix):
    prefix.with_suffix(".sql").write_text(sql, encoding="utf-8")
    started = time.perf_counter()
    try:
        result = subprocess.run(
            [str(shell), str(database), "-no-init", "-no-agent", "-batch", "-bail", "-json"],
            input=sql, text=True, encoding="utf-8", errors="replace", capture_output=True, timeout=120,
        )
    except subprocess.TimeoutExpired as error:
        for suffix, partial in ((".stdout.json", error.stdout), (".stderr.txt", error.stderr)):
            if isinstance(partial, bytes):
                partial = partial.decode("utf-8", errors="replace")
            prefix.with_suffix(suffix).write_text(partial or "", encoding="utf-8")
        raise RuntimeError("CLI timed out; partial output was preserved") from error
    elapsed = time.perf_counter() - started
    prefix.with_suffix(".stdout.json").write_text(result.stdout, encoding="utf-8")
    prefix.with_suffix(".stderr.txt").write_text(result.stderr, encoding="utf-8")
    if result.returncode or "error:" in result.stderr.lower() or "warning:" in result.stderr.lower():
        raise RuntimeError(f"CLI failed ({result.returncode}): {result.stderr}")
    return parse_json_stream(result.stdout), elapsed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--shell", type=Path, required=True)
    parser.add_argument("--database", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--expected-version", required=True)
    args = parser.parse_args()
    shell, database, output = args.shell.resolve(), args.database.resolve(), args.output.resolve()
    if database.exists() or output.exists():
        raise ValueError("Use a new database and a new output directory; existing evidence is never overwritten")
    version_result = subprocess.run(
        [str(shell), "-no-init", "-no-agent", "--version"], text=True, capture_output=True, check=True, timeout=30
    )
    version = (version_result.stdout + version_result.stderr).strip()
    if args.expected_version not in version:
        raise ValueError(f"Executable version does not match expected source: {version}")
    database.parent.mkdir(parents=True, exist_ok=True)
    output.mkdir(parents=True)
    fixture = HERE / "fixture.sql"
    cases_path = HERE / "cases.json"
    metadata = {
        "version": version, "shell": str(shell), "shell_sha256": sha256(shell),
        "fixture_sha256": sha256(fixture), "cases_sha256": sha256(cases_path),
        "platform": platform.platform(), "processor": platform.processor(), "logical_cpus": os.cpu_count(),
        "settings": SETTINGS, "warmups_per_cohort": 2, "runs_per_cohort": 7, "cohorts": 2,
        "rss": "not collected; buffer-manager memory is reported separately", "cases": [],
    }
    (output / "metadata.json").write_text(json.dumps(metadata, indent=2), encoding="utf-8")
    run_cli(shell, database, SETTINGS + fixture.read_text(encoding="utf-8"), output / "setup")
    for case in json.loads(cases_path.read_text(encoding="utf-8")):
        case_dir = output / case["id"]
        case_dir.mkdir()
        settings = SETTINGS + case.get("settings", "") + "\n"
        schema, _ = run_cli(shell, database, settings + "DESCRIBE " + case["sql"], case_dir / "schema")
        if len(schema) != 1:
            raise ValueError(f"Expected one native result schema: {case['id']}")
        integer_string_columns = verify_schema(schema[0], case["result_types"])
        run_cli(shell, database, settings + "EXPLAIN (FORMAT JSON) " + case["sql"], case_dir / "explain")
        sql = settings
        profile_paths = []
        for cohort in range(2):
            sql += "CALL disable_profiling();\n" + (case["sql"] + "\n") * 2
            for run in range(7):
                path = case_dir / f"cohort{cohort + 1}_run{run + 1}.json"
                sql += profiling_command(path)
                sql += case["sql"] + "\n"
                sql += "CALL disable_profiling();\n"
                profile_paths.append(path)
        results, wall = run_cli(shell, database, sql, case_dir / "measured")
        verify_results(results, expected_rows(case["oracle"]), 18, integer_string_columns)
        measurements = []
        for path in profile_paths:
            profile = json.loads(path.read_text(encoding="utf-8"))
            query_sql = " ".join(metric(profile, "query.sql").split())
            if " ".join(case["sql"].split()).rstrip(";") not in query_sql:
                raise ValueError(f"Profile query identity mismatch: {path}")
            measurements.append({name: metric(profile, name) for name in METRICS})
        cohorts = []
        for offset in (0, 7):
            cohort = {}
            for name in METRICS:
                values = [float(row[name]) for row in measurements[offset:offset + 7]]
                middle = statistics.median(values)
                cohort[name] = {"median": middle, "mad": statistics.median(abs(v - middle) for v in values)}
            cohorts.append(cohort)
        metadata["cases"].append({
            "id": case["id"], "results_verified": 18, "shell_wall_seconds": wall,
            "result_types": case["result_types"],
            "cohorts": cohorts, "measurements": measurements,
        })
        print(f'{case["id"]}: 18 result sets and 14 profiles verified', flush=True)
    metadata["status"] = "complete"
    (output / "summary.json").write_text(json.dumps(metadata, indent=2), encoding="utf-8")
    print(f"Baseline complete: {output}")


if __name__ == "__main__":
    main()
