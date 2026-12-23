# A5.4：Outer/MARK/SINGLE 外部统计

范围：普通比较 Join 的 LEFT、RIGHT、OUTER、MARK、SINGLE 原生统计与 CostContext 传播，不改变相关 SQL 的执行准入。

## 原生服务边界

这五种类型已有完整 Join 服务，负责输出布局、保留侧、NULL 扩展和语义上界。现将外部作用域校验与绑定接入同一服务；不能沿用 INNER 的本地 Join 后参数 Filter，否则会改变保留行语义。

RIGHT 的统计副本在右孩子保存隐藏参数，其余类型在左孩子保存。FULL 的左侧只是参数查找载体，不表示 FULL 只有一个保留侧，也不产生执行孩子或属性保证。临时别名避开所有局部/输出/外部绑定；原始 Memo 与输入快照保持不变。

原生服务目前对这五种类型采用保守行数估计，不按外部参数值计算精细选择率。接纳作用域不等于宣称已完成该选择率模型或 A6 成本校准；仍由原生服务消费显式 current/baseline 两侧孩子、保留域和上界，不使用 canonical group 统计代替必要输入。

NULL 扩展侧的 base statistics 按原生规则清除；MARK 添加布尔输出，SINGLE 保留其自身基数合同。明确已知空的保留侧由原生硬上界和域归一化收紧到零，不将估计行数提升为语义证明。额外 Join expressions 和 duplicate-elimination 特殊形态仍拒绝，不放宽原生执行能力门。

## 验证方法

一个真实 NativeStatisticsProvider 用例共 40 组合：五种类型 × 深度 1/2 × 双侧非空/左空/右空/双空。current 两侧为 3/9 行，baseline 为 7/2 行；外层人口 100/200 不乘入结果。核对字面预期行数、零行语义、未知上界、输出类型及 NULL 扩展 metadata。

同一用例通过实际双孩子 CostContext 检查独立统计对及所有权，错误深度必须拒绝。原有特殊形态负回归扩为九种类型 × 两种形态，共 18 组合。全部使用零可选搜索预算。

测试中的双孩子统计对构造夹具与此前单孩子夹具合并，共用实际 physical expression、固定孩子槽和完整快照；移除 Semi/Anti 用例中重复构造逻辑，原有单孩子调用继续保留相同行为。

参考 CLogicalLeftOuterJoin / CLogicalFullOuterJoin 的空输入与 max-cardinality 分支，延用 DuckDB 自身更保守的边界，不照搬 GPDB 公式。两份文件单独冻结，不导入依赖。新证据只证明统计服务与 CostContext，不作为新增物理执行或完整相关 SQL 支持证据。

## 验证记录

- 旧服务构建通过后，新用例实际出现 160 处失败：40 组合各三处服务/统计对拒绝，以及错误深度被过早报为不支持。
- 接入后四处夹具预期错误：原生服务已把空保留侧的估计收紧为 0，夹具仍要求 9/3；纠正预期，不修改原生 helper，不算额外生产功能 RED。
- 最终定向 **4 项通过**，覆盖上述组合及既有 INNER 统计；相邻原生统计、完整统计/子请求、聚合、物理候选及搜索消费者 **207 项通过、0 跳过，30 秒**，计数重叠。
- 验证前后 160 源码/测试、7 运行文件、26 参考身份一致，原有 43 工作文件保持；定向格式及 diff 检查通过。见[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_outer_preserved_statistics_v1/result.json)和[身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_outer_preserved_statistics_v1/identity.json)。

未改动原生 helper、头文件、成本、调度和构造，不机械重跑完整 CBO、默认/配置或性能门。Task 6 的剩余必要形态与原生重扫/物化生命周期仍须逐项审计，Task 8–10 与 A5/A6 整体保持开放。
