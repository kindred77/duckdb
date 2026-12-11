from pathlib import Path
import subprocess,json,sys
p=Path('.superpowers/sdd/gporca_alignment_a5_a6_plan/binding_repeat_v1')
for driver,folder,arg in [('run_combined.py','combined_repeat_closure','closure'),('run_combined.py','combined_repeat_strict','nopruning'),('run_identity.py','identity_closure','closure'),('run_identity.py','identity_strict','nopruning'),('run_identity.py','identity_prune','prune')]:
 with (p/folder/'driver.log').open('x') as stream:r=subprocess.run(['python3',str(p/driver),str(p/folder),arg],stdout=stream,stderr=subprocess.STDOUT)
 print(folder,r.returncode,flush=True)
 if r.returncode:sys.exit(r.returncode)
 print(next(line for line in (p/folder/'tests.log').read_text().splitlines() if line.startswith('RESULT ')),flush=True)
