# 原规划事实与列统计迁移核对及实施顺序

2026-12-13当前核对：Native scan 的列统计消费者已在 rocks_scan.cpp::GetColumnStatistics 接入，test_catalog_scan.cpp::rocks_scan_analyzed_statistics 已覆盖 SQL 列顺序、未知失效及两种规划入口；下方早期“消费者未接”不再作为待办。原显式 Analyze API 的并发/取消/WAL故障合同已补验，见文末。本次只迁移原功能：原 translator 生产源码没有 SQL ANALYZE 入口，新增 SQL 命令不作为迁移退出门；有界typed归档/原子导入和纯归档真实消费者已恢复；原facts步骤4/5/6当前Windows退出复核已完成，见文末映射与证据；完整迁移及S6/S7仍按主文档推进。

> 执行方式：按 executing-plans 在当前分支逐项实施；不启动子代理、不另建工作树。本文属于当前迁移专项。

日期：2026-12-10。原源码冻结在 `a81b9c3987193bceab22da8cbc02a3735b1caa6d`；最初核对只有源码证据；后续列统计存储API切片已有下方单独结果，不能倒填为原审计时已完成。原文件与 Git blob 的规范化字节一致，见[审计证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_original_planning_audit.json)。

## 已确认的遗漏

| 原源码与合同 | 当前入口和实际状态 | 待恢复内容 |
| --- | --- | --- |
| `optimizer/libgpopt/{include/gpopt,src}/metadata/CPlanningFacts.*`：Live/Capture/Archive、SRecords、LoadArchive/ScanSource | PlanningFactsScope/State已接实际ScanWorkState与统计回调，有界owned源记录、一次原子导入及纯归档SQL已验证 | 按原模式/保留降级及消费者退出门逐项复核；不把共享指针或Copy当归档 |
| `translator_duckdb/src/RocksCatalogSession.cpp::Prepare`：先核验源与依赖，再使用 captured facts；Archive 不调用实时统计观察 | RocksScanBind/Post-bind准备及StagedSourcePlan已接源身份、batch和query-wide early证明，归档前及当前绑定均核验 | 保留逻辑源身份、schema/物理列映射、revision/快照及查询额外早期依赖；同一事实用于成本和执行证明 |
| `storage/src/column_statistics.{h,cpp}`、`column_page_tablet.cpp::Analyze/GetColumnStatistics` | StorageDomain::Analyze/GetColumnStatistics、累积/持久 codec及rocks_scan的statistics回调已接；catalog无绑定view的fallback保持未知 | 原显式API、Native消费者及列统计归档已有定向证据；完整消费者退出映射仍须复核 |

本地 `SourceFacts` 的 entry/view 指针是当前规划期缓存键，可以继续用于本地去重；不得序列化为归档身份。当前行数观察、持久剪枝摘要和列统计分别有不同合同，不能互相冒充。

## 不得丢失的原合同

- 原 source facts 协议为 2，固定身份包含 cluster/schema digest、table/tablet/schema ID、publication revision、snapshot sequence、物理列数及属性映射、delta page rows、batch rows、storage_filtering 和额外 early 依赖。Native 必要适配按当前逻辑 catalog/schema/snapshot 合同映射，不复制旧 GPORCA ID 或旧 catalog 框架。
- Base/Delta/visible/synopsis 完整性分别记录；available=false 是已捕获的未知，不能在重放时重新观察。归档缺请求键应拒绝；导入发生在首次请求之前，失败不安装半份记录。
- 原事实保留上限为 payload 16MiB、allocation 64MiB、entries 65536；同请求共享计数。原通用 Capture 超限会标记归档不完整，不能声称可完整重放；源准备先降级 synopsis，再降级可选布局，仍保留必需身份。
- 原 ValidScanSourceFacts 校验列映射排列、页连续性、所有列行数一致、Delta 固定分块、摘要顺序/覆盖/schema/值域及整体物理行数。归档导入不能只校验文件摘要或字段数量。
- Analyze 是显式维护，禁止在优化时隐式全表扫描。原默认 workspace 128MiB、distinct arena 每列65536字节、batch 1024、max_rows UINT64_MAX；容量、取消、错误及发布冲突保留。
- 原统计包括 row_count、null_count、value_bytes、可选精确 distinct_count 和 bounds_complete/min/max。NDV arena 耗尽变未知；浮点 NDV 归一 NaN 和正负零；过长字符串不能留下不完整的可信 bounds。
- 统计记录含 schema digest、source/snapshot sequence、publication revision 和 checksum。读取缺失或新鲜度不符返回未知，损坏传播；分析结束只在源未变化时原子发布。当前共享原子域的必要适配须处理其他表提交与私有 overlay，不可直接套用旧单 Tablet 的 sequence+1。

