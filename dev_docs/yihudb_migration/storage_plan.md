# Base文件与Delta RocksDB迁移实施计划

2026-12-13退出门核对：编号2/3/4/5的当前Windows实施及控制已具独立证据，完整RG列fold已按用户确认改为单RG单文件并复制未更新列；本计划下方旧笼统checkbox不能用来重复触发已证测试。原facts Capture/Archive/import/replay消费门已核对完成；原OperationId/显式维护边界已获用户确认、并行SQL明确后置；原接口实现及受影响Windows控制已完成；后续最终综合交付均以[主跟踪当前面板](主跟踪文档.md)及[本次逐项核对](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_2345_requirements_audit.json)为准。未关闭整个S6/S7，未测试范围不冒称完成。

2026-12-13现行执行口径：按主跟踪C1—C8及已确认T0—T9迁移原已实现能力。本文旧阶段计数保留各自源码身份，不能覆盖最新原设计纠正；下方公共身份/Delta/S6接口已同步当前实现。原真实并行SQL source未完成，用户已确认另立后续任务；不将它视为已实现能力缺失，本轮继续原已实现能力迁移及整体S6/S7受影响验收。

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans or the user-selected superpowers:subagent-driven-development. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 在当前DuckDB原生SQL/执行器下实现Base不可变文件、Delta RocksDB、同catalog事务和有界维护。

**Architecture:** 每attached catalog独占一个物理Delta DB，table/tablet以namespace隔离；本地catalog、PK/删除/可见版本/收据/manifest与Delta同批提交。文件先可靠持久化再发布，快照固定manifest及Delta视图，逻辑compaction直接生成新Base。

**Tech Stack:** 当前DuckDB Catalog/TransactionManager/scan/sink、DataChunk/Vector、FileSystem/缓冲/压缩、迁移RocksDB/codec/bitmap/预算原语；目标级C++20，Catch bundle/sqllogictest。

**Spec:** [design.md](design.md)§5—8/10、[用户已定口径](decisions_and_open_items.md)、[总体计划](implementation_plan.md)。

## 当前执行任务及完成状态（2026-12-13）

1. 已完成当前Windows补证，见acceptance/storage_pipeline_exit_checkpoint.json：S7现有验收要求的原生后端对照与供数/预置计算/连续链路分解；先审计既有控制，只补缺失窗口。storage_sql_layout_cost_checkpoint的两侧都是Rocks布局，不能当作原生后端基线。
2. 已按design.md第10节汇总整个迁移的八类退出门；原已完成证据直接引用，新增窗口独立记录，既有失败不改写或合并计数。作者自行核对，遵守用户不使用代理的要求，不宣称独立审查。
3. CBO预算/SAMPLE等归独立优化器专项；真正并行SQL及已明确的平台/复制/软延迟等保持后置。编号2/3/4/5必需待办仍为零。

执行细则：本轮先核对既有test_catalog_scan.cpp、test_scan_cursor.cpp及SQL测试中的生成数据、RunQuery/Execute、profile和全值oracle，复用当前Catch/runner，不搬旧工具、不新建性能框架。性能窗口开始前固定数据、维护状态、源码/二进制和计时边界；记录准备与查询窗口，供数计数不冒充全引擎I/O，宿主预留不冒充RSS。没有实际对照前不勾选下方S7性能项，不为文档排序重跑已证矩阵。

### P0/P1本轮验收步骤

- [x] 在test/rocksdb/test_catalog_scan.cpp新增隐藏验收用例[rocks_pipeline_cost]，登记现有bundle。沿用自定义Rocks attach以冻结自动维护窗口，显式FlushBase/fold/rewrite使用生产事务。数据532,480行（默认RG跨界），BIGINT PK及64字节VARCHAR；线程1，默认优化器计时，CBO额外做功能对照。
- [x] Rocks与原生内存表由相同range表达式独立生成；clean/sparse/dense/hot/delete/维护阶段逐行全值对比，原SQL事务持旧快照跨改写。直接cursor供数和SQL三路径（Rocks、原生表、预载ColumnDataRef）分别计时并校验，准备/预载/oracle不计入窗口。
- [x] 每阶段预热后平衡路径顺序；记录完整样本、cursor逻辑工作和当前进程资源（独立于宿主预留），不由墙钟差相减推断算子时间，不宣称原生内存表等于磁盘冷态。先发现精确selector再运行；只有该测试、必要扫描/SQL消费者及实际依赖闭包，不跑全领域。
- [x] 逐门汇总design.md第10节八类退出条件，检查证据源身份与边界；既有失败和后置项单列。验收自身无生产代码可作RED；若发现产品缺陷则另存真实RED→GREEN，不用故意错误oracle制造RED。
- [x] 格式化、差异/证据核对、当前分支显式提交push；只在P0/P1全部必要要求有证据后关闭本目标。未测平台/真正并行SQL/CBO独立问题不扩成新设计。

