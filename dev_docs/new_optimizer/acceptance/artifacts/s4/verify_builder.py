import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import time

root = Path(__file__).resolve().parents[5]
folder = Path(__file__).resolve().parent
base = root / 'dev_docs/new_optimizer/acceptance/artifacts/s3/s3_final_verification.json'
files = list(json.loads(base.read_text())['sources']) + [
    'src/include/duckdb/execution/native_physical_plan_builder.hpp',
    'src/include/duckdb/execution/physical_plan_generator.hpp',
    'src/execution/physical_plan_generator.cpp',
    'src/execution/physical_plan/native_physical_plan_builder.cpp',
    'src/execution/physical_plan/CMakeLists.txt',
    'test/optimizer/cbo_physical_builder.cpp',
]
binary = root / 'build/reldebug/test/unittest'
def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()
sources = {f: digest(root / f) for f in files}
binary_hash = digest(binary)
record = {'status': 'running', 'sources': sources, 'binary_sha256': binary_hash}
record_path = folder / 'builder_verification.json'
record_path.write_text(json.dumps(record, indent=2) + '\n')
checks = [
    ('format', [str(root / '.cache/prepare-venv/bin/python'), 'scripts/format.py', '--noconfirm', '--skip-typos',
                '--files-from', str(folder / 'builder_format_files.txt')]),
    ('diff', ['git', 'diff', '--check']),
    ('cbo', [str(binary), '[cbo]']),
    ('default', ['python3', 'scripts/ci/run_tests.py', '--workers', '8', '--batch-size', '10',
                 '--batch-timeout', '600', '--timeout-policy', 'fail', '--max-retries', '0', str(binary)]),
]
env = os.environ.copy()
removed = []
for name in ['http_proxy', 'HTTP_PROXY', 'https_proxy', 'HTTPS_PROXY', 'all_proxy', 'ALL_PROXY']:
    if name in env:
        removed.append(name)
        del env[name]
record['removed_proxy_env_names'] = removed
record['checks'] = {}
passed = True
for name, command in checks:
    start = time.monotonic()
    log_path = folder / ('builder_final_' + name + '.log')
    with log_path.open('w') as log:
        result = subprocess.run(command, cwd=root, env=env, stdout=log, stderr=subprocess.STDOUT)
    output = log_path.read_text()
    summaries = re.findall(r'All tests passed[^\n]*|ran tests:[^\n]*', output)
    record['checks'][name] = {'command': command, 'exit_code': result.returncode,
                              'elapsed_seconds': round(time.monotonic() - start, 2), 'summaries': summaries}
    record_path.write_text(json.dumps(record, indent=2) + '\n')
    if result.returncode:
        passed = False
        break
record['sources_unchanged'] = all(digest(root / f) == value for f, value in sources.items())
record['binary_unchanged'] = digest(binary) == binary_hash
record['status'] = 'passed' if passed and record['sources_unchanged'] and record['binary_unchanged'] else 'failed'
record_path.write_text(json.dumps(record, indent=2) + '\n')
print(json.dumps({key: value for key, value in record.items() if key != 'sources'}, indent=2))
raise SystemExit(0 if record['status'] == 'passed' else 1)