## 实施步骤与验证

1. [x] 当前Windows切片已验证分析累积与持久 codec，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_original_analyzed_statistics_checkpoint.json)。原实施要求：先在现有 Rocks Catch bundle 写原合同反例，再用 Native Vector 迭代器读取 DataChunk；复用原 codec/校验、宿主预留和现有持久元数据入口。候选文件为 `storage/column_statistics.*`、公开存储统计头及 `test/rocksdb` 现有注册，不搬旧 ColumnBatch 执行表示。验证 NULL/空表、四类当前支持类型、长字符串、NaN/正负零、精确 NDV 及耗尽未知、错误输入和损坏记录。
2. [x] 显式 Analyze/GetColumnStatistics 存储API及本轮发布边界通过：pending/Base两种输入的WAL故障、旧快照/owner、同表和其他表冲突、读中取消、Native拒绝和私有overlay均有实际控制。新增SQL入口非原工程功能，不列为本轮退出门。原实施要求：复用当前 cursor、snapshot、事务 writer gate 和原子提交域，先验证有界扫描/取消/并发写冲突、发布失败不安装、旧快照及重开、新鲜度失效；不得按 chunk 发布。原生 `plan_vacuum.cpp`/`physical_vacuum.cpp` 只支持DuckDB表；本轮不为新增SQL入口改通用执行器。
3. [x] 原Native列统计消费者已接入并核对：rocks_scan.statistics按绑定view消费，传统StatisticsPropagator与CBO NativeStatisticsProvider均调用同一回调；原SQL列顺序、copy owner、旧/新鲜度及默认/CBO查询控制通过。此项不代表完整facts归档或成本比较关闭。原实施要求：优先 `TableFunction.statistics/statistics_extended`，使用同一 RocksScanBind view 与不可变 owner；复用 Native BaseStatistics、NumericStats/StringStats/DistinctStatistics 及现有 CBO StatisticsProvider，准确表示 NDV 精确/未知和边界可信度。验证真实 SQL 与默认/CBO 计划，不以手工注入统计或读取 wrapper 测试冒充接线完成。
4. [x] 当前Windows原规划事实归档及producer→consumer退出映射完成，见文末。原实施要求：恢复规划事实归档。先核对 Native StatisticsProvider 已有 BaseStatistics BinarySerializer 快照元数据、TableFunction serialize/deserialize 与逻辑计划序列化的实际边界。共享owned载体/原子导入/真实消费及身份/batch/early证明已有文末证据；原Live源事实特殊保留、源synopsis优先降级和标量数组准入口径已有文末证据；退出前补最终producer→consumer逐项映射，禁止造只供测试调用的Rocks私有重放器。已注册普通候选保留，不改变成本常数或另建优化器。
5. [x] 当前Windows归档真实消费、无provider控制和实际Native计划一致性已验证，见文末。原实施要求：验证归档真实消费。捕获后移除/阻断实时统计 provider，Archive 仍得到同一可用/未知事实与候选；改变环境策略不能重新观察。缺键、schema/revision/snapshot/列依赖不匹配、超限、损坏/重复/乱序页、未知版本须拒绝。不同查询参数/CTE/额外 early 依赖不得错误共享；H=1 验证不冒充分布式验收。
6. [x] 本facts切片的映射、已替换路径删除、定向证据及分批提交push已完成；不代替全专项C8审计。原实施要求：每切片删除被替换的重复实现/构建注册及失效测试，保留有效反例；补源码到消费者映射及定向证据，英文 commit 并正常 push。完整回归必须按实际影响面提前限定；此审计不授权全库、sanitizer 或性能长跑。

原统计先恢复到可供 Native 捕获的真实源，再恢复完整事实归档，避免先建立没有生产者的归档框架。其余 C3/C5–C8、S6/S7 仍按[主文档](主跟踪文档.md)推进，本核对不关闭 C4。

当前存储适配结果：摘要式旧schema列名在Native存储定义中不存在，schema digest使用已有column_id/physical_type/PK/nullability；原记录header/flags/sequence/checksum和64字节端点codec保留。共享native DB下保留严格snapshot/source sequence及单Put发布，其他写入引起冲突或新视图未知，私有overlay也不复用已发布统计；未另加持久版本。此保守可用性边界须在后续Native消费者验证中覆盖，不以已返回统计冒充全量生产接线。最终25项相邻通过、0跳过、6秒；无SQL ANALYZE、并发/故障注入或平台整体验收结论。

## 当前实施切片：原Analyze发布边界（2026-12-13）

