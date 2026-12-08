import hashlib
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import time

ROOT = Path.cwd()
OUT = ROOT / 'build/cbo-progress/top_key_capture_v1/partition_snapshot_green2'
OUT.mkdir(exist_ok=False)
sys.path.insert(0, str(ROOT / 'dev_docs/new_optimizer/acceptance'))
from source_identity import source_fingerprints
os.sched_setaffinity(0, sorted(os.sched_getaffinity(0))[:2])


def digest(p):
    h = hashlib.sha256()
    with p.open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            h.update(chunk)
    return h.hexdigest()


def runtimes():
    names = ['build/reldebug/duckdb', 'build/reldebug/test/unittest',
             'build/reldebug/src/libduckdb.so',
             'build/reldebug/extension/test/test.duckdb_extension',
             'build/reldebug/test/extension/duckdb_tests.duckdb_extension']
    return {name: digest(ROOT / name) for name in names}


def temperature():
    values = [int(p.read_text()) / 1000
              for n in Path('/sys/class/hwmon').glob('hwmon*/name')
              if n.read_text().strip() == 'coretemp'
              for p in n.parent.glob('temp*_input')]
    if not values:
        raise RuntimeError('CPU temperature readings unavailable')
    return max(values)


def stop_owned(child):
    try:
        os.killpg(child.pid, signal.SIGSTOP)
    except ProcessLookupError:
        return []
    groups = {child.pid}
    for _ in range(3):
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


command = [str(ROOT / 'build/reldebug/test/unittest'), '--workers', '1', '--max-retries', '0',
           '--max-threads', '2']
commands = [('list', command + ['--list-tests', '[partition_statistics_snapshot]']),
            ('snapshot', command + ['[partition_statistics_snapshot]']),
            ('partition_filter', command + ['[partition_filter_statistics]']),
            ('cbo_statistics', command + ['[cbo_statistics]'])]

build = json.loads((ROOT / 'build/cbo-progress/top_key_capture_v1/partition_snapshot_green_build2/green_build_result.json').read_text())
assert build['returncode'] == 0 and not build['thermal_abort']
record = {'status': 'collecting_initial_identities', 'pid': os.getpid(),
          'scope': 'Owned column metadata snapshots: five new direct/native lifetime, unknown, write/exactness, limit and cancellation cases plus existing partition filter and CBO statistics controls. Copy bounds apply only after source enumeration; no cost/ranking, semantic bound or release gate changes.',
          'runtime_identity_scope': 'Explicit configured shell, runner, engine shared library, test extension and selected native Catch bundle. LD_DEBUG_OUTPUT records every child loader; any loaded build-tree engine/extension outside this fingerprint set invalidates the run. Historical repository copies and unused test demos are not claimed as release carriers.',
          'affinity': sorted(os.sched_getaffinity(0)), 'build': build,
          'driver_sha256': digest(Path(__file__)), 'checks': {}, 'temperatures': []}


def save():
    (OUT / 'summary.json').write_text(json.dumps(record, indent=2) + '\n')


try:
    save()
    record['sources'] = source_fingerprints(ROOT)
    record['runtimes'] = runtimes()
    record['status'] = 'checks_running'
    save()
    env = os.environ.copy()
    for key in ('http_proxy','HTTP_PROXY','https_proxy','HTTPS_PROXY','all_proxy','ALL_PROXY'):
        env.pop(key, None)
    env['LD_DEBUG'] = 'libs'
    env['LD_DEBUG_OUTPUT'] = str(OUT / 'loader_trace')
    for name, command in commands:
        sample = temperature()
        assert sample < 89, sample
        result = {'command': command}
        record['checks'][name] = result
        save()
        start = time.monotonic()
        with (OUT / (name + '.log')).open('x') as stream:
            child = subprocess.Popen(command, cwd=ROOT, env=env, stdout=stream,
                                     stderr=subprocess.STDOUT, start_new_session=True)
            result['pid'] = child.pid
            high = 0
            while child.poll() is None:
                value = temperature()
                record['temperatures'].append({'time': time.time(), 'check': name, 'cpu_c': value})
                high = high + 1 if value >= 89 else 0
                if high >= 2:
                    result['thermal_abort'] = True
                    result['stopped_groups'] = stop_owned(child)
                    break
                save()
                try:
                    child.wait(timeout=30)
                except subprocess.TimeoutExpired:
                    pass
            result['exit_code'] = child.wait()
        traces = sorted(OUT.glob('loader_trace.*'))
        loaded = set()
        import re
        for trace in traces:
            for match in re.finditer(r'calling init:\s*(\S+)', trace.read_text(errors='replace')):
                target = Path(match.group(1))
                if target.is_absolute() and str(target).startswith(str(ROOT / 'build/reldebug') + '/'):
                    loaded.add(str(target.resolve().relative_to(ROOT)))
        result['loaded_build_runtimes'] = sorted(loaded)
        result['loader_trace_sha256'] = {trace.name: digest(trace) for trace in traces}
        assert loaded, 'No actual built runtime loader evidence'
        assert loaded <= set(record['runtimes']), ('Unbound loaded runtime', sorted(loaded - set(record['runtimes'])))
        assert 'build/reldebug/test/extension/duckdb_tests.duckdb_extension' in loaded
        result['elapsed_seconds'] = round(time.monotonic() - start, 2)
        result['summaries'] = [line for line in (OUT / (name + '.log')).read_text(errors='replace').splitlines()
                               if 'ran tests:' in line]
        print(name, result['exit_code'], result['summaries'], flush=True)
        save()
        if result.get('thermal_abort') or result['exit_code']:
            break
    record['sources_unchanged'] = source_fingerprints(ROOT) == record['sources']
    record['runtimes_unchanged'] = runtimes() == record['runtimes']
    record['driver_unchanged'] = digest(Path(__file__)) == record['driver_sha256']
    record['affinity_unchanged'] = sorted(os.sched_getaffinity(0)) == record['affinity']
    complete = len(record['checks']) == len(commands)
    failed = {k for k,v in record['checks'].items() if v['exit_code']}
    identities = all(record[k] for k in ('sources_unchanged','runtimes_unchanged','driver_unchanged','affinity_unchanged'))
    record['all_planned_checks_completed'] = complete
    record['status'] = ('known_native_shape_failures_only_inspect_log' if failed == {'native_enabled'}
                        else 'passed' if not failed else 'failed') if complete and identities else 'failed'
except Exception as error:
    record['status'] = 'failed'
    record['error'] = repr(error)
    raise
finally:
    save()
print(record['status'], flush=True)
raise SystemExit(0 if record['status'] in ('passed','known_native_shape_failures_only_inspect_log') else 1)
