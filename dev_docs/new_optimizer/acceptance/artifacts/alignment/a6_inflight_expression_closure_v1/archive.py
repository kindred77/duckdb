from pathlib import Path
import gzip
import hashlib
import json
import re
import shutil

w = Path(__file__).resolve().parent
out = Path('dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_inflight_expression_closure_v1')
a = json.loads((w / 'identity_before_final.json').read_text())
b = json.loads((w / 'identity_after_final.json').read_text())
for key in ['sources', 'runtime', 'references', 'original_preserved']:
    assert a[key] == b[key], key
assert b['original_preserved'] == 290
selection = json.loads((w / 'full_batches/selection.json').read_text())
suite = json.loads((w / 'full_batches/results.json').read_text())
assert suite['complete'] and selection['total'] == 809
assert len({n for c in selection['chunks'] for n in c['names']}) == 809
comparison = json.loads((w / 'q16/comparison.json').read_text())
checks = {k: v for k, v in comparison.items() if isinstance(v, bool)}
assert len(checks) == 9 and all(checks.values())
for name in ['green_build/build_result.json', 'green_tests/tests_result.json',
             'q16/compile/tests_result.json', 'q16/closure/tests_result.json',
             'q16/run_budget/tests_result.json', 'q16/run_pruned_budget/tests_result.json']:
    result = json.loads((w / name).read_text())
    assert result['returncode'] == 0 and not result['thermal_abort'], name
out.mkdir(exist_ok=True)


def copy(source, destination):
    destination.parent.mkdir(parents=True, exist_ok=True)
    if source.suffix in ['.log', '.jsonl', '.txt', '.tsv', '.sql', '.cpp', '.patch']:
        destination.with_name(destination.name + '.gz').write_bytes(gzip.compress(source.read_bytes(), mtime=0))
    else:
        shutil.copyfile(source, destination)


for name in ['red_build', 'red_tests', 'green_build', 'green_tests', 'distinct', 'avg',
             'q16/compile', 'q16/closure', 'q16/run_budget', 'q16/run_pruned_budget']:
    for p in (w / name).iterdir():
        if p.suffix in ['.log', '.jsonl', '.json']:
            copy(p, out / name / p.name)
identities = ['identity_before_final.json', 'identity_after_final.json']
if (w / 'integration.json').exists():
    identities.append('identity_after_integration.json')
    for name in ['integration.json', 'integration_dry_run.log']:
        copy(w / name, out / name)
    identities.append('identity_before_integration_tests.json')
    for directory in ['build', 'target_tests', 'q16/compile', 'q16/closure', 'q16/run_budget',
                      'q16/run_pruned_budget']:
        for source in (w / 'integration' / directory).iterdir():
            if source.suffix in ['.log', '.jsonl', '.json']:
                copy(source, out / 'integration' / directory / source.name)
    for name in ['merge.log', 'common_platform.patch', 'changed_paths.txt', 'expected_remote.txt', 'run_diagnostics.py',
                 'q16/comparison.json', 'q16/build_command.json']:
        copy(w / 'integration' / name, out / 'integration' / name)
    copy(w / 'integration_report.py', out / 'integration_report.py')
    if (w / 'identity_after_storage_only.json').exists():
        identities.append('identity_after_storage_only.json')
        for name in ['storage_only_dry_run.log', 'storage_only_merge.log', 'storage_only_paths.txt', 'storage_only_head.txt']:
            copy(w / 'integration' / name, out / 'integration' / name)
        copy(w / 'storage_only_report.py', out / 'storage_only_report.py')
for name in identities:
    (out / (name + '.gz')).write_bytes(gzip.compress((w / name).read_bytes(), mtime=0))
for name in ['archive.py', 'identity.py', 'lifetime_references.json', 'prepare_full.py', 'build.py',
             'run.py', 'run_final.py', 'run_remaining.py', 'run_diagnostics.py', 'run_original.py', 'distinct_command.json',
             'avg_command.json', 'format_check.log', 'files', 'cbo_test_list.txt', 'implementation.patch']:
    copy(w / name, out / name)
