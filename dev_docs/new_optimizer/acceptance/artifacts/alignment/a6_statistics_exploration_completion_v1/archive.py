from pathlib import Path
import gzip, hashlib, json, re, shutil
w = Path(__file__).resolve().parent
out = Path('dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_statistics_exploration_completion_v1')
out.mkdir(exist_ok=True)
def copy(p, d):
 d.parent.mkdir(parents=True, exist_ok=True)
 if p.suffix in ['.log', '.jsonl', '.txt', '.tsv', '.cpp', '.sql', '.patch']:
  d.with_name(d.name + '.gz').write_bytes(gzip.compress(p.read_bytes(), mtime=0))
 else:
  shutil.copyfile(p, d)
for name in ['red_build', 'red_tests', 'green_build', 'green_build2', 'green_tests', 'definition_red_build', 'definition_red_tests', 'definition_green_build', 'definition_green_tests', 'local', 'distinct', 'avg', 'q16/compile', 'q16/closure', 'q16/run_budget', 'q16/run_pruned_budget']:
 for p in (w / name).iterdir():
  if p.suffix in ['.log', '.jsonl', '.json', '.txt']: copy(p, out / name / p.name)
for name in ['identity_before_final.json', 'identity_after_final.json']:
 (out / (name + '.gz')).write_bytes(gzip.compress((w / name).read_bytes(), mtime=0))
for name in ['archive.py', 'run_remaining.py', 'prepare_full.py', 'initial_red_case.cpp', 'initial_red_baseline.json', 'sample_failure_triage.json', 'statistics_provider.hpp.definition_red.gz', 'statistics_provider.cpp.definition_red.gz', 'cbo_rules.cpp.definition_red.gz', 'identity.py', 'lifetime_references.json', 'format_check.log', 'format_files.txt', 'implementation.patch', 'cbo_test_list.txt', 'build.py', 'run.py', 'run_original.py', 'distinct_command.json', 'avg_command.json']:
 copy(w / name, out / name)
copy(w.parent / 'distinct_cbo_config.json', out / 'distinct_cbo_config.json')
for name in ['optimizer.cpp', 'probe.cpp', 'setup.sql', 'query.sql', 'build.py', 'run.py', 'build_command.json', 'compare2.py', 'comparison.json', 'diagnostic_baseline.log.gz']:
 copy(w / 'q16' / name, out / 'q16' / name)
copy(w / 'q16/diagnostic_closure/tests.log.gz', out / 'q16/diagnostic_closure/tests.log.gz')
sel = json.loads((w / 'full_batches/selection.json').read_text())
suite = json.loads((w / 'full_batches/results.json').read_text())
assert suite['complete'] and sel['total'] == 791
assert len({n for c in sel['chunks'] for n in c['names']}) == 791
for c in sel['chunks']:
 p = Path(c['file']); assert hashlib.sha256(p.read_bytes()).hexdigest() == c['sha256']
 copy(p, out / 'full_batches' / p.name)
 copy(w / 'full_batches' / f"chunk{c['index']:02d}_selected.tsv", out / 'full_batches' / f"chunk{c['index']:02d}_selected.tsv")
 for p in (w / 'full_batches' / f"chunk{c['index']:02d}").iterdir():
  if p.suffix in ['.log', '.jsonl', '.json']: copy(p, out / 'full_batches' / f"chunk{c['index']:02d}" / p.name)
