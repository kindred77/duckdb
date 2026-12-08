# Optional Rocks storage backend — Base file stage

Enable `BUILD_YIHUDB_ROCKS_STORAGE=ON` in a native DuckDB build. The default is OFF. The selected `rocksdb` extension is built separately from the native backend; it is not linked into the host by this option.

The extension provides build integration, reusable value contracts and an internal immutable Base file reader/writer that consumes native DataChunks. **It does not yet register a SQL storage type.** Loading it does not make `ATTACH ... (TYPE rocksdb)` available. Delta transactions, catalog and DML remain subsequent tasks in [the storage plan](../../dev_docs/yihudb_migration/storage_plan.md).

Build actual targets `rocksdb_loadable_extension` and `yihudb_rocks_tests_loadable_extension`, plus the native `shell` and `test_loadable_extension` needed by the repository runner. Existing enabled bundles in the same build must also match the host's source version.

```text
python <build>/test/unittest.py --list-tests "[rocks_contracts]"
python <build>/test/unittest.py "[rocks_contracts]" "[rocks_dependency]" --workers 1
python <build>/test/unittest.py "[rocks_base]" "[rocks_chunk]" "[rocks_durability]" --workers 1
```

The dependency tests create their own data through DuckDB's existing test directory helpers. They exercise real RocksDB atomic CF batches, native snapshots, bounded namespace iteration, durable clean reopen, UTF-8 paths and actual LZ4-compressed SSTs. They are not evidence of an implemented SQL transaction manager, process-crash recovery, host resource accounting or storage performance.

RocksDB production sources are pinned in `third_party/rocksdb/SOURCE_MANIFEST.json`; there is no nested Git repository or external vcpkg binary dependency. The source retains complete Apache/GPL and LevelDB/range-tree notices; the Apache alternative is available in those dual-license carriers. The build uses target-level C++20, the host CRT and RTTI; it does not change the host's language standard.

The native Parquet extension and this backend share the existing namespaced DuckDB LZ4 implementation. Fast/default/non-positive LZ4 compression levels are available. The absent HC encoder, including positive levels which select it, must be rejected rather than silently substituting uncompressed output; bottommost/per-level and builtin Blob settings use the same validation. Compatible LZ4 decoding remains available. No second LZ4 copy, OpenSSL wrapper, allocator, filesystem or test framework is introduced.

See [storage contracts and reuse audit](../../dev_docs/yihudb_migration/storage_contracts.md) for Base container v1, stable row incarnation, canonical binary keys, Delta range layout and future node boundaries. Native Windows evidence does not establish Linux or distributed support.

Base file callers supply the expected rowset/layout and absolute row range from their manifest. Readers validate projected coverage and return an independently owned/pinned DataChunk only after all selected columns succeed. File creation is exclusive; unfinished private files are cleaned by their owner. `Finish` syncs the file and relevant directories before returning a prepared reference. Only a durable commit, or an uncertain commit that may own the file, may call `Retain`. The caller must establish a durable catalog root, and its database/filesystem must outlive readers and private owners. Missing filesystem durability or disabled fsync is rejected.

Base payloads and output vectors use the host BufferAllocator. Bounded metadata has a separate conservative reservation (default 4 MiB per live writer/reader), not a claim of equivalent RSS. See [S2/S3 progress and limits](../../dev_docs/yihudb_migration/storage_s2_s3.md).
