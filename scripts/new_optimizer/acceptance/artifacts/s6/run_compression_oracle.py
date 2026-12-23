#!/usr/bin/env python3
"""Run the frozen, unprofiled two-candidate compression diagnostic."""
import datetime
import json
import os
from pathlib import Path
import platform
import statistics
import subprocess
import sys
import time

VALIDATION = Path(__file__).resolve().parents[4] / "validation"
sys.path.insert(0, str(VALIDATION))
from source_identity import digest, source_fingerprints


ROOT = Path(__file__).resolve().parents[5]
HERE = Path(__file__).resolve().parent
BINARY = Path(os.environ.get("DUCKDB_CBO_COMPRESSION_PROBE", str(ROOT / "build/reldebug/cbo_measure_compression")))


def sources():
    return source_fingerprints(ROOT)


def busy():
    lines = subprocess.check_output(["ps", "-eo", "pid,comm"], text=True).splitlines()
    names = {"unittest", "cc1plus", "cc1", "collect2", "ld.lld", "cmake", "ninja"}
    return [line.strip() for line in lines if line.split()[-1] in names]


def middle(values):
    median = statistics.median(values)
    return {"median": median, "mad": statistics.median(abs(x - median) for x in values)}


def summarize(record):
    result = {}
    for name in ("plain", "compressed"):
        values = [s["execution_ms"] for s in record["samples"] if s["variant"] == name]
        cohorts = [
            middle([s["execution_ms"] for s in record["samples"] if s["variant"] == name and s["cohort"] == c])
            for c in (0, 1)
        ]
        result[name] = middle(values)
        result[name]["cohorts"] = cohorts
        result[name]["noise_ms"] = max(result[name]["mad"], abs(cohorts[1]["median"] - cohorts[0]["median"]))
    a, b = result["plain"]["median"], result["compressed"]["median"]
    noise = max(result["plain"]["noise_ms"], result["compressed"]["noise_ms"])
    gate = max(0.1 * min(a, b), 2.0, 3.0 * noise)
    result["difference_gate_ms"] = gate
    result["faster"] = ("plain" if a < b else "compressed") if abs(a - b) > gate else "unresolved"
    result["compressed_over_plain"] = b / a
    result["model_misrank"] = result["faster"] != "unresolved" and result["faster"] != record["auto_choice"]
    return result


