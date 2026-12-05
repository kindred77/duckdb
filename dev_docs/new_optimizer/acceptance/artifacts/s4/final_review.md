# S1–S4 whole-branch independent review

Reviewer: fresh s4_final_review, gpt-6.1-sol/xhigh, read-only. All 75 reviewed source/test hashes matched review_manifest.json. No product edits or builds by reviewer. No Critical findings; four Important findings. No second review is planned; fixes require individual RED→GREEN and whole-suite verification.

1. Important/P1: native sort enforcer only normalized explicitly collated VARCHAR, causing incorrect INTERVAL order and missing other native key normalization/default collations. Parent separately compiled probe_enforcer and confirmed expected 1 month,31 days vs actual31 days,1 month (exit1). Native candidate and extraction must share immutable normalized keys.
2. Important/P2: GET capability gate accepts TableFunctionData without Copy implementation; SELECT name FROM duckdb_settings() LIMIT1 throws internal Copy not supported. Require explicit snapshot copy capability before routing; preserve genuine Copy errors.
3. Important/P2: raw aggregate gate accepts mandatory rewrites that introduce unsupported CTE/DAG shapes; approx_count_distinct+histogram then errors inside CBO. Gate must account for mandatory lowering before entry; full CTE implementation is not needed.
4. Important/P2: fixed StreamingLimit skips native unordered OFFSET warning/error validation. Extract shared validation and reuse it without reselecting algorithm.

Declined to judge:
- Full operator, extension-callback, and table-function coverage: S5. Admitted unsupported inputs are covered by2–3.
- Full TopN competition and expanded spill/parallel recipes: outside finite S4.
- Performance calibration, measured aggregate slowdown and default-on readiness: S6.
- Actual multi-host execution: nativeH=1 runtime; distributed work deferred.

Parent grading: all four Important findings accepted after checking native sources and adding reproductions. No Minor findings to defer. S4 remains incomplete until fixes and final verification.

## Fix-pass evidence (pending whole-suite terminal)

- Four regressions observed RED first: review_client_red.log (two failures), review_ordering_red.log (INTERVAL values reversed), review_limit_red.log (expected warning error instead succeeded).
- Current targeted GREEN:9client/80assertions,1normalized-key/136assertions,1physical SQL/40assertions.
- SupportsCopy explicitly gates opaque table bind data; TableFunctionData defaults false, native TableScanBindData opts in; no copy exceptions swallowed.
- Mandatory aggregate rewrite callbacks not registered in finite S4 route old before CBO; native mandatory lowering remains intact on that old path.
- Provider binds native normalized keys for actual types, stores them in immutable recipes, and extraction only copies/remaps the synthetic ColumnBinding. Provider/Core validate default collation identity. Function work is included in native sort costs.
- Shared native ValidateLimitOffsetOrder preserves the old warning/error contract independently of fixed streaming-limit construction.
- Current fullCBO202/3905 GREEN; warnings-config SQL3/170 GREEN; compiler dependency audit17/17passed. Final full-default verification remains pending review_verification.json.

## ABI correction during fix verification

First full default run failed5 tests withSIGSEGV despite CBO202/3905 and warning-config SQL3/170 passing. The reproduced batch crashes after loading an existing extension; individual grammar/ART checks pass. Adding FunctionData::SupportsCopy changed its existing vtable ABI. That attempt is withdrawn: function.hpp is byte-identical to HEAD, and TableScanBindData has no added virtual override. New capability is an ABI-neutral static TableScanFunction::SupportsBindDataCopy check against native scan callback identities; unknown bind data functions are routed old before CBO, genuine Copy errors are not caught. Current rebuild27340 and final validation remain pending. Original failed review_verification.json is retained.

## Final disposition

All four Important findings are fixed with recorded RED→GREEN regressions and full default suite9486passed/218skipped19partial (126s), CBO202/3905, warnings SQL3/170. Final evidence: review_final_verification.json passed, unchanged source+unit hashes. ABI-safe replacement batch9passed/139assertions, one environment skip. The attempted FunctionData virtual capability is withdrawn; final code uses the static native scan callback registry only. Compiler dependencies18/18 and ABI scope passed. No Critical findings, no deferred Minors. Reviewer declined-scope items have explicit parent Rulings in s1_s4_progress.md. Single fresh review completed; fixes verified by tests, no redundant re-review.
