# Aggregate fixed-plan ranking evidence

Baseline: `6f3041ae7ef86de776b49be84557b743c2bd436a`. See [scope and conclusions](../../../../alignment/a5/aggregate/aggregate_ranking.md).

Run the archive verifier from any directory:

```bash
python3 dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_aggregate_ranking_v1/verify.py
```

This verifies archived checksums, the original frozen input mapping, ABBA sequence, every sample, completion counts, negative controls, and recomputes all twelve pair rankings. It does not execute DuckDB or establish portable runtime reproduction.

`probe.cpp`, `probe.d`, `frozen_protocol.json`, `protocol_draft.json`, `analysis.json`, `compile3/`, `preflight2/` and `measure/` retain their original bytes. The successful final compile is `compile3`; earlier compiler errors during harness authoring are not behavior RED evidence. No binaries are archived. The compiler command, complete 20527-path worktree source manifest, library and probe hashes are recorded. The source manifest includes pre-existing user modifications; the commit alone is insufficient to reconstruct the measured tree.

`frozen_drivers/*.py.txt` preserve the exact historical driver bytes and names before timing. They have the original workspace-relative scratch paths, so they are evidence rather than portable commands to invoke in this archive. For a fresh rerun, restore the scripts (removing `.txt`) and `probe.cpp` at the documented scratch location in a separate prepared environment, compile against its matching DuckDB library, run preflight2, freeze a new protocol with measure.py, and then analyze. Output directories must be new; never overwrite this archive or an existing run. Those new measurements belong to their new source/runtime identity, not to this frozen protocol.

`evidence_sha256.json` binds the copied raw inputs/results and formatted archive verifier. `verify.py` validates those bytes and explicitly identifies the two non-archived binary inputs. `result.json` records current-source validation separately; no full CBO, default/config, resource or performance acceptance is implied by this evidence slice.