本轮结果：最终性能1通过/82秒/140观测与整合后消费者11通过/10秒分别计数，401冻结输入；八类退出门、现状性能差距及后置范围见[当前Windows退出门核对](acceptance/storage_migration_exit_review.md)。本轮验收任务完成，下面旧S6/S7 checkbox保留原范围，不能据此重复已证矩阵；真实并行和未测范围继续后置。

## Global Constraints

继承总体计划全部约束：Base仅文件、Delta仅RocksDB无封存文件、同catalog本机原子域、SI+读己之写/默认持久、无FE施工、无旧数据/测试工具迁移、首批四类型/两种显式单列PK、保留原生存储与CBO主线。每个新机制先审计DuckDB/旧存储已有能力；不新增第N套allocator/FileSystem/表达式/测试框架。

## Review Focus

- 2026-12-09新增P0前置：按[最新定位合同](storage_contracts.md)沿用tablet/rowgroup/ordinal；旧S1—S5勾选仅代表原实现阶段证据，不能代替新模型的验收。

- Base先写成而DB提交失败/UNKNOWN：S2/S3/S6验证引用、孤儿回收与恢复，不靠“写失败”等于未提交。
- 元数据读取与Delta snapshot不一致：S3/S4固定同一native snapshot/manifest，跨表验证。
- 布局变化/PK删除再插入：S1/S3/S5验证已发布group/ordinal不可重绑、删除重插分配新位置及旧目标拒绝；回滚未发布分配沿原head恢复。
- 长快照/维护/新Delta交错：S6验证已吸收范围、GC安全和并发写不被删除。
- 物化输出、缓存/租约提前释放、持续写入超过维护吞吐：S2/S6/S7验证真实DataChunk、资源上限和进展。

## 文件边界与公共类型

仓内`extension/rocksdb`根CMake及入口`rocksdb_extension.cpp`，适配头位于`include/duckdb/rocksdb/`，实现按`catalog/`、`transaction/`、`storage/`、`io/`和`execution/`分组。迁入的codec/Delta/bitmap/maintenance内部代码可在`storage/`继续拆分，不迁旧bench/tests或全部storage_common。

新SQL适配类命名RocksCatalog/RocksSchemaEntry/RocksTableEntry/RocksTransactionManager/RocksTransaction；在duckdb命名空间内遵循现有继承合同。内部值类型放`duckdb::rocks_storage`，不跨接口暴露rocksdb::DB指针。公共值类型先在S1定稿：CatalogId/TableId/TabletId、SchemaVersion/ManifestVersion/CommitVersion（uint64）、RowIdentity（临时目标的catalog/table/编码PK；持久索引仅group/ordinal）、BaseFileRef（逻辑ID、相对定位、长度/校验/格式）、SnapshotDescriptor（manifest/commit/schema版本）。

### S1：复用审计、文件/Delta合同与依赖闭包

**Files:** `dev_docs/yihudb_migration/storage_contracts.md`、`source_manifest.json`；`extension/rocksdb/{CMakeLists.txt,rocksdb_extension.cpp}`、`include/duckdb/rocksdb/storage_contracts.hpp`；`third_party/rocksdb`源码/许可/来源清单；`test/rocksdb/CMakeLists.txt`、`test_storage_contracts.cpp`。修改extension配置接入和test/CMake受开关控制的子目录，不修改优化器规则。

**Interfaces:** `RowIdentity`可编码/解码且不等于物理地址；`SnapshotDescriptor`不含指针；`BaseFileRef`携带完整性/格式信息；`CommitOutcome {COMMITTED, REJECTED, UNKNOWN, transaction_id, commit_version}`。后续任务只依赖这些值合同，不私自增加全局registry。

