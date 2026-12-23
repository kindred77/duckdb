# Task 8 / A6：更大输入的聚合固定候选实测

状态：八组预检和采样完成，完整 A5/A6 仍未完成。基线 `c0c6e250d61`。生产源码、成本系数、搜索额度及原测试断言未改。

证据：[冻结协议](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_aggregate_ranking_v2/frozen_protocol.json)、[完整分析](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_aggregate_ranking_v2/analysis.json)、[归档及复现边界](acceptance/artifacts/alignment/a5_aggregate_ranking_v2/README.md)。

## 范围与方法

沿用[上一轮](gporca_alignment_a5_aggregate_ranking.md)的固定候选提取、实际产品对照、独立完整类型/bag oracle、根身份监测、两轮七组 ABBA 与冻结噪声门限。主样本为 8388608 行，留出样本为 16777216 行；AVG 覆盖 INTEGER 与 BIGINT（值乘以 2^48），分组数为主样本 32、INTEGER 留出 257、BIGINT 留出 65537。DISTINCT 的低基数为 256/512 及留出 257/509，高基数为 131072/262144 及留出 131071/262139。类型和分组数是显式夹具轴，不能把该矩阵当作控制其他因素后的单因素因果实验；未测偏斜、并行或峰值资源。

所有八组 preflight 各六次固定图执行通过，共 48 次；两个故障注入按预期拒绝。采样共 1040 次固定图执行、896 次计时，全部校验完整结果和根身份。计时包含 Execute 及阻塞 Collection()，独立校验和结果析构在计时之外；根检查回调在计时之内。原始/共享候选仍只来自聚合规则限定搜索空间，产品对照使用完整规则和默认额度，不冒称完整规则穷举。

初次高分组预检因工具逐格 GetValue 重建整份行视图而主动中止；最终改为每次校验构造一次 GetRows 视图，保留逐行类型、完整结果及唯一键检查。第一次采样启动另因历史 preflight2 路径残留在协议冻结前失败。两个现场均归档，不算生产 RED；最终夹具和门限未改，未开始计时的数据不混入有效样本。

## 原始/共享配对结果

单位毫秒。判定门限仍为 `max(原始中位数的10%, 2ms, 3×max(MAD,两轮中位数差))`；全部样本和产品对照在分析 JSON。

| 夹具 | 原始中位数 | 共享中位数 | 门限 | 判定 |
| --- | ---: | ---: | ---: | --- |
| avg_main_narrow | 36.085 | 33.337 | 3.609 | 未分辨 |
| avg_holdout_narrow | 75.666 | 68.328 | 7.567 | 未分辨 |
| avg_main_wide | 36.684 | 33.999 | 3.668 | 未分辨 |
| avg_holdout_wide | 417.663 | 390.214 | 41.766 | 未分辨 |
| distinct_main_narrow | 98.324 | 39.507 | 9.832 | 共享更快 |
| distinct_holdout_narrow | 484.051 | 354.284 | 48.405 | 共享更快 |
| distinct_main_wide | 198.809 | 203.312 | 19.881 | 未分辨 |
| distinct_holdout_wide | 889.876 | 908.005 | 88.988 | 未分辨 |

跨过门限的原始/共享排名共 2 组；其中模型偏好原始但实测共享更快的组合共 2 组。两组分别为 distinct_main_narrow 与 distinct_holdout_narrow。未分辨项保持未分辨，不选择性重跑或调低门限。

两组低基数的实际估算成本分别为原始 50397188 / 100794372、共享约 67354278 / 134704888；数值为模型工作量，不能当作毫秒。产品对照八组均选择原始形态。四组 DISTINCT 共享图在实际执行后均为 STREAMING_FANOUT、两个直接 consumer、零 buffered/materialized consumer，构造前的 PIPELINE_DEPENDENT 不代表缺少流式执行。

## 后续与验收边界

静态核对发现 PrepareAggregateCost 仅为 HASH_AGGREGATE 调用完整哈希内存描述，而 UNGROUPED DISTINCT 的实际执行会创建去重 radix 表；另有 AVG 更新/finalize 的表达式节点代理精度待查。见[源码绑定的后续检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_aggregate_ranking_v2/static_followup.json)。这是静态事实，不作为实测 OOM 或模型缺陷 RED；须补实际 CostContext 与原生资源边界证据。

下一步根据这些已登记的数据核对原生聚合更新/finalize 与 CTE 工作量描述；需要进一步证据的项保持开放，不强选方案。不同夹具的结论不能自动迁移到五行 AVG 或百行 DISTINCT 原计划断言，两门及其失败后语句仍需验证。完整 Task 8 全族/规则/入口、Task 9 框架/产品/资源回归与 Task 10 留出校准和最终审计继续开放。

本切片不重跑完整 CBO、默认/配置或资源/并行验收。采样前后完整源码清单及共享库身份保持一致；归档保留运行身份，但不包含二进制。
