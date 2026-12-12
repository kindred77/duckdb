import json,re,subprocess,sys
from pathlib import Path
root=Path.cwd();base=Path(__file__).resolve().parent
sys.path.insert(0,str(root/'dev_docs/new_optimizer/acceptance'))
from source_identity import source_fingerprints,digest
frozen=json.loads((base/'final_sources.json').read_text());assert source_fingerprints(root)==frozen
original=json.loads((base.parent/'aggregate_ranking_v1/original_work_before_publication.json').read_text());assert all(digest(root/p)==h for p,h in original.items())
paths=[x['path'] for x in json.loads((root/'dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_group_metadata_v1/identity.json').read_text())['runtime']]
runtime={p:digest(root/p) for p in paths}
config=base.parent/'distinct_cbo_config.json';config_digest=digest(config)
(base/'runtime_before.json').write_text(json.dumps(runtime,indent=2)+'\n')
focused='[cbo_group_property_lifetime],[cbo_filter_locality],[cbo_filter_fragment_lifetime],[cbo_alias_interning],[cbo_memo_alias_cycle],[cbo_fragments],[cbo_exploration_jobs],[cbo_exploration_closure],[cbo_context_lifecycle],[cbo_retired_expression_job]'
public=','.join('test/optimizer/cbo/'+n+'.test' for n in ['native_count_statistics','native_group_metadata','native_grouped_distinct','native_ungrouped_distinct','native_aggregate_rewrites','native_unused_aggregate','partitioned_aggregate','perfect_aggregate','compression','join_output_metadata','native_limited_distinct','filter_region','join_types','rule_semantics'])
stages=[('focused',focused,None),('public',public,None)]
stages += [(c,public,'test/configs/'+c+'.json') for c in ['warnings_as_errors','verify_serializer','disable_optimizer','verify_column_bindings','verification_projection']]
stages += [('full_cbo','[cbo]',None)]
previous=root/'dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_group_exploration_completion_v1'
for name in ['distinct','avg']:
 command=json.loads((previous/('validation_'+name)/'tests_result.json').read_text())['command'];stages.append((name,command[-1],str(config)))
expected={'full_cbo':['cpp:duckdb_tests:Q16 product search completes within its original work budget and replays its fixed root'],'distinct':['sql:test/sql/aggregate/distinct/rewrite/distinct_aggregate_rewrite.test'],'avg':['sql:test/optimizer/avg_rewrite_profitability.test']}
results={}
for name,pattern,conf in stages:
 out=base/('validation_'+name);out.mkdir()
 command=[sys.executable,str(base.parent/'filter_memo_locality_v1/guarded_tests.py'),str(out),pattern]
 if conf:command.append(conf)
 print('START '+name,flush=True)
 p=subprocess.run(command,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True);(out/'guard_stdout.log').write_text(p.stdout)
 text=re.sub(r'\x1b\[[0-9;]*m','',(out/'tests.log').read_text())
 v={'returncode':p.returncode,'summary':re.findall(r'ran tests: [^\n]+',text),'failures':re.findall(r'error: FAIL ([^\n]+)',text),'locations':sorted(set(re.findall(r'(?:test/[^\n ]+\.test:[0-9]+|cbo_[a-z_]+\.cpp:[0-9]+)',text)))}
 results[name]=v;(base/'validation_results.json').write_text(json.dumps(results,ensure_ascii=False,indent=2)+'\n');print(name+': '+json.dumps(v,ensure_ascii=False),flush=True)
 if p.returncode:assert name in expected and v['failures']==expected[name], 'Unexpected failure '+name
 assert source_fingerprints(root)==frozen
 assert digest(config)==config_digest
assert runtime=={p:digest(root/p) for p in paths}
assert all(digest(root/p)==h for p,h in original.items())
(base/'identity.json').write_text(json.dumps({'source_count':len(frozen),'source_stable':True,'runtime':runtime,'runtime_stable':True,'original_count':len(original),'original_preserved':True,'test_config':{'path':str(config.relative_to(root)),'sha256':config_digest}},indent=2)+'\n')
print('VALIDATION COMPLETE',flush=True)