- [x] 在合同文档逐项审计旧storage/src、storage_common与DuckDB的FileSystem/列段编码/压缩/allocator/buffer、CRoaring、lz4、crypto；说明直接复用/扩展/不能复用的证据。比较旧codec封装、原生列段可拆部分和Parquet读写，选择支持独立读/投影/校验及列段替换的Base容器；首个新容器版本固定为1，不读旧开发格式。
- [x] 按原设计纠正Delta：固定4096行范围累计列页，跨提交保留未修改行；按table/tablet/rowgroup/列序号/chunk定位，复用原编码与真实合并主体。删除每行operation、独立rowset/layout epoch和生命周期列；发布后位置保持不变，改变位置由重写生成新group并原子更新PK。当前Windows证据见[固定累计页](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_original_fixed_delta_checkpoint.json)及主跟踪C2/C7。
- [x] 原生合同验证命名空间、紧凑group/ordinal定位、临时SQL目标、反向/溢出/未知版本拒绝及SnapshotDescriptor编码不含本地地址；删除重插的新位置/旧目标与回滚未发布位置复用见C7生命周期证据，不恢复独立incarnation字段。
- [x] 提取RocksDB实际编译源、cmake/build必需输入及完整许可，保留原dd25101f来源和修改清单，无.git/示例/旧产物；统一CRT/RTTI和LZ4，禁全局FORCE污染其他扩展。必要依赖单独明确，不读取E盘库/头作为产品依赖。
- [x] 构建rocksdb扩展及`yihudb_rocks_tests_loadable_extension`，运行`[rocks_contracts]`并检查开关OFF的原生配置不需新依赖；显式提交S1。此时未承诺ATTACH/SQL可用，不能把扩展加载smoke当存储完成。

**当前Windows验收：** 三项交付完成；合并远端CBO后69项原生、7项CLI、2项许可复制及实际扩展加载通过。独立整体审查的Blob能力校验问题已RED→GREEN修复并复核。见[验收记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_s1.json)与[审查报告](acceptance/storage_s1_review.md)。S2—S7未完成，未宣称SQL后端或性能验收。

### S2：不可变Base列式文件与DataChunk边界

**Files:** `io/base_file.cpp`、`storage/base_codec.cpp`、`include/duckdb/rocksdb/base_file.hpp`、`test/rocksdb/test_base_file.cpp`、`test_datachunk_boundary.cpp`。

**Interfaces:** `BaseSegmentWriter(FileSystem &, allocator, schema, PrivateFileOwner)::Append(const DataChunk &)`同步消费；`Finish()->PreparedBaseFile`返回未发布BaseFileRef及owner；`BaseSegmentReader(FileSystem &, BaseFileRef, projection)::ReadRange(first_row, count, DataChunk &out)`输出独立拥有或明确pin的列批。schema/列ID使用S1合同，不新建业务LogicalType。

- [x] 写`[rocks_base]`和`[rocks_chunk]`测试：四类型/两PK、NULL/空串/长串、flat/constant/dictionary/slice、零批、多个rowgroup/跨页投影，输入复用后输出完整独立；文件末端截断/错误校验/长度溢出/未知版本/晚列损坏不发布半批。
- [x] 先RED，复用S1选定codec与DuckDB当前Vector::Values/Writer，分离文件range读和解码，按需只读投影列元数据。传入DataChunk不逐cell转换旧variant Row，不为普通读无条件Flatten。
- [x] 完成当前平台FileSystem写入/文件sync及目录持久化合同，必要扩展其最小通用能力；private owner析构只清理自己未发布文件，不能删未知目录。尚未持久化的Finish产物不得标为可提交。用测试FS记录/拒绝缺失durability步骤。
- [x] 运行两个tag及相邻Vector/文件控制；计数证明未读未投影列、成功后才发布metrics，记录BufferManager/租约峰值与释放基线。显式提交S2。

**当前Windows验收：** Base/DataChunk/持久化/投影和资源边界已实现，87项原生组合、7项CLI及实际LOAD通过，测试诊断增强后27项存储定向再次通过。见[S2验收](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_s2.json)。S2/S3组合整体独立review在S3结束时执行；Linux/真实断电未验收。

### S3：Delta域、快照与本地原子事务

**Files:** `storage/storage_domain.cpp`、`storage/delta_store.cpp`、`transaction/rocks_transaction.cpp`、`transaction/rocks_transaction_manager.cpp`及相应头；`test/rocksdb/test_delta_transaction.cpp`、`test_snapshot_publication.cpp`。

