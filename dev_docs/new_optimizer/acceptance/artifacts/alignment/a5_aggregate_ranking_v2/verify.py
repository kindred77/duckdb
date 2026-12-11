"""Verify archived fixed-plan samples and recompute the frozen ranking rule."""

import hashlib
import itertools
import json
import math
from pathlib import Path
import statistics

ROOT = Path(__file__).resolve().parent


def read(name):
    return json.loads((ROOT / name).read_text())


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def verify():
    protocol = read('frozen_protocol.json')
    complete = read('measure/complete.json')
    analysis = read('analysis.json')
    assert complete['identity_stable']
    assert complete['protocol_sha256'] == digest(ROOT / 'frozen_protocol.json')
    assert analysis['protocol_sha256'] == complete['protocol_sha256']
    cases = {
        f'{family}_{size}'
        for family in ['avg', 'distinct']
        for size in ['main_narrow', 'holdout_narrow', 'main_wide', 'holdout_wide']
    }
    assert set(complete['results']) == cases == set(analysis['cases'])
    assert all(value == 0 for value in complete['results'].values())
    assert read('measure/results.json') == complete['results']
    for path, expected in read('evidence_sha256.json').items():
        assert digest(ROOT / path) == expected, path
    external = []
    scratch = '.superpowers/sdd/gporca_alignment_a5_a6_plan/aggregate_ranking_v2/'
    for path, expected in protocol['inputs_sha256'].items():
        relative = path.removeprefix(scratch)
        archived = ROOT / relative
        if relative.endswith('.py'):
            archived = ROOT / 'frozen_drivers' / (relative + '.txt')
        if archived.is_file():
            assert digest(archived) == expected, path
        else:
            external.append(path)
    assert external == [scratch + 'probe', 'build/reldebug/src/libduckdb.so']
    preflight = read('preflight/complete.json')
    for case in cases:
        assert preflight[case] == 0
        records = [
            json.loads(line)
            for line in (ROOT / 'measure' / case / 'tests.log').read_text().splitlines()
            if line.startswith('{"kind":')
        ]
        final = [entry for entry in records if entry['kind'] == 'complete']
        assert len(final) == 1 and final[0]['verified']
        assert final[0]['executions'] == final[0]['collector_calls'] == 130
        samples = [entry for entry in records if entry['kind'] == 'timing']
        assert len(samples) == 112
        expected_keys = list(itertools.product(range(2), [1, 2], range(7)))
        for cohort, pair, block in expected_keys:
            block_samples = [
                entry for entry in samples if (entry['cohort'], entry['pair'], entry['block']) == (cohort, pair, block)
            ]
            assert [entry['variant'] for entry in block_samples] == [0, pair, pair, 0]
        assert all(entry['verified'] and math.isfinite(entry['ms']) and entry['ms'] > 0 for entry in samples)
        variants = {str(entry['index']): entry for entry in records if entry['kind'] == 'variant'}
        assert variants == analysis['cases'][case]['variants']
        assert set(variants) == {'0', '1', '2'}
        modes = [entry for entry in records if entry['kind'] == 'cte_mode']
        assert modes == analysis['cases'][case]['cte_modes']
        for pair in [1, 2]:
            calculated = {}
            for variant in [0, pair]:
                values = [entry['ms'] for entry in samples if entry['pair'] == pair and entry['variant'] == variant]
                median = statistics.median(values)
                mad = statistics.median(abs(value - median) for value in values)
                cohorts = [
                    statistics.median(
                        entry['ms']
                        for entry in samples
                        if entry['pair'] == pair and entry['variant'] == variant and entry['cohort'] == cohort
                    )
                    for cohort in range(2)
                ]
                calculated[str(variant)] = {
                    'median_ms': median,
                    'mad_ms': mad,
                    'cohort_medians_ms': cohorts,
                    'noise_ms': max(mad, abs(cohorts[0] - cohorts[1])),
                }
            actual = analysis['cases'][case]['pairs'][str(pair)]
            assert calculated == actual['statistics']
            base = calculated['0']['median_ms']
            other = calculated[str(pair)]['median_ms']
            gate = max(0.1 * base, 2, 3 * max(entry['noise_ms'] for entry in calculated.values()))
            faster = (
                ('original' if base < other else ('shared' if pair == 1 else 'public'))
                if abs(base - other) > gate
                else 'unresolved'
            )
            assert actual['gate_ms'] == gate and actual['faster'] == faster
            assert actual['difference_ms'] == other - base
            assert actual['other_over_original'] == other / base
            assert actual['model_misrank'] == (
                pair == 1 and faster == 'shared' and variants['0']['cost'] < variants['1']['cost']
            )
        run = read(f'measure/{case}/tests_result.json')
        assert run['returncode'] == 0 and not run['thermal_abort'] and not run.get('foreign_busy')
        assert run['before_cpu_c'] < 89
    for negative, message in [('root', 'Fixed root rebound'), ('values', 'Independent tuple oracle mismatch')]:
        assert preflight['negative_' + negative] == {'expected_failure': True, 'returncode': 1}
        assert message in (ROOT / 'preflight' / ('negative_' + negative) / 'tests.log').read_text()
    print('PASS: eight cases, 1040 fixed executions, 896 timed samples; all 16 pair rankings recomputed.')
    print('Binary/library excluded from archive; their measured hashes remain in frozen_protocol.json.')


if __name__ == '__main__':
    verify()
