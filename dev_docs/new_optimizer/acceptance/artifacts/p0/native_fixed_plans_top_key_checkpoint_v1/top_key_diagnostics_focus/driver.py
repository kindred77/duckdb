import hashlib
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import time

ROOT = Path.cwd()
OUT = ROOT / 'build/cbo-progress/top_key_capture_v1/top_key_diagnostics_focus'
OUT.mkdir(exist_ok=False)
sys.path.insert(0, str(ROOT / 'dev_docs/new_optimizer/acceptance'))
from source_identity import source_fingerprints
os.sched_setaffinity(0, sorted(os.sched_getaffinity(0))[:2])


def digest(p):
    h = hashlib.sha256()
    with p.open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            h.update(chunk)
    return h.hexdigest()


def runtimes():
    paths = {ROOT / p for p in ['build/reldebug/src/libduckdb.so', 'build/reldebug/duckdb',
             'build/reldebug/test/unittest', 'build/reldebug/test/run',
             'build/reldebug/test/block_allocator_fault_injection',
             'build/reldebug/test/static_link_smoke', 'build/reldebug/test/static_link_explicit_smoke',
             'build/reldebug/tools/plan_serializer']}
    paths.update((ROOT / 'build/reldebug').rglob('*.duckdb_extension'))
    return {str(p.relative_to(ROOT)): digest(p) for p in sorted(paths) if p.is_file()}


def temperature():
    values = [int(p.read_text()) / 1000
              for n in Path('/sys/class/hwmon').glob('hwmon*/name')
              if n.read_text().strip() == 'coretemp'
              for p in n.parent.glob('temp*_input')]
    if not values:
        raise RuntimeError('CPU temperature readings unavailable')
    return max(values)


def stop_owned(child):
    try:
        os.killpg(child.pid, signal.SIGSTOP)
    except ProcessLookupError:
        return []
    groups = {child.pid}
    for _ in range(3):
        rows = [tuple(map(int, row.split())) for row in
                subprocess.check_output(['ps', '-eo', 'pid,ppid,pgid'], text=True).splitlines()[1:]]
        owned = {child.pid}
        while True:
            added = {pid for pid, parent, gid in rows if parent in owned} - owned
            if not added:
                break
            owned.update(added)
        found = {gid for pid, parent, gid in rows if pid in owned}
        new = found - groups
        groups.update(found)
        for gid in new:
            try:
                os.killpg(gid, signal.SIGSTOP)
            except ProcessLookupError:
                pass
        if not new:
            break
    for gid in groups:
        try:
            os.killpg(gid, signal.SIGKILL)
        except ProcessLookupError:
            pass
    return sorted(groups)


command = [str(ROOT / 'build/reldebug/test/unittest'), '--workers', '1', '--max-retries', '0',
           '--max-threads', '2']
commands = [('native_top_key', command + ['test/optimizer/group_by_top_key*.test']),
            ('native_topn', command + ['test/optimizer/cbo/topn.test,test/optimizer/issue_topn_window_elimination_cte_mixed_partition_types.test,test/optimizer/topn/complex_top_n.test,test/optimizer/topn/topn_optimizer.test,test/optimizer/topn_window_elimination_filter_above_null.test,test/optimizer/topn_window_elimination_group_stats.test,test/optimizer/topn_window_elimination_join_window_column.test,test/optimizer/topn_window_elimination_late_materialization_scan.test,test/optimizer/topn_window_elimination_nearest_setop.test,test/optimizer/topn_window_elimination_negative_zero.test,test/sql/explain/order_by_topn_explain_fqn.test,test/sql/optimizer/topn_window_elimination_argument_order.test,test/sql/optimizer/topn_window_elimination_computed_filter.test,test/sql/optimizer/topn_window_elimination_late_materialization.test,test/sql/optimizer/topn_window_elimination_max_n.test,test/sql/optimizer/topn_window_elimination_multiplicity.test,test/sql/optimizer/topn_window_elimination_nullable_order.test,test/sql/optimizer/topn_window_set_elimination.test,test/sql/order/top_n_issue_21623.test,test/sql/order/top_n_limit_zero.test,test/sql/order/top_n_nulls.test,test/sql/sql_export/aggregate_topn_rewrites.test,test/sql/storage/read_duckdb/read_duckdb_top_n.test,test/sql/topn/test_top_n.test,test/sql/topn/test_top_n_distinct_row_group_pruner.test,test/sql/topn/test_top_n_lists.test,test/sql/topn/test_top_n_medium.test,test/sql/topn/test_top_n_nested_struct.test,test/sql/topn/test_top_n_non_constant_offset_row_group_pruner.test,test/sql/topn/test_top_n_nulls_first.test,test/sql/topn/test_top_n_nulls_first_offset_row_group_pruner.test,test/sql/topn/test_top_n_nulls_first_row_group_reorderer_edge_cases.test,test/sql/topn/test_top_n_nulls_row_group_pruner.test,test/sql/topn/test_top_n_nulls_row_group_pruner_extensive.test,test/sql/topn/test_top_n_nulls_small.test,test/sql/topn/test_top_n_offset_no_limit_pruner.test,test/sql/topn/test_top_n_payload_compaction.test,test/sql/topn/test_top_n_row_group_pruner_deletes.test,test/sql/topn/test_top_n_row_group_pruner_reverted_append.test,test/sql/topn/test_top_n_row_group_pruner_stale_bounds.test,test/sql/topn/test_top_n_structs.test,test/sql/topn/test_top_n_tied_row_group_limit_pruner.test,test/sql/topn/test_top_n_unnest_row_group_pruner.test,test/sql/topn/test_top_n_wide_decimal_row_group_pruner.test,test/sql/topn/test_top_n_window_row_group_pruner.test,test/sql/topn/top_n_materialization.test,test/sql/topn/top_n_pruning.test,test/sql/topn/top_n_pruning_read_ahead.test,test/sql/topn/topn_dynamic_filter_cast.test,test/sql/topn/topn_nulls_first.test,test/sql/topn/tpcds_q14_topn.test,test/sql/topn/tpcds_q59_topn.test']),
            ('runtime_filter_controls', command + ['[runtime_filter_input]']),
            ('topn_warnings', command + ['test/optimizer/cbo/topn.test', '--test-config', 'test/configs/warnings_as_errors.json']),
            ('topn_disabled', command + ['test/optimizer/cbo/topn.test', '--test-config', 'test/configs/disable_optimizer.json']),
            ('workers', command + ['[cbo]'])]