**Interfaces:** `StorageDomain::Open(path, options)`唯一持DB/CF owner；`CaptureSnapshot()->StorageSnapshot`一次捕获同native snapshot下manifest/Delta；事务`BeginStatement()/Stage(const DataChunk &, MutationKind, column_ids)/FinishStatement()/AbortStatement()`；`PrepareCommit()->PreparedCommit`、`Commit(PreparedCommit &)->CommitOutcome`、`Rollback()`。SQL层的RocksTransaction使用内部事务状态，不另做提交路径。

- [x] 写`[rocks_transaction]`：多DataChunk晚约束/资源失败无可见半写、多语句rollback、按列读己之写/NULL/缺列、跨表/tablet原子性；固定statement overlay防Halloween、PK删除重插不继承旧patch；两个事务固定快照/写写冲突/预算释放。
- [x] 先RED；在事务私有有界列集合/索引中Stage，FinishStatement才对本事务后续语句可见；同CommitVersion下保留操作顺序。复用现有维护/codec准备思想但不立即Install。超限明确失败，不分段自动提交。
- [x] 同一WriteBatch包含Delta/PK/删除/版本/本地catalog/manifest引用/收据；默认sync WAL；不将Base载荷Put进DB、不新建封存Delta文件。Base准备在锁外，提交门校验逻辑/布局版本，状态发布预分配，写失败保留UNKNOWN。
- [x] 写`[rocks_snapshot]`：原子发布前/后manifest与Delta对应；commit结果注入UNKNOWN能按收据确认/阻断；旧snapshot文件pin存活，两个catalog独立实例且无namespace误读。运行两个tag和S2控制，显式提交S3。

### S4：原生catalog与持久DDL/扫描

**Files:** `catalog/{rocks_catalog.cpp,rocks_schema_entry.cpp,rocks_table_entry.cpp}`、`execution/rocks_scan.cpp`及相应头；`test/sql/rocksdb/{attach.test,ddl.test,scan.test}`、`test/rocksdb/test_catalog_lifetime.cpp`。

**Interfaces:** StorageExtension::attach/create_transaction_manager注册`rocksdb`；继承当前Catalog/SchemaCatalogEntry/TableCatalogEntry；GetScanFunction绑定S3快照、S2reader及Delta列范围merge，GetStatistics返回数据来源/版本可信度，不读开发TSV；虚拟RowIdentity列经GetVirtualColumns/GetRowIdColumns交给原生DML。

- [x] 写SQL RED：ATTACH新/重开、显式PK建表、DDL事务内可见/rollback、重复名/不支持类型/无PK/CTAS明确拒绝、原生CTAS对照；schema/tablet/文件身份重开稳定，未知目录fail-closed不修改。
- [x] 接入本地catalog持久化、事务私有DDL和commit发布；不依赖server注册内存表；DROP延迟回收、旧plan/snapshot继续合法。StorageExtension生命周期持有正确shared owner，DETACH期间对象不悬空。
- [x] scan统一Base+Delta+本事务前语句overlay，投影/支持的TableFilter推下、其余原生残余计算；统计与剪枝分别处理陈旧/缺失，避免Base旧边界误裁剪Delta更新值。不把metadata count当向量性能主成绩。
- [x] 运行三个SQL文件及`[rocks_catalog]`，验证默认/CBO入口通过当前Catalog回调，不通过关CBO规避缺口；需要通用callback修复先协调最小公共接线，不重写其规则。显式提交S4。

**当前Windows阶段验收：** I1/I2审查问题已修复，最终定向57项通过、0跳过，见[验收](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_s4.json)。S5/S6继续实施，未宣称完整存储后端或其他平台完成。

### S5：普通SQL写入与upsert

**Files:** `execution/{rocks_insert.cpp,rocks_update.cpp,rocks_delete.cpp,rocks_merge.cpp}`、catalog计划回调接线；`test/sql/rocksdb/{dml.test,transactions.test,upsert.test}`、`test/rocksdb/test_dml_identity.cpp`。

**Interfaces:** PlanInsert/PlanUpdate/PlanDelete/PlanMergeInto仅映射原生已绑定计划；sink消费DataChunk并Stage到S3事务，Finalize不抢先提交。GetStorageInfo真实报告PK唯一约束，原生Binder生成的ON CONFLICT→MERGE走统一动作路径。

