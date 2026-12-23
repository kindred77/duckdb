"""Bind validation to all versioned inputs and non-ignored local additions."""

import hashlib
import os
from pathlib import Path
import subprocess


def digest(path):
    checksum = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            checksum.update(chunk)
    return checksum.hexdigest()


def source_paths(root):
    paths = subprocess.check_output(
        [
            "git",
            "ls-files",
            "-z",
            "--cached",
            "--others",
            "--exclude-standard",
            "--",
            ".",
        ],
        cwd=root,
    )
    paths += subprocess.check_output(["git", "ls-tree", "-r", "--name-only", "-z", "HEAD"], cwd=root)
    names = {path.decode("utf-8") for path in paths.split(b"\0") if path}
    return sorted(path for path in names if not path.startswith("dev_docs/"))


def source_fingerprints(root):
    result = {}
    for path in source_paths(root):
        target = root / path
        if target.is_symlink():
            result[path] = "symlink:" + hashlib.sha256(os.fsencode(os.readlink(target))).hexdigest()
        else:
            result[path] = digest(target) if target.exists() else None
    return result
