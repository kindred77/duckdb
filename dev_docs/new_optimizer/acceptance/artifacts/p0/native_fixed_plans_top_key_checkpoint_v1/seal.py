import hashlib
import json
from pathlib import Path
import shutil

ROOT = Path.cwd()
WORK = ROOT / 'build/cbo-progress/top_key_capture_v1'
OUT = ROOT / 'dev_docs/new_optimizer/acceptance/artifacts/p0/native_fixed_plans_top_key_checkpoint_v1'
FLAGS = ('sources_unchanged', 'runtimes_unchanged', 'driver_unchanged',
         'affinity_unchanged', 'all_planned_checks_completed')


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


reports = {}
for name in ('top_key_diagnostics_focus', 'top_key_unordered_full_focus'):
    report = json.loads((WORK / name / 'summary.json').read_text())
    assert report['status'] == 'passed', (name, report['status'])
    assert all(report[flag] for flag in FLAGS), name
    assert all(check['exit_code'] == 0 for check in report['checks'].values()), name
    reports[name] = report

current = reports['top_key_unordered_full_focus']
core = (WORK / 'core_commit_files.txt').read_text().splitlines()
for name in core:
    assert sha(ROOT / name) == current['sources'][name], name
assert not OUT.exists()
OUT.mkdir(parents=True)


def copy(source, destination):
    target = OUT / destination
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source, target)


for name, report in reports.items():
    copy(WORK / name / 'summary.json', name + '/summary.json')
    copy(WORK / (name + '.py'), name + '/driver.py')
    for check in report['checks']:
        copy(WORK / name / (check + '.log'), name + '/' + check + '.log')

reds = {}
for name in ('top_key_limit_red', 'top_key_diagnostics_red'):
    report = json.loads((WORK / name / 'summary.json').read_text())
    assert report['status'] == 'failed' and all(report[flag] for flag in FLAGS), name
    reds[name] = {key: report[key] for key in ('status', 'checks') + FLAGS}
    for check in report['checks']:
        copy(WORK / name / (check + '.log'), name + '/' + check + '.log')

for build in ('top_key_diagnostics_build', 'top_key_unordered_build'):
    for filename in ('green_build_result.json', 'green_build.log', 'green_build_temperatures.jsonl'):
        copy(WORK / build / filename, build + '/' + filename)
for filename in ('core_commit_files.txt', 'core_commit_format_check2.log',
                 'top_key_limit_files.txt', 'top_key_diagnostics_files.txt'):
    copy(WORK / filename, filename)
copy(Path(__file__), 'seal.py')

record = {
    'status': 'native_fixed_plan_and_top_key_increment_checkpoint_verified',
    'scope': 'Accumulated native fixed-plan CBO implementation checkpoint with fresh TopKey LIMIT and selected logical-only OFFSET diagnostic regression coverage. This is an incremental checkpoint, not completion of P0-P4 or any complete native operator family.',
    'changes': [
        'Native fixed recipes and metadata for aggregate, set operations, window and sample; bounded CBO rules, statistics, costs and selected source capabilities',
        'Owned TopN and TopKey recipes, fresh boundary state, exact receiver validation, source occurrence and lifetime checks',
        'Certified complete-root grouped TopN and unordered LIMIT alternatives retain unpruned fallbacks and evaluation occurrence barriers',
        'Pure unordered LIMIT conversion preserves selected OFFSET warning origins through snapshots, serialization and recipe signatures',
        'Logical-only SQL and optimized_only EXPLAIN emit and consume selected OFFSET diagnostics without physical probe construction',
        'Unordered fixed execution validates count and full-group result multiset including COUNT/SUM, hidden keys, ordinary keys and mixed/all NULL keys',
    ],
    'fresh_verification': {name: {key: report[key] for key in ('checks', 'build', 'affinity') + FLAGS}
                           for name, report in reports.items()},
    'effective_red': reds,
    'unordered_execution_matrix': {'projections': 3, 'source_kinds': 3, 'thread_counts': [1, 2],
                                   'fixtures': 18, 'budgets': [0, 1000000], 'repeats_per_fixed_graph': 2,
                                   'fixed_executions': 72},
    'source_sha256': {name: current['sources'][name] for name in core},
    'review': 'Independent read-only review of LIMIT conversion, warning origin, selected diagnostics and 18 unordered execution fixtures found no blocking issue. It does not constitute a new review of every historical change in the checkpoint.',
    'identity_scope': 'Complete workspace source and existing runtime carrier hashes are retained in the full gate summaries. Those workspace runs include independent uncommitted catalog and API/thread fixes outside this optimizer checkpoint; these are not silently included in this commit.',
    'remaining': ['Full native family guards and entrypoint/resource/platform coverage',
                  'Pruning-aware ranking calibration and measured performance gates',
                  'Known native CBO shape assertions and full default/slow/config/vector testing at the final product epoch',
                  'Complete dependency and release carrier audits',
                  'All P0-P4 workpackages remain open; default CBO switch is excluded'],
}
record['materials'] = {str(path.relative_to(OUT)): sha(path)
                       for path in sorted(OUT.rglob('*')) if path.is_file()}
(OUT / 'result.json').write_text(json.dumps(record, indent=2) + '\n')
for name, expected in record['materials'].items():
    assert sha(OUT / name) == expected, name
print('Sealed', len(record['materials']), 'materials; source/runtime gates verified.')
