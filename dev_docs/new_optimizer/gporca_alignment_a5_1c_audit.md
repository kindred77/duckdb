# A5.1c：其余实现与入口审计

状态：**Task 3 / A5.1 已验收**。[最终证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_task3_closure_v1/result.json)绑定当前源码和运行身份，稳定完整 `[cbo]` 为 **527 通过、0 跳过**，包含匹配的 C++ 与 CBO SQL 用例。以下切片记录保留当时的验收范围，最终状态以本节和下方逐项审计为准。

本项覆盖当前 26 个候选工厂实现、ORDER enforcer 与 3 个固定语句包装的统计/定价合同。该计数不替代 S5/S6 全产品矩阵；相关/CTE、全族/规则/入口迁移及 A6 完整产品、配置、资源和性能门继续按 Task 4–10 推进。不得把工厂未枚举的入口归为永久不支持。

## 统计与定价路径清点

| 实现 | 已核对的数据/控制路径 | 验收证据与边界 |
| --- | --- | --- |
| TABLE_SCAN、DUMMY_SCAN、EMPTY_RESULT | `FinalizePlanCost` 消费完整输出快照，分别保留来源估计、单行和语义空关系 | 新通用二十组合覆盖 5/1/0；既有未知来源、版本/事务和完整统计检查纳入 527 门 |
| FILTER、PROJECTION | 固定子 current/baseline 派生输出，最终成本取完整输入/输出行数和宽度 | 新通用回归覆盖向量/计算投影及 Filter；输入 2.5，Filter 原始 0.5 与成本下限 1 分离 |
| STREAMING_LIMIT、TOP_N | 通用 finalizer；常量 limit/offset 是语义参数，成本点估计和原生计划基数分离 | Task 1 六组合及当前 527 门；估计保留量不新授予聚合硬内存 |
| UNNEST | 原生 LIST 来源、复制/保守保留进入选定快照，再由通用 finalizer 定价 | 十六来源组合；CBO SQL 含 ARRAY、递归、padding、NULL/空列表和参数执行。未添加倍数或语义上界，原生 ARRAY 等降级估计保留 |
| ORDER（含 enforcer） | 原生排序 key/payload 布局由冻结类型/表达式决定；最终行数/宽度由固定快照提供；enforcer 传递同组子统计对 | 新通用 ORDER 和既有排序布局、完整统计对/抽取/别名检查；不以快照宽度覆盖原生排序布局 |
| CROSS_PRODUCT、HASH_JOIN、NESTED_LOOP_JOIN | 固定物理方向，全部输入和输出取完整选定快照；表达式工作按选定输入重算 | 新通用 CROSS/Hash/NestedLoop 固定实际定价记录与 SQL oracle 对照；Join 行数/宽度内存仍是模型估计，A6 校准未关闭 |
| HASH_AGGREGATE、PERFECT_HASH_AGGREGATE、PARTITIONED_AGGREGATE、UNGROUPED_AGGREGATE | 原生函数元数据 → 有序 wrapper → 资格/范围/状态内存 → 定价，四种实现共用准备顺序 | Task 2 的完整统计、受控空间和资源证据；本 Task 的 COUNT 资格及有序 wrapper RED→GREEN；无重复晚绑定 |
| UNION_ALL、UNION_DISTINCT、EXCEPT_ALL、EXCEPT_DISTINCT、INTERSECT_ALL、INTERSECT_DISTINCT | 通用 finalizer 后重建原生 grouping/bag Window/比较描述，消费两侧固定统计 | Task 2 六变体、3×3 子组合、未知统计与固定执行；当前 527 门；完整产品域迁移和性能仍属后续 |
| WINDOW | 强制完整输出统计对；函数/排序准备使用选定原生计划基数；阶段成本保留真实 tuple 布局 | 八组合及元数据独立 RED；完整统计对缺失时拒绝；分区/来源/范围及当前 527 门 |
| SAMPLE、SAMPLE_SCAN | 自有 finalizer 原子准备 current/baseline，成本消费完整快照，最终配方取原生输出 hint | 十二组合和既有方法/模式/来源/内存/取消检查；原生采样程序仍使用独立输入 cardinality/rate |
| TOP_KEY_FILTER | 共用 finalizer；另按选定来源树准备真实 key 状态容量 | 单/双来源四组合、完整配对图和原有 key/source/内存/取消矩阵；旧行数专用 finalizer 已删除 |
| EXPLAIN、PREPARE | `SelectStatement` 递归选择内层，前缀迁移配方路径，再加入固定包装 | 客户端检查包括实际选择算法、cached prepare/参数、数据源重绑定和纯逻辑检查；无第二次算法选择 |
| COLUMN_DATA_SCAN | EXPLAIN SQL/仅优化结果的物化诊断输出，不参加 Memo 算法竞争 | 客户端 EXPLAIN SQL / optimized-only 检查；不虚构通用工厂或成本上下文 |

