from pathlib import Path
import gzip
import hashlib
import json
import re
import shutil

w = Path(__file__).resolve().parent
out = Path('dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_cte_fixed_policy_v1')
a = json.loads((w / 'identity_before_final.json').read_text())
b = json.loads((w / 'identity_after_final.json').read_text())
for key in ['sources', 'runtime', 'references', 'original_preserved']:
    assert a[key] == b[key], key
assert b['original_preserved'] == 290
selection = json.loads((w / 'full_batches/selection.json').read_text())
suite = json.loads((w / 'full_batches/results.json').read_text())
assert suite['complete'] and selection['total'] == 795
assert len({n for c in selection['chunks'] for n in c['names']}) == 795
comparison = json.loads((w / 'q16/comparison.json').read_text())
checks = {k: v for k, v in comparison.items() if isinstance(v, bool)}
assert len(checks) == 9 and all(checks.values())
for name in ['source_bound_build/build_result.json', 'source_bound_tests/tests_result.json',
             'q16/compile/tests_result.json', 'q16/closure/tests_result.json']:
    result = json.loads((w / name).read_text())
    assert result['returncode'] == 0 and not result['thermal_abort'], name
out.mkdir(exist_ok=True)


def copy(source, destination):
    destination.parent.mkdir(parents=True, exist_ok=True)
    if source.suffix in ['.log', '.jsonl', '.txt', '.tsv', '.sql', '.cpp', '.patch']:
        destination.with_name(destination.name + '.gz').write_bytes(gzip.compress(source.read_bytes(), mtime=0))
    else:
        shutil.copyfile(source, destination)


for name in ['red_build', 'red_tests', 'green_build', 'final_build', 'final_tests',
             'source_bound_build', 'source_bound_tests', 'diagnostic/compile', 'diagnostic/run',
             'distinct', 'avg', 'q16/compile', 'q16/closure', 'q16/run_budget', 'q16/run_pruned_budget']:
    for p in (w / name).iterdir():
        if p.suffix in ['.log', '.jsonl', '.json']:
            copy(p, out / name / p.name)
for name in ['probe.cpp', 'build.py', 'build_command.json', 'run.py']:
    copy(w / 'diagnostic' / name, out / 'diagnostic' / name)
for name in ['identity_before_final.json', 'identity_after_final.json']:
    (out / (name + '.gz')).write_bytes(gzip.compress((w / name).read_bytes(), mtime=0))
for name in ['archive.py', 'identity.py', 'lifetime_references.json', 'prepare_full.py', 'build.py',
             'run.py', 'run_final.py', 'run_remaining.py', 'run_original.py', 'distinct_command.json',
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
assert len(failed) == counts['failed']
result = {
    'status': 'Fixed materialization option for known-memory CTE requests. Adaptive mode model, measured peak and full priorities 1–6 remain open.',
    'base': a['head'], 'source_count': len(b['sources']), 'runtime_count': len(b['runtime']),
    'reference_count': len(b['references']), 'original_preserved': b['original_preserved'],
    'red': 'The original strict table producer has no executable CTE plan.',
    'diagnostic': 'First coherent policy implementation rejected on UNKNOWN_MEMORY: native scan had discarded the callback maximum. Explicit LIMIT gave bound 3 and modeled required payload 12; forwarding the callback maximum preserves the original SQL regression.',
    'full_suite': counts, 'full_failed_cases': failed, 'exact_unique_cases': 795,
    'printed_graph_checks': checks, 'cost_dag_differences': comparison['cost_dag_differences'],
    'diagnostic_work': comparison['work'],
    'limits': 'Payload bound is a planning input; actual runtime total peak, adaptive mode estimates and repeated execution are open. Frozen mixed worktree does not prove independent submitted tree.'
}
for name in ['source_bound_tests', 'distinct', 'avg']:
    lines = re.findall(r'ran tests:.*', (w / name / 'tests.log').read_text())
    assert lines
    result[name] = lines[-1]
for mode in ['budget', 'pruned_budget']:
    lines = re.findall(r'^TRACE .*$', (w / 'q16' / ('run_' + mode) / 'tests.log').read_text(), re.M)
    assert len(lines) == 1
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
