import os
from pathlib import Path
import subprocess

folder = Path(__file__).resolve().parent
root = folder.parents[4]
names = [
    'test/sql/index/art/scan/test_art_prepared_scan.test',
    'test/sql/extensions/quack_peeling.test',
    'test/sql/extensions/sqlite_alter_table_add_pk.test',
    'test/sql/extensions/load_use_extension_one_query.test',
    'test/fuzzer/sqlsmith/window-rows-overflow.test',
    'test/extension/test_table_in_out_named_args.test',
    'test/extension/consistent_semicolon_extension_parse.test',
    'test/extension/load_extension.test',
    'test/extension/test_loadable_grammar_extension.test',
    'test/extension/local_extension_coverage.test',
]
env = os.environ.copy()
for name in ['http_proxy', 'HTTP_PROXY', 'https_proxy', 'HTTPS_PROXY', 'all_proxy', 'ALL_PROXY']:
    env.pop(name, None)
with (folder / 'review_abi_green_batch.log').open('w') as log:
    result = subprocess.run(
        [str(root / 'build/reldebug/test/unittest'), ','.join('"' + name + '"' for name in names)],
        cwd=root, env=env, stdout=log, stderr=subprocess.STDOUT,
    )
print(result.returncode)
raise SystemExit(result.returncode)
