from pathlib import Path
import subprocess,sys
p=Path('.superpowers/sdd/gporca_alignment_a5_a6_plan/binding_repeat_v1')
for folder,arg in [('execution_strict','nopruning'),('execution_prune','prune')]:
 with (p/folder/'driver.log').open('x') as stream:r=subprocess.run(['python3',str(p/'run_execution.py'),str(p/folder),arg],stdout=stream,stderr=subprocess.STDOUT)
 print(folder,r.returncode,flush=True)
 for line in (p/folder/'tests.log').read_text().splitlines():
  if line.startswith(('RESULT','EXECUTED')):print(line,flush=True)
 if r.returncode:sys.exit(r.returncode)
