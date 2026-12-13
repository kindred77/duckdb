from pathlib import Path
import gzip,hashlib,json,re,shutil
w=Path(__file__).resolve().parent
out=Path('dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_memo_revision_identity_v1');out.mkdir(exist_ok=True)
def copy(p,d):
 d.parent.mkdir(parents=True,exist_ok=True)
 if p.suffix in ['.log','.jsonl','.txt','.tsv','.cpp','.sql','.patch']:
  d.with_name(d.name+'.gz').write_bytes(gzip.compress(p.read_bytes(),mtime=0))
 else:shutil.copyfile(p,d)
for name in ['red_build','red_build2','red_build3','red_tests','red_tests2','red_tests3','green_build','green_build2','green_build3','green_tests','green_tests2','green_tests3','local','local2','distinct','avg','q16/compile','q16/closure','q16/run_budget','q16/run_pruned_budget']:
 for p in (w/name).iterdir():
  if p.suffix in ['.log','.jsonl','.json']:copy(p,out/name/p.name)
for n in ['identity_before_final.json','identity_after_final.json']:
 (out/(n+'.gz')).write_bytes(gzip.compress((w/n).read_bytes(),mtime=0))
for n in ['archive.py','run_remaining.py','prepare_full.py','identity.py','lifetime_references.json','format_check.log','format_files.txt','implementation.patch','cbo_test_list.txt','build.py','run.py','run_original.py','distinct_command.json','avg_command.json','cbo_rules.cpp.first_red.gz','cbo_rules.cpp.red2.gz','cbo_rules.cpp.red3.gz']:
 copy(w/n,out/n)
copy(w.parent/'distinct_cbo_config.json',out/'distinct_cbo_config.json')
for n in ['optimizer.cpp','probe.cpp','setup.sql','query.sql','build.py','run.py','build_command.json','compare2.py','comparison.json','diagnostic_baseline.log.gz']:
 copy(w/'q16'/n,out/'q16'/n)
copy(w/'q16/diagnostic_closure/tests.log.gz',out/'q16/diagnostic_closure/tests.log.gz')
selection=json.loads((w/'full_batches/selection.json').read_text());suite=json.loads((w/'full_batches/results.json').read_text())
assert suite['complete'] and selection['total']==792
assert len({n for c in selection['chunks'] for n in c['names']})==792
for c in selection['chunks']:
 p=Path(c['file']);assert hashlib.sha256(p.read_bytes()).hexdigest()==c['sha256'];copy(p,out/'full_batches'/p.name)
 copy(w/'full_batches'/f"chunk{c['index']:02d}_selected.tsv",out/'full_batches'/f"chunk{c['index']:02d}_selected.tsv")
 for p in (w/'full_batches'/f"chunk{c['index']:02d}").iterdir():
  if p.suffix in ['.log','.jsonl','.json']:copy(p,out/'full_batches'/f"chunk{c['index']:02d}"/p.name)
for n in ['run.py','guarded_batch.py','results.json']:copy(w/'full_batches'/n,out/'full_batches'/n)
(out/'full_batches/selection.json.gz').write_bytes(gzip.compress((w/'full_batches/selection.json').read_bytes(),mtime=0))
a=json.loads((w/'identity_before_final.json').read_text());b=json.loads((w/'identity_after_final.json').read_text())
assert all(a[k]==b[k] for k in ['sources','runtime','references']);assert b['original_preserved']==290
comp=json.loads((w/'q16/comparison.json').read_text());checks=['logical_groups','logical_expressions','local_cost_records','cost_dag','trigger_totals','root_plans','selected','space','referenced_binding_bijection'];assert all(comp[k] for k in checks)
counts={k:sum(r[k] for r in suite['results']) for k in ['passed','failed','skipped']};assert sum(counts.values())==792;assert all(not r['status']['thermal_abort'] for r in suite['results'])
r={'scope':'Memo-owned restorable logical-state revision distinguishes same numeric versions after rollback; task/state/request lifetime and actual CTE definition provenance in snapshots. Full priorities1–6 remain open.','base_head':a['head'],'source_count':len(b['sources']),'runtime_count':len(b['runtime']),'reference_count':len(b['references']),'original_work_preserved':290,'red':'BothBIND_STATS andMEMO_VERSION inoneactualsame-version rollback fixture;10assertions:stalejob/globalcompletedstate,stale request/count,retainedsnapshot falselycurrent. Setup requires equalnumericversion,stable root/A versions,currentB resolution.','prototype_regression':'Epoch-only invalidation passed4newcontrols but local134PASS1FAIL: failed group merge mustpreserve originalrequests. Existingtestunchanged; Memo logical_revision nowrestoredwithoriginalgraph whilemonotonicallocator/readvalidationepoch neverrewind.','printed_graph_checks':{k:comp[k] for k in checks},'cost_dag_differences':comp['cost_dag_differences'],'full_suite':counts,'exact_unique_cases':792,'thermal_batches':8,'limits':'No fullTask1/2, full1–6, independent submitted-tree or calibration completion claim. Remaining numeric-only physical/statistics consumers and same-owner expression incarnation require further proof. Original gates and historical SAMPLE/TopKey failures stay tracked.'}
for n in ['red_tests','red_tests2','red_tests3','green_tests','green_tests2','green_tests3','local','local2','distinct','avg']:
 lines=re.findall(r'ran tests:.*',(w/n/'tests.log').read_text());assert lines;r[n]=lines[-1]
for n in ['green_build3/build_result.json','green_tests3/tests_result.json','local2/tests_result.json','q16/compile/tests_result.json','q16/closure/tests_result.json']:
 v=json.loads((w/n).read_text());assert v['returncode']==0 and not v['thermal_abort']
for mode in ['budget','pruned_budget']:
 traces=re.findall(r'^TRACE .*$',(w/'q16'/('run_'+mode)/'tests.log').read_text(),re.M);assert len(traces)==1;r[mode]=traces[0]
r['diagnostic_work']=comp['work']
before=gzip.decompress((w/'q16/diagnostic_baseline.log.gz').read_bytes()).decode();after=(w/'q16/closure/tests.log').read_text()
r['mandatory_before_after']=[int(re.findall(r'^MANDATORY value=(\d+)$',t,re.M)[0]) for t in [before,after]]
r['full_failed_cases']=[]
for p in (w/'full_batches').glob('chunk??/tests.log'):
 t=re.sub(r'\x1b\[[0-9;]*m','',p.read_text());r['full_failed_cases']+=re.findall(r'^error: FAIL (.*)$',t,re.M)
assert len(r['full_failed_cases'])==counts['failed']
(out/'result.json').write_text(json.dumps(r,indent=2)+'\n')
m={str(p.relative_to(out)):hashlib.sha256(p.read_bytes()).hexdigest() for p in out.rglob('*') if p.is_file() and p.name!='manifest.json'}
(out/'manifest.json').write_text(json.dumps(m,sort_keys=True,indent=2)+'\n');assert all(hashlib.sha256((out/p).read_bytes()).hexdigest()==h for p,h in m.items())
print(json.dumps(r,indent=2));print('verified_manifest',len(m))
