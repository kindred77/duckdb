# 原规划事实与列统计迁移核对及实施顺序

2026-12-13当前核对：Native scan 的列统计消费者已在 rocks_scan.cpp::GetColumnStatistics 接入，test_catalog_scan.cpp::rocks_scan_analyzed_statistics 已覆盖 SQL 列顺序、未知失效及两种规划入口；下方早期“消费者未接”不再作为待办。原显式 Analyze API 的并发/取消/WAL故障合同已补验，见文末。本次只迁移原功能：原 translator 生产源码没有 SQL ANALYZE 入口，新增 SQL 命令不作为迁移退出门；完整原规划事实归档/导入/重放仍未恢复。

> 执行方式：按 executing-plans 在当前分支逐项实施；不启动子代理、不另建工作树。本文属于当前迁移专项。

日期：2026-12-10。原源码冻结在 `a81b9c3987193bceab22da8cbc02a3735b1caa6d`；最初核对只有源码证据；后续列统计存储API切片已有下方单独结果，不能倒填为原审计时已完成。原文件与 Git blob 的规范化字节一致，见[审计证据](acceptance/storage_original_planning_audit.json)。

## 已确认的遗漏

| 原源码与合同 | 当前入口和实际状态 | 待恢复内容 |
| --- | --- | --- |
| `optimizer/libgpopt/{include/gpopt,src}/metadata/CPlanningFacts.*`：Live/Capture/Archive、SRecords、LoadArchive/ScanSource | `execution/rocks_scan_work.cpp` 的 ScanWorkState 只做规划期本地捕获；NativeOperatorSnapshot 做内存复制；TableScanPlan 只提供 Bind | 完整事实捕获、归档导入及仅消费归档的重放，不把共享指针或 Copy 当归档 |
| `translator_duckdb/src/RocksCatalogSession.cpp::Prepare`：先核验源与依赖，再使用 captured facts；Archive 不调用实时统计观察 | 当前 RocksScanBind 已冻结 view/策略/谓词，StagedSourcePlan 校验当前输入，但没有归档事实入口 | 保留逻辑源身份、schema/物理列映射、revision/快照及查询额外早期依赖；同一事实用于成本和执行证明 |
| `storage/src/column_statistics.{h,cpp}`、`column_page_tablet.cpp::Analyze/GetColumnStatistics` | StorageDomain::Analyze/GetColumnStatistics、累积/持久 codec及rocks_scan的statistics回调已接；catalog无绑定view的fallback保持未知 | 原显式API/Native消费者已有定向证据；完整facts归档仍须消费这些真实源 |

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

1. [x] 当前Windows切片已验证分析累积与持久 codec，见[证据](acceptance/storage_original_analyzed_statistics_checkpoint.json)。原实施要求：先在现有 Rocks Catch bundle 写原合同反例，再用 Native Vector 迭代器读取 DataChunk；复用原 codec/校验、宿主预留和现有持久元数据入口。候选文件为 `storage/column_statistics.*`、公开存储统计头及 `test/rocksdb` 现有注册，不搬旧 ColumnBatch 执行表示。验证 NULL/空表、四类当前支持类型、长字符串、NaN/正负零、精确 NDV 及耗尽未知、错误输入和损坏记录。
2. [x] 显式 Analyze/GetColumnStatistics 存储API及本轮发布边界通过：pending/Base两种输入的WAL故障、旧快照/owner、同表和其他表冲突、读中取消、Native拒绝和私有overlay均有实际控制。新增SQL入口非原工程功能，不列为本轮退出门。原实施要求：复用当前 cursor、snapshot、事务 writer gate 和原子提交域，先验证有界扫描/取消/并发写冲突、发布失败不安装、旧快照及重开、新鲜度失效；不得按 chunk 发布。原生 `plan_vacuum.cpp`/`physical_vacuum.cpp` 只支持DuckDB表；本轮不为新增SQL入口改通用执行器。
3. [x] 原Native列统计消费者已接入并核对：rocks_scan.statistics按绑定view消费，传统StatisticsPropagator与CBO NativeStatisticsProvider均调用同一回调；原SQL列顺序、copy owner、旧/新鲜度及默认/CBO查询控制通过。此项不代表完整facts归档或成本比较关闭。原实施要求：优先 `TableFunction.statistics/statistics_extended`，使用同一 RocksScanBind view 与不可变 owner；复用 Native BaseStatistics、NumericStats/StringStats/DistinctStatistics 及现有 CBO StatisticsProvider，准确表示 NDV 精确/未知和边界可信度。验证真实 SQL 与默认/CBO 计划，不以手工注入统计或读取 wrapper 测试冒充接线完成。
4. [ ] 恢复规划事实归档。先核对 Native StatisticsProvider 已有 BaseStatistics BinarySerializer 快照元数据、TableFunction serialize/deserialize 与逻辑计划序列化的实际边界。当前尚无可直接挂接的完整 planning-facts Archive 容器；先据原合同确定必要接口及源身份映射，再实现共用捕获/导入/消费，禁止造只供测试调用的 Rocks 私有重放器。已注册普通候选保留，不改变成本常数或另建优化器。
5. [ ] 验证归档真实消费。捕获后移除/阻断实时统计 provider，Archive 仍得到同一可用/未知事实与候选；改变环境策略不能重新观察。缺键、schema/revision/snapshot/列依赖不匹配、超限、损坏/重复/乱序页、未知版本须拒绝。不同查询参数/CTE/额外 early 依赖不得错误共享；H=1 验证不冒充分布式验收。
6. [ ] 每切片删除被替换的重复实现/构建注册及失效测试，保留有效反例；补源码到消费者映射及定向证据，英文 commit 并正常 push。完整回归必须按实际影响面提前限定；此审计不授权全库、sanitizer 或性能长跑。

