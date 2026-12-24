#!/usr/bin/env python3
"""Inspect compiler dependency records and ELF metadata without compiling or linking."""

import hashlib
import json
from pathlib import Path
import re
import shlex
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[5]
FORBIDDEN = re.compile(
    r"(?:\b(?:gpos|gpopt|naucrates|orca|dxl|velox)\b|\bCDXL[A-Za-z_]*|\bGPOS_[A-Za-z_]*|my_gporca|\byihudb_numeric_value\b|std::(?:span|bit_cast)\b)",
    re.I,
)


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    output = ROOT / "build/new_optimizer/s6" / sys.argv[1]
    output.mkdir(parents=True, exist_ok=False)
    reference = ROOT / (sys.argv[2] if len(sys.argv) > 2 else
                        "build/new_optimizer/s6/setop_after_window_materialization_v1/summary.json")
    frozen = json.loads(reference.read_text())
    if frozen["status"] != "passed" or not frozen["sources_unchanged"] or not frozen["runtimes_unchanged"]:
        raise ValueError("source/runtime reference is not sealed")
    cbo = ROOT / "src/optimizer/cbo"
    sources = sorted(cbo.rglob("*.cpp"))
    headers = sorted(cbo.rglob("*.hpp")) + sorted((ROOT / "src/include/duckdb/optimizer/cbo").rglob("*.hpp"))
    builder = ROOT / "src/execution/physical_plan/native_physical_plan_builder.cpp"
    public_builder = ROOT / "src/include/duckdb/execution/native_physical_plan_builder.hpp"
    # Include the native layout service now shared by costing and execution.
    helpers = [ROOT / p for p in (
        "src/execution/physical_plan/plan_set_operation.cpp",
        "src/common/sort/hashed_sort.cpp",
    )]
    helper_headers = [ROOT / p for p in (
        "src/include/duckdb/execution/set_operation_plan.hpp",
        "src/include/duckdb/common/sorting/hashed_sort.hpp",
    )]
    implementations = sources + [builder] + helpers
    audited_headers = headers + [public_builder] + helper_headers
    selected = implementations + audited_headers
    matches = []
    pattern = FORBIDDEN
    for path in selected:
        for line, text in enumerate(path.read_text().splitlines(), 1):
            if pattern.search(text):
                matches.append({"path": path.relative_to(ROOT).as_posix(), "line": line, "text": text})
    hashes = {p.relative_to(ROOT).as_posix(): digest(p) for p in selected}
    if any(frozen["sources"].get(p) != sha for p, sha in hashes.items()):
        raise ValueError("audited source differs from sealed runtime reference")
    commands_path = ROOT / "build/reldebug/compile_commands.json"
    commands = json.loads(commands_path.read_text())
    units = []
    covered = set()
    all_dependencies = set()
    for entry in commands:
        source = Path(entry["file"])
        if not any(part in str(source) for part in ("/optimizer/cbo/", "/execution/physical_plan/", "/common/sort/")):
            continue
        if not source.is_file():
            continue
        includes = []
        for name in re.findall(r'^#include\s+"([^"]+)"', source.read_text(), re.M):
            includes.append((source.parent / name).resolve())
        relevant = set(includes) & set(implementations)
        if not relevant:
            continue
        tokens = shlex.split(entry["command"])
        standards = [token for token in tokens if token.startswith("-std=")]
        if standards != ["-std=c++17"]:
            raise ValueError(f"unexpected language standard: {standards}")
        raw = subprocess.check_output(
            ["ninja", "-C", str(ROOT / "build/reldebug"), "-t", "deps", entry["output"]], text=True
        )
        lines = raw.splitlines()
        if not lines or "(VALID)" not in lines[0]:
            raise ValueError("missing or invalid compiler dependency record")
        deps = {Path(line.strip()).resolve() for line in lines[1:] if line.strip()}
        if not relevant <= deps:
            raise ValueError("source absent from compiler dependency closure")
        all_dependencies.update(deps)
        covered.update(relevant)
        filename = f"unit_{len(units):02}_dependencies.txt"
        (output / filename).write_text(raw)
        units.append(
            {
                "command": entry,
                "standard": standards[0],
                "unity_source_sha256": digest(source),
                "audited_sources": sorted(p.relative_to(ROOT).as_posix() for p in relevant),
                "dependency_count": len(deps),
                "dependency_record": filename,
            }
        )
    if covered != set(implementations):
        raise ValueError("not all CBO implementation files have compiler dependency evidence")
    if not set(audited_headers) <= all_dependencies:
        raise ValueError("not all audited headers are in the compiler dependency closure")
    verified_dependencies = {}
    for path in sorted(all_dependencies):
        if not path.is_relative_to(ROOT):
            continue
        relative = path.relative_to(ROOT).as_posix()
        if relative not in frozen["sources"]:
            continue
        sha = digest(path)
        if sha != frozen["sources"][relative]:
            raise ValueError(f"compiler input differs from sealed source: {relative}")
        verified_dependencies[relative] = sha
    forbidden_dependencies = [
        str(p) for p in all_dependencies if pattern.search(str(p)) or "/yihudb/optimizer/" in str(p)
    ]
    library = ROOT / "build/reldebug/src/libduckdb.so"
    if digest(library) != frozen["fingerprints"]["loaded_library"]:
        raise ValueError("runtime library differs from sealed reference")
    elf = subprocess.check_output(["readelf", "-d", str(ROOT / "build/reldebug/src/libduckdb.so")], text=True)
    (output / "library_dynamic.txt").write_text(elf)
    needed = re.findall(r"\(NEEDED\).*?\[(.*?)\]", elf)
    if any(re.search(r"gpos|gpopt|naucrates|orca|dxl|velox|yihudb_numeric", name, re.I) for name in needed):
        raise ValueError("forbidden dynamic library dependency")
    if matches or forbidden_dependencies:
        raise ValueError(f"forbidden source/API dependency: {matches}, {forbidden_dependencies}")
    relative_deps = sorted(str(p.relative_to(ROOT)) for p in all_dependencies if p.is_relative_to(ROOT))
    outside_deps = sorted(str(p) for p in all_dependencies if not p.is_relative_to(ROOT))
    repo_roots = ("src/", "build/reldebug/", "third_party/fmt/", "third_party/pdqsort/",
                  "third_party/ska_sort/", "third_party/vergesort/")
    system_roots = ("/usr/include/", "/usr/lib/gcc/")
    unexpected_roots = [p for p in relative_deps if not p.startswith(repo_roots)] + [
        p for p in outside_deps if not p.startswith(system_roots)
    ]
    if unexpected_roots:
        raise ValueError(f"unclassified dependency roots: {unexpected_roots}")
    controls = {
        "rejected": ["gpos", "gpopt", "naucrates", "CDXLNode", "GPOS_ASSERT", "velox", "std::span", "std::bit_cast", "yihudb_numeric_value"],
        "allowed": ["LogicalType", "Catalog", "NativeStatisticsProvider", "TupleDataLayout", "HashedSort"],
    }
    if any(not pattern.search(x) for x in controls["rejected"]) or any(pattern.search(x) for x in controls["allowed"]):
        raise ValueError("forbidden-name controls failed")
    inventory = []
    for name, sha in sorted(hashes.items()):
        raw = subprocess.check_output(
            ["git", "log", "--diff-filter=A", "--format=%H%x09%aI%x09%s", "--", name], cwd=ROOT, text=True
        ).splitlines()
        first = raw[-1].split("\t", 2) if raw else [None, None, None]
        inventory.append({"path": name, "current_sha256": sha,
                          "first_tracked_commit": first[0], "first_tracked_author_date": first[1],
                          "first_tracked_subject": first[2],
                          "provenance_status": "Git introduction only; source/derivative attribution remains unverified." if raw else
                                               "Untracked worktree file; no Git introduction or authorship conclusion."})
    (output / "provenance_inventory.json").write_text(json.dumps({"files": inventory}, indent=2) + "\n")
    (output / "dependency_roots.json").write_text(json.dumps({
        "all_dependency_roots_allowed": True, "repository_dependency_count": len(relative_deps),
        "system_dependency_count": len(outside_deps), "allowed_repository_roots": repo_roots,
        "allowed_external_roots": system_roots,
        "limits": "Allowed paths do not prove licensing, independent origin, or absence of a second Catalog."}, indent=2) + "\n")
    record = {
        "status": "verified_static_subset",
        "audit_script_sha256": digest(Path(__file__)),
        "reference": str(reference.relative_to(ROOT)),
        "reference_sha256": digest(reference),
        "reference_library_sha256": frozen["fingerprints"]["loaded_library"],
        "sources": hashes,
        "native_helper_sources": [str(p.relative_to(ROOT)) for p in helpers],
        "native_helper_headers": [str(p.relative_to(ROOT)) for p in helper_headers],
        "compile_commands_sha256": digest(commands_path),
        "cmake_cache_sha256": digest(ROOT / "build/reldebug/CMakeCache.txt"),
        "compiler_version_now": subprocess.check_output(
            ["/usr/bin/c++", "-dumpfullversion", "-dumpversion"], text=True
        ).strip(),
        "units": units,
        "dependency_paths_in_repository": relative_deps,
        "dependency_paths_outside_repository": outside_deps,
        "dependencies_verified_against_reference": verified_dependencies,
        "direct_forbidden_hits": matches,
        "name_controls": controls,
        "name_controls_passed": True,
        "dependency_license_sha256": {name: digest(ROOT / "third_party" / name / "LICENSE")
                                      for name in ("fmt", "pdqsort", "ska_sort", "vergesort")},
        "forbidden_dependency_paths": forbidden_dependencies,
        "library_needed": needed,
        "root_license_sha256": digest(ROOT / "LICENSE"),
        "limitations": [
            "Compiler dependency records and language flags describe the current local Linux build only.",
            "No compiler or linker was invoked. The current frozen validation separately binds source and runtime hashes.",
            "ELF NEEDED proves dynamic dependencies; static code scope is supported by compiler records, not NEEDED alone.",
            "No forbidden include/name match is not proof of complete code provenance, licensing or absence of a second Catalog.",
            "Per-file mechanism origin/derivative notices and target-platform/compiler audit remain open.",
        ],
    }
    (output / "audit_cbo_dependencies.py").write_bytes(Path(__file__).read_bytes())
    (output / "summary.json").write_text(json.dumps(record, indent=2) + "\n")
    print(
        json.dumps(
            {
                "status": record["status"],
                "source_files": len(sources),
                "headers": len(audited_headers),
                "audited_files": len(selected),
                "units": len(units),
                "dependencies": len(all_dependencies),
                "dynamic_libraries": needed,
            }
        )
    )


if __name__ == "__main__":
    main()