- [x] 写SQL RED：INSERT SELECT/UPDATE FROM/DELETE USING及过滤订正、部分列/NULL、同事务多表操作、重复PK、PK改动及重插、ON CONFLICT DO NOTHING/DO UPDATE与EXCLUDED/条件、late失败全部rollback。
- [x] 用S1稳定RowIdentity从原生虚拟列定位目标；表达式/类型转换由DuckDB执行。相同行被多输入命中按原生语义处理，不擅自last-row-wins。未支持形态提前明确拒绝，禁止借用DuckTableEntry错误cast。
- [x] 运行DML/upsert/事务文件和`[rocks_dml_identity]`；增加同statement扫描写入不反馈测试、重排/布局变化仍正确；P3 MySQL服务端以显式ATTACH新后端验证同一路径，不另写SQL执行器。显式提交S5。

**当前Windows阶段验收：** 普通SQL DML/upsert与MySQL同路径已验证，共享事务审查问题已修复，见[S5验收](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_s5.json)。S6/S7继续活跃。

### S6：Base合并、回收、资源与故障恢复

- [x] P0-1当前Windows定位收敛切片：恢复tablet/rowgroup/ordinal，复用持久发号并实现多group追加/封存，统一codec及读写/维护/回收/恢复消费者，删除旧rowset/epoch类型和可变布局API；显式格式升级/打开前拒绝旧目录。多group同ordinal、PK重插、不复用、旧prepared/快照/UNKNOWN及真实SQL跨组验证通过，见[检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_rowgroups_checkpoint.json)。位置重排/split未实现，不冒称验收；S6其余项目保持未勾选。

**Files:** 当前实现位于`storage/{storage_domain.cpp,storage_data.cpp,base_maintenance.cpp,reclamation.hpp,native_resources.cpp}`及既有Base文件/资源原语；控制在`test/rocksdb/{test_delta_transaction.cpp,test_scan_cursor.cpp,test_wal_faults.cpp,test_native_resources.cpp}`和现有Rocks SQL文件，不新增计划占位模块。

**Interfaces:** 已有`StageCompaction/StageNextCompaction`、`StageBaseFlush/StageDueBaseRelocation/StageBaseRelocation`复用同一`PrepareCommit/Commit`；`Reclaim(max_records)`沿有界退休队列并检查snapshot/file pin/持久归属，不能仅凭路径或缺引用删文件。独立`ReclaimNative(options)`复用原RocksDB有界SST闭包与session/seed续传、取消及恢复栅栏，不代替Base GC；原显式维护请求/等待/停止入口已按确认边界实现并完成当前Windows控制。保持位置的列fold与分配新RG的行rewrite共用原算法；资源owner向宿主预留一次，子请求不双算。

- [ ] 写`[rocks_compaction]`：完整RG单文件fold复制未更新列但只吸收选中Delta、并发新Delta保留、源RG退役或manifest变更拒绝旧prepared结果、旧snapshot读到旧值/旧文件仍在、释放后回收、删除与PK重插；Rocks LSM compaction本身不冒称折入Base。
- [ ] 先RED；固定版本/范围准备Base，在同DB原子发布新manifest及被吸收范围；合并债务统计字节/密度/读merge成本/年龄，策略成本从计数校准，维护线程有配额、背压与shutdown join，不循环忙等。
- [ ] 用现有debug filesystem/test bundle fault点测试文件durability前/后、DB提交前/后、内存catalog发布前/后、UNKNOWN和重开；清楚区分错误注入与真实进程崩溃证据，必要子进程fixture在当前C++测试内实现，不搬旧脚本。有效引用文件缺失应fail-closed，孤儿只清理确认未引用对象。
- [ ] 写`[rocks_resources]`：cache/WBM/headroom owner一次预留、scan/txn/maintenance子限额/取消、pinned输出/长快照保留、持续写入超过合并吞吐有界背压且其他会话进展；没有硬保证的native/RSS成本明确记录。
- [ ] 运行三个tag和long_snapshot SQL/相邻事务，记录D盘当前环境墙钟/资源和恢复范围。显式提交S6，其他平台仍未验收。

### S7：真实向量链路及组合交付（新增并行source已确认后置）

