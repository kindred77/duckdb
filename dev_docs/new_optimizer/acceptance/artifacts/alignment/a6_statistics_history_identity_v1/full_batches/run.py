from pathlib import Path
import json,subprocess,time,re,sys
b=Path(__file__).resolve().parent
entries=json.loads((b/'selection.json').read_text())['chunks']
def temp():
 return max(int(p.read_text())/1000 for n in Path('/sys/class/hwmon').glob('hwmon*/name') if n.read_text().strip()=='coretemp' for p in n.parent.glob('temp*_input'))
initial=json.loads((b/'initial_start_guard_results.json').read_text())
results=[initial['results'][0]]
assert results[0]['index']==0 and results[0]['passed']==100 and results[0]['failed']==0
for entry in entries[1:]:
 if results:
  time.sleep(30)
 while temp()>=65:
  print('cooling before chunk',entry['index'],'cpu_c',temp(),flush=True);time.sleep(30)
 out=b/f"chunk{entry['index']:02d}"
 out.mkdir()
 command=['taskset','-c','0,1',sys.executable,str(b/'guarded_batch.py'),str(out),entry['file']]
 launch=subprocess.run(command,stdout=(out/'launcher.log').open('w'),stderr=subprocess.STDOUT)
 status=json.loads((out/'tests_result.json').read_text()) if (out/'tests_result.json').exists() else {}
 matches=re.findall(r'ran tests: (\d+) passed(?:, (\d+) failed)?, (\d+) skipped', (out/'tests.log').read_text()) if (out/'tests.log').exists() else []
 row={'index':entry['index'],'selected':entry['count'],'launch':command,'returncode':launch.returncode,'status':status}
 if status.get('thermal_abort') or not matches:
  row['incomplete']=True;results.append(row);(b/'results.json').write_text(json.dumps({'complete':False,'results':results},indent=2)+'\n');print('incomplete',row,flush=True);sys.exit(1)
 passed,failed,skipped=map(int,[matches[-1][0],matches[-1][1] or 0,matches[-1][2]])
 assert passed+failed+skipped==entry['count'],row
 row.update(passed=passed,failed=failed,skipped=skipped);results.append(row)
 (b/'results.json').write_text(json.dumps({'complete':len(results)==len(entries),'results':results},indent=2)+'\n')
 print('chunk',entry['index'],'passed',passed,'failed',failed,'skipped',skipped,'after_cpu_c',status.get('after_cpu_c'),flush=True)
assert sum(r['passed']+r['failed']+r['skipped'] for r in results)==786
print('complete', {k:sum(r[k] for r in results) for k in ['passed','failed','skipped']},flush=True)

sys.exit(1 if any(r['failed'] for r in results) else 0)