依据原步骤2，复用test_wal_faults的WalFault/Environment/CheckpointLocalFileSystem及原AnalyzeOptions，不新建故障框架或改原存储设计。目标：pending与外置Base两种输入上，原WAL Append前失败/成功Sync后报错均进入NeedsRecovery、禁止继续发送写，旧快照/统计owner仍有效；重开分别恢复原统计/新统计，原数据/PK完整。统计单条envelope的source/snapshot sequence区分旧/新安装，不以同一row_count冒充原子发布证明。

复用现有FS暂停器增补一次Base读取暂停：分析取得原快照后在读Base时暂停，分别取消、同表提交或同原子域其他表提交。取消不发布，介入写入按已记录的严格DB sequence合同拒绝发布，旧统计owner保持；解除暂停后请求结束并可显式重试。所有测试线程共享状态先声明、故障解除/join guard后声明，异常退出先释放IO再join；不降低预算或添加产品测试钩子。仅构建原测试bundle和repo，先新定向，若发现产品缺口按真实RED→GREEN修复；随后必要原列统计/Native消费者相邻，不跑全域或旧规模矩阵。SQL接线和归档仍是独立活跃未完成，不能用本切片冒充完成。

### 当前发布边界检查点与迁移边界纠正

[完整证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_analyzed_publication_checkpoint.json)。新WAL与交错控制2项通过、0跳过、1秒；预定相邻11项为10通过/1准入夹具失败/0跳过、9秒。唯一失败是夹具误以为一份普通租约占满节点；原Native按共享128MiB额度准入并发，改用既有三个租约占120MiB的原控制后，失败项通过、0跳过，不重复10个已通过项。各纪元冻结输入/实际产物保持；只有test_wal_faults.cpp和测试bundle发生变化，生产代码、参数与资源边界不改。复用原CheckpointLocalFileSystem增一个Base读取暂停点，无产品钩子。改动行格式和diff检查通过。

原源码a81b9c39871的Tablet::Analyze在扫描后持原writer核对取消与DB sequence、再单Put发布；新控制对应此原合同。只读核对原translator_duckdb/src的全部cpp/h/hpp，大小写不敏感搜索analyze/vacuum无生产入口，旧translator测试通过显式Tablet::Analyze提供列统计。Ruling：撤销历史计划把“新增SQL ANALYZE入口”列为迁移必做的推断——用户要求迁移并禁止擅自扩设计，原API/Native消费者已恢复，不能自行新增SQL命令或修改SQL事务语义。将来明确要求SQL入口时另行确认；原facts Capture/Archive/import/replay仍是本轮必做，未以此移出范围。

## 原facts归档下一切片的复用入口（2026-12-13，只读核对）

- 原CPlanningFacts::Records/LoadArchive是有界、独占值语义的typed records，导入先全量校验/计量再swap，且必须先于首次请求；原合同不要求新增数据库文件或第二持久层。Native实现须恢复Live/Capture/Archive模式、已捕获unknown、缺请求拒绝和纯归档消费，不能把现有shared owner或CopyStatistics直接命名为Archive。
- 当前rocks_scan_work.cpp::ScanWorkState/SourceFacts已保存Base/Delta/visible/synopsis并消费原GetStats，含现有16MiB/65536项边界和capacity fallback；它仍用entry/view作规划期本地索引，没有归档导入。优先扩展这个真实生产者，并复用Native BaseStatistics的既有序列化/快照元数据及TableFunction serialize/deserialize入口。下一步核对LogicalGet的函数/表反序列化及work-state归属，再选最小接线；不先造仅测试可用的重放器。
- 当前catalog.identity仅含格式及catalog编号，不是跨不同数据目录的唯一源身份；不能用路径/运行时Catalog OID或view指针替代原source identity。已有RocksDB DB::GetDbIdentity读取Native IDENTITY，db.h:2830及db_impl.cc:7218有现成接口，应先验证同DB重开稳定、两个独立DB不同以及复制/副本语义，再结合已有catalog/schema/table/tablet及schema/revision/snapshot证明作Native必要映射。此处没有决定新增存储身份字段或格式，也不把Native物理DB身份冒称全局cluster身份。
- 原ScanSource完整性校验（列映射排列、所有列行覆盖一致、固定Delta分块、摘要顺序/覆盖/类型和值域）及16MiB payload/64MiB allocation/65536 entries均保留。先完成上述接口/身份复用核对与有界载体，再以实际捕获→导入→关闭实时观察→规划/绑定使用同一记录证明生产消费；成本和执行证明共用事实，Archive缺键不得回退实时观察。

## Native归档接线核对与身份控制（2026-12-13，进行中）

实际FunctionSerializer::DeserializeTableFunction首先按函数名去catalog查找；rocks_scan由表entry直接提供，没有全局函数注册。因此只加serialize/deserialize回调无法使完整LogicalGet往返。LogicalGet还会拒绝带process-local bind_info的源。原CPlanningFacts归档是有界typed事实记录，不是整棵计划序列化；本轮不把完整计划重建或新增SQL函数注册自行升级为迁移要求。优先在真实cardinality/statistics/get_scan_work和staged源绑定生产路径恢复原事实模式，仍共用一个事实权威。

