#!/usr/bin/env python3
"""Check committed Rocks storage state after killing a live DuckDB CLI process."""

import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import time

WAL_CASES = [
    f"wal_{operation}_{phase}"
    for operation in ("mutation", "flush", "rewrite", "reclaim")
    for phase in ("before_append", "after_sync")
]

BASE_PHASES = ("before_file_sync", "after_file_sync", "after_base_directory_sync", "after_catalog_directory_sync")
BASE_CASES = ["base_" + phase for phase in BASE_PHASES]
GC_CASES = ["gc_before_remove", "gc_after_remove"]
CREATION_PHASES = (
    "before_header_sync",
    "after_header_sync",
    "before_registration_append",
    "after_registration_sync",
    "before_payload",
    "after_payload",
)
CREATION_CASES = ["creation_" + phase for phase in CREATION_PHASES]
REGISTERED_CREATION_PHASES = {"after_registration_sync", "before_payload", "after_payload"}
DISCARD_CASES = ["discard_before_append", "discard_after_sync"]
PRESSURE_CASES = ["pressure_before_append", "pressure_after_sync"]
CHECKPOINT_CASES = WAL_CASES + BASE_CASES + GC_CASES + CREATION_CASES + DISCARD_CASES + PRESSURE_CASES


def sql_string(value):
    return "'" + str(value).replace("'", "''") + "'"


def digest(path):
    result = hashlib.sha256()
    with path.open("rb") as source:
        for block in iter(lambda: source.read(1048576), b""):
            result.update(block)
    return result.hexdigest()


def base_files(root):
    return {str(path.relative_to(root)): digest(path) for path in sorted((root / "base").glob("*.yhb"))}


class Session:
    def __init__(self, args, directory, name, environment=None):
        self.args = args
        self.directory = directory
        self.name = name
        self.sql_path = directory / (name + ".sql")
        self.out = (directory / (name + ".stdout")).open("xb")
        self.err = (directory / (name + ".stderr")).open("xb")
        self.command = [str(args.duckdb), "-unsigned", "-no-agent", "-no-init", "-batch", "-bail", "-csv", "-noheader"]
        self.process = subprocess.Popen(
            self.command,
            stdin=subprocess.PIPE,
            stdout=self.out,
            stderr=self.err,
            env={**os.environ, **environment} if environment else None,
            creationflags=subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0,
        )
        self.record = {"command": self.command, "pid": self.process.pid, "sql": str(self.sql_path)}
        if environment:
            self.record["test_environment"] = dict(environment)

    def __enter__(self):
        return self

    def send(self, sql):
        with self.sql_path.open("a", encoding="utf-8", newline="\n") as source:
            source.write(sql + "\n")
        self.process.stdin.write((sql + "\n").encode("utf-8"))
        self.process.stdin.flush()

    def wait_marker(self, marker, expected):
        deadline = time.monotonic() + self.args.timeout
        while time.monotonic() < deadline:
            if self.process.poll() is not None:
                raise RuntimeError(f"{self.name} exited before checkpoint; see {self.directory}")
            try:
                text = marker.read_text(encoding="utf-8").strip()
                ready = expected(text) if callable(expected) else text == expected
            except (FileNotFoundError, PermissionError):
                ready = False
            if ready:
                return text
            time.sleep(0.025)
        raise TimeoutError(f"{self.name} checkpoint did not complete within {self.args.timeout}s")

    def kill_live(self):
        if self.process.poll() is not None:
            raise RuntimeError("The process must still be live at the crash checkpoint")
        self.record["live_before_kill"] = True
        self.process.kill()
        code = self.process.wait(timeout=self.args.timeout)
        self.record["exit_code"] = code
        self.record["termination"] = "subprocess.Popen.kill"
        expected = 1 if os.name == "nt" else -signal.SIGKILL
        if code != expected:
            raise AssertionError(f"Forced process exit returned {code}, expected {expected}")

    def finish(self):
        self.process.stdin.close()
        code = self.process.wait(timeout=self.args.timeout)
        self.record["exit_code"] = code
        return code

    def __exit__(self, *_):
        try:
            if self.process.poll() is None:
                self.process.kill()
                self.process.wait(timeout=self.args.timeout)
        finally:
            try:
                self.process.stdin.close()
            except OSError:
                pass
            self.out.close()
            self.err.close()
            self.record.setdefault("exit_code", self.process.poll())
            (self.directory / (self.name + ".process.json")).write_text(
                json.dumps(self.record, indent=2) + "\n", encoding="utf-8"
            )


