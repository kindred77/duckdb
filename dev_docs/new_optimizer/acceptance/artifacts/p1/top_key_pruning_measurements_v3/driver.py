import datetime
import math
import re
import shutil
import statistics
import hashlib
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import time

ROOT = Path.cwd()
OUT = ROOT / 'build/cbo-progress/top_key_capture_v1/top_key_pruning_measurements_v3'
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
    paths = {ROOT / p for p in ['build/reldebug/src/libduckdb.so', 'build/reldebug/duckdb',
             'build/reldebug/test/unittest', 'build/reldebug/test/run',
             'build/reldebug/test/block_allocator_fault_injection',
             'build/reldebug/test/static_link_smoke', 'build/reldebug/test/static_link_explicit_smoke',
             'build/reldebug/tools/plan_serializer']}
    paths.update((ROOT / 'build/reldebug').rglob('*.duckdb_extension'))
    return {str(p.relative_to(ROOT)): digest(p) for p in sorted(paths) if p.is_file()}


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


WORK = ROOT / 'build/cbo-progress/top_key_capture_v1'
PROTOCOL = WORK / 'top_key_pruning_measurement_frozen_protocol_v3.json'
CPP = WORK / 'top_key_pruning_probe.cpp'
LIBRARY = ROOT / 'build/reldebug/src/libduckdb.so'
PROBE = OUT / 'probe'
COMPILER = Path(shutil.which('g++')).resolve()
protocol = json.loads(PROTOCOL.read_text())
assert digest(CPP) == protocol['probe_source_sha256']


def dependencies(path):
    source = path.read_text().replace('\\\n', ' ')
    names = source.split(':', 1)[1].split()
    return sorted({str((ROOT / name).resolve()) for name in names})


prior_dependencies = dependencies(WORK / 'top_key_pruning_probe.d')
inputs = sorted(set(prior_dependencies + [str(CPP), str(PROTOCOL), str(COMPILER), str(Path(__file__).resolve()), str(ROOT / 'dev_docs/new_optimizer/acceptance/source_identity.py'), str(ROOT / 'dev_docs/new_optimizer/acceptance/runtime_identity.py')]))
record = {'status': 'collecting_initial_identities', 'pid': os.getpid(),
          'scope': 'Frozen native TopKey work and fixed-plan calibration study, not a full P0-P4 or product performance pass. Three actual fixed plans, independent arithmetic/full differential oracle and exact-root collector, native profiling separated from two-cohort ABBA timings. No product coefficients/statistics changed.',
          'affinity': sorted(os.sched_getaffinity(0)), 'protocol_sha256': digest(PROTOCOL),
          'driver_sha256': digest(Path(__file__)), 'checks': {}, 'temperatures': [],
          'compiler_version': subprocess.check_output([str(COMPILER), '--version'], text=True).splitlines()[0]}


def save():
    (OUT / 'summary.json').write_text(json.dumps(record, indent=2) + '\n')


env = os.environ.copy()
for key in list(env):
    if key.startswith('LD_') or key in ('http_proxy','HTTP_PROXY','https_proxy','HTTPS_PROXY','all_proxy','ALL_PROXY'):
        env.pop(key, None)


def run_owned(name, command, directory, loader=False, timeout=240):
    directory.mkdir(exist_ok=False)
    result = {'command': command, 'stdout': str((directory / 'stdout.log').relative_to(ROOT)),
              'stderr': str((directory / 'stderr.log').relative_to(ROOT))}
    record['checks'][name] = result
    start = time.monotonic()
    sample = temperature()
    assert sample < 89, sample
    child_env = dict(env)
    if loader:
        child_env['LD_DEBUG'] = 'libs'
    with (directory / 'stdout.log').open('x') as stdout, (directory / 'stderr.log').open('x') as stderr:
        child = subprocess.Popen(command, cwd=ROOT, env=child_env, stdout=stdout, stderr=stderr,
                                 start_new_session=True)
        result['pid'] = child.pid
        save()
        high = 0
        while child.poll() is None:
            value = temperature()
            point = {'time': time.time(), 'check': name, 'cpu_c': value}
            record['temperatures'].append(point)
            with (OUT / 'temperatures.jsonl').open('a') as thermal:
                thermal.write(json.dumps(point) + '\n')
            high = high + 1 if value >= 89 else 0
            if high >= 2 or time.monotonic() - start >= timeout:
                result['thermal_abort'] = high >= 2
                result['wall_timeout'] = time.monotonic() - start >= timeout
                result['stopped_groups'] = stop_owned(child)
                break
            try:
                child.wait(timeout=30)
            except subprocess.TimeoutExpired:
                pass
        result['exit_code'] = child.wait()
    result['elapsed_seconds'] = round(time.monotonic() - start, 3)
    if loader:
        loaded = [line.split('calling init:', 1)[1].strip()
                  for line in (directory / 'stderr.log').read_text(errors='replace').splitlines()
                  if 'calling init:' in line and 'libduckdb.so' in line]
        actual = sorted({str(Path(path).resolve()) for path in loaded})
        result['loaded_duckdb_libraries'] = actual
        assert actual == [str(LIBRARY.resolve())], (name, actual)
    save()
    print(name, result['exit_code'], result['elapsed_seconds'], flush=True)
    return result