现有Native候选provider的scan_work_states由get_scan_work回调共享，普通和staged消费者已经共用；Rocks ScanWorkState捕获Base/Delta/visible/synopsis后再按本次列/谓词推导工作量。原字段与模式恢复应扩展这些实际生产者/消费者，不另建测试重放器。ClientContext的RegisteredStateManager已有query-local状态生命周期，可复用承接原会话作用域；上述为已定位入口，尚未宣称归档完成。

先以原Catch bundle增加Native身份控制，不新增产品ID字段/API/格式：两个独立DB在相同catalog编号和相同初始descriptor下，GetDbIdentity必须不同；普通单批写不改变persistent identity，关闭/重开persistent identity保持、GetDbSessionId改变，序列及数据保持。该控制用于排除catalog.identity或运行时指针作唯一源身份的错误路线；Native IDENTITY复制语义须按其原文限定，不冒称全局cluster/replication身份。只构建测试bundle+repo、执行这一精确定向；无全域/规模重复。

身份控制1项通过、0跳过：等同catalog descriptor的两个独立Native DB身份不同，单Put后身份不变，重开持久身份/sequence/数据保持、会话ID变化；原测试bundle原生构建通过，改动行格式/diff检查通过。[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_planning_source_identity_checkpoint.json)。此为原生能力控制，没有新增产品ID、格式、SQL、优化器或归档接口；复制DB可保留persistent ID是vendor明确边界，未据此宣称全局cluster/replication身份。下一切片按实际回调接原模式和有界记录，不走新增完整计划重建路线。

### 原模式恢复实施任务（接前述原步骤4/5）

1. 扩展现有Rocks规划事实生产者和BoundScanStatistics的共同作用域：复用ClientContext RegisteredStateManager承接Live/Capture/Archive，默认Live行为保持；同一作用域供cardinality、列统计、普通/staged scan-work与绑定证明消费，不新建SQL入口或另一优化器。
2. 归档载体为无entry/view/回调/路径指针的独占typed源记录，包含原完整身份、属性映射/额外early依赖、策略、请求是否捕获/available及Base/Delta/visible/synopsis/列统计。Native必要身份映射优先复用已有DB身份、catalog/schema/table/tablet/schema/revision/snapshot字段，明确本机源实例与全局cluster边界；不得只用catalog.identity的编号判断同源。
3. 导入在首次请求之前完成：先完整结构校验及原16MiB payload/64MiB allocation/65536 entries计量，再安装独占副本；非法/超限失败不安装半份记录。Capture超限保留原Live规划结果并标不完整，源准备沿原synopsis/可选layout降级；Archive缺请求或输入证明不符明确拒绝，已捕获unknown不能重新观察。
4. 生产回调先查同一事实权威；Archive消费导入的源事实，再用当前已冻结列/谓词/early依赖推导成本与程序，禁止回到实时GetStats/GetColumnStatistics。保持普通合法候选、原staged输入重验和未知保底。不得另造仅测试调用的私有重放器，也不新增整计划序列化要求。
5. 按TDD先缺Archive模式/导入拒绝的原合同RED，再最小接线、实际SQL/Native规划消费。定向覆盖unknown、缺键、身份/依赖/策略变化、无实时provider、畸形/重复/乱序页及预算原子拒绝；旧已通过统计/容量/进程矩阵不机械重复。逐切片提交push，完整归档未完成前本任务持续活跃。

### 源身份读取切片（原归档生产者所需字段）

公共StorageSnapshot缺少原ReadView的Native snapshot sequence及可移植源实例读取入口；新调用GetSourceIdentity的编译RED已实际观察（C2039，不是运行时伪造失败）。恢复只读StorageSourceIdentity：Native DB lineage ID＋现有SnapshotDescriptor＋该view固定Native sequence，不含路径/指针/全局cluster声明。私有overlay返回未知，不得把其底层已提交快照当成完整私有源证明；空的只读事务view可返回真实身份。新增API复用RocksDB现有GetDbIdentity及已持有Snapshot，既不写存储也不新增持久字段。完整table/tablet/schema/依赖证明和归档仍由后续载体完成，不把这个token称作完整归档。

先验证两个同描述DB不同身份、提交后新旧view序列/版本区别、私有overlay未知且提交后也不能冒充已提交view、身份值不保留DB owner、关闭重开token保持。公共头变动重建实际host/rocks/test/program依赖闭包；随后仅新getter及原Native身份、快照/列统计/Native消费者相邻，不因getter而重复全领域或既有规模。

