# Task 8 / A6：AVG+SUM 候选与成本审计

状态：本次只补诊断、固定图验证和证据，不修改生产成本模型或强制选择方案。完整 A5/A6 未完成。
基线 `954c15fd849`；[完整成本树](acceptance/artifacts/alignment/a5_avg_sum_cost_audit_v1/costs.json)、[验收范围](acceptance/artifacts/alignment/a5_avg_sum_cost_audit_v1/result.json)。

对 `avg_rewrite_profitability.test:38` 的 nullable 分组数据，原生 AVG 分解及公共聚合消除阳性对照得到 SUM+COUNT 共享状态。两组完整结果为 `(1,15,30)` 和 `(2,NULL,NULL)`，类型为 INTEGER/DOUBLE/HUGEINT。

实际 SearchEngine 已经产生并定价共享候选，current/baseline 完整；每个可行根按固定配方交给 NativePhysicalPlanBuilder，真实 Executor 重复执行两次，完整类型/元组均正确。因此这一用例不能归因为“共享候选没有接入”。

## 实际定价

下表列出两个 PERFECT_HASH 成本记录；数值为相对工作量和内存估计，均非实测时间或实测内存。

| 聚合状态 | 总成本 | 聚合节点累计 CPU work | 聚合额外 CPU work | 分解投影额外 CPU work | 峰值内存估计/字节 |
| --- | ---: | ---: | ---: | ---: | ---: |
| AVG(x)+SUM(x) | 45.01953125 | 41 | 25 | 0 | 196 |
| SUM(x)+COUNT(x) | 61.033203125 | 41 | 25 | 14 | 132 |

当前模型按最小估算成本选中原始 AVG+SUM。共享候选的聚合节点累计 CPU 与原始方案相同，但另外计入一层投影；较小的内存估计没有使本例总成本更低。是否需要调整通用函数工作量、finalize 或投影计价，须经真实固定图平衡重放和留出数据校准后判断，不能按原 RBO 的计划断言直接改系数。

还有一个覆盖检查边界：只按代表表达式提取根时未看到共享形态，而实际 CostContext 的固定子选择中包含它。成本 JSON 的 `representative_extract_shared=false` 仅描述代表提取，`shared_costed=true` 才是本次实际定价证据。`cpu_work` 包括孩子，不能当作节点本地 CPU 时间。

## 验证及未完成范围

新增诊断及相邻 40/40、0 跳过；完整 CBO 649/649、0 跳过，161 秒。第一次定向诊断也通过。可选环境变量 `CBO_AGGREGATE_COST_AUDIT` 经显式 `--env-passthrough` 输出成本 JSON；正常完整门没有传入报告环境变量，不写报告。

735 源码/测试/配置、8 运行、26 参考文件的最终身份稳定，原有用户工作保持。相对公共聚合切片，仅 `test/optimizer/cbo_native_rules.cpp` 和对应测试模块的字节变化；生产源码与其余七个运行输入相同。因此未机械重跑原生/default/配置门，也不将历史结果当作本次新增执行。

AVG 盈利性第 38 行和原 DISTINCT 两项计划断言继续开放，失败后的后续语句仍未全部验证。本次五行输入的两次执行只证明结果与固定构造，不构成可靠性能排名或校准。下一步继续核对 COUNT/COUNT(*) 统计准备与共享状态的实际流程；A6 仍须完整框架/产品/资源矩阵，以及实际性能、资源、平衡重放及留出校准，所有原定 Task 8–10 范围不缩减。