def prelude(args, root, read_only=False):
    return (
        f"LOAD {sql_string(args.extension.as_posix())};\n"
        "SET max_execution_time=5000;\n"
        f"ATTACH {sql_string(root.as_posix())} AS r (TYPE rocksdb{', READ_ONLY' if read_only else ''});"
    )


def checkpoint(marker, value):
    return f"COPY (SELECT {sql_string(value)}) TO {sql_string(marker.as_posix())} (FORMAT CSV, HEADER false);"


def probe(args, directory, root, name, query=None, expected=None, statements="", error=None, read_only=True):
    result_path = directory / (name + ".csv")
    sql = prelude(args, root, read_only) + "\n" + statements
    if query is not None:
        sql += f"\nCOPY ({query}) TO {sql_string(result_path.as_posix())} (FORMAT CSV, HEADER false);"
    with Session(args, directory, name) as session:
        session.send(sql)
        code = session.finish()
        record = session.record
    if error is not None:
        output = (directory / (name + ".stdout")).read_text(encoding="utf-8", errors="replace")
        output += (directory / (name + ".stderr")).read_text(encoding="utf-8", errors="replace")
        if code == 0 or error.lower() not in output.lower():
            raise AssertionError(f"{name} did not report the expected {error!r} error; see {directory}")
        record["expected_error"] = error
    else:
        if code != 0:
            raise AssertionError(f"{name} failed; see {directory}")
        if expected is not None:
            with result_path.open(newline="", encoding="utf-8") as rows:
                actual = list(csv.reader(rows))
            if actual != [[str(value) for value in row] for row in expected]:
                raise AssertionError(f"{name} recovered unexpected rows: {actual!r}")
            record["verified_rows"] = len(actual)
            record["csv_sha256"] = digest(result_path)
    return record