GetSourceIdentity切片17项通过、0跳过、2秒，173输入/源码/实际产物冻结保持；公共头实际host/rocks/test/program闭包exit0，旧/新view、私有overlay未知、只读事务view、关闭重开及原消费者均验证。3个改动C++文件格式dry-run/diff通过。此前正常合入b5b13f3bb30，merge3f55f4b52a3；四个CBO生产/头、两测试无存储/规范交集，实际闭包及14项SQL/profiling/Native统计消费者通过、0跳过、10秒，源纪元独立保留。新API只提供完整归档所需的原始身份字段，不代表Live/Capture/Archive载体或导入/重放已完成；下一项直接实施同一事实作用域及owned records，沿上方任务接真实回调。

### 当前切片：共享作用域与真实 SQL 行数/列统计

复用 ClientContext RegisteredStateManager 安装 Live/Capture/Archive，绑定保留同一作用域；实际 cardinality/statistics 回调消费无 view/entry/路径指针的 owned records。Archive 在首次请求之前完整校验、计量、复制后安装；已捕获 unknown 不重新观察，缺失源或源版本变化拒绝。预编译语句在活动作用域中要求重绑定。原 16MiB payload/64MiB allocation/65536 entries 上限保持，Capture 容量失败保留 Live 结果并标不完整。

本切片尚未恢复 Base/Delta/synopsis 和 staged 布局归档；真实 scan-work 回调在 Capture 标不完整，Archive 明确拒绝缺失布局，不能回退实时观察。完整事实归档任务仍未完成，不据本切片关闭 C4。先缺公共入口编译 RED，再新 SQL 控制及必要原统计/scan-work 相邻；公共头和新增构建注册重建实际依赖闭包，不重复旧容量/恢复/全领域矩阵。

当前切片结果：[检查点证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_planning_facts_scope_checkpoint.json)。公共入口缺失编译 RED 已观察；端点类型反例实际 RED（编码器隐式转型导致畸形记录被接受），加源 schema 精确类型证明后，最终16项通过、0跳过、3秒。包含两项新 SQL 捕获/回放及14项原行数/列统计、普通/staged work、绑定/过滤/策略相邻；177项源码/输入/实际产物冻结前后保持。公共头实际 host/rocks/test/program 构建闭包 exit0；改动行格式及 diff 检查通过。预编译语句重绑定、已捕获 unknown、缺请求/源变化、畸形/重复/超限导入原子拒绝均验证，无新增 SQL/持久格式/优化器或资源池。

下一步直接扩展既有 ScanWorkState 的原 Base/Delta/visible/synopsis 源记录，接同一作用域；归档再按已冻结列/谓词/额外 early 依赖计算普通和 staged work，删除临时缺布局拒绝占位。先新增实际消费者反例，再恢复完整归档，不重复本轮已经通过的身份/容量/恢复矩阵。完整步骤4/5和C4继续活跃。

### 当前切片：原始 scan-work 布局归档接线

实际 CBO SQL Capture 完整性反例已 RED。扩展同一 owned 源记录保存逐 tablet 的 Base/Delta/visible/synopsis，复用原 ScanWorkState 生产者和成本计算；Archive 仅从已验证记录构建索引，不调用 GetStats，移除临时 RequireLayout 占位。按原 ValidScanSourceFacts 校验规范页网格、Delta 覆盖、逐列/页/组 synopsis 顺序和包含关系，复用现有 synopsis/统计 codec；同一宿主资源权威及原事实配额保持。普通/staged 候选共享原始事实，冻结列映射/early 依赖的完整重验继续按原合同补齐，不以仅能跑通 SQL 冒充所有 C4 验收。

验证先新实际 CBO SQL、Base+Delta+bitmap 的普通/staged work 回放及已捕获 unknown/缺请求，再畸形/重复/乱序/预算导入原子拒绝；补必要原 work、统计与 staged 相邻。公共头改动重建实际依赖闭包，不重复身份/容量/恢复长测。

原 LoadArchive 在成功 clone/swap 后即置 started，禁止同一作用域再次导入；此前适配只在第一次绑定后锁定，违反原一次安装合同。本轮先补实际反例并观察 RED，再恢复成功导入立即锁定；非法/超限导入仍不锁定，允许在尚未成功安装时纠正输入。16种布局结构/预算反例、发布证明拒绝、外置Base+Delta+bitmap与实际CBO SQL纯归档消费均纳入本轮定向，不新增设计决策。

本轮结果：[原始布局检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_planning_layout_checkpoint.json)。真实 CBO Capture 完整性及成功导入后二次导入两个反例均实际 RED→GREEN。修复后17项通过、0跳过、4秒；177项源码/输入/实际产物冻结保持，所用公共头闭包与改动行格式/diff检查通过。外置Base 6000物理行、Delta及bitmap下5999可见行，普通/过滤/staged九项工作量与捕获完全一致；环境剪枝策略反转仍只消费归档，真实CBO SQL返回5998/payload且实时统计观察为0。16类畸形/超限布局导入原子拒绝、修正后可安装，发布版本变化在消费前拒绝，已捕获unknown不重新观察。

