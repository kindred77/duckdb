from pathlib import Path
import json

w = Path(__file__).resolve().parent
i = w / 'integration'
before = json.loads((w / 'identity_after_integration.json').read_text())
after = json.loads((w / 'identity_after_storage_only.json').read_text())
assert after['head'] == (i / 'storage_only_head.txt').read_text().strip()
for k in ['runtime', 'references', 'original_preserved']:
    assert before[k] == after[k], k
incoming = set((i / 'storage_only_paths.txt').read_bytes().decode().rstrip('\0').split('\0'))
assert all(p.startswith(('dev_docs/storage_tuning/', 'extension/rocksdb/', 'test/rocksdb/')) for p in incoming)
changed = {
    name for name in before['sources'].keys() | after['sources'].keys()
    if before['sources'].get(name) != after['sources'].get(name)
}
assert changed == {p for p in incoming if not p.startswith('dev_docs/')}
dry = (i / 'storage_only_dry_run.log').read_text()
assert 'ninja: no work to do.' in dry, dry
p = w / 'integration.json'
report = json.loads(p.read_text())
report['post_build_storage_only'] = {
    'before': before['head'],
    'after': after['head'],
    'paths': sorted(incoming),
    'changed_sources': sorted(changed),
    'cbo_runtime_unchanged': len(after['runtime']),
    'cbo_target_dry_run': 'no work to do',
}
p.write_text(json.dumps(report, indent=2) + '\n')
print(json.dumps(report['post_build_storage_only'], indent=2))
