# CTE 固定物化合同与扫描行数上界

严格内存请求以前无法选择原生 CTE，即使 producer 的行数和固定列宽均有依据。现在这类请求可以选择明确物化的 CTE。回归通过真实搜索生成固定物理根，验证三行 INTEGER 的模型需求、低于 12 字节的模型预算拒绝、批次索引能力及执行后的三行工作表。

参考 GPORCA 的 `CXformImplementCTEProducer` 与 `CostCTEProducer`，将模式作为物理选择的一部分传给准入和定价。DuckDB 普通请求继续使用原生自适应策略。严格请求的 producer、消费者上下文、成本输入与冻结配方持有同一物化策略，导出核对所选 producer 和策略，固定构造按策略关闭交换。已有物化工作表扫描的批次能力进入消费者派生性质。自适应合同仍保留全量物化可能性，运行期直接转发、缓冲与回退的判定继续归 Pipeline。

首次定价验证发现 Memo 扫描统计丢弃了原生 `NodeStatistics` 的最大行数。独立诊断中，同一 producer 添加 `LIMIT 3` 后，严格计划从无解变为可行。扫描统计现将回调提供的估计与上界一并传给原生关系统计入口，缺失估计仍保持未知标记。固定物化用所选 producer baseline 的语义行数上界计模型内的所需负载量，缺少上界或宽度可变仍按未知内存处理。该负载量不代表分配器、交换缓冲及整个查询的实际总峰值。

一致构建完成。73 项定向和相邻检查通过。完整 795 项分八批为 794 通过、1 个原 Q16 预算失败、0 跳过，重负载均按专项热保护运行，无热中止。九项打印候选图和成本对照一致，可选工作 492261、必需工作 308518。原 300000 预算两种剪枝模式仍耗尽，DISTINCT 为 22 通过及第 431 行失败，AVG 第 38 行仍失败，失败后未执行语句不计覆盖。本轮 SAMPLE 和 TopKey 通过，其历史问题继续跟踪。[检查记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_cte_fixed_policy_v1/result.json)

验证期间 20547 个源码文件、10 个运行文件及 15 份参考文件的身份保持一致，原有 290 项内容逐字保留。自适应模式细分成本、重复执行候选、实际峰值与留出样本、独立提交树门及完整第 1–6 项继续开放。

实现提交 `d4076c9c13f` 已正常合入远程 `319b5a7669f`。合并后仅四项 Rocks 源码与测试身份变化，12 项本次源码、10 个运行文件、15 份参考均相同，六目标预检无需重建。[集成记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_cte_fixed_policy_remote_integration_v1/result.json)