下一项保留完整请求/批大小/额外early依赖的归档证明与Native绑定重验，以及原C3/C7等消费者验收；本轮只关闭临时缺布局占位，C4与全项目标继续活跃。远端3f6331fa04f的四个CBO生产/头及优化器测试/文档已审查，无存储或规则交集；正常合并并只补实际集成所需控制，不重复完整领域或规模矩阵。

集成已完成：正常merge209e552173f合入3f6331fa04f，存储及测试与f8c9b07b379完全相同。实际host/扩展依赖闭包构建exit0；只补新归档普通/staged work与真实SQL/列统计及原work、默认/CBO过滤和profiling六项，全部通过、0跳过、1秒，177项源码/输入/实际产物冻结保持。与合并前17项为独立纪元且存在重叠，不相加宣称一次23项全绿。原请求/批大小/额外early证明与完整C4及其他专项任务保持活跃。

### 当前切片：原 batch capacity 绑定证明

原 RocksCatalogSession::Prepare 对 captured.batch_rows 与当前准备值做精确比较；之前的Native源记录缺少此证明。同一DB重开后Native读批1024→512、identity/descriptor/sequence不变的真实CBO SQL反例已实际RED（最初夹具在无活动事务调用Catalog，已修正后确认目标失败）。按Native既有 StorageReadRowCapacity/标准向量上限生成逐投影宽度的实际批容量，纳入同一有界owned源记录、导入结构校验和绑定比对；staged成本/程序读取已捕获值，公式及默认不变，不按SQL/谓词另建请求键或执行计划序列化。

额外early原合同指可选运行时hint上界。Native通用TopN目标按filter_pushdown等现有资格识别；不能仅凭Rocks没有显式TopN字段便登记为空。本轮不写假的known-empty，下一项接实际query-wide资格与lineage/可达CTE依赖证明，保留普通合法候选和原Native冻结输入重验。完整C4仍未完成。

验证只跑新重开批策略反例、原Scope/布局归档及staged相关定向，公共头重建实际依赖闭包；不重复容量/恢复长测。非法批数组和失败后修正导入应拒绝，改变环境策略仍纯归档，恢复原批策略可重放。

本切片结果：[批容量证明证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_planning_batch_checkpoint.json)。同源/同快照重开1024→512未拒绝的目标反例RED→GREEN；最终10项通过、0跳过、2秒，177项源码/输入/产物冻结保持，实际公共头闭包及改动行格式/diff检查通过。五类畸形/超限批数组导入原子拒绝后可修正；恢复1024且metadata4→8MiB而实际容量相同时接受，证明确认的是Native批容量而非原始配置。改参数及materialized可达CTE真实结果分别5997起三行/5998起两行，Archive实时统计观察为0；不新增query/predicate请求键，也不冻结错误的查询结果。

下一项：复用OptimizerExtension的pre-optimize根入口，按Native GetTopNFilterTargets/GetPushdownFilterTargets资格和lineage、可达CTE收集原additional-early上界，并接同一源记录和Native冻结绑定重验。先写实际TopN/计算列/CTE依赖变化反例；不把当前缺失登记为空，不新增Native优化器或runtime hint旁路。完整原C4步骤4/5和其他专项任务继续活跃。

### 当前切片：query-wide additional-early 证明

ORDER BY id LIMIT 1捕获后改为ORDER BY value LIMIT 1仍被Archive接受的真实SQL反例已RED。复用更早且覆盖关闭optimizer情形的现有PlannerExtension post_bind：从完整绑定根收集带LIMIT/TopN的可能order依赖，通过Native GetPushdownFilterTargets及既有CTE目标collector识别资格和lineage，只遍历可达materialized CTE producer；计算列/不明lineage保留unknown。原普通ORDER BY不带LIMIT不增加依赖。

同一owned源记录保存captured/known/有序逻辑列ID并原子校验；源成本与冻结staged计划共享该证明。extra early列并入原early集合；与正向storage预过滤叠加时沿原CCostModelGPDB保留普通候选，不虚构row-work节省。无scope的Native SQL也通过同一post_bind准备；直接Native回调控制显式调用同一准备入口，不造私有重放器或SQL-key记录。准备/保留预算沿宿主权威，Capture容量失败标不完整并保守降级，Archive拒绝缺失/不匹配，不新增优化器或hint生产器。

