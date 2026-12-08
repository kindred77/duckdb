from pathlib import Path
import subprocess
import tempfile
import json

paths = ['dev_docs/new_optimizer/acceptance/source_identity.py',
         'dev_docs/new_optimizer/acceptance/runtime_identity.py',
         'dev_docs/new_optimizer/baseline/test_source_identity.py',
         'dev_docs/new_optimizer/baseline/test_runtime_identity.py',
         'dev_docs/new_optimizer/acceptance/artifacts/s5/verify_setops.py',
         'dev_docs/new_optimizer/acceptance/artifacts/s6/run_compression_oracle.py']
root = Path.cwd()
with tempfile.TemporaryDirectory(prefix='cbo-staged-identity-') as temporary:
    snapshot = Path(temporary)
    for name in paths:
        target = snapshot / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(subprocess.check_output(['git','show',':'+name]))
    for pattern in ('test_source_identity.py', 'test_runtime_identity.py'):
        subprocess.run(['python3','-m','unittest','discover','-s',str(snapshot/'dev_docs/new_optimizer/baseline'),'-p',pattern], cwd=snapshot, check=True)
    smoke = r'''
import importlib.util,json,subprocess,tempfile
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch
import sys
base=Path(sys.argv[1])
p=base/'dev_docs/new_optimizer/acceptance/artifacts/s5/verify_setops.py'
spec=importlib.util.spec_from_file_location('staged_verifier',p)
m=importlib.util.module_from_spec(spec);spec.loader.exec_module(m)
with tempfile.TemporaryDirectory(prefix='cbo-verifier-smoke-') as temp:
 r=Path(temp)
 def write(name,data):
  p=r/name;p.parent.mkdir(parents=True,exist_ok=True);p.write_text(data)
 write('.gitignore','build/\n')
 write('src/example.cpp','int x;\n')
 for name in ('test/unittest','duckdb','src/libduckdb.so','extension/test/test.duckdb_extension','test/extension/duckdb_tests.duckdb_extension'):
  write('build/reldebug/'+name,'fixture bytes\n')
 subprocess.run(['git','init','-q'],cwd=r,check=True)
 subprocess.run(['git','-c','user.name=Fixture','-c','user.email=fixture@example.invalid','add','.'],cwd=r,check=True)
 subprocess.run(['git','-c','user.name=Fixture','-c','user.email=fixture@example.invalid','commit','-qm','fixture'],cwd=r,check=True)
 m.ROOT=r;m.OUTPUT=r/'dev_docs/new_optimizer/acceptance/artifacts/s5';m.OUTPUT.mkdir(parents=True)
 m.PREFIX='smoke';m.SUMMARY=m.OUTPUT/'smoke_verification.json'
 commands=[]
 real_run=subprocess.run
 def fake_run(command,**kwargs):
  if not hasattr(kwargs.get('stdout'),'write'): return real_run(command,**kwargs)
  commands.append(command)
  kwargs['stdout'].write('ran tests: 1 passed, 0 skipped in 0s\n')
  return SimpleNamespace(returncode=0)
 with patch.object(m.subprocess,'run',side_effect=fake_run):
  assert m.main()==0
 for command in commands:
  if command[0].endswith('/test/unittest'):
   assert command[command.index('--workers')+1]=='1'
   assert command[command.index('--max-threads')+1]=='2'
   assert '--max-test-threads' not in command
  if 'scripts/format.py' in command: assert '-j1' in command
 assert len(commands)==7,len(commands)
 result=json.loads(m.SUMMARY.read_text())
 assert result['status']=='passed' and result['sources_unchanged'] and result['runtimes_unchanged']
 print('Staged verifier command/lifecycle smoke passed; native subprocesses intentionally mocked.')
'''
    subprocess.run(['python3','-c',smoke,str(snapshot)],cwd=snapshot,check=True)
    subprocess.run([str(root/'.cache/prepare-venv/bin/python'),'-m','black','--check','--skip-string-normalization','--line-length=120',*[str(snapshot/name) for name in paths]],check=True)
    for name in paths:
        compile((snapshot/name).read_text(),name,'exec')
print('Exact index snapshot: source9/runtime8 + verifier lifecycle/CLI smoke + formatting passed.')
