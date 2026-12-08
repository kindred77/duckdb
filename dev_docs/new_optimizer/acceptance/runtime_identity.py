"""Identify the local binaries used by the configured validation runner."""

import os
from pathlib import Path

from source_identity import digest


def runtime_fingerprints(root):
    root = Path(root)
    required = [
        "build/reldebug/test/unittest",
        "build/reldebug/duckdb",
        "build/reldebug/src/libduckdb.so",
        "build/reldebug/extension/test/test.duckdb_extension",
        "build/reldebug/test/extension/duckdb_tests.duckdb_extension",
    ]
    result = {path: digest(root / path) for path in required}
    build = root / "build/reldebug"
    paths = set(build.rglob("*.duckdb_extension")) | set(build.rglob("*.so")) | set(build.rglob("*.so.*"))
    paths.update(path for path in (build / "test").iterdir() if path.is_file() and os.access(path, os.X_OK))
    for path in sorted(paths):
        if not path.is_file():
            continue
        name = path.relative_to(root).as_posix()
        if name not in result:
            result[name] = digest(path)
    return result
