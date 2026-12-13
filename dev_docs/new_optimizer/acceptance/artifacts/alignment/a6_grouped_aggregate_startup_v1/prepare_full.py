from pathlib import Path
import hashlib,json,subprocess
w=Path(__file__).resolve().parent
b=w/'full_batches';b.mkdir()
raw=subprocess.check_output(['taskset','-c','0,1','build/reldebug/test/unittest','--list-tests','[cbo]'],text=True)
(w/'cbo_test_list.txt').write_text(raw)
lines=raw.splitlines();assert lines[0]=='name\tgroup'
names=[l.split('\t')[0] for l in lines[1:] if l];assert len(names)==len(set(names))
chunks=[]
for i,start in enumerate(range(0,len(names),100)):
 selected=names[start:start+100];p=b/f'chunk{i:02d}.txt'
 p.write_text(''.join(('sql:' if n.startswith('test/') else 'cpp:duckdb_tests:')+n+'\n' for n in selected))
 observed=subprocess.check_output(['taskset','-c','0,1','build/reldebug/test/unittest','--list-tests','--test-list',str(p)],text=True)
 (b/f'chunk{i:02d}_selected.tsv').write_text(observed)
 assert set(l.split('\t')[0] for l in observed.splitlines()[1:] if l)==set(selected)
 chunks.append({'index':i,'file':str(p.relative_to(Path.cwd())),'names':selected,'count':len(selected),'sha256':hashlib.sha256(p.read_bytes()).hexdigest()})
(b/'selection.json').write_text(json.dumps({'total':len(names),'exact_unique_union':True,'source_list_sha256':hashlib.sha256((w/'cbo_test_list.txt').read_bytes()).hexdigest(),'chunks':chunks},indent=2)+'\n')
old=w.parent/'statistics_dependency_handles_v1/full_batches'
(b/'guarded_batch.py').write_bytes((old/'guarded_batch.py').read_bytes())
(b/'run.py').write_text((old/'run.py').read_text().replace('==788','=='+str(len(names))))
print('Frozen independentlyverified',len(names),'cases',len(chunks),'chunks',flush=True)
