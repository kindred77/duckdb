# A5.4：Aggregate 外部统计

范围：Task 6 的原生统计服务与 CostContext 传播。允许单孩子 Aggregate 复用既有外部绑定适配；不改变相关 SQL 的准入或物理构造。

## 实现合同

按词法深度和原始列绑定解析外部参数，在统计副本中分配临时绑定，保留外层总体域，将单次调用的当前域限制为至多一个值。原始 Memo、局部孩子与外部输入快照保持不变。

Aggregate 直接复用 `ExtractAggregationStats`，消费所选孩子的域。与此前非相关 Aggregate 相同，清除统计副本中的占位孩子，避免将 `LogicalEmptyResult` 占位节点误当作结构性空输入或唯一性证明。合并为一处派生分支，不保留重复实现。

分组与无分组的基数、grouping sets、空输入及 first 选择值域均由原生 helper 决定。估计行数不作为硬基数上界；明确已知空输入和无分组聚合的单行语义继续保留。

## 验证范围

两个真实 NativeStatisticsProvider 用例共 40 个受控组合：32 个分组组合覆盖本地/外部同绑定、深度 1/2、NULL 参数、空输入和 grouping sets；8 个无分组 first 组合验证空输入仍返回一行及参数域。分组用例另通过实际 CostContext 分别派生 current/baseline，并验证缺少 baseline 时不发布部分统计对。全部使用零可选搜索预算。

这些是原生统计服务和统计对合同证据，不作为新增物理执行、完整相关 SQL 或性能验收证据。非 INNER 外部 Join、其他必要相关形态、原生重扫/物化及其余 Task 6 边界继续开放；A5.5 已验收状态不变。

参考 `CLogicalGbAgg::PstatsDerive` 对选定孩子统计的消费；该参考方法未使用外部统计参数，不能将其描述为直接移植了外部统计算法。外部绑定适配和估算继续使用 DuckDB 原生服务。参考文件单独冻结，不引入 GPORCA 依赖。

## 验证记录

- 构建通过后，旧服务实际复现两项测试、112 处行为失败，均为 Aggregate 外部统计尚未接通。此前夹具私有字段访问的编译错误已单独修正，不算功能 RED。
- 接通后定向两项通过，40 个受控组合全部覆盖；相邻原生统计、完整/计划统计、CostContext、子统计、输入上下文及聚合共 **163 项通过、0 跳过，17 秒**，与定向计数重叠。
- 验证前后 160 份源码/测试、7 份运行文件和 22 份参考身份一致，原有 43 份工作文件保持；定向格式与 diff 检查通过。详见[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_outer_aggregate_statistics_v1/result.json)及[身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_outer_aggregate_statistics_v1/identity.json)。
- 未改动原生 helper、头文件、成本模型、调度或构造，非相关 Aggregate 仍使用同一服务。未机械重跑完整 CBO、默认/配置或性能门；此前 613 项完整门保留为其原验收纪元。Task 6 与 A5/A6 整体仍未完成。
