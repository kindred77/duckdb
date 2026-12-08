import hashlib
import json
import math
from pathlib import Path
import shutil
import statistics

ROOT = Path.cwd()
WORK = ROOT / 'build/cbo-progress/top_key_capture_v1'
RAW = WORK / 'top_key_pruning_measurements_v3'
OUT = ROOT / 'dev_docs/new_optimizer/acceptance/artifacts/p1/top_key_pruning_measurements_v3'
FLAGS = ('sources_unchanged', 'runtimes_unchanged', 'inputs_unchanged', 'probe_unchanged',
         'driver_unchanged', 'affinity_unchanged', 'all_planned_checks_completed')


def sha(path):
    h = hashlib.sha256()
    with path.open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            h.update(block)
    return h.hexdigest()


def canonical_sha(value):
    return hashlib.sha256(json.dumps(value, sort_keys=True, separators=(',', ':')).encode()).hexdigest()


s = json.loads((RAW / 'summary.json').read_text())
assert s['status'] == 'passed' and all(s[k] for k in FLAGS)
assert s['checks']['compile']['exit_code'] == 0
assert s['checks']['wrong_root']['exit_code'] == 1
assert s['checks']['wrong_root']['validated_expected_failure']
p = json.loads((RAW / 'protocol_frozen.json').read_text())
assert sha(WORK / 'top_key_pruning_probe.cpp') == p['probe_source_sha256']
assert sha(WORK / 'measure_top_key_pruning_v3.py') == s['driver_sha256']
assert sha(RAW / 'probe') == s['compiled_probe_sha256']
for module, expected in p['identity_provider_sha256'].items():
    assert s['sources'][module] == expected == s['inputs'][str(ROOT / module)] == sha(ROOT / module)

prior_path = ROOT / 'dev_docs/new_optimizer/acceptance/artifacts/p0/top_key_execution_cancel_v1/top_key_cancel_strict_focus/summary.json'
prior = json.loads(prior_path.read_text())
source_delta = sorted(k for k in set(prior['sources']) | set(s['sources'])
                      if prior['sources'].get(k) != s['sources'].get(k))
assert source_delta == ['AGENTS.md', 'dev_docs/new_optimizer/acceptance/runtime_identity.py',
                        'dev_docs/new_optimizer/acceptance/source_identity.py'], source_delta
assert s['runtimes'] == prior['runtimes']

cases = []
comparison_count = 0
for case in p['cases']:
    name = case['label']
    directory = RAW / name
    check = s['checks'][name]
    assert check['validated'] and check['exit_code'] == 0
    assert check['loaded_duckdb_libraries'] == [str((ROOT / 'build/reldebug/src/libduckdb.so').resolve())]
    rows = [json.loads(line) for line in (directory / 'stdout.log').read_text().splitlines() if line.startswith('{')]
    assert [r for r in rows if r['event'] == 'complete'] == [{'event':'complete','fixed_executions':186}]
    executions = [r for r in rows if r['event'] == 'execution']
    assert len(executions) == 186 and all(r['verified'] for r in executions)
    assert [(r['block'],r['variant']) for r in executions if r['phase']=='profile'] == [(b,v) for b in range(2) for v in range(3)]
    assert [(r['cohort'],r['block'],r['variant']) for r in executions if r['phase']=='warmup'] == [(c,b,v) for c in range(2) for b in range(2) for v in range(3)]
    timing = [r for r in executions if r['phase'] == 'timed']
    pairs = {1:(0,1),2:(0,2),3:(1,2)}
    expected_order = [(c,k,b,i,v) for c in range(2) for k,(a,z) in pairs.items()
                      for b in range(7) for i,v in enumerate((a,z,z,a))]
    assert [(r['cohort'],r['pair'],r['block'],r['slot'],r['variant']) for r in timing] == expected_order
    measured = json.loads((directory / 'analysis.json').read_text())
    comparisons = {}
    for key,(a,b) in pairs.items():
        samples = {v:[r['milliseconds'] for r in timing if r['pair']==key and r['variant']==v] for v in (a,b)}
        assert all(len(x)==28 and all(math.isfinite(t) and t>0 for t in x) for x in samples.values())
        median = {v:statistics.median(samples[v]) for v in (a,b)}
        mad = {v:statistics.median(abs(t-median[v]) for t in samples[v]) for v in (a,b)}
        gaps = {v:abs(statistics.median(r['milliseconds'] for r in timing if r['pair']==key and r['variant']==v and r['cohort']==0)-statistics.median(r['milliseconds'] for r in timing if r['pair']==key and r['variant']==v and r['cohort']==1)) for v in (a,b)}
        noise = max(*mad.values(),*gaps.values())
        gate = max(0.1*median[a],2.0,3*noise)
        delta = median[b]-median[a]
        decision = 'first_faster' if delta>gate else 'second_faster' if -delta>gate else 'indistinguishable'
        actual = measured['pairs'][str(key)]
        assert actual['decision']==decision
        assert math.isclose(actual['gate_ms'],gate,rel_tol=1e-12,abs_tol=1e-12)
        assert math.isclose(actual['second_minus_first_ms'],delta,rel_tol=1e-12,abs_tol=1e-12)
        comparisons[str(key)] = {'variants':[a,b],'median_ms':{str(v):median[v] for v in (a,b)},
                                 'MAD_ms':{str(v):mad[v] for v in (a,b)},
                                 'cohort_gap_ms':{str(v):gaps[v] for v in (a,b)},
                                 'gate_ms':gate,'decision':decision}
        comparison_count += 1
    costs = {str(v):json.loads((directory / ('costs_'+str(v)+'.json')).read_text()) for v in range(3)}
    work = {}
    for variant in range(3):
        profiles = []
        for repeat in range(2):
            nodes = [r for r in rows if r['event']=='profile' and r['variant']==variant and r['repeat']==repeat]
            assert nodes
            expected_keys = variant if variant < 2 else costs['2']['top_key_count']
            assert sum(n['operator']=='TOP_KEY_FILTER' for n in nodes)==expected_keys
            profiles.append({'scan_output_rows':sum(n['rows'] for n in nodes if n['operator']=='TABLE_SCAN'),
                             'scan_rows_scanned':sum(n['rows_scanned'] for n in nodes if n['operator']=='TABLE_SCAN'),
                             'scan_row_groups':sum(n['row_groups_scanned'] for n in nodes if n['operator']=='TABLE_SCAN'),
                             'top_key_nodes':sum(n['operator']=='TOP_KEY_FILTER' for n in nodes),
                             'top_key_output_rows':sum(n['rows'] for n in nodes if n['operator']=='TOP_KEY_FILTER'),
                             'group_by_nodes':[{'operator':n['operator'],'rows':n['rows']} for n in nodes if n['operator'].endswith('GROUP_BY')]})
        work[str(variant)] = profiles
    cases.append({**case,'comparisons':comparisons,'native_work_probes':work,
                  'forced_unpruned_model_cost':costs['0']['total'],
                  'forced_pruned_model_cost':costs['1']['total'],'public_cbo':costs['2']})

