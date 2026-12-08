import hashlib
import json
from pathlib import Path
import re
import shutil

work = Path('build/cbo-progress/top_key_capture_v1')
source = Path('test/optimizer/cbo_top_key_filter.cpp')
out = Path('dev_docs/new_optimizer/acceptance/artifacts/p0/top_key_semantic_guards_v1')
flags = ('sources_unchanged', 'runtimes_unchanged', 'driver_unchanged',
         'affinity_unchanged', 'all_planned_checks_completed')


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


s = json.loads((work / 'top_key_guards_focus/summary.json').read_text())
assert s['status'] == 'passed' and all(s[k] for k in flags)
assert all(v['exit_code'] == 0 for v in s['checks'].values())
assert sha(source) == s['sources'][str(source)]
assert sha(work / 'top_key_guards_focus.py') == s['driver_sha256']
section = source.read_text().split('TEST_CASE("CBO TopKey root exploration respects native semantic guards')[1]
cases = section.split('const vector<GuardCase> cases {')[1].split('for (auto &entry : cases)')[0]
entries = re.findall(r'\{"([^"]+)",\s*(?:(?:"[^"]*"\s*)+|base),\s*(true|false)', cases)
assert len(entries) == 39, len(entries)
assert sum(eligible == 'true' for _, eligible in entries) == 9
assert not out.exists()
out.mkdir(parents=True)


def copy(path, name):
    target = out / name
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(path, target)


copy(work / 'top_key_guards_focus/summary.json', 'verification/summary.json')
copy(work / 'top_key_guards_focus.py', 'verification/driver.py')
for check in s['checks']:
    copy(work / 'top_key_guards_focus' / (check + '.log'), 'verification/' + check + '.log')
for name in ('green_build.log', 'green_build_result.json', 'green_build_temperatures.jsonl'):
    copy(work / 'top_key_guards_build3' / name, 'build/' + name)
copy(work / 'top_key_guards_build/green_build.log', 'fixture_compile_error.log')
copy(Path(__file__), 'seal.py')
record = {
    'status': 'native_top_key_semantic_guard_and_rule_boundary_matrix_passed',
    'scope': 'Native eligibility and CBO rule discovery for 39 independently expected positive/negative semantic and capacity fixtures. This validates rewrite legality, not fixed execution support for every declined native shape.',
    'cases': [{'name': name, 'native_eligible': eligible == 'true'} for name, eligible in entries],
    'counts': {'cases': 39, 'eligible': 9, 'declined': 30,
               'zero_disabled_full_sections': 117, 'full_mode_candidates': 9},
    'checks': ['Native preflight agrees with independently expected guard result in every mode',
               'CBO zero-budget and disabled-rule discovery generates no candidates or Memo mutation',
               'Normal discovery generates exactly one pure complete-root candidate per eligible fixture',
               'All original expression alternatives survive, exploration converges without another version change',
               'Memo import and exploration do not advance seeded RNG; native preflight and CBO probing do not advance sequence',
               'Only eligible fixtures assert CBO front-door admission; e.g. percentage LIMIT remains a rule rejection, not a new streaming implementation'],
    'actual_verification': {key: s[key] for key in ('checks', 'build', 'affinity') + flags},
    'source_sha256': {str(source): sha(source)},
    'baseline_commit': 'eff540721a145ce83ed64bf79b270ca7ffd4d738',
    'fixture_corrections': ['Initial test compile used QueryResult.GetValue, which does not exist; fixed using Collection row access. No product RED claimed.',
                            'Static inspection identified percentage LIMIT as a deliberate streaming-recipe rejection; only eligible guards require whole-plan admission. Raw Memo rule-rejection checks still execute for every declined fixture.'],
    'remaining': ['Actual cancellation/error recovery of the same fixed graph',
                  'Further parameter/Catalog/entrypoint/resource/platform and full native-family coverage',
                  'Measured pruning benefit and ranking calibration',
                  'Full default/slow/config/vector and release/dependency gates at final product epoch',
                  'All P0-P4 and workpackages 1-10 remain open; default CBO switch excluded'],
}
record['materials'] = {str(p.relative_to(out)): sha(p) for p in sorted(out.rglob('*')) if p.is_file()}
(out / 'result.json').write_text(json.dumps(record, indent=2) + '\n')
for name, expected in record['materials'].items():
    assert sha(out / name) == expected, name
print('Sealed', len(record['materials']), 'materials, 39 guards / 117 sections.')
