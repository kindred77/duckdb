# Inline checks

- Columns formerly assigned owner type[i] to requested slot map(owner,requested)[i]. New layout reads type[map(requested,owner)[slot]], the inverse permutation. Canonical owner directly borrows snapshot types. Original raw bindings are never rebound to canonical coordinates.
- Actual child collation mismatch is still checked with EqualsIncludingCollation in MemoExpressionHandle. No use of coarse original Group.types; no added persistent cache, no new Memo state layout.
- Read view is synchronous and valid until Memo mutation, same borrowing boundary as existing snapshot/original bindings references. No retention in recipes or selected CostContexts.
- Owned output vector entries remain one work.Step each; real alias mapping retains GetGroupSlotMapping checkpoints. Type validation remains charged. No budget constants changed.
- Existing selected statistics/finalization algorithms and layout mapping outside logical Columns are untouched.
- Final whole goal review is deferred until1–6 truly complete. This slice does not close unified native adaptation or normalize generated binding histories.
