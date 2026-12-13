from pathlib import Path
import json

w = Path(__file__).resolve().parent
incoming_dir = w / 'integration'
before = json.loads((w / 'identity_after_final.json').read_text())
after = json.loads((w / 'identity_after_storage_only.json').read_text())
assert after['head'] == (incoming_dir / 'remote.txt').read_text().strip()
for key in ('runtime', 'references', 'original_preserved'):
    assert before[key] == after[key], key
paths = {path.decode() for path in (incoming_dir / 'incoming.txt').read_bytes().split(b'\0') if path}
assert paths and all(path.startswith(('dev_docs/storage_tuning/', 'extension/rocksdb/', 'test/rocksdb/'))
                     for path in paths)
sources = {
    path for path in before['sources'].keys() | after['sources'].keys()
    if before['sources'].get(path) != after['sources'].get(path)
}
assert sources == {path for path in paths if not path.startswith('dev_docs/')}, sources
dry_run = (incoming_dir / 'dry_run.log').read_text()
assert 'ninja: no work to do.' in dry_run, dry_run
report = {
    'before': before['head'],
    'after': after['head'],
    'paths': sorted(paths),
    'changed_sources': sorted(sources),
    'cbo_runtime_matches': len(after['runtime']),
    'cbo_target_dry_run': 'no work to do',
}
(incoming_dir / 'result.json').write_text(json.dumps(report, indent=2, ensure_ascii=False) + '\n')
print(json.dumps(report, indent=2, ensure_ascii=False))
