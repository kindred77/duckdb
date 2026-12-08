import hashlib
import json
from pathlib import Path
import shutil

work = Path('build/cbo-progress/top_key_capture_v1')
source = Path('test/optimizer/cbo_top_key_filter.cpp')
out = Path('dev_docs/new_optimizer/acceptance/artifacts/p0/top_key_execution_cancel_v1')
flags = ('sources_unchanged', 'runtimes_unchanged', 'driver_unchanged',
         'affinity_unchanged', 'all_planned_checks_completed')


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


reports = {}
for name in ('top_key_cancel_focus2', 'top_key_cancel_strict_focus'):
    s = json.loads((work / name / 'summary.json').read_text())
    assert s['status'] == 'passed' and all(s[k] for k in flags), name
    assert all(v['exit_code'] == 0 for v in s['checks'].values()), name
    assert sha(work / (name + '.py')) == s['driver_sha256'], name
    reports[name] = s
full, strict = reports.values()
assert '430 passed' in full['checks']['workers']['summaries'][0]
assert 'ran tests: 1 passed,' in strict['checks']['workers']['summaries'][0]
assert sha(source) == strict['sources'][str(source)]
before = work / 'top_key_cancel_full_green__cbo_top_key_filter.cpp'
assert sha(before) == full['sources'][str(source)]
a = '\t\t\t\t\t\t\tREQUIRE(result->GetErrorType() == ExceptionType::INTERRUPT);\n'
b = a + '\t\t\t\t\t\t\tREQUIRE(result->GetError().find(InterruptException::INTERRUPT_MESSAGE) != string::npos);\n'
assert before.read_text().count(a) == 1
assert before.read_text().replace(a, b) == source.read_text()
assert strict['prior_unchanged_product_controls']['source_changes'] == [str(source)]
syntax = json.loads((work / 'top_key_cancel_no_threads_syntax2/green_build_result.json').read_text())
assert syntax['returncode'] == 0 and not syntax['thermal_abort']
assert not out.exists()
out.mkdir(parents=True)


def copy(path, name):
    target = out / name
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(path, target)


for name, report in reports.items():
    copy(work / name / 'summary.json', name + '/summary.json')
    copy(work / (name + '.py'), name + '/driver.py')
    for check in report['checks']:
        copy(work / name / (check + '.log'), name + '/' + check + '.log')
for name in ('top_key_cancel_build2', 'top_key_cancel_strict_build', 'top_key_cancel_no_threads_syntax2'):
    for filename in ('green_build.log', 'green_build_result.json', 'green_build_temperatures.jsonl'):
        copy(work / name / filename, name + '/' + filename)
copy(work / 'cancel_no_threads_syntax.py', 'no_threads_syntax_driver.py')
copy(before, 'full_gate_test_source.cpp')
copy(Path(__file__), 'seal.py')
record = {
    'status': 'actual_partial_execution_interrupt_and_same_fixed_root_recovery_passed',
    'scope': 'Actual native and certified generated TopKey fixed physical graphs interrupt after synchronized observation of a real updated lower boundary, then recover twice on the same root against an independent complete oracle. This is execution cancellation, not merely optional search-budget exhaustion.',
    'matrix': {'root_origins': ['native', 'certified_complete_root'], 'scheduler_threads': [1, 2],
               'fixtures': 4, 'fixed_budgets_per_fixture': [0, 1000000], 'required_actual_interruptions': 8,
               'successful_same_root_recovery_executions': 16, 'maximum_attempts_per_interruption': 3,
               'fixture_rows': 1000000, 'groups': 10000, 'key_permutation': '(i*37)%10000',
               'aggregates': ['count(*)', 'sum(v)']},
    'invariants': ['Each executing graph starts with poisoned own upper/lower boundaries',
                   'Lock-protected initialized/value witness proves the native lower producer updated its boundary',
                   'Require both INTERRUPT type and native explicit interrupt message; deadline expiry cannot qualify',
                   'Result collector asserts the exact selected physical root for cancellation and recovery',
                   'Interrupter joins and collector is restored on normal and exceptional execution paths',
                   'Other graph producer flags and values remain unchanged after every cancellation attempt',
                   'Source Memo/search owners are gone before execution; zero/full graphs and old boundaries remain isolated',
                   'Original ordered oracle, recipe/physical receiver identity and repeated reset assertions remain active'],
    'verification': {name: {key: report[key] for key in ('checks', 'build', 'affinity') + flags}
                     for name, report in reports.items()},
    'verification_epoch_note': 'Full 430-case CBO/native gate preceded one additional assertion on the explicit interrupt message. Current focused case reruns all four fixtures and inherits full controls only after verifying unchanged product source/runtime hashes. Exact one-line source delta is checked by seal.py.',
    'no_threads_syntax': syntax,
    'portability_scope': 'Concurrent case is excluded under DUCKDB_NO_THREADS; the full test translation unit passes C++17 syntax-only compilation with that define. This is not a complete no-threads/platform build or runtime gate.',
    'operator_stop': 'Initial driver PID 3229581 was explicitly terminated with exit 143 while collecting initial identities, before any test child, to add the no-threads guard. No failed product gate or successful verification is inferred from that stopped run.',
    'review': 'Independent read-only review found no blocking concurrency, exception-join, collector restoration or validation issue. Bounded scheduling retries remain explicit; no actual worker overlap is claimed.',
    'baseline_commit': '5731c270223',
    'source_sha256': {str(source): sha(source)},
    'remaining': ['Native work-reduction and pruning-aware ranking measurements/calibration',
                  'Further parameter/Catalog/entrypoint, error/resource, platform and full native-family coverage',
                  'Full default/slow/config/vector and dependency/release gates at final product epoch',
                  'All P0-P4 and workpackages 1-10 remain open; default CBO switch excluded'],
}
record['materials'] = {str(p.relative_to(out)): sha(p) for p in sorted(out.rglob('*')) if p.is_file()}
(out / 'result.json').write_text(json.dumps(record, indent=2) + '\n')
for name, expected in record['materials'].items():
    assert sha(out / name) == expected, name
print('Sealed', len(record['materials']), 'materials; eight execution interruptions and sixteen same-root recoveries.')
