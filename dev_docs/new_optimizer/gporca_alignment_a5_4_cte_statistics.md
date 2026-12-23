# A5.4：CTE Memo 身份与选定人口统计

范围：在已交付的固定 CTE 构造/执行之上，接通节点快照和 producer→consumer 统计服务。Task 6 / A5.4 仍进行中；原生 CTE 工厂、多个 consumer 的要求回推、producer 重优化及搜索等待/恢复尚未闭合。

## 实现合同

| 环节 | 合同 |
| --- | --- |
| 快照 | 保存物化策略、producer 身份、consumer 自身与引用身份、列名、相关列元数据及原生 filter dependency；副本不共享可变节点。既有优化入口仍在变换前清除不能继承的 filter dependency。 |
| Memo 身份 | 相等性覆盖上述语义字段，hash 包含 producer/consumer 身份和物化策略；不同引用与策略不会因输出类型相同而合并。 |
| producer 依赖 | 在已有查询内统计缓存中登记 CTE 引用的 producer group，区分“已登记依赖”和“已派生统计”；沿 Memo 版本变化一起失效。当前需要同一 CTE 身份有明确、无歧义的定义。 |
| canonical | 从 producer 的 canonical 统计派生参考锚点；这个锚点不能替代选定计划所需的显式 producer 输入。 |
| 计划输入 | `NativeCTEStatistics` 携带 CTE 身份与不可变人口快照；校验查询/事务/参数/Memo/会话版本、producer group、原始列布局、类型及排序规则，拒绝缺少、重复、外来或过期输入。 |
| 原生派生 | 复用 `RelationStatisticsHelper::RebindOutputStats`；先按 producer group 的槽位映射恢复输入坐标，再重绑定到 consumer。行数、未知状态、总体/当前域、唯一性、真实上界和列元数据保留。 |
| 统计对 | CostContext 的 CTE consumer 强制分别消费 current/baseline 输入；即使 consumer 没有关系孩子，也不能走无输入的 canonical 快捷路径。缺少必要基线会拒绝。 |

CTE 的输入是一整个人口，不是每次调用的一个标量参数。因此不套用外部参数的 NDV≤1 正规化，也不缩放成一行或乘额外 producer 人口。两个 consumer 的组合仍由既有原生连接统计处理，CTE 输出统计来自查询孩子。

原生字段和统计服务继续由 DuckDB 持有；没有引入第二套 CTE 估计公式或独立搜索核心。GPORCA 的 CTE producer/consumer 上下文与成对计划统计流程继续作为框架对应，完整要求回推和重优化按后续同一 Job 流程实现。

## 定向验证

最终定向 **3 项**、相邻 **152 项通过，0 跳过**（计数重叠，22 秒）。验证期间相关 125 份源码、7 份运行文件、13 份参考指纹一致，原有 43 份工作文件保留；见[验证证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_statistics_v1/result.json)。

- Memo 首个用例复现缺少 CTE 快照 trait 的行为失败；补齐后检查物化策略及 consumer 引用身份。后续类型边界错误来自测试中的 EmptyResult carrier 未先解析类型，修正夹具并保留严格布局检查。
- 实际 CTE 统计服务用例在两个 consumer、两种行数知识状态下复现 4 处缺少 CTE_SCAN 服务失败。
- 12 行 producer 的选定估计为 3、基线为 12；总体域 12、当前域 3、唯一性与真实上界 12 保留，已知/未知行数状态不变。空人口保留点估计和语义上界 0。
- 两个 consumer 各 3 行经原生 CrossProduct 派生为 9 行，物化 CTE 根仍为 9；没有再乘 producer 行数。
- producer 的等价 group 输入槽位为 9/7 时，consumer 的原始输出恢复为 7/9；源快照不变。
- 已缓存 canonical 12 行后仍拒绝缺少显式输入；错误 CTE 身份、空/重复输入、错误 producer、外来参数会话、缺少基线及 Memo 版本过期均拒绝。

这里的 CostContext 夹具证明真实统计消费者与快照对，不代替 producer/consumer 的完整搜索调度或新增相关 SQL 的 CBO 主入口验收。既有固定执行切片继续证明其原生构造和执行范围。完整 CTE 工厂与要求传播、producer 重优化/等待、属性/成本/资源集成、取消/关闭及 A6 产品/性能门仍待完成。