## Window 切片

参考仍为 A0 冻结的本地 YihuDB/GPORCA `CCostContext::DeriveStats/CostCompute` 与 `CExpressionHandle::DerivePlanStats`：先取得固定子选择的 current/baseline，完整派生后定价；不要求复制 GPOS 所有权或 ORCA 节点布局。两个参考文件的 SHA-256 在本切片重新核对一致。

回归使用真实五行表和 50% BERNOULLI，固定选定统计为 2.5。覆盖流式/阻塞 Window、统计传播开关、零/正常预算八组合。原代码观察到 96 个失败检查：原生计划基数错误向上取整、成本读取冗余 child.cost、缺少统计对仍可定价。另保留旧元数据行数路径做隔离 RED，两个 SUM Window 用例观察到回调收到 1000 而非 2。

修复让函数元数据与排序描述使用选定快照的原生计划基数，成本输入使用完整选定快照，Window 输出 current/baseline 由现有服务派生。输出宽度仍来自各原生阶段的 TupleDataLayout；不以通用快照宽度覆盖原生排序/物化布局。最终配方使用输出快照的计划基数。统计传播关闭时同样要求父/子完整统计对。

最终验证范围在启动前登记于专项 ledger：新增 Window 回归与固定图重复执行；Window 来源/分区/范围/入口，通用候选、共用函数元数据与受影响聚合检查，计划抽取和完整统计 frontier。该切片不重复整个 CBO 或默认/配置/性能门；这些门仍按稳定检查点和 A6 计划执行。

本切片验证结果：[记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_window_cost_v1/result.json)。新增回归 1 项（八组合）、相邻 53 项，共 **54 项通过、0 跳过**；固定图每组合执行两次。74 个源码、7 个运行文件在声明范围内身份稳定，原有 43 个路径未变；构建温度峰值 72.0°C，无温控中断。

## TopKey 切片

[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_topkey_cost_v1/result.json)。真实 5001 行、50% BERNOULLI 的单来源，以及两个该来源的 UNION ALL，分别在零/正常预算下验证。完整配对计划保留 2500.5/5001 的成本估计和原生计划基数 2500/5001；从禁用 TopKey 优化的 SQL 获取完整结果 oracle，固定图每组合执行两次。

原代码四组合观察到 26 个失败检查，修复后新增 1 项和相邻 66 项通过、0 跳过。相邻范围含现有 TopKey key/source 矩阵、配对状态、内存、规则、取消恢复及通用候选/抽取检查。统一服务消费完整父/子统计对；四种缺失统计成员均被拒绝。多来源 key 状态仍由原生容量服务计算。删除原 68 行 `FinalizeSelectedRows`，不保留第二条行数专用定价通路。


## Sample 配方切片

[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_sample_hint_v1/result.json)。六形态 × 两种预算共十二组合：Bernoulli/System/Reservoir 百分比、融合 System 扫描、嵌套百分比及小数输入后的 System 行采样。原代码只有 14 个输出配方基数检查失败；采样程序、采样率和固定执行检查已通过。

最终配方改用完整输出快照的 `GetCardinalityForPlan`，移除无用成本行数局部变量。原生采样程序仍消费原始选定树的 `EstimateCardinality`，不以成本点估计替换：回归独立检查输入基数 5/2，System 行上限 1 与采样率 0.5。成本保留 2.5/1.25，配方使用原生整数 2/1；含 NULL 的固定 CBO 图每组合执行两次，与原生物理生成器的结果一致。

新增及相邻共 **17 项通过、0 跳过**。

## UNNEST 扫描来源切片

[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_unnest_source_v1/result.json)。原生扫描已返回 LIST 总长度，但 `ExtractGetStats` 只保存 base_stats/value_bounds，导致现有 UNNEST 服务读不到 list_stats。本切片仅把同一份已复制的 LIST_STATS 接入关系列统计，继续使用原生 `DeriveListStats`、`ScaleListStats` 和 `ExtractUnnestStats`。

八形态 × 两预算覆盖已知总长度、Sample 保守保留、CROSS 行复制、list_sort、缺失列统计、过滤、NULL/空列表及更新后的累计统计。首次失败含两个未接纳的 table-in-out 夹具；改用实际两行表保留 CROSS 验证后，原代码有 **84 个行为失败检查、无入口异常**。修复后十六组合固定原生图各执行两次，完整结果与 SQL oracle 一致。

原生点估计与实际行数保持分离：五行两元素来源估计 10；50% Sample 输入为 2.5，原生减少行数策略仍保留总长度 10；两行 CROSS 将总长度扩为 20；无列统计仍以五行降级，不假定两倍。当前存储更新后累计总长度为 11、实际元素为 9，仍按原生估计传递，不新授予语义行数上界或硬资源准入。

新增、相邻 C++ 和三份相关 SQL 共 **51 项通过、0 跳过**。79 个源码、7 个运行文件身份在声明范围内稳定，原有 43 个路径保留。

