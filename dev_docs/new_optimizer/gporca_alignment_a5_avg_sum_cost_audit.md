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

## 十二组根候选诊断

以 `e921e3353e8` 和[同一绑定复用输入统计](gporca_alignment_a5_count_statistics_bounds.md#同一绑定的聚合输入统计)
后的构建对照。取原文件对应 SELECT 和各自前置 statement，线程数 2，300000 额度，关闭剪枝。
诊断沿用产品注册表、NormalizeInput、两阶段 OptimizeStages，在根组的可执行 CostContext 上递归读取
固定 children 的聚合调用，分别取保留 AVG 和不含 AVG 的最低根成本。使用 SELECT 直接绑定，
没有 EXPLAIN 外壳或产品入口的 LowerNativeInputOperators，不能据此认定所有产品路径都相同。
十二组搜索均完成。两次打印的 Memo 聚合调用、可执行聚合及根成本记录和胜者成本一致。
表内为估计成本，不代表耗时。行号对应 `test/optimizer/avg_rewrite_profitability.test`。

| 行号 | 保留 AVG | 分解后 | 最低成本分解的聚合调用 |
| --- | ---: | ---: | --- |
| 38、43、48、53、214 | 37.0195 | 51.0332 | SUM、COUNT |
| 112 | 42.0469 | 56.0625 | SUM、COUNT(*) |
| 117、122、139 | 43.0703 | 76.0938 | 两个 SUM、一个 COUNT(*) |
| 133 | 65.1758 | 无 | 物化 CTE，Memo 中也没有分解聚合 |
| 144 | 31.8367 | 45.6355 | SUM、COUNT(*) |
| 170 | 26.0098 | 36.0156 | SUM、COUNT |

第 133 行先解决可见性。聚合输入模式在 CTE 引用处留下不透明组，局部片段的 NotNullExpressionAnalyzer
找不到生产者。后续对接生产者依赖及消费者的列映射，验证重命名、可空列、禁用统计、外连接补 NULL、
多个消费者和生产者变化。不能将估算的零 NULL 比例当成非空证明。
其余 11 行已有分解根参与竞争，下一步分别审计聚合状态更新、终结和分解投影的真实工作，
按固定计划平衡重放和留出数据校准。原文件仍在第 38 行失败，不能用这一诊断替代整份验收。
