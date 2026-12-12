# Filesystem ABI integration validation

The six requested targets rebuilt successfully at -j1 after merging 0e4ba13452d (BaseFileSystem virtual layout and DiskSpaceInfo changes). Source20536/runtime10 identities remained stable throughout validation; the original290 unrelated files are byte-exact. identity.json records the source-manifest digest and runtime hashes; source_delta.json retains the merge reconstruction evidence.

Filesystem72 and focused45 tests passed. Seven public SQL files passed under default settings and five configurations, with zero skips. Full CBO749 passed/1 known Q16 budget failure/0 skipped in191s. The four failure checks remain cbo_optimizer.cpp3769/3770 under both pruning modes. DISTINCT22 passed/1 original431 failure; AVG0 passed/1 original38 failure. Statements after failed SQL assertions are not covered. Raw phase logs and exact commands/results are retained under tests/.

This is scoped integration evidence, not all-green acceptance. No RocksDB-specific platform test claim is made. Q16 original300000 budget, DISTINCT/AVG plan gates and full Tasks8-10/A5/A6 remain open. A later remote storage-test update is a separate integration epoch.

The two SQL failure logs containing whitespace in rendered source excerpts are stored as lossless tests.log.gz files; decompression restores their exact original bytes.

Later remote b958a8d5504 was merged conflict-free at ef06d823564. Its three source-path changes are confined to unconfigured RocksDB tests. The same six-target dry run reports no work; runtime10 and original290 remain byte-exact. latest_remote_identity.json records the separate source20537 epoch and delta. No new RocksDB runtime acceptance is inferred.
