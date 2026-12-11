# Scope before isolated Memo validation

Only memo.cpp and cbo_memo.cpp form this implementation slice. Five pending mapped-filter/native-property changes are preserved in pending_mapped_work with hashes and temporarily restored to the published baseline, so the independent Memo fix can be validated and published promptly. No user-owned work parked or changed. Whole A5/A6 scope remains active.

Reference: current local GPORCA FRehash / MoveDuplicateGExpr, hashes in reference.json. Minimal actual RED: both parent merge orders expose two congruent logical members rather than one; original IDs/bindings remain valid.

Final controls: four merge/order combinations, retain nonidentity requested slot mappings, preserve the canonical representative and stable IDs, execute both exported groups (8 complete one-row results with exact column counts). Existing alias/cycle/binding/filter closure tests and strict original Q16 quota/pruning/fixed-replay gate. Six public SQL files default and five configs. One full CBO run because Memo membership/index affects all operator families. Original manual CBO DISTINCT/AVG assertions retained; only their exact pre-existing failed files are allowed and detailed failures must be inspected. No allunit/default-product/platform completion claim.

Frozen all-source and 10 explicit runtime files/mutation tokens; original-work290 hashes unchanged. No test retries or concurrent heavy tasks. Scoped formatting and commit/push after green applicable gates; source/current remote identity checked. Reapply pending owned five-file slice after publication and resume its remaining strict budget/candidate work.
