#!/usr/bin/env python3
"""Exercise the rebuilt static CLI as well as the shared unittest runtime."""

import hashlib
import json
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[5]
OUTPUT = Path(__file__).resolve().parent


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    target = OUTPUT / "scan_pushdown_cli_verification.json"
    if target.exists():
        raise SystemExit("Preserving previous CLI verification")
    accepted = json.loads((OUTPUT / "scan_pushdown_verification.json").read_text())
    assert all(
        accepted["checks"][name]["exit_code"] == 0
        for name in ["format", "diff", "cbo", "warnings", "disabled", "default"]
    )
    assert all(digest(ROOT / path) == expected for path, expected in accepted["sources"].items())
    binaries = ["build/reldebug/duckdb", "build/reldebug/src/libduckdb.so", "build/reldebug/test/unittest"]
    record = {"status": "running", "binaries": {path: digest(ROOT / path) for path in binaries}, "checks": {}}
    record["coverage_status"] = accepted["status"]
    record["native_compatibility_exit_code"] = accepted["checks"]["native_enabled"]["exit_code"]
    temporary = tempfile.TemporaryDirectory(prefix="duckdb-cbo-partitioned-")
    hive_path = str(Path(temporary.name) / "hive").replace("'", "''")
    setups = {
        "topn": "CREATE TABLE t AS SELECT i::INTEGER k FROM range(10000) r(i);",
        "unnest": "CREATE TABLE t(k INTEGER,a INTEGER[]); INSERT INTO t VALUES(1,[10,NULL]),(2,[20]);",
        "outer": "CREATE TABLE t(k INTEGER); INSERT INTO t VALUES(1),(2); CREATE TABLE r(k INTEGER); INSERT INTO r VALUES(2);",
    }
    cases = [
        ("values", setups["topn"] + "SELECT k FROM t ORDER BY k DESC LIMIT 3 OFFSET 1;", "9998\n9997\n9996\n"),
        ("unnest", setups["unnest"] + "SELECT k,coalesce(unnest(a),-1) v FROM t ORDER BY k,v;", "1,-1\n1,10\n2,20\n"),
        (
            "outer",
            setups["outer"] + "SELECT t.k,coalesce(r.k,-1) FROM t LEFT JOIN r ON t.k=r.k ORDER BY t.k;",
            "1,-1\n2,2\n",
        ),
        (
            "prepared",
            setups["topn"] + "PREPARE p AS SELECT k FROM t ORDER BY k DESC LIMIT $1; EXECUTE p(2);",
            "9999\n9998\n",
        ),
        ("topn_plan", setups["topn"] + "EXPLAIN SELECT k FROM t ORDER BY k DESC LIMIT 3;", None),
        (
            "zero_plan",
            setups["topn"] + "SET debug_cbo_budget=0; EXPLAIN SELECT k FROM t ORDER BY k DESC LIMIT 3;",
            None,
        ),
    ]
    perfect_setup = "CREATE TABLE pa(k INTEGER,v INTEGER); INSERT INTO pa SELECT (i%4)-2,i%11 FROM range(10000) r(i);"
    cases += [
        (
            "perfect_values",
            perfect_setup + "SELECT k,sum(v),count(*) FROM pa GROUP BY k ORDER BY k;",
            "-2,12497,2500\n-1,12500,2500\n0,12503,2500\n1,12495,2500\n",
        ),
        ("perfect_plan", perfect_setup + "EXPLAIN SELECT k,sum(v),count(*) FROM pa GROUP BY k;", None),
        (
            "perfect_zero_plan",
            perfect_setup + "SET debug_cbo_budget=0; EXPLAIN SELECT k,sum(v),count(*) FROM pa GROUP BY k;",
            None,
        ),
    ]
    hive_setup = (
        "COPY (SELECT CASE WHEN i%2=0 THEN 'east' ELSE 'west' END region,i::INTEGER v FROM range(10000) r(i)) TO '"
        + hive_path
        + "' (FORMAT parquet,PARTITION_BY(region),OVERWRITE_OR_IGNORE);"
    )
    hive_source = " FROM read_parquet('" + hive_path + "/*/*.parquet',hive_partitioning=true) GROUP BY region"
    cases += [
        (
            "partitioned_values",
            hive_setup + "SELECT region,sum(v),count(*)" + hive_source + " ORDER BY region;",
            "east,24995000,5000\nwest,25000000,5000\n",
        ),
        ("partitioned_plan", hive_setup + "EXPLAIN SELECT region,sum(v),count(*)" + hive_source + ";", None),
        (
            "partitioned_zero_plan",
            hive_setup + "SET debug_cbo_budget=0; EXPLAIN SELECT region,sum(v),count(*)" + hive_source + ";",
            None,
        ),
    ]
    cases += [
        (
            "file_filter_values",
            hive_setup
            + "SELECT area,sum(value),count(*) FROM read_parquet('"
            + hive_path
            + "/*/*.parquet',hive_partitioning=true) AS t(value,area) WHERE area='west' GROUP BY area ORDER BY area;",
            "west,25000000,5000\n",
        ),
        (
            "file_filter_plan",
            hive_setup
            + "EXPLAIN SELECT region,v FROM read_parquet('"
            + hive_path
            + "/*/*.parquet',hive_partitioning=true) WHERE region='west';",
            None,
        ),
    ]
    for name, sql, expected in cases:
        sql = "SET debug_enable_cbo=true;" + sql
        (OUTPUT / f"scan_pushdown_cli_{name}.sql").write_text(sql + "\n")
        command = [str(ROOT / binaries[0]), "-no-init", "-no-agent", "-csv", "-noheader", "-c", sql]
        result = subprocess.run(command, cwd=ROOT, text=True, capture_output=True)
        (OUTPUT / f"scan_pushdown_cli_{name}.log").write_text(result.stdout + result.stderr)
        passed = result.returncode == 0 and (expected is None or result.stdout == expected)
        if name == "file_filter_plan":
            passed = passed and "File Filters" in result.stdout and "1/2" in result.stdout
        elif name.startswith("partitioned_") and name.endswith("plan"):
            partitioned = "PARTITIONED_AGGREGATE" in result.stdout or "Partitioned Aggregate" in result.stdout
            regular = ("HASH_GROUP_BY" in result.stdout or "Hash Group By" in result.stdout) and not partitioned
            passed = passed and (partitioned if name == "partitioned_plan" else regular)
        elif name.startswith("perfect_") and name.endswith("plan"):
            perfect = "PERFECT_HASH_GROUP_BY" in result.stdout or "Perfect Hash Group By" in result.stdout
            regular = ("HASH_GROUP_BY" in result.stdout or "Hash Group By" in result.stdout) and not perfect
            passed = passed and (perfect if name == "perfect_plan" else regular)
        elif name.endswith("plan"):
            topn = "Top N" in result.stdout or "TOP_N" in result.stdout
            order = "Order By" in result.stdout or "ORDER_BY" in result.stdout
            passed = passed and (topn if name == "topn_plan" else order and not topn)
        record["checks"][name] = {"exit_code": result.returncode, "passed": passed}
        print(name, record["checks"][name], flush=True)
    temporary.cleanup()
    record["sources_unchanged"] = all(digest(ROOT / path) == expected for path, expected in accepted["sources"].items())
    record["binaries_unchanged"] = all(digest(ROOT / path) == expected for path, expected in record["binaries"].items())
    passed = all(check["passed"] for check in record["checks"].values())
    passed = passed and record["sources_unchanged"] and record["binaries_unchanged"]
    record["status"] = "passed" if passed else "failed"
    target.write_text(json.dumps(record, indent=2) + "\n")
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
