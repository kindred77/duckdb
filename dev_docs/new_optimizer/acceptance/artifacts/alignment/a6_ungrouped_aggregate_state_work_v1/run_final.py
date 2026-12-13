from pathlib import Path
import json, subprocess, sys
w=Path(__file__).resolve().parent
rc=subprocess.run([sys.executable,str(w/'full_batches/run.py')]).returncode
suite=json.loads((w/'full_batches/results.json').read_text())
assert suite['complete'],rc
print('full exit',rc,'counts',{k:sum(r[k] for r in suite['results']) for k in ['passed','failed','skipped']},flush=True)
raise SystemExit(subprocess.run([sys.executable,str(w/'run_remaining.py')]).returncode)
