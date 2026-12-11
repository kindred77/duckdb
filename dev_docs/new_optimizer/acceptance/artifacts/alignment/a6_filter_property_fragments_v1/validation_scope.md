# Read-only native filter property fragments

Scope: NativeFilterProperties header/implementation and its existing full locality fixture. The original five pending mapped-filter/interner files were saved including the new RED test block, then restored to published HEAD. Only the fragment reuse and bounded true/false implication checks are included in this independent validation.

Baseline profiling at the mapped preparation source epoch: complete457897work117groups321expressions80contexts, cost164.77211914062499; maximumCollectdepth5, FindInputFilterdepth0. CopyExpression2124calls109751GENwork. Exact repeated implication294calls18530work; not the dominant source. Scratch reuse prototype371892work with identical graph and cost; strict300000stillfails. Those counts are diagnostics, not performance acceptance or a final product gate.

Production fragments are private to one NativeFilterProperties, keyed by raw group plus expression, and cleared on Memo version change. Existing read consumers copy their result expressions; they never rewrite the retained fragment. Cold copies and warm lookup are budgeted; no partial failed copy enters the cache. No static/global production cache, no predicate-result cache, no cross-version reuse, no new pruning, changed quota or cost coefficient.

Actual RED runs with pending mapped files present: the custom16work scope catches duplicate adapter copies for true and false implication. Final independent validation parks pending preparation and runs the same contract plus all existing raw mapping/alias/merge/type/cancellation/partial publication controls, original Q16bothpruning/fixedroot, sixSQL default+fiveconfigs and complete CBO. Original DISTINCT431 and AVG38 stay active. FullTask8-10 and clean committed tree/resources/performance are not closed.

References bind the actual read-only native traversal and adapter methods from the local DuckDB tree; no upstream GPORCA version or verbatim property implementation equivalence is claimed.
