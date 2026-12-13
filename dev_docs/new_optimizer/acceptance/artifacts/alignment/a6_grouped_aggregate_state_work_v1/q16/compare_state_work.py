from pathlib import Path
from collections import Counter
import gzip
import json
import math
import re

path = Path(__file__).resolve().parent
before = gzip.decompress((path / 'diagnostic_baseline.log.gz').read_bytes()).decode()
after = (path / 'closure/tests.log').read_text()


def costs(log):
    result = {}
    for line in log.splitlines():
        if line.startswith('COST '):
            prefix = line.split(' functions=', 1)[0]
            row = dict(field.split('=', 1) for field in prefix.split()[1:])
            result[int(row['id'])] = row
    return result


def roots(log):
    return [re.sub(r'^ROOT_PLAN \d+ \S+', 'ROOT_PLAN', part)
            for part in re.findall(r'^ROOT_PLAN .*?\n.*?\nEND_ROOT_PLAN', log, re.M | re.S)]


old, new = costs(before), costs(after)
profiles = {}
for line in after.splitlines():
    if line.startswith('STATE_WORK '):
        row = dict(field.split('=', 1) for field in line.split()[1:])
        record_id = int(row.pop('id'))
        profiles[record_id] = {key: float(value) for key, value in row.items()}
deltas = Counter()
unexplained = []
structural = []
for i in sorted(old.keys() & new.keys()):
    a, b = old[i], new[i]
    if {k: v for k, v in a.items() if k not in ['total', 'cpu', 'extra']} != {
            k: v for k, v in b.items() if k not in ['total', 'cpu', 'extra']}:
        structural.append(i)
        continue
    delta = float(b['cpu']) - float(a['cpu'])
    if not delta and i not in profiles and a['extra'] == b['extra']:
        continue
    children = [int(v) for v in b['children'].split(',') if v]
    if any(child not in old or child not in new for child in children):
        unexplained.append(i)
        continue
    inherited = sum(float(new[child]['cpu']) - float(old[child]['cpu']) for child in children)
    local = float(b['extra']) - float(a['extra']) + sum(profiles.get(i, {}).values())
    if not math.isclose(delta, inherited + local, abs_tol=1e-9):
        unexplained.append(i)
    deltas[(b['op'], round(delta, 9), round(local, 9))] += 1
result = {
    'records_before': len(old), 'records_after': len(new),
    'id_set_equal': old.keys() == new.keys(),
    'root_shapes_equal': roots(before) == roots(after),
    'profile_count': len(profiles),
    'profile_values': [{'work': dict(value), 'count': count} for value, count in
                       Counter(tuple(row.items()) for row in profiles.values()).items()],
    'structural_record_differences': structural,
    'unexplained_cpu_deltas': unexplained,
    'deltas': [{'operator': key[0], 'cpu_delta': key[1], 'local_delta': key[2], 'count': count}
               for key, count in sorted(deltas.items())],
}
(path / 'state_work_comparison.json').write_text(json.dumps(result, indent=2) + '\n')
print(json.dumps(result, indent=2))
