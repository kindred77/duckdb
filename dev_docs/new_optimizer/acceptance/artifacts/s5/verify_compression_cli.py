#!/usr/bin/env python3
"""Compare the rebuilt static CLI's set operation results across search policies."""
import hashlib
import json
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[5]
OUTPUT = Path(__file__).resolve().parent / "compression_cli_verification.json"
if OUTPUT.exists():
    raise SystemExit("Preserving existing CLI evidence")


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


binary = ROOT / "build/reldebug/duckdb"
before = digest(binary)
setup = """
CREATE TABLE a(k INTEGER, s VARCHAR);
INSERT INTO a VALUES(1,'a'),(1,'a'),(NULL,'n');
CREATE TABLE b(k INTEGER, s VARCHAR);
INSERT INTO b VALUES(1,'a'),(2,'b'),(NULL,'n');
CREATE TABLE many AS SELECT 1 AS k FROM range(5000);
CREATE TABLE few AS SELECT 1 AS k FROM range(600);
"""
queries = {
    op.lower().replace(" ", "_"): f"SELECT * FROM (SELECT * FROM a {op} SELECT * FROM b) ORDER BY ALL"
    for op in ("UNION ALL", "UNION", "EXCEPT ALL", "EXCEPT", "INTERSECT ALL", "INTERSECT")
}
queries.update(
    sorted_payload="SELECT k,s FROM a ORDER BY k,s",
    grouped_payload="SELECT s,count(*) FROM a GROUP BY s ORDER BY s",
    joined_payload="SELECT l.k,l.s,r.s FROM a l JOIN b r ON l.k=r.k ORDER BY ALL",
    sorted_collation="SELECT s COLLATE NOCASE sc FROM a ORDER BY sc",
    filtered_intersect="SELECT * FROM (SELECT k FROM a WHERE k=1 INTERSECT ALL SELECT k FROM b) ORDER BY ALL",
    filtered_except="SELECT * FROM (SELECT k FROM a EXCEPT SELECT k FROM b) t WHERE k=1 ORDER BY ALL",
    filtered_bag_except="SELECT * FROM (SELECT k FROM a EXCEPT ALL SELECT k FROM b) t WHERE k=1 ORDER BY ALL",
    filtered_nary="SELECT * FROM (SELECT k FROM a UNION ALL SELECT k FROM b UNION ALL SELECT k FROM b) t WHERE k=1 ORDER BY ALL",
    bag_except_blocks="SELECT k,count(*) FROM (SELECT * FROM many EXCEPT ALL SELECT * FROM few) GROUP BY k ORDER BY k",
    bag_intersect_blocks="SELECT k,count(*) FROM (SELECT * FROM many INTERSECT ALL SELECT * FROM few) GROUP BY k ORDER BY k",
    nary="SELECT * FROM (SELECT * FROM a UNION ALL SELECT * FROM b UNION ALL SELECT 3,'c') ORDER BY ALL",
    lists="SELECT * FROM (SELECT [1,NULL] x EXCEPT ALL SELECT [2,NULL]) ORDER BY ALL",
    structs="SELECT {'x': [1,NULL]} INTERSECT ALL SELECT {'x': [1,NULL]}",
    collation="SELECT count(*) FROM (SELECT s COLLATE NOCASE FROM a INTERSECT ALL SELECT upper(s) FROM b)",
    nulls="SELECT NULL EXCEPT SELECT NULL",
    empty="SELECT 42 WHERE false EXCEPT SELECT 42 WHERE false",
)
record = {"status": "running", "binary_sha256": before, "cases": {}}
for name, query in queries.items():
    results = {}
    for policy, settings in {
        "legacy": "SET debug_enable_cbo=false;",
        "full": "SET debug_enable_cbo=true;",
        "zero": "SET debug_enable_cbo=true; SET debug_cbo_budget=0;",
    }.items():
        command = [str(binary), "-json", "-c", setup + settings + query]
        process = subprocess.run(command, cwd=ROOT, text=True, capture_output=True)
        results[policy] = {
            "exit_code": process.returncode,
            "stdout": process.stdout.strip(),
            "stderr": process.stderr.strip(),
        }
    passed = all(value["exit_code"] == 0 for value in results.values())
    passed = passed and len({value["stdout"] for value in results.values()}) == 1
    record["cases"][name] = {"query": query, "passed": passed, "results": results}
record["binary_unchanged"] = digest(binary) == before
record["status"] = (
    "passed" if record["binary_unchanged"] and all(v["passed"] for v in record["cases"].values()) else "failed"
)
OUTPUT.write_text(json.dumps(record, indent=2) + "\n")
print(record["status"], len(record["cases"]))
raise SystemExit(0 if record["status"] == "passed" else 1)
