# Optional Rocks storage backend

Enable `BUILD_YIHUDB_ROCKS_STORAGE=ON` in a native DuckDB build. The default is OFF. The selected `rocksdb` extension is built separately from the native backend; it is not linked into the host by this option.

The extension registers the `rocksdb` SQL storage type. Each attached catalog owns one RocksDB Delta database and references independent immutable columnar Base files. Persistent catalog metadata, primary-key state, deletes, manifests and commit receipts share the Delta atomic domain. DuckDB provides SQL binding, expressions, joins and aggregation; this backend supplies native DataChunks.

Active Rocks catalogs in one DuckDB instance share the original native cache, write-buffer manager and IO limiter. The original native provision is charged once through DuckDB's BufferManager and released with the last owner, including retained write leases. Persistent deletes use the original portable bitmap, merge operator and debt policy in the catalog transaction; scans and maintenance read its snapshot and fixed private overlay. Production writes use original native admission before consuming prepared ownership; iterators retain original permits until destruction. Foreground Rocks and external Base IO share the original limiter. Complete maintenance scheduling/cancellation/shutdown and further design corrections remain active work in the [migration tracker](../../dev_docs/yihudb_migration/主跟踪文档.md).

```sql
LOAD '<build>/extension/rocksdb/rocksdb.duckdb_extension';
ATTACH './analytics.rocks' AS analytics (TYPE rocksdb);
CREATE TABLE analytics.main.events(id BIGINT PRIMARY KEY, value DOUBLE, note VARCHAR);
INSERT INTO analytics.main.events VALUES (1, 10.5, 'first');
INSERT INTO analytics.main.events VALUES (1, 20.5, 'updated')
    ON CONFLICT(id) DO UPDATE SET value=excluded.value, note=excluded.note;
BEGIN;
UPDATE analytics.main.events SET value=value+1 WHERE id=1;
SELECT * FROM analytics.main.events;
ROLLBACK;
DETACH analytics;
```

Current storage types are BIGINT, DOUBLE, BOOLEAN and VARCHAR, with one explicit non-null BIGINT or VARCHAR primary key. VARCHAR primary keys retain their raw bytes and are limited to 1024 bytes. Missing columns use native default expressions or NULL. Ordinary INSERT SELECT, UPDATE FROM, DELETE USING, ON CONFLICT and supported native MERGE actions use the same transactional write path. Unsupported types, composite or missing keys, Rocks CTAS, RETURNING, generated columns, arbitrary ALTER and additional constraints are rejected explicitly. Native DuckDB tables retain their own capabilities.

Delta updates use one accumulated page at each fixed group/column/chunk key. A transaction merges the page visible to its snapshot before replacing cells; RocksDB snapshots preserve older versions. The complete encoded page is subject to the tablet's persisted page limit. Maintenance rejects publication after its input table or manifest changes.

Transactions use snapshot isolation and read their earlier statements' writes. A failed multi-chunk write publishes no partial result; explicit failed transactions require ROLLBACK. Statements in joined/inherited connections share one transaction writer admission, while readers retain a fixed statement overlay. Waiting checks cancellation/deadlines; a nested write that would wait on its own executing statement is rejected. Transaction writes are bounded, with no automatic chunk commits or unlimited spill. Cross-catalog writes retain DuckDB's existing restriction.

READ_ONLY attachments do not initialize missing directories or mutate data files. Opening requires an exclusive lease on the existing native LOCK file; multiple independent read-only instances and read-only filesystem mounts are not supported by this contract. Old or unknown formats fail closed and preserve the directory.

The current development catalog marker and column-coverage manifest use version 2. Earlier development catalogs are rejected before opening RocksDB; there is no automatic migration. Snapshot descriptors and Base file containers retain their version 1 encoding.

