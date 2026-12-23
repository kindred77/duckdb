# S2 / S3 实施跟踪

2026-12-09当前状态：S2/S3当前Windows实现、定向验收和独立整体审查修复完成，见[报告](acceptance/storage_s2_s3_review.md)与[S3验收](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_s3.json)。审查的三项持久化/预算问题均已RED→GREEN。最后组合131项通过，唯一新增测试的ID预留基线窗口修正后定向1项（5个section）通过；产品源码未变，不冒称一次132全绿。继续S4→S5→S6，整个专项及目标不结束。Linux、真实进程崩溃、SQL接入、维护/资源稳态和S7性能不属于本阶段已验收结论。

2026-12-08；活跃。用户最新目标扩展为按优先级持续完成至S6；当前先完成S3，再按[存储计划](storage_plan.md)进入S4、S5、S6。当前分支原地、小批提交并push。起点57bfa753499；S1三项已完成，不重跑无关full、不启用sanitizer。

## 目标和退出判据

S2实现既定Base v1 writer/reader、真实DataChunk边界、按列范围读取与损坏拒绝、当前平台可靠持久化和私有文件生命周期。S3实现每catalog Delta域、事务私有有界列写集、固定语句overlay、同snapshot的manifest/Delta、同批提交及UNKNOWN收据、冲突/回滚、稳定身份发号与文件pin。具体范围和测试tag以storage_plan.md的S2/S3为准，不用局部codec或DB写入证据代替阶段验收。

S3本阶段提供S4可直接消费的内部事务状态；完成后继续S4 SQL注册/catalog、S5 DML与S6维护/资源/恢复，不复制SQL表达式/类型系统。FE、分布式运行时仍不施工；逻辑ID/版本/范围保持可序列化。S7完整并行与性能组合验收不因目标扩至S6而计为已完成。

## 新增前审计与选择

- S1的storage_contracts及Base/Delta精确格式直接复用，新的列值编码器由Base和Delta共同消费。四类型在单一codec注册点映射，非逐查询特判；未支持类型明确拒绝。
- DuckDB Vector::Values和FlatVector::Writer支持当前flat/constant/dictionary边界；不逐cell转旧variant，不为读无条件Flatten。输出先在私有chunk完整构造，全部投影成功后才发布。
- 审计Allocator/BufferAllocator、StandardBufferManager::ReserveMemory及VectorBuffer。BufferAllocator已经把分配/重分配/释放记入宿主池；编码字节和输出向量直接使用它，不再对同一内存ReserveMemory重复计费。目录等元数据的上限与owner另行显式验证，不能把宿主实际分配记账当成所有资源已受限。
- FileSystem/FileHandle已有范围读写、exclusive create、Sync和AbortWrite；LocalFileSystem已有原子MoveFile，但Windows优先SetFileInformation路径不声明目录持久化。RocksDB的WinDirectory::Fsync实际是no-op，不能拿它证明Base文件名持久化。S2必须补通用、明确拒绝缺能力的持久发布合同及测试，不伪造成功。
- 复用现有mbedTLS SHA256和namespaced LZ4；无新crypto/压缩/FS/cache/allocator/test框架。按原生Catch bundle、TestCreatePath及现有runner测试，不迁旧工具/数据。

## 当前状态

2026-12-09 S3审查修复最终验证范围：三项发现均已完成对应行为RED，I1/I2已绿色归档，I3初步47项相关通过；补入前语句占用预算和实际计数正向控制后，冻结修复进行一次S2/S3组合验收。影响面为公共主键编码合同、整个Base/Delta元数据Reservation、事务Stage与读目标生成，超过存储领域10%；单独47项未覆盖native facade、真实WAL故障、全部元数据规模/页codec与协议调用边界，因此复用此前128项组合范围并补新增tags。旧128项对应修复前源码，不能证明本次公共预算/编码变化；不重复旧ABBA性能实验，不执行全库SQL full或sanitizer。构建shell、test及两个迁移bundle，合并远端CBO接线提交后的实际源码同批验证。任何FAIL保留现场修复，不机械重跑整批。

