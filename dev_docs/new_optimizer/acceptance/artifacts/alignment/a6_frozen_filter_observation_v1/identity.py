from pathlib import Path
import os,sys,json,hashlib,subprocess
root=Path.cwd();w=root/'.superpowers/sdd/gporca_alignment_a5_a6_plan/frozen_filter_observation_refs_v1'
os.sched_setaffinity(0,sorted(os.sched_getaffinity(0))[:2])
def sha(path):
 h=hashlib.sha256()
 with Path(path).open('rb') as stream:
  while chunk:=stream.read(1024*1024):h.update(chunk)
 return h.hexdigest()
sys.path.insert(0,str(root/'dev_docs/new_optimizer/acceptance'))
from source_identity import source_fingerprints
sources=source_fingerprints(root)
runtime_paths=json.loads((root/'dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_group_metadata_v1/identity.json').read_text())['runtime']
runtime={entry['path']:sha(entry['path']) for entry in runtime_paths}
refs={p:sha(p) for p in json.loads((w/'lifetime_references.json').read_text())}
assert refs==json.loads((w/"lifetime_references.json").read_text()),"GPORCA reference changed during the slice"
original=json.loads((w.parent/'aggregate_ranking_v1/original_work_before_publication.json').read_text());changed=[p for p,h in original.items() if not Path(p).exists() or sha(p)!=h];assert not changed,changed
result={'head':subprocess.check_output(['git','rev-parse','HEAD'],text=True).strip(),'sources':sources,'runtime':runtime,'references':refs,'original_preserved':len(original),'runtime_hashing_block_bytes':1024*1024}
(w/sys.argv[1]).write_text(json.dumps(result,sort_keys=True)+'\n');print({'sources':len(sources),'runtime':len(runtime),'references':len(refs),'original_preserved':len(original)})