def analyze(directory):
    lines = (directory / 'stdout.log').read_text().splitlines()
    rows = [json.loads(line) for line in lines if line.startswith('{')]
    completed = [row for row in rows if row['event'] == 'complete']
    assert completed == [{'event': 'complete', 'fixed_executions': 186}], completed
    executions = [row for row in rows if row['event'] == 'execution']
    assert len(executions) == 186
    assert all(row['verified'] and math.isfinite(row['milliseconds']) and row['milliseconds'] > 0
               for row in executions)
    profile_exec = [row for row in executions if row['phase'] == 'profile']
    assert [(r['block'],r['variant']) for r in profile_exec] == [(b,v) for b in range(2) for v in range(3)]
    warm = [row for row in executions if row['phase'] == 'warmup']
    assert [(r['cohort'],r['block'],r['variant']) for r in warm] == [(c,b,v) for c in range(2) for b in range(2) for v in range(3)]
    timing = [row for row in executions if row['phase'] == 'timed']
    pairs = {1:(0,1),2:(0,2),3:(1,2)}
    expected = [(cohort,pair,block,slot,v) for cohort in range(2) for pair,(a,b) in pairs.items()
                for block in range(7) for slot,v in enumerate((a,b,b,a))]
    assert [(r['cohort'],r['pair'],r['block'],r['slot'],r['variant']) for r in timing] == expected
    result = {'pairs': {}, 'profiles': [r for r in rows if r['event'] == 'profile']}
    costs = {str(v): json.loads((directory / ('costs_' + str(v) + '.json')).read_text()) for v in range(3)}
    result['model_costs'] = costs
    for variant in range(3):
        for repeat in range(2):
            nodes = [r for r in result['profiles'] if r['variant'] == variant and r['repeat'] == repeat]
            assert nodes, (variant, repeat)
            key_count = sum(r['operator'] == 'TOP_KEY_FILTER' for r in nodes)
            expected_keys = variant if variant < 2 else costs['2']['top_key_count']
            assert key_count == expected_keys, (variant, repeat, key_count)
            assert any(r['operator'] == 'TABLE_SCAN' and r['rows_scanned'] > 0 for r in nodes)
    for pair,(a,b) in pairs.items():
        samples = {v:[r['milliseconds'] for r in timing if r['pair'] == pair and r['variant'] == v] for v in (a,b)}
        medians = {v:statistics.median(samples[v]) for v in (a,b)}
        mad = {v:statistics.median(abs(x-medians[v]) for x in samples[v]) for v in (a,b)}
        gaps = {v:abs(statistics.median(r['milliseconds'] for r in timing if r['pair']==pair and r['variant']==v and r['cohort']==0)-statistics.median(r['milliseconds'] for r in timing if r['pair']==pair and r['variant']==v and r['cohort']==1)) for v in (a,b)}
        noise = max(*mad.values(), *gaps.values())
        gate = max(0.1 * medians[a], 2.0, 3 * noise)
        delta = medians[b] - medians[a]
        decision = 'first_faster' if delta > gate else 'second_faster' if -delta > gate else 'indistinguishable'
        result['pairs'][str(pair)] = {'variants':[a,b], 'samples':{str(v):len(samples[v]) for v in (a,b)},
            'medians_ms':medians, 'MAD_ms':mad, 'cohort_gap_ms':gaps, 'noise_ms':noise,
            'gate_ms':gate, 'second_minus_first_ms':delta, 'decision':decision}
    (directory / 'analysis.json').write_text(json.dumps(result, indent=2) + '\n')
    return result