assert len(cases)==10 and comparison_count==30
assert not OUT.exists()
OUT.mkdir(parents=True)
copies = {WORK/'top_key_pruning_probe.cpp':'probe.cpp',
          WORK/'measure_top_key_pruning_v3.py':'driver.py',
          RAW/'protocol_frozen.json':'protocol_frozen.json',Path(__file__):'seal.py'}
for source,name in copies.items():
    shutil.copyfile(source,OUT/name)
raw_manifest = {str(path.relative_to(ROOT)):sha(path) for path in sorted(RAW.rglob('*')) if path.is_file()}
result = {
    'status':'frozen_top_key_native_work_and_ranking_calibration_completed',
    'product_changed':False,'full_p1_or_product_performance_gate_closed':False,
    'scope':'Ten predeclared synthetic BIGINT/count/sum cases, three independently fixed native query roots and a bounded actual CostBasedOptimizer entry. Actual native work reductions and per-case direct comparisons are evidence; no global optimality, worker overlap, no-regression or full-family conclusion follows from indistinguishable timing.',
    'counts':{'cases':10,'variants':3,'profiled_executions':60,'warmup_executions':120,
              'timed_executions':1680,'successful_fixed_executions':1860,'direct_comparisons':30,
              'expected_wrong_root_negative_controls':1},
    'cases':cases,
    'faster_feasible_candidate_than_public_auto':[c['label'] for c in cases if any(c['comparisons'][key]['decision']=='first_faster' for key in ('2','3'))],
    'pruned_slower_than_public_auto':[c['label'] for c in cases if c['comparisons']['3']['decision']=='second_faster'],
    'identity':{**{k:s[k] for k in FLAGS},'source_manifest_digest':canonical_sha(s['sources']),
                'source_inputs':len(s['sources']),'declared_extra_inputs_digest':canonical_sha(s['inputs']),
                'compiled_probe_sha256':s['compiled_probe_sha256'],'runtime_carriers':s['runtimes'],
                'provider_sha256':p['identity_provider_sha256'],'protocol_sha256':s['protocol_sha256'],
                'driver_sha256':s['driver_sha256'],'raw_summary_sha256':sha(RAW/'summary.json'),
                'product_source_reference':str(prior_path.relative_to(ROOT)),
                'product_source_reference_sha256':sha(prior_path),
                'source_delta_from_that_reference':source_delta,
                'same_product_runtime_carriers_as_reference':True},
    'raw_run_location':str(RAW.relative_to(ROOT)),
    'raw_materials_retained_outside_git':raw_manifest,
    'invalid_predecessors':{'v1':'Completed all cases but omitted the actual identity collector dependency; diagnostic only, never accepted as a complete tool-input gate.',
                            'v2':'Owned job stopped before merging shared-branch Root AGENTS input update; incomplete final identity closure, not product FAIL; output and interruption assessment retained.'},
    'temperature_max_observed_c':max(r['cpu_c'] for r in s['temperatures']),
    'limitations':['Configured scheduler threads do not prove active worker overlap.',
                   'Profiler operator counters are native work observations; buffer metrics are not total RSS or a memory capacity proof.',
                   'Execute timings exclude planning/startup and full result validation; profiled probes are excluded from timed samples.',
                   'Workspace/runtime provenance includes independent existing catalog/API/thread fixes; this is not a clean-checkout release assertion.',
                   'P0-P4, full family/resource/platform/real workload/release/dependency gates remain open; CBO stays disabled by default.'],
}
result['published_materials'] = {name:sha(OUT/name) for name in copies.values()}
(OUT/'result.json').write_text(json.dumps(result,indent=2)+'\n')
for name, expected in result['published_materials'].items():
    assert sha(OUT/name)==expected,name
print('Independently verified 1860 executions / 1680 timings / 30 frozen-gate comparisons.')
print('Public auto slower than a feasible fixed candidate:',result['faster_feasible_candidate_than_public_auto'])
print('Pruned slower than public auto:',result['pruned_slower_than_public_auto'])
