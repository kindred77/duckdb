"""Source manifests must bind committed inputs even in a clean checkout."""

import importlib.util
from pathlib import Path
import subprocess
import tempfile
import unittest

ACCEPTANCE = Path(__file__).resolve().parents[1] / "acceptance"


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


verifier = load("verify_setops", ACCEPTANCE / "artifacts/s5/verify_setops.py")
oracle = load("run_compression_oracle", ACCEPTANCE / "artifacts/s6/run_compression_oracle.py")


class SourceIdentityTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        self.git("init", "-q")
        self.git("config", "user.email", "test@example.invalid")
        self.git("config", "user.name", "Manifest Test")
        self.write("src/optimizer/example.cpp", "original\n")
        self.write("CMakeLists.txt", "project(example)\n")
        self.write("scripts/build.py", "print('build')\n")
        self.write("test/optimizer/example.test", "statement ok\nSELECT 1\n")
        self.write("dev_docs/new_optimizer/acceptance/artifacts/sample.log", "historical\n")
        self.git("add", ".")
        self.git("commit", "-qm", "fixture")
        for module in (verifier, oracle):
            original = module.ROOT
            module.ROOT = self.root
            self.addCleanup(setattr, module, "ROOT", original)

    def git(self, *args):
        return subprocess.check_output(["git", *args], cwd=self.root, text=True)

    def write(self, name, content):
        target = self.root / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(content)

    def test_clean_checkout_binds_committed_sources_and_build_inputs(self):
        expected = {
            "src/optimizer/example.cpp",
            "test/optimizer/example.test",
            "CMakeLists.txt",
            "scripts/build.py",
        }
        self.assertEqual(set(verifier.source_paths()), expected)
        self.assertEqual(set(oracle.sources()), expected)

    def test_staged_and_untracked_sources_are_both_bound(self):
        self.write("src/staged.cpp", "staged\n")
        self.git("add", "src/staged.cpp")
        self.write("src/untracked.cpp", "untracked\n")
        for paths in (verifier.source_paths(), oracle.sources()):
            self.assertIn("src/staged.cpp", paths)
            self.assertIn("src/untracked.cpp", paths)

    def test_deleted_source_is_recorded_without_attempting_to_hash_it(self):
        (self.root / "src/optimizer/example.cpp").unlink()
        self.assertIn("src/optimizer/example.cpp", verifier.source_paths())
        self.assertIn("src/optimizer/example.cpp", oracle.sources())
        self.assertIsNone(oracle.sources()["src/optimizer/example.cpp"])

    def test_staged_deletion_keeps_a_tombstone_for_the_head_input(self):
        self.git("rm", "-q", "src/optimizer/example.cpp")
        self.assertIn("src/optimizer/example.cpp", verifier.source_paths())
        self.assertIn("src/optimizer/example.cpp", oracle.sources())
        self.assertIsNone(oracle.sources()["src/optimizer/example.cpp"])

    def test_newline_in_filename_does_not_split_manifest_entries(self):
        self.write("src/name\npart.cpp", "newline\n")
        self.assertIn("src/name\npart.cpp", verifier.source_paths())
        self.assertIn("src/name\npart.cpp", oracle.sources())

    def test_symbolic_links_bind_the_link_even_with_directory_or_missing_targets(self):
        link = self.root / "src/link"
        link.symlink_to("../scripts", target_is_directory=True)
        before = oracle.sources()
        self.assertIsNotNone(before["src/link"])
        link.unlink()
        link.symlink_to("../missing")
        after = oracle.sources()
        self.assertIsNotNone(after["src/link"])
        self.assertNotEqual(before["src/link"], after["src/link"])

    def test_modified_source_changes_fingerprint_but_evidence_does_not(self):
        before = oracle.sources()
        self.write("src/optimizer/example.cpp", "modified\n")
        self.assertNotEqual(oracle.sources(), before)
        after = oracle.sources()
        self.write("dev_docs/new_optimizer/acceptance/artifacts/sample.log", "new evidence\n")
        self.assertEqual(oracle.sources(), after)

    def test_identity_tools_are_bound_before_and_after_being_committed(self):
        tools = (
            "dev_docs/new_optimizer/acceptance/source_identity.py",
            "dev_docs/new_optimizer/acceptance/runtime_identity.py",
        )
        for tool in tools:
            self.write(tool, "identity provider version one\n")
        for state in ("untracked", "staged", "committed"):
            with self.subTest(state=state):
                if state == "staged":
                    self.git("add", *tools)
                elif state == "committed":
                    self.git("commit", "-qm", "identity tools")
                for tool in tools:
                    self.assertIn(tool, verifier.source_paths())
                    self.assertIn(tool, oracle.sources())

    def test_identity_tool_edits_and_staged_deletion_change_fingerprints(self):
        tools = (
            "dev_docs/new_optimizer/acceptance/source_identity.py",
            "dev_docs/new_optimizer/acceptance/runtime_identity.py",
        )
        for tool in tools:
            self.write(tool, "identity provider version one\n")
        self.git("add", *tools)
        self.git("commit", "-qm", "identity tools")
        before = oracle.sources()
        for tool in tools:
            self.assertIn(tool, before)
            self.write(tool, "identity provider version two\n")
            after = oracle.sources()
            self.assertNotEqual(after[tool], before[tool])
            before = after
        self.git("rm", "-f", "-q", tools[0])
        self.assertIn(tools[0], verifier.source_paths())
        self.assertIsNone(oracle.sources()[tools[0]])


if __name__ == "__main__":
    unittest.main()