原统计先恢复到可供 Native 捕获的真实源，再恢复完整事实归档，避免先建立没有生产者的归档框架。其余 C3/C5–C8、S6/S7 仍按[主文档](主跟踪文档.md)推进，本核对不关闭 C4。

当前存储适配结果：摘要式旧schema列名在Native存储定义中不存在，schema digest使用已有column_id/physical_type/PK/nullability；原记录header/flags/sequence/checksum和64字节端点codec保留。共享native DB下保留严格snapshot/source sequence及单Put发布，其他写入引起冲突或新视图未知，私有overlay也不复用已发布统计；未另加持久版本。此保守可用性边界须在后续Native消费者验证中覆盖，不以已返回统计冒充全量生产接线。最终25项相邻通过、0跳过、6秒；无SQL ANALYZE、并发/故障注入或平台整体验收结论。

## 当前实施切片：原Analyze发布边界（2026-12-13）

依据原步骤2，复用test_wal_faults的WalFault/Environment/CheckpointLocalFileSystem及原AnalyzeOptions，不新建故障框架或改原存储设计。目标：pending与外置Base两种输入上，原WAL Append前失败/成功Sync后报错均进入NeedsRecovery、禁止继续发送写，旧快照/统计owner仍有效；重开分别恢复原统计/新统计，原数据/PK完整。统计单条envelope的source/snapshot sequence区分旧/新安装，不以同一row_count冒充原子发布证明。

复用现有FS暂停器增补一次Base读取暂停：分析取得原快照后在读Base时暂停，分别取消、同表提交或同原子域其他表提交。取消不发布，介入写入按已记录的严格DB sequence合同拒绝发布，旧统计owner保持；解除暂停后请求结束并可显式重试。所有测试线程共享状态先声明、故障解除/join guard后声明，异常退出先释放IO再join；不降低预算或添加产品测试钩子。仅构建原测试bundle和repo，先新定向，若发现产品缺口按真实RED→GREEN修复；随后必要原列统计/Native消费者相邻，不跑全域或旧规模矩阵。SQL接线和归档仍是独立活跃未完成，不能用本切片冒充完成。

### 当前发布边界检查点与迁移边界纠正

[完整证据](acceptance/storage_analyzed_publication_checkpoint.json)。新WAL与交错控制2项通过、0跳过、1秒；预定相邻11项为10通过/1准入夹具失败/0跳过、9秒。唯一失败是夹具误以为一份普通租约占满节点；原Native按共享128MiB额度准入并发，改用既有三个租约占120MiB的原控制后，失败项通过、0跳过，不重复10个已通过项。各纪元冻结输入/实际产物保持；只有test_wal_faults.cpp和测试bundle发生变化，生产代码、参数与资源边界不改。复用原CheckpointLocalFileSystem增一个Base读取暂停点，无产品钩子。改动行格式和diff检查通过。

原源码a81b9c39871的Tablet::Analyze在扫描后持原writer核对取消与DB sequence、再单Put发布；新控制对应此原合同。只读核对原translator_duckdb/src的全部cpp/h/hpp，大小写不敏感搜索analyze/vacuum无生产入口，旧translator测试通过显式Tablet::Analyze提供列统计。Ruling：撤销历史计划把“新增SQL ANALYZE入口”列为迁移必做的推断——用户要求迁移并禁止擅自扩设计，原API/Native消费者已恢复，不能自行新增SQL命令或修改SQL事务语义。将来明确要求SQL入口时另行确认；原facts Capture/Archive/import/replay仍是本轮必做，未以此移出范围。

## 原facts归档下一切片的复用入口（2026-12-13，只读核对）

- 原CPlanningFacts::Records/LoadArchive是有界、独占值语义的typed records，导入先全量校验/计量再swap，且必须先于首次请求；原合同不要求新增数据库文件或第二持久层。Native实现须恢复Live/Capture/Archive模式、已捕获unknown、缺请求拒绝和纯归档消费，不能把现有shared owner或CopyStatistics直接命名为Archive。
- 当前rocks_scan_work.cpp::ScanWorkState/SourceFacts已保存Base/Delta/visible/synopsis并消费原GetStats，含现有16MiB/65536项边界和capacity fallback；它仍用entry/view作规划期本地索引，没有归档导入。优先扩展这个真实生产者，并复用Native BaseStatistics的既有序列化/快照元数据及TableFunction serialize/deserialize入口。下一步核对LogicalGet的函数/表反序列化及work-state归属，再选最小接线；不先造仅测试可用的重放器。
- 当前catalog.identity仅含格式及catalog编号，不是跨不同数据目录的唯一源身份；不能用路径/运行时Catalog OID或view指针替代原source identity。已有RocksDB DB::GetDbIdentity读取Native IDENTITY，db.h:2830及db_impl.cc:7218有现成接口，应先验证同DB重开稳定、两个独立DB不同以及复制/副本语义，再结合已有catalog/schema/table/tablet及schema/revision/snapshot证明作Native必要映射。此处没有决定新增存储身份字段或格式，也不把Native物理DB身份冒称全局cluster身份。
- 原ScanSource完整性校验（列映射排列、所有列行覆盖一致、固定Delta分块、摘要顺序/覆盖/类型和值域）及16MiB payload/64MiB allocation/65536 entries均保留。先完成上述接口/身份复用核对与有界载体，再以实际捕获→导入→关闭实时观察→规划/绑定使用同一记录证明生产消费；成本和执行证明共用事实，Archive缺键不得回退实时观察。