build = json.loads((ROOT / 'build/cbo-progress/top_key_capture_v1/top_key_diagnostics_build/green_build_result.json').read_text())
assert build['returncode'] == 0 and not build['thermal_abort']
record = {'status': 'collecting_initial_identities', 'pid': os.getpid(),
          'scope': 'Selected unordered OFFSET diagnostics survive logical-only result entrypoints. Native LIMIT and CBO descriptions share a pure offset/order predicate. Selected extraction counts actual chosen LIMIT warnings using chosen child preserve_source_order (after removing only parent enforcers), plus converted TopN warning origins, without emitting or constructing a physical probe tree. EXPLAIN SQL and optimized_only emit/consume those selected diagnostics before dropping the graph; normal physical execution retains native constructor warnings with no extra emission. Public 0/full budget x4 query/explain forms and zero-offset/explicit-order controls drive the effective RED. Native12/TopN52/API5/warnings/disabled/full CBO rerun. Actual unordered-LIMIT fixed group-completeness execution, more entrypoint/diagnostic multiplicity and complete native/resource/ranking/P0-P4 gates remain open.',
          'runtime_identity_scope': 'Explicit engine and runner/tool paths plus every existing built .duckdb_extension under build/reldebug; exact paths and hashes recorded. Not a claim of all possible release carriers.',
          'affinity': sorted(os.sched_getaffinity(0)), 'build': build,
          'driver_sha256': digest(Path(__file__)), 'checks': {}, 'temperatures': []}


def save():
    (OUT / 'summary.json').write_text(json.dumps(record, indent=2) + '\n')


try:
    save()
    record['sources'] = source_fingerprints(ROOT)
    record['runtimes'] = runtimes()
    record['status'] = 'checks_running'
    save()
    env = os.environ.copy()
    for key in ('http_proxy','HTTP_PROXY','https_proxy','HTTPS_PROXY','all_proxy','ALL_PROXY'):
        env.pop(key, None)
    for name, command in commands:
        sample = temperature()
        assert sample < 89, sample
        result = {'command': command}
        record['checks'][name] = result
        save()
        start = time.monotonic()
        with (OUT / (name + '.log')).open('x') as stream:
            child = subprocess.Popen(command, cwd=ROOT, env=env, stdout=stream,
                                     stderr=subprocess.STDOUT, start_new_session=True)
            result['pid'] = child.pid
            high = 0
            while child.poll() is None:
                value = temperature()
                record['temperatures'].append({'time': time.time(), 'check': name, 'cpu_c': value})
                high = high + 1 if value >= 89 else 0
                if high >= 2:
                    result['thermal_abort'] = True
                    result['stopped_groups'] = stop_owned(child)
                    break
                save()
                try:
                    child.wait(timeout=30)
                except subprocess.TimeoutExpired:
                    pass
            result['exit_code'] = child.wait()
        result['elapsed_seconds'] = round(time.monotonic() - start, 2)
        result['summaries'] = [line for line in (OUT / (name + '.log')).read_text(errors='replace').splitlines()
                               if 'ran tests:' in line]
        print(name, result['exit_code'], result['summaries'], flush=True)
        save()
        if result.get('thermal_abort') or result['exit_code']:
            break
    record['sources_unchanged'] = source_fingerprints(ROOT) == record['sources']
    record['runtimes_unchanged'] = runtimes() == record['runtimes']
    record['driver_unchanged'] = digest(Path(__file__)) == record['driver_sha256']
    record['affinity_unchanged'] = sorted(os.sched_getaffinity(0)) == record['affinity']
    complete = len(record['checks']) == len(commands)
    failed = {k for k,v in record['checks'].items() if v['exit_code']}
    identities = all(record[k] for k in ('sources_unchanged','runtimes_unchanged','driver_unchanged','affinity_unchanged'))
    record['all_planned_checks_completed'] = complete
    record['status'] = ('known_native_shape_failures_only_inspect_log' if failed == {'native_enabled'}
                        else 'passed' if not failed else 'failed') if complete and identities else 'failed'
except Exception as error:
    record['status'] = 'failed'
    record['error'] = repr(error)
    raise
finally:
    save()
print(record['status'], flush=True)
raise SystemExit(0 if record['status'] in ('passed','known_native_shape_failures_only_inspect_log') else 1)