for name in ['run.py', 'guarded_batch.py', 'results.json']: copy(w / 'full_batches' / name, out / 'full_batches' / name)
(out / 'full_batches/selection.json.gz').write_bytes(gzip.compress((w / 'full_batches/selection.json').read_bytes(), mtime=0))
a = json.loads((w / 'identity_before_final.json').read_text()); b = json.loads((w / 'identity_after_final.json').read_text())
assert all(a[k] == b[k] for k in ['sources', 'runtime', 'references'])
assert b['original_preserved'] == 290
comp = json.loads((w / 'q16/comparison.json').read_text())
checks = ['logical_groups', 'logical_expressions', 'local_cost_records', 'cost_dag', 'trigger_totals', 'root_plans', 'selected', 'space', 'referenced_binding_bijection']
assert all(comp[k] for k in checks)
counts = {k: sum(r[k] for r in suite['results']) for k in ['passed', 'failed', 'skipped']}
assert sum(counts.values()) == 791
assert all(not r['status']['thermal_abort'] for r in suite['results'])
r = {'scope': 'Memo exploration completion owns auxiliary statistics dependencies; current query scope and CTE definition ownership checked. Full priorities1–6 remain open.', 'base_head': a['head'], 'source_count': len(b['sources']), 'runtime_count': len(b['runtime']), 'reference_count': len(b['references']), 'original_work_preserved': 290, 'red': 'Original:8-filter closure after unrelated insertion returnedUNEXPLORED and88CONTEXT vs8; stalequery scheduling didnotthrow (3assertions). Definition prototype:stable consumer and old producer versions after definition rollback/replacement; oldEXPLORED, calls1vs2, producer{A}vs{A,B}, values{7}vs{7,9} (4assertions); two base controls pass.', 'printed_graph_checks': {k:comp[k] for k in checks}, 'cost_dag_differences': comp['cost_dag_differences'], 'full_suite': counts, 'exact_unique_cases':791, 'thermal_batches':8, 'limits':'Stats rules use application/certificate provenance for local completion; explicit global dependency, dynamic Promise, extra reads and local rule/policy/outer quotas remain conservative. FullTask1/2, full1–6, independent submitted-tree and calibration remain open. Original Q16/DISTINCT/AVG gates and historical SAMPLE/TopKey issues remain. Numeric Memo version reuse after rollback is a later unproven audit candidate, not a claimed fix.'}
for n in ['red_tests', 'green_tests', 'definition_red_tests', 'definition_green_tests', 'local', 'distinct', 'avg']:
 lines = re.findall(r'ran tests:.*', (w / n / 'tests.log').read_text()); assert lines; r[n] = lines[-1]
for n in ['green_build2/build_result.json', 'definition_green_build/build_result.json', 'definition_green_tests/tests_result.json', 'local/tests_result.json', 'q16/compile/tests_result.json', 'q16/closure/tests_result.json']:
 v=json.loads((w/n).read_text()); assert v['returncode']==0 and not v['thermal_abort']
for mode in ['budget', 'pruned_budget']:
 trace=re.findall(r'^TRACE .*$',(w/'q16'/('run_'+mode)/'tests.log').read_text(),re.M); assert len(trace)==1; r[mode]=trace[0]
r['fixture_and_compile_corrections']='Initial green_build failed on const optional_ptr budget counter access, fixed with mutable external budget handle. Initial green_tests failed only test merge direction (left representative retained); swapped test arguments, no production weakening. Actual owner RED observed afterwards before owner fix.'
r['diagnostic_work']=comp['work']
r['mandatory_before_after']=[re.findall(r'^MANDATORY value=(\d+)$',gzip.decompress((w/'q16/diagnostic_baseline.log.gz').read_bytes()).decode(),re.M),re.findall(r'^MANDATORY value=(\d+)$',(w/'q16/closure/tests.log').read_text(),re.M)]
r['full_failed_cases']=[]
for p in (w/'full_batches').glob('chunk??/tests.log'):
 text=re.sub(r'\x1b\[[0-9;]*m','',p.read_text());r['full_failed_cases']+=re.findall(r'^error: FAIL (.*)$',text,re.M)
assert len(r['full_failed_cases'])==counts['failed']
(out/'result.json').write_text(json.dumps(r,indent=2)+'\n')
m={str(p.relative_to(out)):hashlib.sha256(p.read_bytes()).hexdigest() for p in out.rglob('*') if p.is_file() and p.name!='manifest.json'}
(out/'manifest.json').write_text(json.dumps(m,sort_keys=True,indent=2)+'\n')
assert all(hashlib.sha256((out/p).read_bytes()).hexdigest()==h for p,h in m.items())
print(json.dumps(r,indent=2));print('verified_manifest',len(m))