**Files:** `execution/rocks_scan.cpp`、既有`test_scan_cursor.cpp/test_catalog_scan.cpp`与Rocks SQL文件及专项acceptance；不将尚不存在的计划文件当已落地消费者。以下真实多worker与唤醒两项仍未完成，用户已确认另立后续任务；原范围/预付/single-local/指标迁移已有独立证据。

**Interfaces:** 复用原生global/local TableFunction及任务调度，基于S3同snapshot的rowgroup/页范围；多local共享scan预留/单任务峰值租约，指标按source汇总。无自建线程池或进程内指针跨节点计划合同。

- [ ] 写`[rocks_parallel]`：1/2/4线程全值/类型一致、不漏重、单大group/大页/偏斜、紧预算单worker保底、取消/唤醒、错误共取消和输出pin；实际并行未接好前MaxThreads不宣称多线程。
- [ ] 先RED再接原生调度/旧范围及预付容量机制，避免复制旧GPORCA ScanReadMode；所有同族自动受益。按列批读取Delta范围，不逐行点Get；真实DataChunk通过原生表达式/过滤/agg/join/order/window。
- [ ] 用SQL临时生成数据，分别测供数/预置输入计算/连续链路和原生存储对照；稀疏/密集/热点Delta、长快照与维护并发，记录墙钟/RSS/CPU/I/O/写放大/预算及噪声。冻结两侧源码/二进制，不恢复旧数据集/工具或把旧收益算入本次。
- [ ] 定向覆盖默认/CBO、原生/Rocks、协议/CLI组合及资源反例；必要整体回归前在主跟踪写影响面/去重依据。当前环境已证通用收益保留，不用固定倍数否定资源成果，也不以局部收益掩盖硬边界/墙钟退化。
- [ ] 对照总体设计退出门独立整分支review，源码/构建/测试/故障/性能证据逐项归档，未测平台及独立新增项留活跃待办。显式提交S7；缺一必要门则专项仍活跃。

## 已确认原接口迁移任务（2026-12-13）

Spec：[当前定案](decisions_and_open_items.md)首段；原冻结源码column_page_tablet.cpp的Receipt/Begin/Install和Schedule/Wait/Stop。执行继续采用executing-plans，由当前agent完成，不分agent、不建worktree；此前用户已选择直接执行，不再次申请计划审批。

### Task 1 — P0 整事务OperationId及收据

Files：既有storage_contracts.hpp、storage_domain.hpp、storage_domain_internal.hpp、storage_domain.cpp、prepared_batch.hpp，test_domain_metadata.cpp/test_wal_faults.cpp。复用原domain.gate、ForegroundWriteOptions(true)、PreparedWriteBatch stamps、Native准入/UNKNOWN栅栏/ResolveCommit；不新增资源权威、SQL入口或并行通道。

Interfaces：OperationRequest携带原operation_id及32字节request_digest；摘要代表调用方完整逻辑请求，在进入事务执行前生成，不哈希内部发号或执行结果。StorageDomain::ExecuteOperation(request, prepare)在执行回调前查收据，命中同摘要只同步确认、不调用prepare；首次执行prepare(StorageTransaction&)后沿原PrepareCommit/Commit。StorageDomain::FindReceipt(id)返回摘要、内部事务ID/版本和同步请求标志。提交时同gate再次查收据，避免并发同ID重复发布；冲突不得覆盖原收据。内部Begin/事务API保持原语义。

- [x] 用既有Catch bundle写API缺失RED：整个多表/多语句请求只执行一次，同ID不同摘要拒绝，空/257字节ID拒绝、256字节及二进制ID有效，catalog隔离、rollback不占ID、重开收据稳定。
- [x] 实施原Receipt/Begin/Install等价入口及同批记录/固定宽版本stamp；收据键在现COMMIT_RECEIPT域独立tag，catalog标记升版并拒绝旧开发目录，不双读补造。所有新持有请求/临时收据按原宿主Reservation计费。
- [x] 加真实WAL追加前/持久后失败及收据确认失败：UNKNOWN禁止继续提交，重开后按收据判定，确认路径不得重放行；并发同ID同摘要/不同摘要只允许一个发布。
- [x] Windows MSVC Release j8实际依赖闭包构建，定向RED→GREEN及必要相邻事务/快照/准备/恢复/原SQL控制；冻结源码/产物，检查wrapper内层exit/跳过/失败，不重跑规模/全领域矩阵。审查格式、显式stage、英文commit并push。