先新真实SQL证明，再TopN/计算列/可达和unused CTE、不同参数/依赖变化、非法列/unknown值/缺证明导入及Native冻结绑定控制。改公共Native目标collector声明只暴露已有实现，重建实际依赖闭包；不重复既有容量/恢复或完整CBO矩阵。

实现核对与反例：Windows测试模块和loadable Rocks DLL的回调地址不同，改用get_table_entry返回的Rocks catalog权威识别实际源，四项接线控制已通过；禁止用地址或函数名充当可移植身份。新增真实SQL矩阵覆盖纯ORDER、计算lineage未知、可达/unused CTE及关闭optimizer，均已通过。冻结staged计划额外验证当前绑定的依赖证明；旧计划依赖变化、不同但等价snapshot绑定的错误依赖以及预算失败仍沿用旧证明均已观察RED。修复后预算失败清除查询源证明，保留普通work，资源恢复后可重新准备；不允许借旧original对象替代当前绑定证明。

本轮结果：[额外early检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_planning_early_checkpoint.json)。四个真实缺口均实际RED→GREEN：TopN依赖变化未拒绝、旧冻结计划未核验新证明、准备预算失败沿用旧证明、鲜绑定借旧original证明绕过验证。最终25项通过、0跳过、44秒；178项源码/输入/实际产物冻结保持，实际公共头闭包及改动行格式/diff通过。三项新注册控制包含七种SQL矩阵：纯ORDER、未知计算lineage、可达/unused CTE、关闭optimizer、PK最后的物理排列及同源两alias；有普通work保底、预算恢复及匹配/错误新绑定控制。六类非法依赖导入原子拒绝、缺请求拒绝，Archive观察为0。

按原始freeze.json更正上两轮文档计数181→177（对应layout remote和batch final）；原JSON、通过/跳过数和冻结结果未变。本轮仍按实际178计。完整C4不提前关闭：下一步对照原CPlanningFacts，检查Live的ScanSource特殊保留、源synopsis/layout保留降级和计数准入口径，补仅缺失的原消费者证据；不机械重跑上述25项或已通过规模/恢复矩阵。

远端2453e7e8af7已审查，仅CBO源注册/统计生命周期四个生产/头及优化器测试/文档，无存储或规则交集；本切片提交后正常合并，重建实际闭包，只补归档/依赖/CTE/Native统计所需集成控制，独立纪元保存。

本轮集成：正常merge0284895010c合入2453e7e8af7，所有存储/证明/测试源码与d806204ae65完全一致。实际依赖闭包构建exit0；七项额外early/可达CTE/当前冻结绑定及batch/行数/布局/列统计归档控制通过、0跳过、8秒，178项冻结保持。与合并前25项是独立且重叠纪元，不合计为一次32项全绿。原Live保留与降级/准入及最终C4消费者复核继续活跃，其余已授权迁移任务保持原范围。

### 当前切片：Live特殊源保留与原降级顺序

原ScanSource明确将Live按Capture保留源，通用Observe调用仍直接走provider；Live导出为空的真实预编译SQL反例已RED。恢复Live身份/batch/依赖/布局源记录保留，普通行数/列统计保持实时而不填Capture缓存；作用域预编译语句同样重绑定，并验证当前facts权威。默认无scope的原缓存路径不改。

原Measure明确计入Base/Delta/synopsis数组元素；属性映射等标量数组只计payload/allocation，不将原MAX_ENTRIES误解为仅map键数。下一步同一源保留超限先去synopsis再去可选布局，消费准入后的结果，不能Capture用完整Live成本而Archive用降级成本。保留原16MiB/64MiB/65536上限与宿主预算，不新增旁路或资源池。先定向反例和有必要的模式/成本/未知相邻，不重复完整领域或容量/恢复长测。

本切片结果：[Live与源降级检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_planning_live_degradation_checkpoint.json)。真实Live源保留反例与同一作用域65536-entry容量反例均RED→GREEN；第三源保留2048个Base页但无synopsis，第四源保留captured-unknown布局，作用域仍完整。Capture/Archive普通与过滤work的九个字段、known/unknown一致，四表真实SQL行数一致，Archive实时统计观察为0。最终七项通过、0跳过、3秒，178项源码/输入/产物冻结保持；实际闭包构建、改动行格式和diff检查通过。

夹具过程单独保留：纯flush和大批rewrite不会凭物理page_rows重建旧逻辑网格；窄表逐行rewrite先触维护预算，均不计目标RED。最终改用64列、250/234/32/32行的真实表和原有逐行rewrite，保留相同数组条目压力、降低重写行数；仅夹具预算调整，产品上限不变。过滤控制经既有storage predicate回调接线，synopsis缺失时过滤work仍未知，不将普通work存在误要求为过滤work存在。

