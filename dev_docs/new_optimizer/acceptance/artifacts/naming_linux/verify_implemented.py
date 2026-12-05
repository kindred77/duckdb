from pathlib import Path
import json,shlex,subprocess
root=Path.cwd();tmp=Path('/tmp/cbo-naming');tmp.mkdir(parents=True,exist_ok=True);build=root/'build/reldebug'
s=(root/'test/optimizer/cbo_rules.cpp').read_text()
s=s.replace('#include "duckdb/optimizer/cbo/rule_registry.hpp"\n','')
a=s.index('NativeRuleDefinition RegistryConstantRule(');b=s.index('} // namespace',a)
s=s[:a]+s[b:]
s=s[:s.index('TEST_CASE("CBO rule registry validates')]
source=tmp/'cbo_rules_implemented.cpp';source.write_text(s)
entries=json.loads((build/'compile_commands.json').read_text())
e=next(x for x in entries if x['file'].endswith('/ub_test_cbo_rules.cpp'))
cmd=shlex.split(e['command']);obj=tmp/'cbo_rules_implemented.o'
cmd[cmd.index('-o')+1]=str(obj);cmd[cmd.index('-c')+1]=str(source)
with (tmp/'matcher_build.log').open('w') as log:
 subprocess.run(cmd,cwd=build,stdout=log,stderr=subprocess.STDOUT,check=True)
commands=subprocess.run(['ninja','-C',str(build),'-t','commands','test/unittest'],text=True,capture_output=True,check=True)
cmd=shlex.split(commands.stdout.splitlines()[-1])[2:-2]
cmd[cmd.index('-o')+1]=str(tmp/'unittest')
idx=cmd.index('test/optimizer/CMakeFiles/test_cbo_rules.dir/ub_test_cbo_rules.cpp.o');cmd[idx]=str(obj)
with (tmp/'test_link.log').open('w') as log:
 subprocess.run(cmd,cwd=build,stdout=log,stderr=subprocess.STDOUT,check=True)
with (tmp/'cbo_tests.log').open('w') as log:
 subprocess.run([str(tmp/'unittest'),'[cbo]'],cwd=root,stdout=log,stderr=subprocess.STDOUT,check=True)
print((tmp/'cbo_tests.log').read_text())