def main():
    if len(sys.argv) != 4:
        raise SystemExit("expected preflight|run OUTPUT_NAME PROTOCOL_PATH")
    mode = sys.argv[1]
    protocol_path = Path(sys.argv[3])
    protocol = json.loads(protocol_path.read_text())
    if mode not in ("preflight", "run"):
        raise ValueError("expected preflight or run")
    output = ROOT / "build/new_optimizer/s6" / sys.argv[2]
    output.mkdir(parents=True, exist_ok=False)
    source_before = sources()
    fingerprints = {
        "probe": digest(BINARY),
        "library": digest(ROOT / "build/reldebug/src/libduckdb.so"),
        "probe_source": digest(HERE / "measure_compression.cpp"),
        "driver": digest(Path(__file__)),
        "source_collector": digest(VALIDATION / "source_identity.py"),
        "protocol": digest(protocol_path),
        "cmake_cache": digest(ROOT / "build/reldebug/CMakeCache.txt"),
    }
    if fingerprints["probe_source"] != protocol["probe_source_sha256"]:
        raise ValueError("probe source changed after protocol freeze")
    if fingerprints["driver"] != protocol["driver_sha256"]:
        raise ValueError("driver changed after protocol freeze")
    if fingerprints["source_collector"] != protocol["source_collector_sha256"]:
        raise ValueError("source collector changed after protocol freeze")
    record = {
        "status": "running",
        "mode": mode,
        "started_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "head": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip(),
        "platform": platform.platform(),
        "logical_cpus": os.cpu_count(),
        "cpu_affinity": sorted(os.sched_getaffinity(0)),
        "cpu_model": next(
            (
                x.split(":", 1)[1].strip()
                for x in Path("/proc/cpuinfo").read_text().splitlines()
                if x.startswith("model name")
            ),
            "unknown",
        ),
        "fingerprints": fingerprints,
        "sources": source_before,
        "protocol": protocol,
        "cases": [],
        "limitations": protocol["limitations"],
    }
    summary = output / "summary.json"
    summary.write_text(json.dumps(record, indent=2) + "\n")
    if busy():
        raise RuntimeError(f"build/test processes are live: {busy()}")
    if mode == "run":
        print("quiet window: 60 seconds", flush=True)
        quiet_start = time.monotonic()
        time.sleep(60)
        record["quiet_seconds"] = time.monotonic() - quiet_start
        if busy():
            raise RuntimeError(f"build/test processes appeared during quiet window: {busy()}")
    cases = protocol["cases"] if mode == "run" else [{"rows": 5, "strings": 2}]
    for case in cases:
        target = output / f"rows_{case['rows']}_strings_{case['strings']}"
        target.mkdir()
        cycles, cohorts = (protocol["cycles"], protocol["cohorts"]) if mode == "run" else (1, 1)
        command = [
            str(BINARY),
            str(case["rows"]),
            str(case["strings"]),
            str(cycles),
            str(cohorts),
            str(target),
        ]
        start = time.monotonic()
        with (target / "raw.json").open("w") as stdout, (target / "stderr.txt").open("w") as stderr:
            process = subprocess.run(command, cwd=ROOT, stdout=stdout, stderr=stderr, timeout=900)
        if process.returncode:
            record["status"] = "failed"
            record["failed_command"] = command
            summary.write_text(json.dumps(record, indent=2) + "\n")
            raise RuntimeError(f"probe failed: {target}")
        data = json.loads((target / "raw.json").read_text())
        if data["rows"] != case["rows"] or data["strings"] != case["strings"]:
            raise ValueError("case identity mismatch")
        if len(data["samples"]) != 4 * cycles * cohorts or data["verified_executions"] != cohorts * (4 + 4 * cycles):
            raise ValueError("sample or verified execution count mismatch")
        for sample in data["samples"]:
            expected = "compressed" if sample["position"] in (1, 2) else "plain"
            if sample["variant"] != expected or sample["verified"] is not True:
                raise ValueError("ABBA or correctness failure")
        entry = {
            "case": case,
            "wall_seconds": time.monotonic() - start,
            "raw_sha256": digest(target / "raw.json"),
            "plain_cost": data["plain_cost"],
            "compressed_cost": data["compressed_cost"],
            "auto_choice": data["auto_choice"],
            "auto_cost": data["auto_cost"],
            "plain_width": data["plain_width"],
            "compressed_width": data["compressed_width"],
        }
        if mode == "run":
            entry["analysis"] = summarize(data)
        record["cases"].append(entry)
        summary.write_text(json.dumps(record, indent=2) + "\n")
        print(entry, flush=True)
    record["sources_unchanged"] = sources() == source_before
    record["library_unchanged"] = digest(ROOT / "build/reldebug/src/libduckdb.so") == fingerprints["library"]
    record["probe_unchanged"] = digest(BINARY) == fingerprints["probe"]
    record["driver_unchanged"] = digest(Path(__file__)) == fingerprints["driver"]
    record["source_collector_unchanged"] = (
        digest(VALIDATION / "source_identity.py") == fingerprints["source_collector"]
    )
    record["protocol_unchanged"] = digest(protocol_path) == fingerprints["protocol"]
    if not all(
        record[k]
        for k in (
            "sources_unchanged",
            "library_unchanged",
            "probe_unchanged",
            "driver_unchanged",
            "source_collector_unchanged",
            "protocol_unchanged",
        )
    ):
        raise RuntimeError("measurement inputs changed")
    record["status"] = "passed" if mode == "preflight" else "diagnostic_complete"
    summary.write_text(json.dumps(record, indent=2) + "\n")


if __name__ == "__main__":
    main()
