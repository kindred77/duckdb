import json, re, subprocess, sys
from pathlib import Path
root=Path.cwd()
base=Path(__file__).resolve().parent
sys.path.insert(0,str(root/'dev_docs/new_optimizer/acceptance'))
from source_identity import source_fingerprints, digest
frozen=json.loads((base/'green_sources.json').read_text())['sources']
assert source_fingerprints(root)==frozen
original=json.loads((base.parent/'aggregate_ranking_v1/original_work_before_publication.json').read_text())
assert all((root/p).exists() and digest(root/p)==h for p,h in original.items())
paths=[x['path'] for x in json.loads((root/'dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_group_metadata_v1/identity.json').read_text())['runtime']]
runtime={p:digest(root/p) for p in paths}
(base/'runtime_before.json').write_text(json.dumps(runtime,indent=2)+'\n')
native=','.join(['test/sql/aggregate/aggregates/test_count.test','test/sql/aggregate/aggregates/test_count_star.test','test/sql/aggregate/aggregates/test_count_all_types.test','test/sql/optimizer/aggregate_stats_propagation.test','test/sql/optimizer/sum_aggregate_stats_propagation.test','test/sql/optimizer/null_check_statistics_propagation.test','test/sql/optimizer/join_order/reuse_membership_statistics.test','test/sql/optimizer/distinctness_statistics.test','test/sql/window/test_window_filter.test','test/sql/window/test_empty_frames.test'])
public=','.join('test/optimizer/cbo/'+x+'.test' for x in ['native_count_statistics','native_group_metadata','native_grouped_distinct','native_ungrouped_distinct','native_aggregate_rewrites','native_unused_aggregate','partitioned_aggregate','perfect_aggregate','compression','join_output_metadata','native_limited_distinct'])
stages=[('native',native,None),('public',public,None)]
stages += [(c,public,'test/configs/'+c+'.json') for c in ['warnings_as_errors','verify_serializer','disable_optimizer','verify_column_bindings','verification_projection']]
stages += [('full_cbo','[cbo]',None),('distinct','test/sql/aggregate/distinct/rewrite/*',None),('avg','test/optimizer/avg_rewrite_profitability.test',None)]
results={}
for name,pattern,config in stages:
    out=base/('validation_'+name);out.mkdir()
    cmd=[sys.executable,str(base.parent/'filter_memo_locality_v1/guarded_tests.py'),str(out),pattern]
    if config: cmd.append(config)
    print('START '+name,flush=True)
    done=subprocess.run(cmd,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)
    (out/'guard_stdout.log').write_text(done.stdout)
    log=(out/'tests.log').read_text() if (out/'tests.log').exists() else done.stdout
    log=re.sub(r'\x1b\[[0-9;]*m','',log)
    failures=re.findall(r'error: FAIL ([^\n]+)',log)
    summary=re.findall(r'ran tests: [^\n]+',log)
    item={'returncode':done.returncode,'summary':summary,'failures':failures}
    results[name]=item
    (base/'validation_results.json').write_text(json.dumps(results,ensure_ascii=False,indent=2)+'\n')
    print(name+': '+json.dumps(item,ensure_ascii=False),flush=True)
    if done.returncode:
        expected={'full_cbo':['cpp:duckdb_tests:Q16 product search completes within its original work budget and replays its fixed root'],'distinct':['sql:test/sql/aggregate/distinct/rewrite/distinct_aggregate_rewrite.test'],'avg':['sql:test/optimizer/avg_rewrite_profitability.test']}
        assert name in expected and failures==expected[name], 'Unexpected failure: '+name
    assert source_fingerprints(root)==frozen, 'Sources changed during '+name
assert all((root/p).exists() and digest(root/p)==h for p,h in original.items())
assert runtime=={p:digest(root/p) for p in paths}, 'Runtime changed'
(base/'identity.json').write_text(json.dumps({'source_count':len(frozen),'source_stable':True,'runtime':runtime,'runtime_stable':True,'original_count':len(original),'original_preserved':True},indent=2)+'\n')
print('VALIDATION COMPLETE; known failures retained',flush=True)
