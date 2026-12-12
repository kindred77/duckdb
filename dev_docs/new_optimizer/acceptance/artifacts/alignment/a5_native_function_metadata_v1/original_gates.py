import json,re,subprocess,sys
from pathlib import Path
base=Path(__file__).resolve().parent
results=json.loads((base/'validation_results.json').read_text())
for name,pattern,config in json.loads((base/'original_gates.json').read_text()):
 out=base/('validation_'+name);out.mkdir()
 done=subprocess.run([sys.executable,str(base.parent/'filter_memo_locality_v1/guarded_tests.py'),str(out),pattern,config],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)
 (out/'guard_stdout.log').write_text(done.stdout)
 log=re.sub(r'\x1b\[[0-9;]*m','',(out/'tests.log').read_text())
 item={'returncode':done.returncode,'summary':re.findall(r'ran tests: [^\n]+',log),'failures':re.findall(r'error: FAIL ([^\n]+)',log)}
 results[name]=item
 (base/'validation_results.json').write_text(json.dumps(results,ensure_ascii=False,indent=2)+'\n')
 print(name+': '+json.dumps(item,ensure_ascii=False),flush=True)
 expected={'distinct':['sql:test/sql/aggregate/distinct/rewrite/distinct_aggregate_rewrite.test'],'avg':['sql:test/optimizer/avg_rewrite_profitability.test']}
 assert item['returncode']==1 and item['failures']==expected[name]