error = None
try:
    save()
    record['sources'] = source_fingerprints(ROOT)
    record['runtimes'] = runtimes()
    for module, expected in protocol['identity_provider_sha256'].items():
        assert record['sources'][module] == expected == digest(ROOT / module), module
    record['inputs'] = {path:digest(Path(path)) for path in inputs}
    for path, actual in record['inputs'].items():
        try:
            relative = str(Path(path).relative_to(ROOT))
        except ValueError:
            continue
        if relative in record['sources']:
            assert record['sources'][relative] == actual, relative
    shutil.copyfile(PROTOCOL, OUT / 'protocol_frozen.json')
    record['status'] = 'compiling_frozen_probe'
    save()
    command = [str(COMPILER), '-std=c++17', '-O0', '-g0', '-MMD', '-MF', str(OUT / 'probe.d'),
               '-Isrc/include', str(CPP), '-Lbuild/reldebug/src', '-lduckdb',
               '-Wl,-rpath,'+str((ROOT / 'build/reldebug/src').resolve()), '-o', str(PROBE)]
    compiled = run_owned('compile', command, OUT / 'compile')
    assert compiled['exit_code'] == 0 and not compiled.get('thermal_abort'), compiled
    assert dependencies(OUT / 'probe.d') == prior_dependencies
    record['compiled_probe_sha256'] = digest(PROBE)
    record['status'] = 'negative_control_running'
    save()
    directory = OUT / 'wrong_root'
    negative = run_owned('wrong_root', [str(PROBE),'ascending','1','4','60000',str(directory),'wrong_root'], directory, True)
    message = (directory / 'stderr.log').read_text(errors='replace')
    assert negative['exit_code'] == 1 and 'fixed execution root identity mismatch' in message
    assert '"event":"complete"' not in (directory / 'stdout.log').read_text()
    negative['validated_expected_failure'] = True
    record['status'] = 'measurements_running'
    save()
    for case in protocol['cases']:
        name = case['label']
        directory = OUT / name
        result = run_owned(name, [str(PROBE),case['distribution'],str(case['threads']),str(case['limit']),
                                 str(case['groups']),str(directory)], directory, True)
        assert result['exit_code'] == 0 and not result.get('thermal_abort') and not result.get('wall_timeout'), name
        analysis = analyze(directory)
        result['validated'] = True
        result['pairs'] = analysis['pairs']
        save()
        print(name, {k:v['decision'] for k,v in analysis['pairs'].items()}, flush=True)
    record['status'] = 'collecting_final_identities'
    save()
except Exception as exception:
    error = repr(exception)
    record['error'] = error
finally:
    record['sources_unchanged'] = source_fingerprints(ROOT) == record.get('sources')
    record['runtimes_unchanged'] = runtimes() == record.get('runtimes')
    record['inputs_unchanged'] = all(Path(path).is_file() and digest(Path(path)) == expected
                                     for path,expected in record.get('inputs', {}).items())
    record['probe_unchanged'] = PROBE.is_file() and digest(PROBE) == record.get('compiled_probe_sha256')
    record['driver_unchanged'] = digest(Path(__file__)) == record['driver_sha256']
    record['affinity_unchanged'] = sorted(os.sched_getaffinity(0)) == record['affinity']
    record['all_planned_checks_completed'] = (len(record['checks']) == 12 and
        record['checks'].get('wrong_root', {}).get('validated_expected_failure') and
        all(record['checks'].get(case['label'], {}).get('validated') for case in protocol['cases']))
    flags = ('sources_unchanged','runtimes_unchanged','inputs_unchanged','probe_unchanged',
             'driver_unchanged','affinity_unchanged','all_planned_checks_completed')
    record['status'] = 'passed' if error is None and all(record[key] for key in flags) else 'failed'
    save()
print(record['status'], flush=True)
raise SystemExit(0 if record['status'] == 'passed' else 1)