copy(w.parent / 'distinct_cbo_config.json', out / 'distinct_cbo_config.json')
for name in ['optimizer.cpp', 'probe.cpp', 'setup.sql', 'query.sql', 'build.py', 'run.py',
             'build_command.json', 'compare2.py', 'comparison.json', 'diagnostic_baseline.log.gz']:
    copy(w / 'q16' / name, out / 'q16' / name)
copy(w / 'q16/diagnostic_closure/tests.log.gz', out / 'q16/diagnostic_closure/tests.log.gz')
failed = []
for entry in selection['chunks']:
    p = Path(entry['file'])
    assert hashlib.sha256(p.read_bytes()).hexdigest() == entry['sha256']
    copy(p, out / 'full_batches' / p.name)
    copy(w / 'full_batches' / f"chunk{entry['index']:02d}_selected.tsv",
         out / 'full_batches' / f"chunk{entry['index']:02d}_selected.tsv")
    batch = w / 'full_batches' / f"chunk{entry['index']:02d}"
    for p in batch.iterdir():
        if p.suffix in ['.log', '.jsonl', '.json']:
            copy(p, out / 'full_batches' / batch.name / p.name)
    text = re.sub(r'\x1b\[[0-9;]*m', '', (batch / 'tests.log').read_text())
    failed += re.findall(r'^error: FAIL (.*)$', text, re.M)
for name in ['selection.json', 'results.json', 'run.py', 'guarded_batch.py']:
    copy(w / 'full_batches' / name, out / 'full_batches' / name)
counts = {key: sum(r[key] for r in suite['results']) for key in ['passed', 'failed', 'skipped']}
assert counts == {'passed': 808, 'failed': 1, 'skipped': 0}, counts
assert failed == ['cpp:duckdb_tests:Q16 product search completes within its original work budget and replays its fixed root'], failed
result = {
    'status': 'Initial Expression exploration closes after revision changes when its input and application proofs are current. Full priorities 1–6 remain open.',
    'base': a['head'], 'source_count': len(b['sources']), 'runtime_count': len(b['runtime']),
    'reference_count': len(b['references']), 'original_preserved': b['original_preserved'],
    'red': 'A local queued transformation ran successfully on current inputs, but the old expression task handed off and caused two child Group jobs.',
    'full_suite': counts, 'full_failed_cases': failed, 'exact_unique_cases': 809,
    'printed_graph_checks': checks, 'cost_dag_differences': comparison['cost_dag_differences'],
    'diagnostic_work': comparison['work'],
    'limits': 'A drained task without current rule proofs remains eligible for Group late handling; global, capped and unproven statistics paths retain revalidation.'
}
for name in ['green_tests', 'distinct', 'avg']:
    lines = re.findall(r'ran tests:.*', (w / name / 'tests.log').read_text())
    assert lines
    result[name] = lines[-1]
assert result['green_tests'].startswith('ran tests: 68 passed, 0 skipped ')
assert result['distinct'].startswith('ran tests: 22 passed, 1 failed, 0 skipped ')
assert result['avg'].startswith('ran tests: 0 passed, 1 failed, 0 skipped ')
for mode in ['budget', 'pruned_budget']:
    lines = re.findall(r'^TRACE .*$', (w / 'q16' / ('run_' + mode) / 'tests.log').read_text(), re.M)
    assert len(lines) == 1 and lines[0].endswith(' work=300000 outcome=2'), lines
    result[mode] = lines[0]
for label in ['before', 'after']:
    data = (gzip.decompress((w / 'q16/diagnostic_baseline.log.gz').read_bytes()).decode()
            if label == 'before' else (w / 'q16/closure/tests.log').read_text())
    result['mandatory_' + label] = int(re.findall(r'^MANDATORY value=(\d+)$', data, re.M)[0])
(out / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
manifest = {str(p.relative_to(out)): hashlib.sha256(p.read_bytes()).hexdigest()
            for p in out.rglob('*') if p.is_file() and p.name != 'manifest.json'}
(out / 'manifest.json').write_text(json.dumps(manifest, sort_keys=True, indent=2) + '\n')
for name, digest in manifest.items():
    assert hashlib.sha256((out / name).read_bytes()).hexdigest() == digest
print(json.dumps(result, indent=2))
print('verified_manifest', len(manifest))