### Task 2 — P1 原显式维护入口

Files：既有base_maintenance.hpp/.cpp及既有test_native_resources.cpp/test_wal_faults.cpp，不另建worker/线程池。

- [x] 先核对原请求合并/在途参数固定/统计错误/停止等待，再写缺API或行为RED。
- [x] 按表/tablet恢复ScheduleMaintenance/WaitForMaintenance/StopMaintenance，共用原owner和Native调度。Stop等待该类任务安全退出，禁止持有逻辑writer等待；暂停只影响Delta/bitmap债务维护，落地、文件整理和GC继续。
- [x] 验证并发请求合并、Wait完成/失败、Stop正在运行/空闲/重复调用、Schedule恢复、关闭取消join、DROP及UNKNOWN，并证明Stop后落地/GC仍有进展。
- [x] 只做受影响维护/资源/SQL控制，复用已证默认容量与GiB证据；记录实际行为、移除被替换路径，审查提交推送。

### Task 3 — 受影响消费者综合交付

- [x] 在两接口完成后审查原源码→迁移接口→真实消费者和废弃代码，受影响范围验收；Windows证据不冒充未测平台。并行SQL保留后续明确待办，CBO既有两项失败沿所属专项处理。

Task 1接线说明：ExecuteOperation只覆盖当前catalog中的一个StorageTransaction；调用方在进入接口前依据完整逻辑请求计算32字节摘要，不能使用每次执行新发的内部ID或回调执行后的物理WriteBatch作为摘要。本接口检查ID与该请求摘要的绑定，prepare仅使用传入事务完成请求；不增加自动SQL重放、跨catalog原子性或调用方任意外部副作用的保证。Native现有写入始终同步，收据confirmation继续使用同一ForegroundWriteOptions(true)，未新增异步持久化选项。

Task1当前Windows结果：[收据检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_operation_receipt_checkpoint.json)，最终36项通过/0跳过，161输入匹配。原API缺失及无修改请求真实RED分开保存，未将各阶段计数加总；Task2及最后综合交付继续。

Task2当前Windows结果：[显式维护检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_explicit_maintenance_checkpoint.json)，实际取消RED→GREEN、同ID/同scope并发及真实WAL控制完成；最终C++24/SQL11分别通过，161输入匹配。Task1原目录选择错误已更正并在当前纪元补齐实际11 SQL，不把先前计数改大。Task3整体迁移综合核对继续，已确认范围不再重复提问。

Task3生命周期差项（2026-12-13，当前Windows修复验证完成）：8KiB控制元数据下保留一个活跃table，连续create/Stop/DROP第三个临时table无法准入，8秒内旧控制不释放，实际RED。恢复原tablet退役时维护状态释放：沿现RunFiles阶段以原64项量级有界续扫空闲控制；仅Native精确TABLE_METADATA缺失可证明表已退役，错误/恢复栅栏不作缺失。队列中/在途/Stop等待者不清理，重查同一owner再移除，外部Wait持有的shared owner继续计费。表已不存在时Stop幂等返回，不重建已退休控制；活跃表的非法tablet仍拒绝。仅私有HasTable点查用于资源生命周期，不新增公共SQL、持久字段、worker或额度。先真实RED再同scope/取消/UNKNOWN/GC相邻验证，不重跑规模矩阵。

资源清理点查复用注册owner既有固定控制预留，并在domain.gate内串行，仅持有Native PinnableSlice、不复制整条表定义；不为释放控制状态再申请临时宿主额度。HasTable保持私有，经维护owner调用，不新增外部存储查询接口。

本生命周期差项最终证据：同一显式维护检查点dropped_control_lifetime；12项通过/0跳过/29秒，162输入匹配。整体清单综合核对继续，不将一次差项修复冒充全部迁移完成。

2026-12-13 Task3本轮编号2/3/4/5及其必要原接口的受影响消费者综合核对完成：17条原要求与24源码标记、162当前输入、原始证据逐项复核，见storage_2345_requirements_audit.json的final_requirement_review_20261213。未将本轮结项扩称整个迁移/S6/S7、CBO或用户后置平台/功能完成；历史未勾选总阶段仍按对应范围理解，不据此机械重跑矩阵。
