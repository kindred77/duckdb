# A5.1c：其余实现与入口审计

状态：**进行中**。本表覆盖当前 26 个候选工厂实现和 3 个语句包装实现，只是 A5.1 的清点范围；完整产品域继续以 S5/S6 矩阵为准。已有 finalizer 不等于该族全部合同已验收，也不能把工厂未枚举的产品入口归为永久不支持。

## 统计与定价路径清点

| 实现 | 当前路径 | 尚须核对 |
| --- | --- | --- |
| TABLE_SCAN、DUMMY_SCAN、EMPTY_RESULT | `FinalizePlanCost`，叶节点使用完整输出快照 | 来源/未知统计、空关系与语义上界、无子选择的下界 |
| FILTER、PROJECTION | `FinalizePlanCost`，固定子 current/baseline | 列映射、宽度、选择率和副作用相关的提前拒绝 |
| STREAMING_LIMIT、TOP_N | Task 1 已验证小数输入和原生配方基数 | 全族审计中的下界/资源消费者 |
| UNNEST | Task 1 保留原生派生服务；本切片补齐扫描 LIST_STATS 进入关系统计的通路 | 来源、保守保留/复制及未知总长度已验证；全族提前拒绝/失败发布和剩余原生类型行为继续核对 |
| ORDER | `FinalizePlanCost`；排序布局来自原生服务 | 固定子统计与原生排序状态/资源拒绝一致性 |
| CROSS_PRODUCT、HASH_JOIN、NESTED_LOOP_JOIN | `FinalizePlanCost`，固定全部子统计 | 方向、域/宽度、算法准备和提前拒绝依赖 |
| HASH_AGGREGATE、PERFECT_HASH_AGGREGATE、PARTITIONED_AGGREGATE、UNGROUPED_AGGREGATE | Task 2 已验收完整统计、元数据/资格重准备及受控空间；本切片移除分区聚合的额外提前资格门 | 本切片已验证；完整产品域迁移和 A6 门仍待后续 Task 8–10 |
| UNION_ALL、UNION_DISTINCT、EXCEPT_ALL、EXCEPT_DISTINCT、INTERSECT_ALL、INTERSECT_DISTINCT | Task 2 已验收原生布局、定价、未知统计及受控空间 | 完整产品域迁移和 A6 门仍待后续 Task 8–10 |
| WINDOW | 本切片改为完整选定输入；强制派生输出对；保留原生分阶段布局 | 本切片已验证；全部提前拒绝和失败发布审计仍待完成 |
| SAMPLE、SAMPLE_SCAN | 独立 finalizer 原子准备 current/baseline，再消费完整快照定价 | 本切片已修复输出配方基数；原生采样程序的 cardinality 合同独立于成本点估计。剩余下界/失败发布审计继续推进 |
| TOP_KEY_FILTER | 本切片接入 `FinalizePlanCost`，删除旧 `FinalizeSelectedRows`；保留选定来源 key 容量包装 | 本切片已验证；全族提前拒绝和失败发布审计继续推进 |
| EXPLAIN、PREPARE | `SelectStatement` 递归选择内层，再构造固定语句包装 | 包装入口、诊断模式与内层固定选择一致性 |
| COLUMN_DATA_SCAN | EXPLAIN SQL/仅优化结果的物化诊断输出 | 材料化输出合同；不能误称为通用竞争候选工厂 |

## Window 切片

参考仍为 A0 冻结的本地 YihuDB/GPORCA `CCostContext::DeriveStats/CostCompute` 与 `CExpressionHandle::DerivePlanStats`：先取得固定子选择的 current/baseline，完整派生后定价；不要求复制 GPOS 所有权或 ORCA 节点布局。两个参考文件的 SHA-256 在本切片重新核对一致。

回归使用真实五行表和 50% BERNOULLI，固定选定统计为 2.5。覆盖流式/阻塞 Window、统计传播开关、零/正常预算八组合。原代码观察到 96 个失败检查：原生计划基数错误向上取整、成本读取冗余 child.cost、缺少统计对仍可定价。另保留旧元数据行数路径做隔离 RED，两个 SUM Window 用例观察到回调收到 1000 而非 2。

修复让函数元数据与排序描述使用选定快照的原生计划基数，成本输入使用完整选定快照，Window 输出 current/baseline 由现有服务派生。输出宽度仍来自各原生阶段的 TupleDataLayout；不以通用快照宽度覆盖原生排序/物化布局。最终配方使用输出快照的计划基数。统计传播关闭时同样要求父/子完整统计对。

最终验证范围在启动前登记于专项 ledger：新增 Window 回归与固定图重复执行；Window 来源/分区/范围/入口，通用候选、共用函数元数据与受影响聚合检查，计划抽取和完整统计 frontier。该切片不重复整个 CBO 或默认/配置/性能门；这些门仍按稳定检查点和 A6 计划执行。

本页不关闭 Task 3、A5.1、A5 或 A6。待全部清点项及对应证据闭合后才更新整项状态。

本切片验证结果：[记录](acceptance/artifacts/alignment/a5_1_window_cost_v1/result.json)。新增回归 1 项（八组合）、相邻 53 项，共 **54 项通过、0 跳过**；固定图每组合执行两次。74 个源码、7 个运行文件在声明范围内身份稳定，原有 43 个路径未变；构建温度峰值 72.0°C，无温控中断。完整 A5.1c 仍未关闭。