def run_case(args, name):
    directory = args.output_dir / name
    directory.mkdir()
    root = directory / "catalog"
    mixed = name.startswith("mixed")
    private_tail = name.endswith("private_tail")
    marker = directory / "committed.csv"
    setup = (
        prelude(args, root)
        + "\n"
        + (
            "CREATE TABLE r.main.t(id BIGINT PRIMARY KEY, value BIGINT, payload VARCHAR) "
            "WITH (base_flush_wait_ms=3600000);\nBEGIN;\n"
        )
    )
    if mixed:
        # The original same-statement 128 MiB logical boundary publishes Base synchronously.
        rows = " UNION ALL ".join(f"SELECT {i}, {i * 10}, repeat('p',1048576)" for i in range(128))
        setup += "INSERT INTO r.main.t " + rows + ";\nCOMMIT;\n"
        setup += (
            "BEGIN;\nUPDATE r.main.t SET value=999 WHERE id=1;\nDELETE FROM r.main.t WHERE id=2;\n"
            "INSERT INTO r.main.t VALUES (200,2000,'tail');\nCOMMIT;\n"
        )
        expected = [(i, 999 if i == 1 else i * 10) for i in range(128) if i != 2] + [(200, 2000)]
    else:
        setup += "INSERT INTO r.main.t VALUES (1,10,'seed'),(2,20,'seed'),(3,30,'seed');\nCOMMIT;\n"
        expected = [(1, 10), (2, 20), (3, 30)]
    setup += checkpoint(marker, "committed")
    with Session(args, directory, "writer") as writer:
        writer.send(setup)
        writer.wait_marker(marker, "committed")
        initial_files = base_files(root)
        if bool(initial_files) != mixed:
            raise AssertionError(f"{name} did not establish the required pending/Base source state")
        if private_tail:
            private_marker = directory / "private.csv"
            writer.send(
                "BEGIN;\nINSERT INTO r.main.t VALUES (999,12345,'uncommitted');\n"
                "UPDATE r.main.t SET value=12345 WHERE id=1;\nDELETE FROM r.main.t WHERE id=3;\n"
                "COPY (SELECT "
                "(SELECT count(*) FROM r.main.t WHERE id=999 AND value=12345 AND payload='uncommitted'),"
                "(SELECT count(*) FROM r.main.t WHERE id=1 AND value=12345),"
                "(SELECT count(*) FROM r.main.t WHERE id=3)) "
                f"TO {sql_string(private_marker.as_posix())} (FORMAT CSV, HEADER false);"
            )
            writer.wait_marker(private_marker, "1,1,0")
        writer.kill_live()
        result = {
            "writer": writer.record,
            "checkpoint": "private_tail" if private_tail else "acknowledged_commit",
            "base_before_kill": initial_files,
            "probes": [],
        }
        if private_tail:
            result["private_view_before_kill"] = private_marker.read_text(encoding="utf-8").strip()
        (directory / "crash.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    if base_files(root) != initial_files:
        raise AssertionError("Base objects changed across the forced exit")
    if mixed:
        required = root / next(iter(initial_files))
        held = required.with_suffix(".required-base-held")
        if not required.resolve().is_relative_to(directory.resolve()):
            raise AssertionError("Required Base probe must stay inside the owned run directory")
        required.rename(held)
        try:
            result["probes"].append(
                probe(
                    args, directory, root, "required_base_missing", query="SELECT id,value FROM r.main.t", error=".yhb"
                )
            )
        finally:
            held.rename(required)
    result["probes"].append(
        probe(
            args, directory, root, "recover_rows", query="SELECT id,value FROM r.main.t ORDER BY id", expected=expected
        )
    )
    result["probes"].append(
        probe(
            args,
            directory,
            root,
            "recover_payload",
            query=f"SELECT length(payload),md5(payload) FROM r.main.t WHERE id={0 if mixed else 1}",
            expected=[(1048576 if mixed else 4, hashlib.md5(b"p" * 1048576 if mixed else b"seed").hexdigest())],
        )
    )
    if mixed:
        result["probes"].append(
            probe(
                args,
                directory,
                root,
                "recover_pending_payload",
                query="SELECT payload FROM r.main.t WHERE id=200",
                expected=[("tail",)],
            )
        )
    result["probes"].append(
        probe(
            args,
            directory,
            root,
            "duplicate_pk",
            statements="INSERT INTO r.main.t VALUES (1,0,'duplicate');",
            error="Duplicate storage primary key",
            read_only=False,
        )
    )
    if mixed:
        result["probes"].append(
            probe(
                args,
                directory,
                root,
                "reuse_deleted_pk",
                statements="BEGIN; INSERT INTO r.main.t VALUES (2,222,'reused'); COMMIT;",
                query="SELECT id,value,payload FROM r.main.t WHERE id=2",
                expected=[(2, 222, "reused")],
                read_only=False,
            )
        )
    result["probes"].append(
        probe(
            args,
            directory,
            root,
            "reuse_private_pk",
            statements="BEGIN; INSERT INTO r.main.t VALUES (999,9990,'fresh'); COMMIT;",
            query="SELECT id,value FROM r.main.t WHERE id=999",
            expected=[(999, 9990)],
            read_only=False,
        )
    )
    if base_files(root) != initial_files:
        raise AssertionError("Recovery or a new small commit modified an immutable Base object")
    result["status"] = "PASS"
    return result


def test_protocol(args):
    repository = Path(__file__).resolve().parents[2]
    if str(repository) not in sys.path:
        sys.path.insert(0, str(repository))
    from scripts.ci import run_tests

    return run_tests


def checkpoint_query(args, state_database, operation):
    protocol = test_protocol(args)
    _, _, bundles = protocol.resolve_test_protocol_paths(str(args.duckdb))
    if operation == "base":
        selector = "cpp:yihudb_rocks_tests:Base process checkpoints preserve pending data before publication"
    elif operation == "gc":
        selector = "cpp:yihudb_rocks_tests:GC process checkpoints preserve live Base across physical deletion"
    elif operation == "creation":
        selector = "cpp:yihudb_rocks_tests:Base creation process checkpoints preserve registration ownership and original pending data"
    elif operation == "discard":
        selector = (
            "cpp:yihudb_rocks_tests:Discarded Base process checkpoints preserve original receipt and atomic disposition"
        )
    elif operation == "pressure":
        selector = "cpp:yihudb_rocks_tests:Cross domain hard wait survives maintenance publication process checkpoints"
    else:
        selector = "cpp:yihudb_rocks_tests:Rocks WAL process checkpoints preserve atomic recovery"
    query = (
        f"SELECT * FROM run_tests({protocol.sql_string_list([selector])}, "
        f"extension_roots={protocol.sql_string_list(bundles)}, "
        f"state_database={sql_string(state_database.as_posix())});"
    )
    return protocol.build_test_protocol_sql(str(args.duckdb), query)


def run_checkpoint_case(args, name):
    directory = args.output_dir / name
    directory.mkdir()
    if name in BASE_CASES:
        operation, phase = "base", name.removeprefix("base_")
    elif name in GC_CASES:
        operation, phase = "gc", name.removeprefix("gc_")
    elif name in CREATION_CASES:
        operation, phase = "creation", name.removeprefix("creation_")
    elif name in DISCARD_CASES:
        operation, phase = "discard", name.removeprefix("discard_")
    elif name in PRESSURE_CASES:
        operation, phase = "pressure", name.removeprefix("pressure_")
    else:
        operation, phase = name.removeprefix("wal_").split("_", 1)
    root, proof, verified = (directory / "catalog", directory / "checkpoint.csv", directory / "verified.csv")
    environment = {
        "DUCKDB_TEST_BUILD_DIRECTORY": str(args.duckdb.parent),
        "DUCKDB_ROCKS_WAL_PROCESS_ACTION": "write",
        "DUCKDB_ROCKS_WAL_PROCESS_PHASE": phase,
        "DUCKDB_ROCKS_WAL_PROCESS_OPERATION": operation,
        "DUCKDB_ROCKS_WAL_PROCESS_ROOT": root.as_posix(),
        "DUCKDB_ROCKS_WAL_PROCESS_PROOF": proof.as_posix(),
        "DUCKDB_ROCKS_WAL_PROCESS_VERIFIED": verified.as_posix(),
    }
    with Session(args, directory, "writer", environment) as writer:
        writer.send(checkpoint_query(args, directory / "writer-state.duckdb", operation))
        text = writer.wait_marker(proof, lambda value: value.endswith("\npaused"))
        fields = list(csv.DictReader(text.splitlines()[:2]))
        if len(fields) != 1 or fields[0]["phase"] != phase or fields[0]["operation"] != operation:
            raise AssertionError("The writer reached a different process checkpoint")
        result = {"writer": writer.record, "checkpoint": fields[0], "probes": []}
        if operation == "pressure":
            with Path(str(proof) + ".pressure.csv").open(newline="", encoding="utf-8") as source:
                pressure = list(csv.DictReader(source))
            if len(pressure) != 1:
                raise AssertionError("Pressure checkpoint needs one shared resource observation")
            observed = {key: int(value) for key, value in pressure[0].items()}
            if (
                observed["node_before"] != observed["node_paused"]
                or observed["node_paused"] != int(fields[0]["pending_before"]) + observed["other_pending"]
                or observed["checks_paused"] < observed["checks_before"] + 2
                or observed["attempts_paused"] != observed["attempts_before"]
                or observed["write_headroom"] <= 0
                or observed["old_views_valid"] != 1
            ):
                raise AssertionError(f"Pressure checkpoint lost pending ownership or foreground wait: {observed!r}")
            result["pressure_before_kill"] = observed
            if base_files(Path(str(root) + ".other")):
                raise AssertionError("Other domain must retain committed pending without Base")
        writer.kill_live()
        if operation == "base":
            result["base_before_verification"] = base_files(root)
            if len(result["base_before_verification"]) != 1:
                raise AssertionError("Base checkpoint did not leave exactly one private output")
            with Path(str(proof) + ".sync.csv").open(newline="", encoding="utf-8") as source:
                counters = list(csv.DictReader(source))
            expected_counts = dict(
                zip(
                    ("file_syncs", "base_directory_syncs", "catalog_directory_syncs"),
                    [(0, 0, 0), (1, 0, 0), (1, 1, 0), (1, 1, 1)][BASE_PHASES.index(phase)],
                )
            )
            if len(counters) != 1 or {key: int(value) for key, value in counters[0].items()} != expected_counts:
                raise AssertionError(f"Unexpected completed sync calls: {counters!r}")
            result["completed_sync_calls"] = expected_counts
            result["expected_live_files"] = {}
        if operation == "creation":
            before = base_files(root)
            if len(before) != 1:
                raise AssertionError("Creation checkpoint did not leave exactly one output")
            with Path(str(proof) + ".sync.csv").open(newline="", encoding="utf-8") as source:
                counters = list(csv.DictReader(source))
            if len(counters) != 1:
                raise AssertionError("Creation checkpoint has invalid IO counters")
            observed = {key: int(value) for key, value in counters[0].items()}
            file_bytes = observed.pop("file_bytes")
            expected = {
                "header_syncs": int(phase != "before_header_sync"),
                "payload_writes": int(phase == "after_payload"),
                "file_syncs": 0,
                "base_directory_syncs": 0,
                "catalog_directory_syncs": 0,
            }
            if observed != expected or (file_bytes <= 64 if phase == "after_payload" else file_bytes != 64):
                raise AssertionError(f"Unexpected creation IO checkpoint: {counters!r}")
            registered = phase in REGISTERED_CREATION_PHASES
            result["completed_creation_calls"] = {**observed, "file_bytes": file_bytes}
            result["base_before_verification"] = before
            result["expected_live_files"] = {} if registered else before
            result["registered"] = registered
        if operation == "gc":
            before = base_files(root)
            live_key = str(Path(Path(str(proof) + ".output.path").read_text(encoding="utf-8")))
            old_key = str(Path(Path(str(proof) + ".old.path").read_text(encoding="utf-8")))
            if live_key not in before or (old_key in before) != (phase == "before_remove"):
                raise AssertionError("GC checkpoint has unexpected live/retired files")
            if len(before) != (2 if phase == "before_remove" else 1):
                raise AssertionError("GC fixture has unexpected Base files")
            with Path(str(proof) + ".sync.csv").open(newline="", encoding="utf-8") as source:
                counters = list(csv.DictReader(source))
            expected_counts = {"removes": int(phase == "after_remove"), "base_directory_syncs": 0}
            if len(counters) != 1 or {key: int(value) for key, value in counters[0].items()} != expected_counts:
                raise AssertionError(f"Unexpected completed GC calls: {counters!r}")
            result["completed_gc_calls"] = expected_counts
            result["base_before_verification"] = before
            result["expected_live_files"] = {live_key: before[live_key]}
        if operation == "discard":
            before = base_files(root)
            if len(before) != 1:
                raise AssertionError("Discard checkpoint did not retain exactly one unused output")
            result["base_before_verification"] = before
            result["expected_discarded"] = phase == "after_sync"
            result["expected_live_files"] = {}
        if operation not in ("base", "gc", "creation", "discard"):
            before = base_files(root)
            result["base_before_verification"] = before
            selected = (
                ".old.path"
                if operation == "mutation" or (operation == "rewrite" and phase == "before_append")
                else (".output.path" if operation in ("reclaim", "rewrite") or phase == "after_sync" else None)
            )
            result["expected_live_files"] = {}
            if selected:
                live_key = str(Path(Path(str(proof) + selected).read_text(encoding="utf-8")))
                if live_key not in before:
                    raise AssertionError("WAL checkpoint is missing its retained Base")
                result["expected_live_files"] = {live_key: before[live_key]}
        (directory / "crash.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    environment["DUCKDB_ROCKS_WAL_PROCESS_ACTION"] = "verify"
    with Session(args, directory, "verify", environment) as verification:
        verification.send(checkpoint_query(args, directory / "verify-state.duckdb", operation))
        code = verification.finish()
        result["probes"].append(verification.record)
    if code != 0 or not verified.is_file():
        raise AssertionError(f"Native checkpoint recovery verification failed; see {directory}")
    with verified.open(newline="", encoding="utf-8") as source:
        rows = list(csv.DictReader(source))
    expected = "COMMITTED" if phase == "after_sync" or operation in ("reclaim", "gc") else "REJECTED"
    if len(rows) != 1 or rows[0]["status"] != "verified" or rows[0]["receipt"] != expected:
        raise AssertionError(f"Unexpected recovered receipt: {rows!r}")
    if operation == "pressure":
        with Path(str(proof) + ".pressure.verified.csv").open(newline="", encoding="utf-8") as source:
            recovered = list(csv.DictReader(source))
        expected_pending = result["pressure_before_kill"]["other_pending"] * 2
        expected_pressure = {
            "other_receipt": "REJECTED",
            "first_pending": "0",
            "other_pending": str(expected_pending),
            "node_pending": str(expected_pending),
            "retry_receipt": "COMMITTED",
        }
        if recovered != [expected_pressure]:
            raise AssertionError(f"Cross-domain recovery or write progress failed: {recovered!r}")
        current = base_files(root)
        retained = result["expected_live_files"]
        if any(current.get(path) != checksum for path, checksum in retained.items()):
            raise AssertionError("Pressure recovery changed a committed immutable Base")
        paths = [str(Path(path)) for path in Path(str(proof) + ".live.paths").read_text(encoding="utf-8").splitlines()]
        if len(paths) != len(set(paths)) or set(paths) != set(current):
            raise AssertionError("Pressure recovery files differ from verified live references")
        if base_files(Path(str(root) + ".other")):
            raise AssertionError("Successful retry must remain in original pending atomic domain")
        result["pressure_recovered"] = recovered[0]
        result["expected_live_files"] = current
    if base_files(root) != result["expected_live_files"]:
        raise AssertionError("Recovery lost or changed retained Base bytes, or failed to collect proven unused Base")
    unknown_output = operation == "creation" and phase not in REGISTERED_CREATION_PHASES
    if rows[0]["orphan_remains"] != str(int(unknown_output)):
        raise AssertionError("Recovery did not preserve the registered versus unknown ownership boundary")
    result["recovered"] = rows[0]
    result["verified_sha256"] = digest(verified)
    result["status"] = "PASS"
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--duckdb", type=Path, required=True)
    parser.add_argument("--extension", type=Path, required=True)
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--timeout", type=float, default=30)
    parser.add_argument("--wal-checkpoints", action="store_true", help="Also run eight Native WAL checkpoint cases")
    parser.add_argument(
        "--base-checkpoints", action="store_true", help="Also run four Base file/directory sync checkpoints"
    )
    parser.add_argument("--gc-checkpoints", action="store_true", help="Also run two GC physical deletion checkpoints")
    parser.add_argument(
        "--creation-checkpoints", action="store_true", help="Also run six Base creation ownership checkpoints"
    )
    parser.add_argument(
        "--discard-checkpoints", action="store_true", help="Also run two atomic unused Base disposition checkpoints"
    )
    parser.add_argument(
        "--case",
        action="append",
        choices=["pending", "pending_private_tail", "mixed", "mixed_private_tail"] + CHECKPOINT_CASES,
    )
    args = parser.parse_args()
    if not 0 < args.timeout <= 60:
        parser.error("--timeout must be positive and at most 60 seconds")
    args.duckdb = args.duckdb.resolve(strict=True)
    args.extension = args.extension.resolve(strict=True)
    selected = args.case or ["pending", "pending_private_tail", "mixed", "mixed_private_tail"]
    if args.wal_checkpoints:
        selected = list(dict.fromkeys(selected + WAL_CASES))
    if args.base_checkpoints:
        selected = list(dict.fromkeys(selected + BASE_CASES))
    if args.gc_checkpoints:
        selected = list(dict.fromkeys(selected + GC_CASES))
    if args.creation_checkpoints:
        selected = list(dict.fromkeys(selected + CREATION_CASES))
    if args.discard_checkpoints:
        selected = list(dict.fromkeys(selected + DISCARD_CASES))
    if len(selected) != len(set(selected)):
        parser.error("--case entries must be distinct")
    if any(name in CHECKPOINT_CASES for name in selected) and sys.version_info < (3, 10):
        parser.error("Native process checkpoints reuse the CI protocol and require Python 3.10+")
    args.output_dir = args.output_dir.resolve()
    args.output_dir.mkdir(parents=True, exist_ok=False)
    inputs = [args.duckdb, args.extension, Path(__file__).resolve()]
    native_host = args.duckdb.parent / "src" / "duckdb.dll"
    if native_host.exists():
        inputs.append(native_host)
    if any(name in CHECKPOINT_CASES for name in selected):
        protocol = test_protocol(args)
        extension, _, bundles = protocol.resolve_test_protocol_paths(str(args.duckdb))
        inputs.extend([extension.resolve(strict=True), Path(protocol.__file__).resolve()])
        found = [root / "yihudb_rocks_tests.duckdb_extension" for root in bundles]
        inputs.append(next(path.resolve() for path in found if path.is_file()))
        core = args.duckdb.parent / "extension" / "core_functions" / "core_functions.duckdb_extension"
        if core.exists():
            inputs.append(core)
    frozen = {str(path): digest(path) for path in inputs}
    result = {
        "status": "RUNNING",
        "inputs_sha256": frozen,
        "cases": {},
        "platform": os.name,
        "python_version": sys.version,
        "invocation": sys.argv,
    }
    started = time.monotonic()
    try:
        for name in selected:
            result["cases"][name] = (
                run_checkpoint_case(args, name) if name in CHECKPOINT_CASES else run_case(args, name)
            )
            print(f"PASS {name}", flush=True)
        if {str(path): digest(path) for path in inputs} != frozen:
            raise AssertionError("Input identities changed during the recovery run")
        result["status"] = "PASS"
    except Exception as error:
        result["status"] = "FAIL"
        result["error"] = str(error)
        raise
    finally:
        result["elapsed_seconds"] = time.monotonic() - started
        (args.output_dir / "result.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