- S2当前Windows实现和定向验收完成：共享列页codec、Base v1文件读写、投影/绝对rowset范围、持久化/私有owner和资源边界均已实现。详见[S2验收](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_s2.json)。S2/S3组合独立整体审查在S3结束时进行，不把本阶段定向测试冒充最终整体审查。
- S3当前Windows阶段完成，目标保持持续推进至S6；S4接入SQL仍待实施，内部facade不代表SQL后端已可用。

## S2 / S3 接口衔接决定

- Base根目录不重复存储manifest的行数。Reader必须接收预期rowset/layout/行数范围并核对选中列的完整覆盖，不能仅从任意一个损坏列反推“合法行数”。空文件也接收明确的预期0行。S2的range读不提供元数据答案替代实际向量扫描。
- Base列ID0保留给内部行生命周期，和Delta的系统列0职责一致。其原生类型为VARCHAR，非NULL，值为16字节BE creation_transaction/creation_ordinal。复用现有列codec，不新增业务类型或另一套逐行数据存储；PK仍只存业务PK列。初期该内部列有offset开销，未来可通过同一encoding注册机制优化，不能改变稳定身份合同。S3产生/验证它，S2通用文件层按给定列规范承载。任意维护重排必须保持生命周期流同步，不能从物理ordinal重建身份。
- 一个Append的非空chunk形成一个rowgroup，各列按配置page_rows拆页，rowset内first_row连续；零行Append不生成空group。page_rows/max_page_bytes/max_metadata_bytes是明确运行时预算/布局参数，不冒充性能已校准的最优常数。
- 当前文件只在exclusive create成功后取得私有清理权；未知/已有canonical对象不覆盖、不删除。Finish只返回prepared owner；S3提交成功或UNKNOWN可能已引用时保留文件，未发布且确定不被引用时才清理。
- Windows文件持久化需实际FileSync，不能只Close或把目录Fsync no-op算成功。微软文档说明FlushFileBuffers也刷新文件系统元数据，参考[File Caching](https://learn.microsoft.com/en-us/windows/win32/fileio/file-caching)及[FlushFileBuffers](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-flushfilebuffers)。本机只读探测证实GENERIC_READ/WRITE+BACKUP_SEMANTICS可以打开既有目录并Flush成功（原始windows_directory_flush.json）。因此扩展现有FileSystem的DirectorySync通用能力；默认后端明确拒绝，LocalFileSystem使用本机目录句柄刷新，POSIX使用fsync目录。Base先同步文件再同步base目录，始终同步catalog root，不依赖哪个writer创建目录。catalog root本身须由调用方先可靠创建，S3负责其创建/父目录持久化。缺能力或fsync禁用时不能返回“可提交”。这些API与探测证据不冒充真实断电测试。

目录同步会改动BaseFileSystem/FileSystem/LocalFileSystem公共头，需重编实际依赖闭包；只增加显式调用能力，不改变既有FileSync和MoveFile行为。验证使用新增目录/故障用例、S2及相邻原生文件控制，不因头重编自动启动full。Rocks源码不依赖这些头；扩展版本宏已从该固定依赖的目录定义中移除，后续版本切换不应再触发全库重编。

## S3 复用审计与实施顺序

1. 先实现Delta的YDV1列批记录、位置/身份/范围校验及按列批扫描。S1已有BE Reader、S2已有LE Cursor/列缓冲读写，先抽取共用的有界固定字节序底座，避免第三套解析器；key合同保持纯stdlib、不引入Native序列化依赖。已审计MemoryStream：可复用其原生流式/分配设施，但不能用原生TLV/host-endian字段替代既定有序key和固定文件格式。
2. Delta头不重复存储NULL计数；共享列codec允许“未提供预期NULL计数”并自行严格校验validity及NULL槽，Base仍提供并核对精确计数。不能为Delta另写一套NULL/字符串解码。
3. 同catalog事务域只由StorageDomain持DB/CF与提交门，事务/快照共享生命周期；不暴露裸DB作为调用方写入入口。事务ID与对象ID在首次实际需要时持久预留，先写highwater再发号，回滚/重开不复用；只读事务不因发号或收据产生无谓持久写。
4. 事务私有不可变列批按语句保留；语句扫描固定前语句overlay，约束检查同时检查当前pending批，避免重复PK漏检。晚失败失效写入/禁止prepare，rollback释放所有owner。Prepare在提交门外完成Base/编码与资源准备，门内核对table/schema/layout版本并一次写入Delta/PK/删除/本地catalog/manifest/收据。
5. Native Transaction/TransactionManager已审计：使用当前Context/MetaTransaction入口，写提交复用同一内部事务状态；只读完成不伪造正的持久提交版本。后端注册与SQL catalog消费仍属S4，不在此提前注册半成品SQL后端。
6. UNKNOWN保留稳定事务ID，收据查证或将域置为需恢复状态；不得当确定失败清理可能已引用文件。S3覆盖注入的提交前/后窗口和重开，S6继续真实子进程崩溃、长期GC/维护压力验收。

S3列批检查点：YDV1生产/消费、位置/生命周期/操作与列域校验、范围乘加和记录预算已实现，共用原有列页编码。初始新增5项行为RED（8个原合同通过、5个新增失败）；实现后NULL计数缺口仍能复现（31通过/1失败），修复后32项存储定向通过。S1 BE合同、Base LE文件和列codec统一使用同一有界固定字节序底座，已有golden字节/损坏用例继续通过；尚未实现的事务域、快照、原子提交和Native transaction facade不能由此计为完成。

故障注入审计：vendored RocksDB的SyncPoint类及宏在NDEBUG下被禁用，不能拿Release中未执行的hook当证据。S3优先复用RocksDB现有FileSystemWrapper/FSWritableFileWrapper和composite Env能力，通过后端本地配置在测试中包装真实WAL文件Append/Sync；测试可让底层Sync成功后返回IO错误，以验证“持久但Write报告不确定”的恢复窗口。不添加返回假成功的存储分支，也不建设另一套故障/文件系统框架。

S3元数据运行时检查点（非S3完成）：StorageDomain实际持有一个native DB、共享cache/WBM与宿主一次预留；catalog身份先验证再打开DB，未知非空目录和不匹配身份不初始化。固定native snapshot读取表/rowset/catalog，snapshot共享DB owner，释放前保持独占打开与资源租约。事务/对象ID先持久预留高水位，再发号；只读完成不写WAL。事务的DDL及opaque native catalog记录按pending/finished语句分层，prepare冻结，同一sync WAL WriteBatch写入表/rowset/catalog/root版本/收据，保守版本冲突拒绝旧prepared结果。

初始事务域RED为4通过/5失败；补元数据与发号后，原有合同/Base等合计34通过、数据运行时3项仍RED。新增5项元数据边界得到4通过/1失败，定位到layout变化错误增加schema version；分开逻辑schema与物理layout版本后，元数据边界及相邻控制35通过。元数据用例单列到test_domain_metadata.cpp，检查点297976fdd5d通过100项组合回归，随后合入远端CBO更新并push到e85c773b040。原3项数据RED已在后续数据检查点重新接入bundle并转绿，见下。

当前资源和实现限制仍属S3活跃工作：真实WAL错误的UNKNOWN恢复证据未完成。元数据快照当前有界加载表和默认rowset，需继续校验规模预算，包括大量表/列下是否会在提交后超过快照读取容量，以及临时元数据所有权。native WAL/manifest目录持久化也须按S2的显式合同审计，不能拿Windows native directory Fsync no-op当证明。当前故障失败返回UNKNOWN并阻断域的代码不是故障测试通过的证据。不得将这些未决转入S4/S6或宣布S3验收。

S3数据检查点：Stage直接读取原生Vector，将按列/row range编码的不可变Delta批放入事务私有有序集合；pending语句不参与公开read/lookup，约束检查同时看到pending以拒绝晚重复键。FinishStatement才合并前语句overlay，AbortStatement清除当前语句；晚失败使整个事务失效。scan按范围迭代系统生命周期与投影列，按(commit/statement/piece/operation)选版本并核对incarnation，使用共享codec注册表上的typed scatter，输出拷贝后独立拥有，不按行Get主键索引供数。

显式BASE INSERT在门外生成外部Base文件及内部16字节生命周期列，同批只发布manifest和PK等元数据；普通INSERT仍为Delta，不默认为每chunk制造小文件。Base文件新增max_file_bytes通用上限，事务私有Base预算在实际写入前检查；未发布失败清理自己的文件，可能已提交的UNKNOWN路径Retain。快照从同native snapshot加载manifest并持file pin，snapshot释放前DB owner和文件租约存活；历史weak pin在新捕获时清理。

数据RED进展为11通过/3失败（已合入CBO版本）；接通Delta读写后38通过/1个BASE失败，接通Base后43项存储测试通过。再覆盖两种载体的四类型/二进制字符串PK/输入复用/跨range、同catalog跨表/tablet原子可见性、保守冲突、删除重插和私有Base超限清理。新增跨tablet重复PK用例先RED，修复为表级唯一性后48项通过。新增长PK目标副本预算用例先RED，统一计入read元数据owner的剩余预算后，最终组合109项通过（含协议/原生事务/文件/parquet控制）。原始日志s3-data-checkpoint-native，未运行full/sanitizer，未测Linux/真实进程崩溃/断电。

当前PK唯一性在INSERT约束路径检查表内所有tablet，配合保守table write-version冲突避免并发重复；这有明确O(tablet数)索引检查成本，不冒称已完成路由优化。当前SQL尚未注册该后端；未来S4/tablet路由能力必须在通用元数据/路由合同上减少该成本，不能仅信任调用方传入tablet、让同表重复PK合法。资源仍按已测范围报告，不把固定预留、逻辑写集字节或上述定向回归误称为全进程RSS硬上限。

S3准备阶段检查点：Prepare在提交门外构造完整、有独立owner的native WriteBatch，按实际capacity计入宿主预留；编码与临时工作区均在锁外。复用WriteBatch受保护rep_与原生Iterate定位应用层固定宽度字段，不复制Rocks wire编码、不改951份vendor源码、不const_cast、不修改native标签/sequence头/长度。批次禁用per-key保护字节，WAL校验在正式Write时由native生成；只使用default CF/非timestamp模式。发布门仍读取权威冲突fence并校验schema/table/layout，在已冻结批次中填实际schema/manifest/commit版本后直接Write；不在锁内重编表/PK/Delta/manifest或复制载荷。PreparedCommit::Metrics提供实际批次条数、字节、capacity及活跃预留，不等于RSS峰值。

新增3项准备测试初始全部RED；首轮实现后51通过/1项紧宿主预算仍失败。审计定位到ReserveMemory的小额计数缓存：优先复用BufferPool::TryReserveMemory严格准入，必要时复用原有eviction，再核对完整计数；失败撤回自己申请的增量。未改宿主公共分配策略。转绿52项；随后补已有Base+旧Delta补丁的manifest续写，证明旧Base版本不被重盖成新提交版本。另一个RED揭示PK target可写入但超过metadata读限；Stage现按相同读限拒绝，整个事务失效；metadata Get使用PinnableSlice先校验长度再拷贝。最终组合113项通过，见s3-prepare-checkpoint-native；这仍不是S3最终验收或性能倍数结论。

准备检查点ef6c1bb457a已提交，合入远端CBO完整关系统计b4df00065d1后以bdc5ffc5df8推送；无存储目录重叠。Native facade构建与以下组合回归验证了这个合并后的源码，未把旧113项结果追认成新版本通过。

Native facade检查点：RocksTransaction继承原生Transaction，持有同一StorageTransaction；RocksTransactionManager继承原生TransactionManager，以reference_map维护活跃owner，捕获快照和持久提交在manager锁外，完成/回滚释放owner。只读完成走FinishRead，既不发持久ID也不写收据。写事务必须已在原生层登记修改；普通提交复用PrepareCommit/Commit，冲突明确REJECTED，不另写提交协议。错误对象在正式Write前准备好，UNKNOWN携带稳定transaction_id并要求重开查证；此映射尚待真实WAL故障用例验收。Checkpoint只调用已提交native WAL/SST flush，不冒充逻辑Delta折入Base。

WAL故障取证进行中：真实FSWritableFileWrapper在Append前持续返回IOStatus错误，或先执行底层Sync/Fsync成功再返回IOStatus错误；故障保持至native DB关闭以防失败缓冲区在Close时重试成功。首批直接存储测试已输出两份proof.csv：阻断Append的事务重开REJECTED，成功Sync后报告错误的事务重开COMMITTED，均为同一事务ID，并验证Base/Delta/catalog原子可见及UNKNOWN文件保留。这不是进程崩溃/断电证据。

较长的保留现场路径暴露native Windows接入缺口：RocksDB原路径宏只做UTF转换，未处理Windows长路径；系统错误使用FormatMessageA产生本机ACP字节，进而破坏DuckDB的UTF8错误/测试结果合同。新增长中文路径建库/flush/重开及实际NewSequentialFile系统错误UTF8用例，得到明确0通过/2失败（s3-windows-path-red-v3）。早期报告器因非法编码中断及诊断BLOB重载错误均不算行为RED；后者已改成原始字节BLOB诊断，保留原始记录。

复用审计：DuckDB LocalFileSystem已有规范化长路径设计，但vendored RocksDB OS层不能反向依赖宿主；因此扩展其现有RX_FN统一入口，文件路径做GetFullPathNameW及必要extended路径处理，分类和目录项比较单独保留原始UTF转换，避免把相对名、点目录错误改成绝对名。系统消息改用FormatMessageW并复用现有UTF16→UTF8。保留4份vendor源文件原CRLF和固定来源，在SOURCE_MANIFEST.source_changes记录适配；951份来源/覆盖哈希逐项核对通过，不更新上游快照。

构建影响：port_win.h为native Rocks公共平台头，需按真实Ninja依赖闭包重编Windows native库（重型-j8/link2）；这是必要构建，不是full测试的理由。定向验证新Windows边界、两个真实WAL故障、既有Rocks/Shared LZ4/Base/事务及相邻原生控制即可；本批不启动数据库full或sanitizer。

本批构建实际583步/267秒完成；Windows/WAL四项全部通过，随后120项组合回归通过，见[WAL检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_s3_wal_checkpoint.json)。保留现场的三份proof：before-append事务2重开REJECTED/version0且blocked_appends=1；after-durable-sync事务2重开COMMITTED/version2且durable_sync_errors=1；Native manager事务1重开COMMITTED/version1且durable_sync_errors=1，原回调返回UNKNOWN和同一ID。两个故障点的可见状态及Base保留符合合同。此处已补真实native IOStatus错误证据，目录持久化、元数据规模/所有权审计和整体review仍为S3活跃必要门，S4—S6继续按原计划接续。

新增3项原生接口测试RED0/3后转绿；56项存储控制及116项组合回归通过（s3-native-transaction-green、s3-facade-checkpoint-native）。这些测试在真实DuckDB Context/MetaTransaction旁调用manager回调，覆盖只读零写、提交收据、回滚/租约释放、冲突状态、外来owner及漏登记写标志拒绝。尚未注册StorageExtension，也没有宣称普通SQL已通过该后端；真正ATTACH/catalog/SQL接线属于接续S4。当前仍须完成S3的WAL故障、目录持久化/规模预算审计及整体review，再继续S4—S6。

## 验收记录

2026-12-09正向替代实现：保留原生forward迭代。首次值立即解码；后续覆盖值使用原生BufferAllocator持有编码页，每个目标槽只持最终候选，完全被覆盖的页立即释放；末尾按仍被引用的页分组解码。候选槽/对象/最终分组按每读取行384字节计入既有有界metadata owner，编码载荷由宿主实际分配记账，不重复Reserve。候选只在有覆盖时分配；单版本读取继续原生正向迭代和即时解码。不存在逐查询/类型分支，四类型共用codec/scatter，逻辑ID/版本/范围及单catalog事务合同不变；未来分布式仍由每个tablet范围的本地scan执行，候选不进入跨节点计划。新增`delta_deferred_peak_bytes`仅表示同时保留的候选编码载荷，不冒称RSS。首次RED为9页而非期望2页；实现后29项通过，ABBA×3热点153.342→52.283µs、解码589905→131090字节、scatter9→2，单版本30.320→29.828µs。部分页被覆盖/全部页被覆盖/NULL/提交后读取新增用例先RED（scatter9而非6），随后启用`delta_defer_overwrites=true`默认继续验收；false为一行回退。此前逆向迭代及其旧开关已删除，历史负收益证据保留；这是替换失败实现路径，不否定已证方向。当前尚待默认路径组合/容量验证与最终整体review。

默认正向延迟解码已通过128项组合（0跳过）；随后仅增加资源测试与峰值断言，3项热点/部分覆盖/资源测试通过。128次更新的同一行读取访问130条记录，但只解码/复制2次，候选编码峰值不超过65545字节；输出释放后宿主用量回到读取前基线。最终当前二进制ABBA×3热点150.578→51.952µs（2.90x内部供数），单版本29.287→29.761µs，与首轮-1.6%相反方向，本轮+1.6%落在样本变化范围，未证明可归因超噪声退化；不宣称单版本提升或精确RSS下降。全部24行CSV/源码与二进制身份见[正向检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_s3_forward_checkpoint.json)。主体运行时必要证据已补，S2/S3整体独立审查仍为完成门，未勾选S3完成。最新构建包含已合入的CBO child statistics/admission代码，不追认旧检查点测试到新源码。

热点Delta审计仍活跃：新增真实解码页数/字节与scatter值数计数，64KiB字符串经过8次更新的读取先RED（实际9页，期望1页）。按键从新到旧遍历、事务私有overlay优先后，热点及NULL/旧快照/读己之写均正确，29项定向通过。保留同一测试进程ABBA×3、每形态8次预热/256次读取与单版本对照CSV：热点中位151.745µs→34.554µs，解码589905→65545字节，scatter9→1；单版本对照30.217µs→31.768µs，约5.13%退化，各组有同向证据。测试数据、日志与分析保留在`s3-hot-delta-abba*`。因此`StorageOptions.delta_latest_first=false`仍为默认，反向迭代只供受控取证，不能按热点收益掩盖对照退化；不声称RSS精确下降或整查询4.39倍。该方向的解码/复制收益已证，不能因这一实现的逆向迭代代价否定方向。下一候选是复用原生正向迭代，对被覆盖值延迟解码并用有界owner只保留最终候选，需先证明单版本保底不退化及热点临时内存有界。它仍是S3必要审计，不转移成S7已完成项，也不关闭S3。

保持forward默认的最终构建后，38项存储/事务/facade/WAL/Windows控制通过；同一当前二进制显式切换两侧的第二次ABBA仍复现热点150.841→35.092µs、单版本29.868→32.127µs（约7.57%退化），因此不是以第一次噪声任意搁置。先前127项组合属于切回默认之前的源码，不追认为当前127项通过。见[热点审计证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_s3_hot_delta_checkpoint.json)，包含当前源码/二进制身份与全部24行计数和计时。不再重复未受影响协议回归或full。

元数据规模审计：检索SnapshotCore、StorageSnapshot/Transaction、ReadData、PreparedWriteBatch及DuckDB现有外部catalog入口，确认原生Rocks snapshot已经提供按需读取的一致版本，当前问题来自适配层强制遍历全库。新增16表/8KiB快照预算用例已RED（`s3-metadata-scale-red`），目标是让开启事务和访问单表不依赖全库元数据总量。复用既有native snapshot与有界Reservation，改为按表/tablet惰性加载；枚举只返回有界ID集合，不填充全部对象缓存。快照仍注册提交版本水位，供S6保护尚未惰性读取的历史Base，不能只依靠已加载文件pin。当前未引入FE或第二套元数据权威。

元数据检查点已转绿：16表用例先0通过/1失败；宽表容量用例在建表准入缺失处失败；8个Base文件的manifest用例在Prepare未拒绝处失败。现在按需加载同native snapshot下的表/tablet，按解码对象/校验节点/副本预算计费；建表在分配校验树和私有schema副本前准入，Prepare在发布前校验新增manifest可读容量。原有两个1KiB紧预算fixture改为2KiB，以容纳真实解码schema；PK长度相应300→700、1100→2200，保留值扫描成功/目标副本超限、持久目标不可读拒绝的原断言。提交冲突所需原版本信息在锁外准备为有界fence向量，锁内只读最新权威版本，不重新加载快照缓存。最终源码126项组合通过、0跳过，见[元数据检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_s3_lazy_metadata_checkpoint.json)。测试包装器一次因复用历史日志名而未保存新结果，历史日志未覆盖，改用唯一名称重新取得上述证据；不以丢失结果的执行宣称通过。热点Delta临时内存审计及S2/S3整体review仍活跃。

目录持久化检查点：新增3项 `[rocks_native_durability]` 测试先得到0通过/3失败，接入后与WAL故障及Windows边界共7项通过。通过现有CompositeEnvWrapper包装原生FileSystem的Directory，目录同步同时执行宿主DirectorySync，保留传入Env的线程/时钟与故障注入行为；覆盖Fsync及FsyncWithDirOptions，不将Windows原生空实现当作持久化证明。初始化目录同步失败保留现场；Flush失败阻断新事务，已确认COMMITTED收据不改写。当前源码构建成功，`s3-directory-checkpoint-native` 123项组合回归通过、0跳过。未执行full/sanitizer，未新增真实断电证据。S3元数据规模/临时所有权审计与整体review仍未完成。

原始构建/测试日志保留在本机`.superpowers/sdd/storage_s2_s3/runs/`，小型验收清单在阶段完成时归档到acceptance。当前Windows i9-9900K/D盘SSD，约618GiB可用；独立migration Release build，重型-j8/link2。初始fetch未发现远端新提交，无其他cl/ninja/link进程。

S2证据：codec的RED为0通过/5失败；Base+durability RED为0通过/6失败；非零rowset范围RED为4通过/1失败，均已转绿。最终87项原生组合回归、7项CLI及实际扩展加载通过；之后仅测试诊断/UTF-8根路径增强，27项存储定向再次通过。无full/sanitizer。构建中明确使用shell目标更新duckdb.exe，不能把duckdb DLL目标当作CLI已更新；最初版本不一致导致的0项scan拒绝不计作行为RED。

资源：复用既有runner采样RSS，存储批次98—101 MiB（含宿主与fixture），非独立后端或最大规模结论。复用既有temp-dir-root/temp-dir-destroy保留C++测试生成的资源CSV；宿主BufferManager基线0、阶段观测峰值4,587,784字节、保留输出393,480字节、释放后0。峰值是阶段观测点，不冒称捕获每次短暂分配的精确highwater。当前writer/reader各显式预留最多max_metadata_bytes（默认4 MiB）覆盖有界元数据，编码/解码及输出使用BufferAllocator实际计费，两者不重复计同一载荷；reservation不等于RSS。元数据估算保守，后续通过实测优化，不能把保守预留误称零成本。Linux/真实断电未验收，S6组合崩溃恢复仍活跃。
