"""Check archived tests and fixed-root diagnostics without executing DuckDB."""

import hashlib
import json
from pathlib import Path

ROOT = Path(__file__).resolve().parent


def read(path):
    return json.loads((ROOT / path).read_text())


def verify():
    for name, expected in read('evidence_sha256.json').items():
        assert hashlib.sha256((ROOT / name).read_bytes()).hexdigest() == expected, name
    final = read('validation_complete.json')
    assert final['identity_stable'] and final['original_work_preserved']
    assert len(read('source_manifest.json')) == final['source_count'] == 20528
    assert len(read('runtime_manifest.json')) == len(read('runtime_metadata.json')) == final['runtime_count'] == 10
    for name, count in [('final_controls', 12), ('warnings', 1), ('serializer', 1), ('disabled', 1), ('full_cbo', 698)]:
        result = read(name + '/tests_result.json')
        assert result['returncode'] == final['results'][name] == 0 and not result['thermal_abort']
        assert f'ran tests: {count} passed, 0 skipped' in (ROOT / name / 'tests.log').read_text()
    assert read('red_tests_actual/tests_result.json')['returncode'] == 1
    red = (ROOT / 'red_tests_actual/tests.log').read_text()
    assert 'costs[1].extra_cpu_work := 200.0' in red and 'costs[1].fixed_memory_bytes := 0.0' in red
    assert final['results']['distinct'] == final['results']['profitability'] == 1
    assert '22 passed, 1 failed, 0 skipped' in (ROOT / 'original_distinct/tests.log').read_text()
    assert 'distinct_aggregate_rewrite.test:36' in (ROOT / 'original_distinct/tests.log').read_text()
    assert 'avg_rewrite_profitability.test:38' in (ROOT / 'original_profitability/tests.log').read_text()
    observations = read('diagnostic/observations.json')
    assert len(observations) == 4
    preflight = read('diagnostic/preflight/complete.json')
    for name, records in observations.items():
        assert preflight[name] == 0
        variants = {entry['index']: entry for entry in records if entry['kind'] == 'variant'}
        assert set(variants) == {0, 1, 2}
        search = [entry for entry in records if entry['kind'] == 'public_search']
        assert len(search) == 1 and search[0]['outcome'] == 0
        assert search[0]['optional_work'] < 300000 and search[0]['pruned'] == 0
        assert variants[2]['strategy'] == 'original' and search[0]['selected_cost'] == variants[2]['cost']
        if name.endswith('narrow'):
            assert variants[1]['cost'] < variants[0]['cost'] == variants[2]['cost']
        finish = [entry for entry in records if entry['kind'] == 'complete']
        assert len(finish) == 1 and finish[0]['executions'] == finish[0]['collector_calls'] == 6
        assert finish[0]['verified']
    for name in ['root', 'values']:
        assert preflight['negative_' + name] == {'expected_failure': True, 'returncode': 1}
    for folder in ['compile', 'compile2']:
        result = read('diagnostic/' + folder + '/green_build_result.json')
        assert result['returncode'] == 0 and result['sources_unchanged'] and result['library_unchanged']
        assert (
            result['source_manifest_sha256'] == hashlib.sha256((ROOT / 'source_manifest.json').read_bytes()).hexdigest()
        )
    print('PASS: raw hashes, behavior RED, final controls/configs, 698 CBO tests, retained gates and four diagnostics.')
    print('No new timing or total peak-memory acceptance; product candidate-space/stage difference remains open.')


if __name__ == '__main__':
    verify()
