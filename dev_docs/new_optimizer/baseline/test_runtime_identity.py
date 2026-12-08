"""The runner script alone does not identify the compiled tests it loads."""

from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "acceptance"))
from runtime_identity import runtime_fingerprints


class RuntimeIdentityTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.paths = [
            "build/reldebug/test/unittest",
            "build/reldebug/duckdb",
            "build/reldebug/src/libduckdb.so",
            "build/reldebug/extension/test/test.duckdb_extension",
            "build/reldebug/test/extension/duckdb_tests.duckdb_extension",
        ]
        for name in self.paths:
            self.write(name, name.encode())

    def write(self, name, value):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(value)

    def test_runner_and_required_native_test_artifacts_are_bound(self):
        self.assertEqual(set(self.paths), set(runtime_fingerprints(self.root)))

    def test_changing_compiled_tests_changes_identity_without_changing_runner(self):
        before = runtime_fingerprints(self.root)
        self.write(self.paths[-1], b"changed C++ tests")
        self.assertNotEqual(before, runtime_fingerprints(self.root))

    def test_new_and_removed_local_extension_change_the_inventory(self):
        before = runtime_fingerprints(self.root)
        extension = "build/reldebug/test/extension/nested/extra.duckdb_extension"
        self.write(extension, b"extra tests")
        after = runtime_fingerprints(self.root)
        self.assertNotEqual(before, after)
        (self.root / extension).unlink()
        self.assertEqual(before, runtime_fingerprints(self.root))

    def test_missing_test_runtime_fails_closed(self):
        for name in self.paths[-2:]:
            with self.subTest(path=name):
                path = self.root / name
                content = path.read_bytes()
                path.unlink()
                with self.assertRaises(FileNotFoundError):
                    runtime_fingerprints(self.root)
                path.write_bytes(content)

    def test_other_local_loadable_extensions_are_bound(self):
        name = "build/reldebug/repository/linux_amd64/other.duckdb_extension"
        self.write(name, b"first extension")
        before = runtime_fingerprints(self.root)
        self.write(name, b"second extension")
        self.assertNotEqual(before, runtime_fingerprints(self.root))

    def test_auxiliary_test_executables_are_bound(self):
        name = "build/reldebug/test/block_allocator_fault_injection"
        self.write(name, b"first executable")
        (self.root / name).chmod(0o755)
        before = runtime_fingerprints(self.root)
        self.write(name, b"second executable")
        self.assertNotEqual(before, runtime_fingerprints(self.root))

    def test_versioned_local_shared_libraries_are_bound(self):
        name = "build/reldebug/third_party/libhelper.so.2"
        self.write(name, b"first library")
        before = runtime_fingerprints(self.root)
        self.write(name, b"second library")
        self.assertNotEqual(before, runtime_fingerprints(self.root))

    def test_result_logs_do_not_change_runtime_identity(self):
        before = runtime_fingerprints(self.root)
        self.write("build/reldebug/test/check.log", b"new result")
        self.assertEqual(before, runtime_fingerprints(self.root))


if __name__ == "__main__":
    unittest.main()