下一项是原源标量数组的entries计数准入和最终producer→consumer退出核对：现Native对schema/batch/early标量数组额外计entries，而原相应数组仅计payload/allocation，须按原合同逐项纠正与补边界证据。Base/Delta/synopsis元素继续计entries；禁止借此取消原有数组元素计数。完整C4及其他已授权任务保持活跃，不重跑已验规模/恢复长测，不新增设计决策。

### 原源标量数组准入计数纠正

schema列/tablet ID、batch容量和additional-early标量数组恢复原payload/allocation计费，不额外占entries；源键、Base/Delta/synopsis元素及原有结构/字节上限保持。Dependencies准备和导入MeasureRecord同口径。真实64列250/250/10/10行临界形态已先RED（第三源synopsis被提前去掉）再GREEN；原250/234/32/32降级形态仍保持先去synopsis、后布局未知，不能借修正计数取消原数组条目上限。

[本轮证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_planning_scalar_entries_checkpoint.json)：五项定向通过、0跳过、5秒；同一注册测试含上述两种真实布局形态，Capture/Archive普通/过滤work、未知状态、SQL行数一致且Archive实时观察为0。178项冻结保持，实际目标闭包及改动行格式/diff检查通过。首次generator共用目录导致重复建表属于夹具失败，改为独立路径后才确认目标RED。与前轮七项分纪元保留、不叠加计数。

原Live特殊源保留、synopsis/layout降级和本次标量准入口径已恢复。下一步仅对照原producer→consumer逐项整理退出映射及尚缺的实际控制，再决定C4步骤4/5/6能否关闭；不重新开发已验证的归档框架，不重复容量/恢复/CBO长测。其他迁移任务仍按主施工队列，设计边界不变。

### 原facts生产者到消费者退出映射（2026-12-13，当前Windows）

原步骤4/5/6已逐项核对，不再循环列为待开发归档框架。[逐项源码/证据映射](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_planning_consumer_exit_checkpoint.json)包含以下链路：

| 原合同 | 当前生产者 → 实际消费者 | 行为证据 |
| --- | --- | --- |
| 身份、schema/属性映射、batch/过滤策略 | Native DB identity+固定snapshot → BindSource → 真实扫描绑定及冻结staged Bind | identity/batch/early检查点；同源重开、物理PK最后排列及当前新绑定反例 |
| query-wide early上界 | 既有post_bind与scan/可达CTE collector → owned依赖 → 普通/staged共同消费及Bind核验 | early检查点七形态、计算未知、unused CTE、关闭optimizer及错误新绑定 |
| Base/Delta/visible/synopsis | 原GetStats → 同一源记录 → ScanWorkState索引 → 原Estimate → Native physical_candidate | layout检查点九项work、真实SQL和降级/未知控制 |
| 列统计与行数 | 原Analyze原子发布/GetColumnStatistics、GetStats → Rows/Columns → 原生StatisticsPropagator及CBO NativeStatisticsProvider | analyzed/publication/scope检查点；没有新增SQL ANALYZE |
| 模式、导入和原配额 | 同一PlanningFactsScope/State → 校验计量后swap、作用域预编译重绑定 → 所有生产回调 | Live特殊保留、一次导入/失败原子性、已知/未知/缺失区分、共享预算及先synopsis后layout降级 |
| 原规划消费与owner | 真实CBO查询/EXPLAIN → 已导入事实 → Native计划/普通及staged成本；返回spans持事实owner | 新provider隔离控制、相同EXPLAIN/SQL值、作用域及archive销毁后返回列/页仍有效 |

新增`rocks_planning_archive_provider_isolation`将真实Rows/Columns/Layouts所接收的三个实时回调设为调用即抛错；先直接调用确认三个拒绝有效，再验证归档known/unknown/missing均不调用。已知归档得到逐字相同的真实CBO EXPLAIN，unknown保留正确SQL结果，missing明确拒绝，实时观察均0。该拒绝回调是在实际共享facts方法边界供应，并非对SQL执行物理FS/RocksDB做故障注入；实际SQL调用链另以源码与0观察控制核对，不能混称二者。

本轮仅新增测试和退出映射，生产源码/成本常数/资源/格式不变，编译修正只涉及本仓库异常匹配宏。最终三项通过、0跳过、1秒，178项输入/产物冻结保持，测试bundle/repo构建及改动行格式/diff检查通过。旧各检查点保留原源码纪元，不相加冒称一次全绿；无新全域、规模、恢复或其他平台结论。CMake只注册一份facts实现，临时RequireLayout路径已在原layout切片删除，无新私有重放器、SQL入口或整执行计划序列化要求。

接下来转原C3批量/选择性读取消费者与C7类型/临时目标/收据审计，按已完成证据排除重复任务；C5/C6及S6/S7仍依主队列，不以本次facts退出代替总体迁移验收。
