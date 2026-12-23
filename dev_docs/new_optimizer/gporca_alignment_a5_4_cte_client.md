# A5.4：非递归 CTE 客户端接纳与重绑定

更新：2026-12-10。范围为已支持非递归 CTE 的公共入口；Task 6 / A5.4 与 A5/A6 整体仍未完成。

## 接纳合同

此前固定构造、统计、实际搜索、producer 要求回推及等待/恢复已有切片证据，公共入口仍统一拒绝 CTE。
本切片在 `CostBasedOptimizer::CanOptimize` 的既有有界遍历中维护只读词法作用域，接纳受支持的非递归 producer/consumer。
producer 对自己的定义不可见，对 query 孩子可见；嵌套 producer 可读取祖先。全图 producer ID 必须唯一，
列数及已经解析的类型（含 collation）必须匹配。尚未解析的类型仍由后续固定构造完整解析并在依赖回调前检查，不在预检阶段修改输入。

CTE scan 单独匹配现有 COLUMN_DATA_SCAN 实现，不开放任意 CHUNK_GET。
递归、recurring、孤立 consumer、自引用、重复 producer 和布局错误保持拒绝；原有 raw outer depth、
表函数 bind-copy/table-in-out trait、优化器扩展回调等保护不放宽。
进入后沿同一 Memo、NativeRuleSearch、SearchEngine、选定配方及原生 builder 执行，没有第二套优化器。

原生 ADAPTIVE 工厂的构造参数与资源合同固定，最终 fanout 模式允许随实际管线和运行时额度决定。
本切片复用已验证的参数交接、条件峰值及运行时资源拒绝/恢复，不伪造规划期模式，不替换为总是物化。
模式相关的精确定价与性能校准仍属 A6；接纳不等于承诺全部模式都满足某个硬内存额度。
`debug_enable_cbo` 默认仍为 false。

## 实际客户端验证

- 零/正常可选工作预算 × 共享/嵌套 CTE，共四组合。直接规划并经实际 CBO 优化确认选定 CTE 实现，规划期间序列不前进；释放该物理图与绑定对象后，再由正常 Connection 查询各执行三次。
- 独立 VALUES oracle 核对五行结果的重复值和 NULL，序列列核对每次 producer 恰好求值四次，三次后从 1 增至 13；collector 核对真实图中的一个/两个 CTE。只读 post-bind 观察器确认每个完全绑定的 CTE 计划均被 ShouldOptimize 接纳，不安装自制客户端物理根。
- API Prepare 的参数从 1 改为 2，随后插入新行并 ALTER TABLE 触发目录重绑定；完整聚合行、NULL 和输出名称保持正确，重绑定的 CTE 计划仍接纳。绑定可多次执行，不把绑定次数误当查询次数。
- 非法作用域及布局、recurring 与递归计划的负回归确认接纳边界。

功能 RED 为新增三项测试中的两项失败：四个共享/嵌套组合被 CanOptimize 拒绝；两个参数预算组合虽由旧路径返回正确结果，但观察到的六次完全绑定均未接纳。
初次 fixture 使用不存在的 PlannerExtensionInfo.Cast 所致编译失败已纠正，不计作功能 RED。

## 验证与剩余边界

[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_client_v1/result.json)与[身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_client_v1/identity.json)。
最终定向三项通过、0 跳过、1 秒；完整当前 CBO **589/589、0 跳过、133 秒**，计数重叠。
156 份相关源码/测试、7 运行文件、17 参考在完整门前后相同，原有 43 份工作文件保留；范围格式及 diff 检查通过。
公共入口改变已有规则/客户端输入的接纳路径，因此需要当前完整门，不能复用旧 586 门作为本纪元证据。
没有修改原生执行实现，不重复默认原生门；也不把这些检查宣称为 A6 的完整产品/配置或性能验收。
参考仍为既有 17 份读取快照，不宣称统一上游版本或完整依赖闭包。

本切片不关闭独立 consumer 的完整属性组合、未知统计、重扫/物化边界、其余相关/Delim/递归/特殊入口，
也不关闭并发关闭、阻塞 I/O、所有外存/结果格式等生命周期范围。
Task 7 实际阶段策略、Task 8 全族迁移与旧代码退出、Task 9–10 完整验收/校准及最终整分支 review 仍有效。

## 后续默认相关入口

[默认相关 SQL 客户端](gporca_alignment_a5_4_correlated_client.md)补充 LATERAL、EXISTS/NOT EXISTS、标量 SUM/COUNT 的实际 CBO 搜索和正常预备图重复执行。本文显式 WITH 用例的 post-bind 观察器不用于这些相关 SQL 的最终准入判断；完整去相关化发生在该回调之后，后续证据使用完整 Planner、真实搜索与实际客户端图。当前完整 CBO 621/621 通过，其余 Task 6/Task 8–10 边界仍按主清单审计。
