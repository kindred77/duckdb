# 普通哈希聚合的状态初始化成本

普通哈希聚合为新分组初始化聚合状态。CBO 过去计入了普通更新和输出终结，初始化工作量一直为零。现在按所选物理候选的输出组数乘聚合函数数估计基本初始化工作，计入启动和总 CPU 成本。多个 grouping set 共用各自输出组数的总估计，空 grouping set 的合成输出也有一次初始化。DISTINCT 的去重表、重放更新与主表状态仍分别计价。

单线程常驻用例有三个输入行和两个 grouping set，实际原生计划输出四组。旧成本为六次更新和四次终结。回归要求再计四次初始化，使状态工作从 10 增至 14。

GPORCA 的 `CPhysicalAgg::FAggregateWork` 根据所选物理阶段区分原始输入和过渡状态合并，并在暂未建模多次 flush 时以输入行数描述风险。DuckDB 的执行层在单线程、单哈希表、未放弃或导出状态时直接扫描。进入归并路径后，`GroupedAggregateHashTable::Combine` 整行搬移每个新键的首份状态，只对重复键调用状态合并。`AggregateStateSpilling::ImportStates` 在反序列化前还会初始化临时状态。基础估计没有覆盖这些增量。后续需要按所选运行模式校验并行或表周转产生的本地状态数、归并时的重复状态数，以及每个输出分区就绪前的工作。

9 步增量构建和 58 项定向回归通过。完整诊断逐条对照 1274 条成本记录。165 条聚合记录增加了本地初始化成本，369 条 CPU 和总成本变化均可由本地初始化及子计划成本解释。逻辑组、表达式、规则触发、根计划形状、最终选择及搜索工作量一致。两种剪枝模式仍在原 300000 预算处停止。

完整 CBO 共执行 816 项，815 项通过、1 项原预算用例失败、0 项跳过。原 DISTINCT 和 AVG 验收仍分别在第 431 行和第 38 行失败。固定 AVG 对照的两种计划仍返回相同的可空结果，AVG＋SUM 和 SUM＋COUNT 的最小成本均增加四个初始化单位，分别为 45.01953125 和 61.033203125。[验收记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_hash_aggregate_initialize_v1/result.json)
