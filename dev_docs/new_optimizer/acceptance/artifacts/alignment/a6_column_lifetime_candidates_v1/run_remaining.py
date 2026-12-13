from pathlib import Path
import json,subprocess,sys
w=Path(__file__).resolve().parent
suite=json.loads((w/'full_batches/results.json').read_text());assert suite['complete']
def run(script,out,arg=None):
 out.mkdir()
 cmd=[sys.executable,str(script),str(out)] + ([str(arg)] if arg is not None else [])
 with (out/'launcher.log').open('w') as log:
  rc=subprocess.run(cmd,stdout=log,stderr=subprocess.STDOUT).returncode
 print(str(out.relative_to(w)), 'exit',rc,flush=True)
 return rc
for name in ['native_projection', 'verification_projection']:
 run(w/'run_original.py',w/name,w/(name+'_command.json'))
 log=(w/name/'tests.log').read_text(); print(name, '\n'.join(l for l in log.splitlines() if 'ran tests:' in l),flush=True)
for name in ['distinct','avg']:
 run(w/'run_original.py',w/name,w/(name+'_command.json'))
 log=(w/name/'tests.log').read_text(); print(name, '\n'.join(l for l in log.splitlines() if 'ran tests:' in l),flush=True)
assert subprocess.run([sys.executable,str(w/'identity.py'),'identity_after_final.json']).returncode==0