## TopKey 切片

[结果](acceptance/artifacts/alignment/a5_1_topkey_cost_v1/result.json)。真实 5001 行、50% BERNOULLI 的单来源，以及两个该来源的 UNION ALL，分别在零/正常预算下验证。完整配对计划保留 2500.5/5001 的成本估计和原生计划基数 2500/5001；从禁用 TopKey 优化的 SQL 获取完整结果 oracle，固定图每组合执行两次。

原代码四组合观察到 26 个失败检查，修复后新增 1 项和相邻 66 项通过、0 跳过。相邻范围含现有 TopKey key/source 矩阵、配对状态、内存、规则、取消恢复及通用候选/抽取检查。统一服务消费完整父/子统计对；四种缺失统计成员均被拒绝。多来源 key 状态仍由原生容量服务计算。删除原 68 行 `FinalizeSelectedRows`，不保留第二条行数专用定价通路。

此切片未关闭整个 Task 3：Sample 配方基数与原生采样程序的关系、UNNEST 列表统计来源，以及其余实现/入口的下界和失败发布审计仍须完成。

## Sample 配方切片

[结果](acceptance/artifacts/alignment/a5_1_sample_hint_v1/result.json)。六形态 × 两种预算共十二组合：Bernoulli/System/Reservoir 百分比、融合 System 扫描、嵌套百分比及小数输入后的 System 行采样。原代码只有 14 个输出配方基数检查失败；采样程序、采样率和固定执行检查已通过。

最终配方改用完整输出快照的 `GetCardinalityForPlan`，移除无用成本行数局部变量。原生采样程序仍消费原始选定树的 `EstimateCardinality`，不以成本点估计替换：回归独立检查输入基数 5/2，System 行上限 1 与采样率 0.5。成本保留 2.5/1.25，配方使用原生整数 2/1；含 NULL 的固定 CBO 图每组合执行两次，与原生物理生成器的结果一致。

新增及相邻共 **17 项通过、0 跳过**。Task 3 继续处理 UNNEST 列表来源、其余实现/入口及提前拒绝、失败发布审计。

## UNNEST 扫描来源切片

[结果](acceptance/artifacts/alignment/a5_1_unnest_source_v1/result.json)。原生扫描已返回 LIST 总长度，但 `ExtractGetStats` 只保存 base_stats/value_bounds，导致现有 UNNEST 服务读不到 list_stats。本切片仅把同一份已复制的 LIST_STATS 接入关系列统计，继续使用原生 `DeriveListStats`、`ScaleListStats` 和 `ExtractUnnestStats`。

八形态 × 两预算覆盖已知总长度、Sample 保守保留、CROSS 行复制、list_sort、缺失列统计、过滤、NULL/空列表及更新后的累计统计。首次失败含两个未接纳的 table-in-out 夹具；改用实际两行表保留 CROSS 验证后，原代码有 **84 个行为失败检查、无入口异常**。修复后十六组合固定原生图各执行两次，完整结果与 SQL oracle 一致。

原生点估计与实际行数保持分离：五行两元素来源估计 10；50% Sample 输入为 2.5，原生减少行数策略仍保留总长度 10；两行 CROSS 将总长度扩为 20；无列统计仍以五行降级，不假定两倍。当前存储更新后累计总长度为 11、实际元素为 9，仍按原生估计传递，不新授予语义行数上界或硬资源准入。

新增、相邻 C++ 和三份相关 SQL 共 **51 项通过、0 跳过**。79 个源码、7 个运行文件身份在声明范围内稳定，原有 43 个路径保留。Task 3 的其余实现/入口、提前资格与失败发布审计继续有效。

## 分区聚合的元数据资格切片

[结果](acceptance/artifacts/alignment/a5_1_partitioned_metadata_v1/result.json)。原 `Build` 在原生函数统计准备前调用 `CanUsePartitionedAggregate`，按未准备函数的可选 clustered-update 回调提前丢弃候选。合法的原生 COUNT 保留普通更新内核、缺少可选 clustered 内核时，非 NULL 列统计仍可经实际 `CountPropagateStats` 改写为具备该内核的 COUNT(*)；提前检查遮蔽了这条路径。

八组合使用真实分区源，覆盖列下推开关、非 NULL/未知列统计和零/正常预算。修正测试源非下推的全列初始化后，原代码复现 10 个行为失败检查，无入口异常。移除重复的早期复制、排序绑定和资格门，保持原分区键请求；资格仍由公共 `PrepareAggregateCost` 在原生元数据准备后最终校验。未知列统计下缺少内核的方案继续被拒绝，不发布分区聚合成本记录。

新增及相邻 **47 项通过、0 跳过**。每组合实际固定图执行两次；正常预算且有非 NULL 证明时，执行的是搜索引擎实际定价的分区候选，胜者成本不高于该参考候选；其他情况保持合法方案。结果与 SQL oracle 完整元组一致，各组计数 3 独立断言。未使用 mock 成本或替代元数据改写。测试源只补齐非下推必须输出完整声明列的初始化，原 Window 分区/固定执行检查也通过。

Task 3 尚待通用实现、语句入口、其余提前拒绝和失败发布的逐项收尾，以及有明确影响理由的稳定集成检查。