Default commits sync the native WAL after prepared Base files and required directories are durable. An I/O failure can report UNKNOWN with a transaction ID; preserve the directory and resolve the durable receipt rather than blindly retrying. The storage maintenance API can prepare selected column/range Base compaction and atomically publish references with absorbed Delta deletion. It preserves newer writes and rejects competing manifest publication. Fully covered files are retired in the same batch; bounded reclamation checks snapshots, pins, current references and physical file identity. DROP cleanup, unpublished/UNKNOWN orphan reclamation, automatic scheduling, complete maintenance/resource acceptance and real process-crash recovery remain active [S6 work](../../dev_docs/yihudb_migration/storage_s6.md). Scanning is currently single-worker; parallel and complete workload performance acceptance remain S7 work.

Build actual targets `rocksdb_loadable_extension` and `yihudb_rocks_tests_loadable_extension`, plus the native `shell` and `test_loadable_extension` needed by the repository runner. Existing enabled bundles in the same build must also match the host's source version.

```text
python <build>/test/unittest.py --list-tests "[rocks_contracts]"
python <build>/test/unittest.py "[rocks_contracts]" "[rocks_dependency]" --workers 1
python <build>/test/unittest.py "[rocks_base]" "[rocks_chunk]" "[rocks_durability]" --workers 1
```

The tests generate their own data through DuckDB's existing helpers. SQL tests under `test/sql/rocksdb` and `[rocks_dml_identity]` cover native SQL/transactions and shared statement ownership. When programs are enabled, `[rocks_mysql]` exercises the same backend through real MySQL loopback connections. Dependency-only tests do not substitute for these SQL, resource or recovery checks. Current evidence and remaining scope are in [the migration tracker](../../dev_docs/yihudb_migration/主跟踪文档.md).

RocksDB production sources are pinned in `third_party/rocksdb/SOURCE_MANIFEST.json`; there is no nested Git repository or external vcpkg binary dependency. The source retains complete Apache/GPL and LevelDB/range-tree notices; the Apache alternative is available in those dual-license carriers. The build uses target-level C++20, the host CRT and RTTI; it does not change the host's language standard.

The native Parquet extension and this backend share the existing namespaced DuckDB LZ4 implementation. Fast/default/non-positive LZ4 compression levels are available. The absent HC encoder, including positive levels which select it, must be rejected rather than silently substituting uncompressed output; bottommost/per-level and builtin Blob settings use the same validation. Compatible LZ4 decoding remains available. No second LZ4 copy, OpenSSL wrapper, allocator, filesystem or test framework is introduced.

The original portable Roaring position codec uses the original backend's CRoaring 4.3.5, built from the production sources under `third_party/roaring` with the host CRT. Its full Apache-2.0/MIT license and source hashes are retained there. This dependency is enabled only with the Rocks backend. The original delete bitmap's persistent consumers and per-tablet merge policy are connected; obsolete Delta tombstones are rejected. Catalog format v5 refuses previous development directories before native open and preserves their files.

See [storage contracts and reuse audit](../../dev_docs/yihudb_migration/storage_contracts.md) for Base files, stable tablet/rowgroup/ordinal positions, delete bitmaps and the original Delta page format. INSERT appends Base; Delta stores column updates. Native Windows evidence does not establish Linux or distributed support.

Physical locations use tablet, rowgroup and group-local ordinal. Group IDs are not reused; full groups seal and new inserts allocate a new group. Column maintenance preserves positions and advances the manifest. A position-changing rewrite must create new groups and publish its index changes atomically. The default group row limit is 65,536, inherited from the former backend; it is not a performance acceptance claim.

Base file callers supply the expected rowgroup and absolute group-local row range from their manifest. Readers validate projected coverage and return an independently owned/pinned DataChunk only after all selected columns succeed. File creation is exclusive; unfinished private files are cleaned by their owner. `Finish` syncs the file and relevant directories before returning a prepared reference. Only a durable commit, or an uncertain commit that may own the file, may call `Retain`. The caller must establish a durable catalog root, and its database/filesystem must outlive readers and private owners. Missing filesystem durability or disabled fsync is rejected.

Base payloads and output vectors use the host BufferAllocator. Bounded metadata has a separate conservative reservation (default 4 MiB per live writer/reader), not a claim of equivalent RSS. See [S2/S3 progress and limits](../../dev_docs/yihudb_migration/storage_s2_s3.md).
