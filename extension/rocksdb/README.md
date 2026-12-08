# Optional Rocks storage backend — contract/dependency stage

Enable `BUILD_YIHUDB_ROCKS_STORAGE=ON` in a native DuckDB build. The default is OFF. The selected `rocksdb` extension is built separately from the native backend; it is not linked into the host by this option.

At this stage the extension provides build integration and reusable value contracts. **It does not yet register a SQL storage type.** Loading it does not make `ATTACH ... (TYPE rocksdb)` available. Base file I/O, Delta transactions, catalog and DML are subsequent tasks in [the storage plan](../../dev_docs/yihudb_migration/storage_plan.md).

Build actual targets `rocksdb_loadable_extension` and `yihudb_rocks_tests_loadable_extension`, plus the native `shell` and `test_loadable_extension` needed by the repository runner. Existing enabled bundles in the same build must also match the host's source version.

```text
python <build>/test/unittest.py --list-tests "[rocks_contracts]"
python <build>/test/unittest.py "[rocks_contracts]" "[rocks_dependency]" --workers 1
```

The dependency tests create their own data through DuckDB's existing test directory helpers. They exercise real RocksDB atomic CF batches, native snapshots, bounded namespace iteration, durable clean reopen, UTF-8 paths and actual LZ4-compressed SSTs. They are not evidence of an implemented SQL transaction manager, process-crash recovery, host resource accounting or storage performance.

RocksDB production sources are pinned in `third_party/rocksdb/SOURCE_MANIFEST.json`; there is no nested Git repository or external vcpkg binary dependency. The source retains complete Apache/GPL and LevelDB/range-tree notices; the Apache alternative is available in those dual-license carriers. The build uses target-level C++20, the host CRT and RTTI; it does not change the host's language standard.

The native Parquet extension and this backend share the existing namespaced DuckDB LZ4 implementation. Fast/default/non-positive LZ4 compression levels are available. The absent HC encoder, including positive levels which select it, must be rejected rather than silently substituting uncompressed output; bottommost/per-level and builtin Blob settings use the same validation. Compatible LZ4 decoding remains available. No second LZ4 copy, OpenSSL wrapper, allocator, filesystem or test framework is introduced.

See [storage contracts and reuse audit](../../dev_docs/yihudb_migration/storage_contracts.md) for Base container v1, stable row incarnation, canonical binary keys, Delta range layout and future node boundaries. Native Windows evidence does not establish Linux or distributed support.
