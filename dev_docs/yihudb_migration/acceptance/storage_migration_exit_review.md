# 当前 Windows 迁移退出门核对

2026-12-13；对应 storage_plan.md 当前 P0/P1 和 design.md 第10节。范围是已确认迁移能力及其当前 Windows 验收；原未完成并行 SQL、平台/复制等用户后置事项保持原边界。当前文件随最终运行收口，不以旧阶段 checkbox 或一次测试冒充整个产品交付。

## 八类退出门

| 退出门 | 当前生产者与真实消费者 | 对应证据及限制 |
| --- | --- | --- |
| 边界/构建 | extension/rocksdb 与 program 的目标级依赖、原生 DuckDB host/扩展/bundle | storage_s1.json、source_manifest.json 和本轮真实依赖闭包；vendored RocksDB/replxx/indicators 来源及许可已有核对。没有 GPOS/Velox/旧 translator 产品依赖，不从原 yihudb checkout 链接。原生后端仍参与 SQL 对照 |
| 协议/终端 | MySqlServer → DuckDbSession → 原生 QueryResultStream；dbclient 的流式消费与终端输出 | protocol.json、server.json、client.json、program_review.md 及当前 [rocks_mysql]/[mysql_rocks_node_policy]；真实 wire Rocks DML/事务/CBO 与默认策略可消费。真实交互终端视觉/编辑/密码尚未运行，保留原边界，不把非TTY测试写成真实TTY验收 |
| 批边界 | Base/Delta 共用原列编码，DataChunk 的 Values/Writer、输出 owner 与预算 | storage_s2.json、storage_original_fixed_delta_checkpoint.json、storage_original_string_ingress_checkpoint.json、storage_scan_cache_lifecycle_checkpoint.json；四种业务值类型/两种单列PK及 NULL、输入复用、晚错误/保留输出控制。旧 S2 的 rowset 文本仅历史，当下沿 tablet/RG/ordinal |
| SQL/类型 | RocksCatalog/Schema/TableEntry → 原生绑定及 INSERT/UPDATE/DELETE/MERGE、rocks_scan → 原生计算 | storage_s4.json、storage_s5.json、storage_s5_review.md、storage_original_positions_checkpoint.json 和本轮四个实际SQL文件；join/聚合/order/window、默认/CBO有现有消费控制。无PK/CTAS/不支持类型与语句显式拒绝；未承诺全部 DuckDB 类型与任意DDL |
| 事务 | 原 StorageTransaction 的完整语句/事务 → 原子 Rocks WriteBatch、PK/固定累计Delta/持久bitmap/收据 | storage_2345_requirements_audit.json 最终17条核对、storage_operation_receipt_checkpoint.json、storage_native_reclaim_checkpoint.json；原 UNKNOWN/恢复栅栏、OperationId 整事务重试、跨表/tablet及取消/晚错误原子性保持。原生跨catalog写限制保持，不宣称分布式原子性 |
| 持久化 | Base durable-before-publish → 同域manifest；快照/文件pin → 有界引用回收与重开 | storage_base_sync_process_checkpoint.json、storage_wal_process_checkpoint.json、storage_process_recovery_checkpoint.json、storage_gc_process_checkpoint.json、storage_gc_remove_process_checkpoint.json、storage_explicit_maintenance_checkpoint.json；真实进程退出与错误注入分开，缺文件/未知格式fail-closed。未声称硬件断电/所有文件系统证明 |
| 资源/性能 | 原共享 NativeResources 与宿主预留、scan/txn/维护子限额 → 自动落地/债务/GC；直接供数、ColumnDataRef计算与完整SQL | storage_maintenance_admission_checkpoint.json、storage_memory_hard_checkpoint.json、storage_disk_hard_checkpoint.json、storage_multidomain_overload_epochs_checkpoint.json、storage_pending_default_capacity_checkpoint.json、storage_base_physical_memory_checkpoint.json 与本轮 storage_pipeline_exit_checkpoint.json。Windows 有限规模/持续写入、旧快照、恢复/资源释放证据保留各自纪元；不是硬RSS上界、TB/百亿行或无限长期证明 |
| 原生/CBO | 原生普通规划和显式 debug_enable_cbo 路径 → 实际 Rocks SQL、统计/facts/archive/CTE消费者 | storage_native_analyzed_consumer_checkpoint.json、storage_planning_consumer_exit_checkpoint.json、本轮11项消费者及性能用例末尾显式 CBO 校验；默认仍false。独立优化器 Q16 原300000预算仍失败，历史 SAMPLE/取消问题仍归 new_optimizer，不隐瞒或通过关闭优化器消除 |

## 性能结论的边界

本轮补齐此前缺失的对照：相同生成数据与全值校验下，分开测 Rocks cursor 供数、原生内存表 SQL、预载 ColumnDataRef 上的原生 SQL 以及完整 Rocks SQL。预载路径仍包含列集合扫描、绑定/规划和原生计算，不能称纯算子内核时间；各路径耗时不能相减当作精确算子分解。直接 cursor 窗口包含行数/主键和累加消费，避免未消费输出；完整逐行 oracle 在计时外。

原生表是同机内存原生存储对照，Rocks Base 是文件系统上的热态数据；没有制造两侧相同冷态或产品性能持平的结论。样本显示的供数差距和重写后全扫描成本如实保留。当前每列累计Delta/持久bitmap和原RG重写默认没有因性能数字改变。当前重写前后解码页数若相同，不能套用旧数值夹具的页几何归因；尚未取得函数级归因的墙钟差只记录为观察。

Windows 进程 CPU、内存与 I/O 采样包含数据准备、独立oracle、两种后端、旧快照及测试结果，并非单路径资源；OS传输字节不是物理盘字节。Base有效/退役字节在计时外记录，可描述原子重写输出/快照保留，不等于 Rocks WAL/SST/设备的总写放大。既有 Base布局输入/输出证据继续保留在 storage_sql_layout_cost_checkpoint.json 和 storage_base_physical_memory_checkpoint.json。

## 审查与待办边界

这是作者按用户不使用代理的要求进行的单独自查，不宣称新的独立审查。原 S1—S5 的独立审查及真实修复证据仍有效；原存储生产源码和程序在 a7e575509f3 到本轮起点29ac45848aa没有变化，本轮新增验收用例没有修改生产设计、格式、默认阈值、预算或调度权威。远端 CBO 改动按各自产物纪元记录。

尚未关闭的独立范围：真正并行 SQL source，Linux/sanitizer、分布式/replication、L3、发布文件跨事务追加、前台软减速；完整类型/更多DDL、大事务spill、长期规模和发布打包/真实终端仍按遗留清单处理。原 CBO Q16/SAMPLE/取消问题不由本核对关闭。当前Windows验收不代表全产品上线或未来功能完成。

最终运行及本轮 P0/P1 完成核对见 [本轮检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pipeline_exit_checkpoint.json)。
