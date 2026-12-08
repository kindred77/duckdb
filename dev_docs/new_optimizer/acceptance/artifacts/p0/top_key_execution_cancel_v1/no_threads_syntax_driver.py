import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import time

os.sched_setaffinity(0, sorted(os.sched_getaffinity(0))[:2])
output = Path(sys.argv[1])
log = output / 'green_build.log'
summary = output / 'green_build_result.json'
temperatures = output / 'green_build_temperatures.jsonl'
assert not any(p.exists() for p in (log, summary, temperatures))

def temperature():
    values = [int(p.read_text()) / 1000
              for name in Path('/sys/class/hwmon').glob('hwmon*/name')
              if name.read_text().strip() == 'coretemp'
              for p in name.parent.glob('temp*_input')]
    if not values:
        raise RuntimeError('CPU temperature readings unavailable')
    return max(values)

def stop_owned_tree(child):
    os.killpg(child.pid, signal.SIGSTOP)
    groups = {child.pid}
    for attempt in range(3):
        rows = [tuple(map(int, row.split())) for row in
                subprocess.check_output(['ps', '-eo', 'pid,ppid,pgid'], text=True).splitlines()[1:]]
        owned = {child.pid}
        while True:
            added = {pid for pid, parent, gid in rows if parent in owned} - owned
            if not added:
                break
            owned.update(added)
        found = {gid for pid, parent, gid in rows if pid in owned}
        new = found - groups
        groups.update(found)
        for gid in new:
            try:
                os.killpg(gid, signal.SIGSTOP)
            except ProcessLookupError:
                pass
        if not new:
            break
    for gid in groups:
        try:
            os.killpg(gid, signal.SIGKILL)
        except ProcessLookupError:
            pass
    return sorted(groups)

command = ['g++', '-std=c++17', '-DDUCKDB_NO_THREADS', '-I/home/kindred/mywork/projects/cpp/duckdb/test/include', '-I/home/kindred/mywork/projects/cpp/duckdb/src/include', '-I/home/kindred/mywork/projects/cpp/duckdb/third_party/fsst', '-I/home/kindred/mywork/projects/cpp/duckdb/third_party/fmt/include', '-I/home/kindred/mywork/projects/cpp/duckdb/third_party/hyperloglog', '-I/home/kindred/mywork/projects/cpp/duckdb/third_party/fastpforlib', '-I/home/kindred/mywork/projects/cpp/duckdb/third_party/skiplist', '-I/home/kindred/mywork/projects/cpp/duckdb/third_party/ska_sort', '-I/home/kindred/mywork/projects/cpp/duckdb/third_party/fast_float', '-I/home/kindred/mywork/projects/cpp/duckdb/third_party/re2', '-I/home/kindred/mywork/projects/cpp/duckdb/third_party/miniz', '-I/home/kindred/mywork/projects/cpp/duckdb/third_party/utf8proc/include', '-I/home/kindred/mywork/projects/cpp/duckdb/third_party/concurrentqueue', '-I/home/kindred/mywork/projects/cpp/duckdb/third_party/pcg', '-I/home/kindred/mywork/projects/cpp/duckdb/third_party/pdqsort', '-I/home/kindred/mywork/projects/cpp/duckdb/third_party/tdigest', '-I/home/kindred/mywork/projects/cpp/duckdb/third_party/mbedtls/include', '-I/home/kindred/mywork/projects/cpp/duckdb/third_party/httplib', '-I/home/kindred/mywork/projects/cpp/duckdb/third_party/jaro_winkler', '-I/home/kindred/mywork/projects/cpp/duckdb/third_party/vergesort', '-I/home/kindred/mywork/projects/cpp/duckdb/third_party/yyjson/include', '-I/home/kindred/mywork/projects/cpp/duckdb/third_party/zstd/include', '-I/home/kindred/mywork/projects/cpp/duckdb/third_party/jemalloc/include', '-I/home/kindred/mywork/projects/cpp/duckdb/test/../third_party/catch', '-I/home/kindred/mywork/projects/cpp/duckdb/test/../third_party/sqlite/include', '-I/home/kindred/mywork/projects/cpp/duckdb/test/extension/debug_fs/include', '-fsyntax-only', 'test/optimizer/cbo_top_key_filter.cpp']
before = temperature()
assert before < 89, before
record = {'command': command, 'before_cpu_c': before, 'thermal_abort': False}
with log.open('x') as stream, temperatures.open('x') as thermal:
    child = subprocess.Popen(command, stdout=stream, stderr=subprocess.STDOUT, start_new_session=True)
    high = 0
    while child.poll() is None:
        value = temperature()
        thermal.write(json.dumps({'time': time.time(), 'max_cpu_c': value, 'pid': child.pid}) + '\n')
        thermal.flush()
        high = high + 1 if value >= 89 else 0
        if high >= 2:
            record['thermal_abort'] = True
            record['stopped_groups'] = stop_owned_tree(child)
            break
        try:
            child.wait(timeout=30)
        except subprocess.TimeoutExpired:
            pass
    record['returncode'] = child.wait()
    record['after_cpu_c'] = temperature()
summary.write_text(json.dumps(record, indent=2) + '\n')
print(json.dumps(record), flush=True)
print(log.read_text()[-2400:], flush=True)
raise SystemExit(record['returncode'] or int(record['thermal_abort']))
