#!/usr/bin/env bash

set -euo pipefail
export COPYFILE_DISABLE=1

usage() {
	echo "Usage: $0 <cli|cli-zip|test|shared-libs|static-libs> <artifact-suffix> <input> [...]" >&2
	exit 1
}

if [[ $# -lt 3 ]]; then
	usage
fi

artifact_kind="$1"
artifact_suffix="$2"
shift 2

if [[ ! "$artifact_suffix" =~ ^[a-z0-9][a-z0-9._-]*$ ]]; then
	echo "Invalid artifact suffix: $artifact_suffix" >&2
	exit 1
fi

case "$artifact_kind" in
cli)
	artifact_name="duckdb-cli-${artifact_suffix}.tar.gz"
	if [[ $# -ne 1 ]]; then
		usage
	fi
	;;
cli-zip)
	artifact_name="duckdb-cli-${artifact_suffix}.zip"
	if [[ $# -ne 1 ]]; then
		usage
	fi
	;;
test)
	artifact_name="duckdb-test-${artifact_suffix}.tar.gz"
	if [[ $# -ne 2 ]]; then
		usage
	fi
	;;
shared-libs)
	artifact_name="duckdb-shared-libs-${artifact_suffix}.tar.gz"
	;;
static-libs)
	artifact_name="duckdb-static-libs-${artifact_suffix}.tar.gz"
	;;
*)
	usage
	;;
esac

output_dir="${ARTIFACT_OUTPUT_DIR:-.}"
if [[ ! -d "$output_dir" ]]; then
	echo "Artifact output directory does not exist: $output_dir" >&2
	exit 1
fi

staging_dir="$(mktemp -d "${TMPDIR:-/tmp}/duckdb-release-artifact.XXXXXX")"
temporary_archive="$(mktemp "${output_dir}/.duckdb-release-artifact.XXXXXX")"
cleanup() {
	rm -rf "$staging_dir"
	rm -f "$temporary_archive"
}
trap cleanup EXIT

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repository_root="$(cd "$script_dir/.." && pwd)"

members=()
stage_file() {
	local source_path="$1"
	local member_name
	member_name="${2:-$(basename "$source_path")}"

	if [[ ! -e "$source_path" && ! -L "$source_path" ]]; then
		echo "Release artifact input does not exist: $source_path" >&2
		exit 1
	fi
	if [[ -e "$staging_dir/$member_name" || -L "$staging_dir/$member_name" ]]; then
		echo "Duplicate release artifact member: $member_name" >&2
		exit 1
	fi

	mkdir -p "$(dirname "$staging_dir/$member_name")"
	cp -Pp "$source_path" "$staging_dir/$member_name"
	members+=("$member_name")
}

if [[ "$artifact_kind" == "cli" || "$artifact_kind" == "cli-zip" || "$artifact_kind" == "test" ]]; then
	cli_name="$(basename "$1")"
	if [[ "$cli_name" != "duckdb" && "$cli_name" != "duckdb.exe" ]]; then
		echo "CLI input must be named duckdb or duckdb.exe: $1" >&2
		exit 1
	fi
	stage_file "$1"
	if [[ "$artifact_kind" == "test" ]]; then
		stage_file "$2" extension/test/test.duckdb_extension
	fi
else
	for library in "$@"; do
		stage_file "$library"
	done

	stage_file "$repository_root/src/include/duckdb.h"
	stage_file "$repository_root/src/include/duckdb_v2.h"
	stage_file "$repository_root/src/include/duckdb_extension.h"
	stage_file "$repository_root/src/include/duckdb_extension_v2.h"
	stage_file "$repository_root/src/include/duckdb_static_extension.h"
fi

stage_file "$repository_root/LICENSE" LICENSE
"${PYTHON:-python3}" - "$repository_root" > "$staging_dir/notice-members" <<'PYTHON'
from pathlib import Path
import re
import sys

root = Path(sys.argv[1])
for path in sorted((root / "third_party").rglob("*")):
    if path.is_file() and re.fullmatch(r"(license|licence|copying|copyright|notices?)(?:[._-].*)?", path.name, re.I):
        sys.stdout.buffer.write(path.relative_to(root).as_posix().encode() + b"\0")
PYTHON
while IFS= read -r -d '' notice; do
	stage_file "$repository_root/$notice" "licenses/$notice"
done < "$staging_dir/notice-members"

if [[ "$artifact_kind" == "cli-zip" ]]; then
	"${PYTHON:-python3}" - "$staging_dir" "$temporary_archive" "${members[@]}" <<'PYTHON'
from pathlib import Path
import sys
import zipfile

with zipfile.ZipFile(sys.argv[2], "w", compression=zipfile.ZIP_DEFLATED) as archive:
    for member in sys.argv[3:]:
        archive.write(Path(sys.argv[1]) / member, member)
PYTHON
else
	tar -C "$staging_dir" -czf "$temporary_archive" "${members[@]}"
fi
mv "$temporary_archive" "$output_dir/$artifact_name"

echo "Created $output_dir/$artifact_name"
if [[ "$artifact_kind" == "cli-zip" ]]; then
	"${PYTHON:-python3}" -m zipfile -l "$output_dir/$artifact_name"
else
	tar -tzf "$output_dir/$artifact_name"
fi
