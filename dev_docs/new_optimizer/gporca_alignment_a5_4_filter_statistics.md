# A5.4：Filter 外部统计切片

范围：在已交付的 [Projection 服务](gporca_alignment_a5_4_outer_statistics.md)之上接通 Filter 统计。Task 6 / A5.4 仍未完成，原生相关物理执行、Join 统计、CTE 回推/重优化和重扫/物化继续保留为待办。

## 框架与原生服务

| 环节 | 实现合同 |
| --- | --- |
| 请求与快照 | 复用显式 scope、原始绑定/深度、查询/事务/参数/Memo 版本校验；节点副本中的临时绑定隔离同名本层/外层列。 |
| 本地条件 | 拆分 AND 条件，先使用原生过滤服务派生局部统计；OR 不拆分为独立条件。 |
| 参数条件 | 随后消费更新后的局部域与单值参数，复用原生 NDV 估计及范围/NULL 证明。未知分布保持原生回退。 |
| null-safe 比较 | 在副本中使用原生 distinct 比较归一化，再做范围证明；纯 NULL 的普通与 null-safe 比较分别遵守过滤语义。 |
| 输出与资源 | 只输出原始局部列，等值参数条件给出最多一个当前值的域上界；不乘外层总体行数，不把点估计转为语义空集。 |
| 成对派生 | 同一 CostContext 分别消费 current/baseline 输入，允许当前结果为空、基线仍非空；结果坐标和输入快照身份保持。 |

过滤逻辑进入 `RelationStatisticsHelper::ExtractParameterFilterStats`，不是另建 CBO 过滤估计器。原有普通过滤调用不传参数上下文，继续使用原生行为。`StatisticsPropagator` 既有 distinct 归一化规则开放给该服务复用，不复制另一套范围公式。不可移除的 volatile/可能抛错表达式不据此获得范围短路证明，optional pruning 条件不获得必需谓词的域约束。

对应 GPORCA 的 `CFilterStatsProcessor::MakeStatsFilterForScalarExpr`：先本地过滤，再处理外部引用；`CJoinStatsProcessor::DeriveStatsWithOuterRefs` 将总体组合规范为每次调用统计。这里外部值按每次调用单值处理，实际 rebind/执行次数仍需后续原生相关执行流程接入。具体分布与选择率继续复用 DuckDB 原生服务。

## 验证范围

- 首个 Filter 服务用例先出现 4 处行为失败：服务明确拒绝 FILTER；接入后两种比较方向分别验证参数域内 3 行、域外语义空集。
- 扩展用例复现纯 NULL 参数的 4 处失败；补齐 SQL NULL 语义后，null-safe 域外比较又复现 4 处失败，原生归一化复用修复该路径。
- 本地条件更新后的 NDV 用于后续参数条件：12 行、NDV 4 的输入先经另一列的 IN 条件保留 6 行，再得到原生 `ceil(6/3.5)=2`，交换条件顺序结果不变。
- Engine 夹具验证 current 为 0 行且语义上界为 0、baseline 为 1 行，完整快照对及原始输出绑定同时保留。该夹具是框架可行性证据，不是相关 SQL 固定物理执行证据。
- 最终定向 **3 项**、相邻 **222 项通过，0 跳过**（计数重叠）；最终验证期间相关 96 份源码、7 份运行文件、11 份参考身份一致，原有 43 份工作文件保留。见 [验证证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_filter_statistics_v1/result.json)。

本切片不关闭其他相关节点、CTE producer/consumer 要求回推、producer 重优化/等待、重扫/物化构造与资源 owner，也不替代 A6 默认/配置、完整 SQL、资源/取消或性能门。原有 BoundColumnRef depth 和原生物理能力拒绝保留。
