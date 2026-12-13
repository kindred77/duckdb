from pathlib import Path
import gzip, json, subprocess, sys
w=Path(__file__).resolve().parent
suite=json.loads((w/'full_batches/results.json').read_text());assert suite['complete']
def run(script,out,arg=None):
 out.mkdir()
 cmd=[sys.executable,str(script),str(out)] + ([str(arg)] if arg is not None else [])
 with (out/'launcher.log').open('w') as log:
  rc=subprocess.run(cmd,stdout=log,stderr=subprocess.STDOUT).returncode
 print(str(out.relative_to(w)), 'exit',rc,flush=True)
 return rc
assert run(w/'q16/build.py',w/'q16/compile')==0
for mode in ['closure','budget','pruned_budget']:
 out=w/'q16'/('closure' if mode=='closure' else 'run_'+mode)
 assert run(w/'q16/run.py',out,mode)==0
q=w/'q16'; (q/'diagnostic_closure').mkdir()
(q/'diagnostic_closure/tests.log.gz').write_bytes(gzip.compress((q/'closure/tests.log').read_bytes(),mtime=0))
with (q/'comparison_output.json').open('w') as log:
 comparison_status=subprocess.run([sys.executable,str(q/'compare2.py')],stdout=log,stderr=subprocess.STDOUT).returncode
print('Q16 comparison exit',comparison_status,flush=True)
c=json.loads((q/'comparison.json').read_text()); print('Q16 comparison', {k:v for k,v in c.items() if isinstance(v,bool)},flush=True); print('Q16 work',c['work'],flush=True)
for name in ['distinct','avg']:
 run(w/'run_original.py',w/name,w/(name+'_command.json'))
 log=(w/name/'tests.log').read_text(); print(name, '\n'.join(l for l in log.splitlines() if 'ran tests:' in l),flush=True)
assert subprocess.run([sys.executable,str(w/'identity.py'),'identity_after_final.json']).returncode==0
