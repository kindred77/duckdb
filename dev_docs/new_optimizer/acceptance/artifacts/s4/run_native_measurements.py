import hashlib
import json
import os
from pathlib import Path
import platform
import statistics
import subprocess

folder = Path(__file__).resolve().parent
root = folder.parents[4]
records = []
for rows in [1000, 10000, 1000000]:
    for budget in [0, 300000]:
        command = [str(folder / 'measure_native'), str(rows), str(budget)]
        result = subprocess.run(command, capture_output=True, text=True, cwd=root)
        (folder / f'measurement_{rows}_{budget}.json').write_text(result.stdout)
        (folder / f'measurement_{rows}_{budget}.err').write_text(result.stderr)
        if result.returncode:
            raise RuntimeError(f'{command}: {result.returncode}: {result.stderr}')
        record = json.loads(result.stdout)
        assert len(record['execution_ms']) == 100
        assert len(record['rss_after_execution_kb']) == 100
        assert record['buffer_after_release_bytes'] == record['buffer_baseline_bytes']
        assert (record['selected_aggregate_alternatives'] > 0) == (budget > 0)
        record['execution_median_ms'] = statistics.median(record['execution_ms'])
        record['execution_first_ms'] = record['execution_ms'][0]
        record['rss_last_20_range_kb'] = [min(record['rss_after_execution_kb'][-20:]), max(record['rss_after_execution_kb'][-20:])]
        records.append(record)
summary = {
    'status': 'passed',
    'threads': 1,
    'memory_limit': '1GB',
    'platform': platform.platform(),
    'logical_cpu_count': os.cpu_count(),
    'source_sha256': hashlib.sha256((folder / 'measure_native.cpp').read_bytes()).hexdigest(),
    'library_sha256': hashlib.sha256((root / 'build/reldebug/src/libduckdb.so').read_bytes()).hexdigest(),
    'records': records,
}
(folder / 'native_measurements.json').write_text(json.dumps(summary, indent=2) + '\n')
for record in records:
    print({k: record[k] for k in ['rows', 'budget', 'planning_ms', 'contexts', 'execution_median_ms', 'rss_last_20_range_kb']})
