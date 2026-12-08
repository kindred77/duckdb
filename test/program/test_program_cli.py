"""Native program entrypoint checks using the repository's unittest/subprocess pattern.

Core protocol/session tests live in the DuckDB Catch bundle. These checks cover
real process arguments, startup and file preservation; they generate their own inputs.
"""

import argparse
import contextlib
import os
from pathlib import Path
import re
import socket
import subprocess
import tempfile
import time
import unittest

SERVER = None
WORK = None
MYSQL = None
CLIENT = None
CREATE_FLAGS = getattr(subprocess, "CREATE_NO_WINDOW", 0)


class ProgramCliTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if SERVER is None:
            raise unittest.SkipTest("invoke with --server and a fresh --work-dir")

    def run_server(self, *arguments):
        return subprocess.run(
            [str(SERVER), *arguments], capture_output=True, timeout=10, cwd=WORK, creationflags=CREATE_FLAGS,
        )

    def directory(self):
        path = Path(tempfile.mkdtemp(prefix="cli-", dir=WORK)).resolve()
        self.assertIn(WORK, path.parents)
        return path

    def test_help_and_invalid_arguments(self):
        result = self.run_server("--help")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(b"dbserver", result.stdout)
        for arguments in [
            ["--port", "70000"], ["--query-timeout-ms", "-1"],
            ["--max-connections", "0"], ["--password-hash", "not-a-hash"],
            ["--password", "secret", "--password-hash", "0" * 40],
            ["--database", ":memory:", "--data-dir", "conflicting"],
            ["--protocol", "unknown"], ["--unknown-option"],
        ]:
            with self.subTest(arguments=arguments):
                result = self.run_server(*arguments)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertNotIn(b"secret", result.stderr)

    def client(self, port, directory, *arguments, input=None):
        if CLIENT is None:
            self.skipTest("--client required")
        result = subprocess.run(
            [str(CLIENT), "--port", str(port), "--password", "private-cli-password", *arguments],
            input=input, capture_output=True, timeout=10, cwd=directory, creationflags=CREATE_FLAGS,
            env=dict(os.environ, NO_COLOR="1"),
        )
        self.assertNotIn(b"\x1b", result.stdout + result.stderr)
        self.assertNotIn(b"private-cli-password", result.stdout + result.stderr)
        return result

    def test_client_utf8_command_and_file(self):
        with self.server() as (port, directory):
            sql = "SELECT '\u4e2d\u6587\U0001f642' AS value, NULL AS n, '' AS empty; SELECT 2 AS two;"
            expected = "value\tn\tempty\n\u4e2d\u6587\U0001f642\t\\N\t\n two\n2\n".replace("\n two", "\ntwo").encode()
            for arguments in [("-c", sql), ("-f", str(directory / "\u6570\u636e.sql"))]:
                (directory / "\u6570\u636e.sql").write_text(sql, encoding="utf-8")
                result = self.client(port, directory, *arguments)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout.replace(b"\r\n", b"\n"), expected)

    def test_client_stdin_native_lexing_and_cbo(self):
        with self.server() as (port, directory):
            sql = "SELECT '\\'; SELECT $tag$a;b$tag$; SELECT 1 /* outer /* inner */ ; outer */;\nSET debug_enable_cbo=true; SELECT sum(i) FROM range(10) t(i);\n"
            result = self.client(port, directory, "--headers", "off", "--color", "always", input=sql.encode())
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout.replace(b"\r\n", b"\n"), b"\\\\\na;b\n1\n45\n")

    def test_client_deadline_and_strict_arguments(self):
        with self.server() as (port, directory):
            result = self.client(port, directory, "--query-timeout-ms", "30", "-c",
                                 "SELECT sum(a.i*b.i) FROM range(1000000000) a(i), range(1000) b(i)")
            self.assertEqual(result.returncode, 3, result.stderr)
            self.assertIn(b"query timeout", result.stderr)
            result = self.client(port, directory, "--port", str(port) + "junk", "-c", "SELECT 1")
            self.assertEqual(result.returncode, 2, result.stderr)

    def test_unknown_persistent_file_is_preserved(self):
        path = self.directory() / "unknown.duckdb"
        content = b"unknown persistent data; do not overwrite\x00\xff"
        path.write_bytes(content)
        result = self.run_server("--database", str(path), "--port", "0")
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(path.read_bytes(), content)

    @contextlib.contextmanager
    def server(self):
        directory = self.directory()
        with (directory / "stdout.log").open("wb") as stdout, (directory / "stderr.log").open("wb") as stderr:
            process = subprocess.Popen(
                [str(SERVER), "--database", ":memory:", "--port", "0", "--password", "private-cli-password"],
                stdout=stdout, stderr=stderr, cwd=directory, creationflags=CREATE_FLAGS,
            )
            try:
                deadline = time.monotonic() + 8
                port = None
                while time.monotonic() < deadline:
                    text = (directory / "stderr.log").read_text(encoding="utf-8", errors="replace")
                    match = re.search(r"dbserver listening on 127\.0\.0\.1:(\d+)", text)
                    if match:
                        port = int(match.group(1))
                        break
                    self.assertIsNone(process.poll(), text)
                    time.sleep(0.05)
                self.assertIsNotNone(port, "server did not report its actual bound port")
                yield port, directory
            finally:
                if process.poll() is None:
                    # Windows terminate is fixture cleanup, not evidence of graceful signal handling.
                    process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=5)
        self.assertEqual((directory / "stdout.log").read_bytes(), b"")
        self.assertNotIn(b"private-cli-password", (directory / "stderr.log").read_bytes())

    def test_ephemeral_listener_starts_without_leaking_credentials(self):
        with self.server() as (port, _):
            with socket.create_connection(("127.0.0.1", port), timeout=2):
                pass

    def test_independent_mysql_client_preserves_native_values(self):
        if MYSQL is None:
            self.skipTest("optional installed MySQL client oracle")
        with self.server() as (port, directory):
            sql = (
                "CREATE SCHEMA oracle_schema; USE oracle_schema; SELECT DATABASE(), current_schema();\n"
                "SELECT 42, NULL, '', 18446744073709551615::UBIGINT;\n"
                "SELECT '\u4e2d\u6587', 'a''b', 'a\\b';\n"
                "SELECT '\\x00\\xFF'::BLOB;\n"
            )
            result = subprocess.run(
                [str(MYSQL), "--no-defaults", "--protocol=TCP", "--host=127.0.0.1", "--port=" + str(port),
                 "--user=root", "--batch", "--raw", "--binary-mode", "--skip-column-names",
                 "--default-character-set=utf8mb4"],
                input=sql.encode("utf-8"), capture_output=True, timeout=10, creationflags=CREATE_FLAGS,
                env=dict(os.environ, MYSQL_PWD="private-cli-password"), cwd=directory,
            )
            (directory / "mysql.stdout").write_bytes(result.stdout)
            (directory / "mysql.stderr").write_bytes(result.stderr)
            self.assertEqual(result.returncode, 0, result.stderr)
            expected = (
                b"oracle_schema\toracle_schema\n42\tNULL\t\t18446744073709551615\n"
                + "\u4e2d\u6587\ta'b\ta\\b\n".encode("utf-8") + b"\x00\xff\n"
            )
            self.assertEqual(result.stdout.replace(b"\r\n", b"\n"), expected)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("--work-dir", type=Path, required=True)
    parser.add_argument("--mysql", type=Path)
    parser.add_argument("--client", type=Path)
    options, remaining = parser.parse_known_args()
    SERVER = options.server.resolve(strict=True)
    MYSQL = options.mysql.resolve(strict=True) if options.mysql else None
    CLIENT = options.client.resolve(strict=True) if options.client else None
    WORK = options.work_dir.resolve()
    WORK.mkdir(parents=True, exist_ok=False)  # Each run owns a new root; no previous evidence is overwritten.
    unittest.main(argv=[__file__, *remaining])
