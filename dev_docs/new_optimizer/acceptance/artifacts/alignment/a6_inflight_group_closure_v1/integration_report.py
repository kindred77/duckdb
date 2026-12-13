from pathlib import Path
import json
import re

w = Path(__file__).resolve().parent
i = w / 'integration'
before = json.loads((w / 'identity_after_final.json').read_text())
integrated = json.loads((w / 'identity_before_integration_tests.json').read_text())
after = json.loads((w / 'identity_after_integration.json').read_text())
assert integrated == after
assert before['references'] == after['references']
assert before['original_preserved'] == after['original_preserved'] == 290
assert after['head'] == (i / 'expected_remote.txt').read_text().strip()
incoming = set((i / 'changed_paths.txt').read_bytes().decode().rstrip('\0').split('\0'))
changed = {
    name for name in before['sources'].keys() | after['sources'].keys()
    if before['sources'].get(name) != after['sources'].get(name)
}
assert changed == {p for p in incoming if not p.startswith('dev_docs/')}
own = set((w / 'files').read_text().splitlines())
assert not own & changed
for name in ['build/build_result.json', 'target_tests/tests_result.json', 'q16/compile/tests_result.json',
             'q16/closure/tests_result.json', 'q16/run_budget/tests_result.json', 'q16/run_pruned_budget/tests_result.json']:
    result = json.loads((i / name).read_text())
    assert result['returncode'] == 0 and not result['thermal_abort'], name
checks = json.loads((i / 'q16/comparison.json').read_text())
assert len([v for v in checks.values() if isinstance(v, bool)]) == 9
assert all(v for v in checks.values() if isinstance(v, bool))
assert checks['work'][0] == checks['work'][1]
for mode in ['run_budget', 'run_pruned_budget']:
    def trace(root):
        return re.findall(r'^TRACE .*$', (root / 'q16' / mode / 'tests.log').read_text(), re.M)
    assert trace(w) == trace(i) and len(trace(i)) == 1
target_tests = re.findall(r'ran tests:.*', (i / 'target_tests/tests.log').read_text())
assert target_tests and '68 passed, 0 skipped' in target_tests[-1]
result = {
    'previous_head': before['head'],
    'integrated_head': after['head'],
    'incoming_paths': sorted(incoming),
    'changed_source_paths': sorted(changed),
    'cbo_sources_unchanged': sorted(own),
    'changed_runtime_inputs': [p for p in before['runtime'] if before['runtime'][p] != after['runtime'][p]],
    'source_count': len(after['sources']),
    'runtime_count': len(after['runtime']),
    'preserved_original': after['original_preserved'],
    'target_tests': target_tests[-1],
    'diagnostic_work': checks['work'],
    'printed_graph_checks': {k: v for k, v in checks.items() if isinstance(v, bool)},
    'cost_dag_differences': checks['cost_dag_differences'],
    'coverage': 'Separate Linux integration rebuild, directed CBO tests and all three Q16 modes. Full exact CBO and original DISTINCT/AVG counts are from before the storage synchronization.'
}
(w / 'integration.json').write_text(json.dumps(result, indent=2) + '\n')
print(json.dumps(result, indent=2))