## 分区聚合的元数据资格切片

[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_partitioned_metadata_v1/result.json)。原 `Build` 在原生函数统计准备前调用 `CanUsePartitionedAggregate`，按未准备函数的可选 clustered-update 回调提前丢弃候选。合法的原生 COUNT 保留普通更新内核、缺少可选 clustered 内核时，非 NULL 列统计仍可经实际 `CountPropagateStats` 改写为具备该内核的 COUNT(*)；提前检查遮蔽了这条路径。

八组合使用真实分区源，覆盖列下推开关、非 NULL/未知列统计和零/正常预算。修正测试源非下推的全列初始化后，原代码复现 10 个行为失败检查，无入口异常。移除重复的早期复制、排序绑定和资格门，保持原分区键请求；资格仍由公共 `PrepareAggregateCost` 在原生元数据准备后最终校验。未知列统计下缺少内核的方案继续被拒绝，不发布分区聚合成本记录。

新增及相邻 **47 项通过、0 跳过**。每组合实际固定图执行两次；正常预算且有非 NULL 证明时，执行的是搜索引擎实际定价的分区候选，胜者成本不高于该参考候选；其他情况保持合法方案。结果与 SQL oracle 完整元组一致，各组计数 3 独立断言。未使用 mock 成本或替代元数据改写。测试源只补齐非下推必须输出完整声明列的初始化，原 Window 分区/固定执行检查也通过。



## 通用合同、发布和提前拒绝审计

1. 通用 22 个工厂经 `FinalizePlanCost` 强制派生计划统计，并在最终化时检查父/子完整对、版本/布局及有限非负子成本；Window、Sample 两类和 TopKey 的专用细化也在固定子选择之后。十形态 × 两预算的新验收覆盖九个通用实现，实际完整图执行 40 次；剩余通用实现由 Task 1/2 及本 Task 的族内回归映射覆盖。
2. `ExpressionOptimizationJob` 只在没有 finalizer 时允许子选择前的成本拒绝；当前原生工厂和 ORDER enforcer 都有 finalizer。`PriceCost` 在最终统计/程序准备后计算下界，仅在完整 current/baseline 相同、属性相同且 deferred/reclaimable 内存条件允许时淘汰。窗口、采样、原生 scan/source/partition、表达式和 join kernel 的早期拒绝分别来自结构、原生能力或语义证明，不由未固定组行数授予下界。
3. 聚合元数据资格的代表统计拒绝、分区 clustered 回调提前拒绝和有序 wrapper 准备次序已分别用真实原生服务复现并修复；后者新增十二组合/24 次固定执行。公共准备现在与原生 `ExtractAggregateExpressions` 的顺序一致。Hash/Perfect 的较晚重复绑定和旧 `FinalizeSelectedRows` 已退出。
4. `CostContext::DeriveStatistics` 在两次派生均成功后发布统计对，`RefineStatistics` 先验证双方；`PrepareCost` 仅在 finalizer 完成且属性/布局有效后进入定价，`PublishCost` 才写入上下文。当前 C++ 检查覆盖真实 scalar callback 在 baseline 成功后的 current 失败、缺少/外来快照、取消，以及 native aggregate metadata 失败时无父成本/seed/winner、新查询恢复。当前完整 527 门包含这些检查与既有实际 spill、来源状态/取消和固定图检查。
5. `SelectStatement` 的三个包装不需要另造竞争成本上下文：普通包装保留内层选择与路径，诊断输出是选定逻辑图的物化文本。当前客户端检查和完整门验证这条适配，不能把包装缺少普通工厂当作产品拒绝。

## 稳定集成与剩余范围

第一轮稳定 `[cbo]` 为 525 通过、1 份 SQL 失败：有序 list 的分区聚合在构造时发现 wrapper 使 clustered 能力失效。其原始日志保留；新增十二组合复现 20 个准备状态失败检查。修复公共排序准备后，定向/相邻 38 项通过，再冻结源码重跑，最终 **527 通过、0 跳过，118 秒**。二次完整运行由实际失败和公共生产代码修复触发。

最终记录绑定 84 个声明源码、7 个运行文件；从最终构建到完整门身份稳定，A0 的两个相关本地参考指纹一致，原有 43 个路径未变，格式/diff 检查通过。`[cbo]` 的实际选择包含匹配的 C++ 与 CBO SQL 文件；此前把完整标签简称 C++-only 的文字不能当作范围限制，也不修改原始日志。它仍不覆盖所有 SQL、默认/配置、目标平台或性能门。

本审计关闭 Task 3 和 A5.1，**不关闭整个 A5/A6**。下一步为 A5.2 的规则 Promise、局部限额和正常截断结果发布；A5.3–A5.5、完整 S5 族/规则/入口迁移和 A6 的语义/资源/并行/取消/重绑定/配置、原生成本校准、留出验证及最终整体 review 继续按主计划执行。
