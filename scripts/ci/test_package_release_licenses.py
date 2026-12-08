import os
from pathlib import Path
import re
import subprocess
import tarfile
import tempfile
import unittest
import zipfile

ROOT = Path(__file__).resolve().parents[2]


class ReleaseLicensesTest(unittest.TestCase):
    def test_five_archive_kinds_preserve_full_notices_and_payloads(self):
        notices = {"LICENSE": (ROOT / "LICENSE").read_bytes()}
        for path in (ROOT / "third_party").rglob("*"):
            if path.is_file() and re.fullmatch(
                r"(license|licence|copying|copyright|notices?)(?:[._-].*)?", path.name, re.I
            ):
                notices["licenses/" + path.relative_to(ROOT).as_posix()] = path.read_bytes()
        self.assertGreater(len(notices), 2)
        notices["licenses/third_party/tdigest/NOTICES"] = (ROOT / "third_party/tdigest/NOTICES").read_bytes()
        for kind in ("cli", "cli-zip", "test", "shared-libs", "static-libs"):
            with self.subTest(kind=kind), tempfile.TemporaryDirectory() as temporary:
                work = Path(temporary)
                executable = "duckdb.exe" if kind == "cli-zip" else "duckdb"
                inputs = (
                    [executable]
                    if kind.startswith("cli") or kind == "test"
                    else ["libduckdb.a" if kind == "static-libs" else "libduckdb.so.1"]
                )
                if kind == "test":
                    inputs.append("test.duckdb_extension")
                for name in inputs:
                    (work / name).write_bytes(("opaque fixture " + name).encode())
                    (work / name).chmod(0o755)
                if kind == "shared-libs":
                    (work / "libduckdb.so").symlink_to("libduckdb.so.1")
                    inputs.insert(0, "libduckdb.so")
                output = work / "output"
                output.mkdir()
                run = subprocess.run(
                    ["bash", str(ROOT / "scripts/package_release_artifact.sh"), kind, "fixture"]
                    + [str(work / name) for name in inputs],
                    env=dict(os.environ, ARTIFACT_OUTPUT_DIR=str(output)),
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(run.returncode, 0, run.stderr)
                (archive,) = output.iterdir()
                if archive.suffix == ".zip":
                    with zipfile.ZipFile(archive) as stream:
                        members = {name: stream.read(name) for name in stream.namelist() if not name.endswith("/")}
                        self.assertTrue(stream.getinfo(executable).external_attr >> 16 & 0o111)
                else:
                    with tarfile.open(archive, "r:gz") as stream:
                        members = {
                            entry.name: stream.extractfile(entry).read()
                            for entry in stream.getmembers()
                            if entry.isfile()
                        }
                        if kind == "shared-libs":
                            self.assertEqual(stream.getmember("libduckdb.so").linkname, "libduckdb.so.1")
                        if kind in ("cli", "test"):
                            self.assertTrue(stream.getmember(executable).mode & 0o111)
                for name, data in notices.items():
                    self.assertIn(name, set(members))
                    self.assertEqual(members[name], data)
                for name in inputs:
                    if (work / name).is_symlink():
                        continue
                    member = "extension/test/" + name if name.endswith(".duckdb_extension") else name
                    self.assertEqual(members[member], (work / name).read_bytes())
                if kind in ("shared-libs", "static-libs"):
                    for name in (
                        "duckdb.h",
                        "duckdb_v2.h",
                        "duckdb_extension.h",
                        "duckdb_extension_v2.h",
                        "duckdb_static_extension.h",
                    ):
                        self.assertEqual(members[name], (ROOT / "src/include" / name).read_bytes())


if __name__ == "__main__":
    unittest.main()
