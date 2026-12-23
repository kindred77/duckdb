# Task 8 / A6：聚合固定候选实测

状态：六组采样及证据校验完成，**成本校准和两个原有计划门仍未完成**。基线 `6f3041ae7ef`，生产源码、成本系数、搜索额度和原测试断言均未修改。

证据见 [冻结协议](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_aggregate_ranking_v1/frozen_protocol.json)、[分析结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_aggregate_ranking_v1/analysis.json)及[归档说明](../../../acceptance/artifacts/alignment/a5_aggregate_ranking_v1/README.md)。

## 方法与范围

AVG+SUM 与双 COUNT DISTINCT 各使用原小夹具、262144 行主样本及 1048576 行留出样本。每组比较三个实际固定物理根：仅聚合规则、无剪枝的 200 万预算搜索中观察到的最低成本原始候选与共享候选，以及完整规则、默认 30 万预算的产品实际选择。前两个是明确限定搜索空间中的候选，不代表完整规则的穷举最优。

原生路径先作阳性对照，独立整数计数/求和 oracle 核对所有输出类型和完整 bag。每次固定图执行通过 result collector 核对根地址，禁止隐藏重绑定；计时包含 Execute 与阻塞 Collection()，结果检查和析构在计时之外，根检查回调开销在计时之内。两个故障注入分别实际触发根身份及结果 oracle 拒绝；结果故障注入在原生阳性对照即被拒绝，不冒称测到了候选结果损坏。

每组规划完成后静置 60 秒；两轮 cohort，每轮各候选两次预热，然后原始/共享及原始/产品各七组 ABBA。每组 130 次固定执行，其中 112 次计时；共 **780 次固定执行、672 次计时**，全部通过类型、完整结果及根身份检查。另六组 preflight 各六次固定执行，不计入该总数。线程为 1、内存限制 256MB；单进程、双 CPU affinity、温控保护；无热中断或检测到的其他重负载。监测只覆盖所记录的进程名和采样时刻，不宣称消除了系统噪声。

## 结果

单位为毫秒；这里只列原始/共享配对的中位数。产品对照及全部 MAD、轮间差异在分析 JSON 中。

| 夹具 | 原始 | 共享 | 判定门限 | 判定 |
| --- | ---: | ---: | ---: | --- |
| AVG 小夹具 | 0.609 | 0.839 | 2.000 | 未分辨 |
| AVG 主样本 | 2.162 | 2.606 | 19.807 | 未分辨 |
| AVG 留出样本 | 4.722 | 4.407 | 2.000 | 未分辨 |
| DISTINCT 小夹具 | 1.846 | 1.135 | 2.000 | 未分辨 |
| DISTINCT 主样本 | 3.865 | 4.127 | 2.000 | 未分辨 |
| DISTINCT 留出样本 | 16.558 | 17.044 | 2.000 | 未分辨 |

判定门限在首个计时前冻结为 `max(原始中位数的10%, 2ms, 3×噪声)`；噪声为各候选 MAD 和两轮中位数差异的最大值。全部十二个配对均未跨过门限。AVG 主样本原始两轮中位数约为 7.338/1.186ms，共享约为 7.855/1.252ms；该波动如实保留，不选择性剔除或重跑。

三个 DISTINCT 共享图在实际执行后均解析为 STREAMING_FANOUT，两个直接 consumer、零 buffered consumer、零 materialized consumer。构造前文本显示的 PIPELINE_DEPENDENT 是尚未解析状态，不能据此判断流式执行缺失。当前产品六组均选择原始方案；其估算成本不作为实测时间。

## 后续

这批数据既不能证明共享方案应胜出，也不能证明当前模型已经正确校准。因此不改成本系数、不强选共享方案，不关闭 `avg_rewrite_profitability.test:38` 或原 DISTINCT 的共享输入计划断言，失败后的语句仍须完整验证。

下一轮先冻结能够放大算子本体差异的更大输入与不同状态宽度/分组数/去重率夹具，再测原始/共享固定根；主样本与留出范围及噪声判据必须先登记。并行、峰值内存、偏斜、更多类型与实际 CTE 模式成本仍属 A6，完整 Task 8 全族/规则/入口范围保持开放。

本切片仅新增诊断证据和校验器，不重跑完整 CBO、默认/配置或产品验收；先前 696 项 CBO 结果仍只属于先前切片。合并远程更新前核对的 20527 项源码身份与 probe 编译前记录逐字节一致，库哈希保持一致；归档不包含可执行文件和共享库，不能脱离该运行身份冒称已复现执行。

提交时正常合并远程 Rocks 存储更新；源码差异仅位于 Rocks 扩展及其测试，实测共享库未变化。见[合并身份核对](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_aggregate_ranking_v1/integration.json)。保留原测量纪元，不声称新跑了 Rocks 构建或合并后全套验收。
