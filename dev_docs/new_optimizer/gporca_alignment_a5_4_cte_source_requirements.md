# A5.4：CTE producer 原生源能力请求

状态：本切片已验证；Task 6 按[原始合同审计](gporca_alignment_a5_4_audit.md)关闭。Task 8–10 与完整 A5/A6 仍未完成。

## 实际失败与修复

真实 INNER Join 的 Hash 实现交付 NO_ORDER、无 batch index；Nested Loop 可继承 probe 源的顺序与 batch index。独立 producer 在零预算下已能搜索、提取并构造 FIXED_ORDER/batch 的原生方案，但同一 producer 放入完整 CTE 后无可执行方案。失败发生在完整 CTE 的 best 检查，先前的独立原生构造检查已通过；没有伪造成本、派生属性或强选算法。

正常可选 Job 会遍历保留的 producer frontier，mandatory Seed 则只取一个子 seed。原 CTE_QUERY 仅向 query 孩子传递源能力要求，便宜的无能力 producer 因而使零预算路径失去可行方案。修复在现有 SourceVariants 中保留无约束路径，并仅在父请求有源顺序/batch/保序要求时，增加三个原生顺序值 × 两个 batch 值的有限 producer 请求。请求交给 producer 孩子，query 仍使用自己的根要求及所选 producer 帧。

这只是请求，实际能力仍由原生 provider、最终定价与固定构造校验。没有改写通用 Seed、增加 SQL 排序组合、向 producer 强加 consumer 的 single-source 要求，或改变既有排序回推、重优化 Job 和依赖等待。

## 原生对照与验证

每行分别使用零/正常可选预算，先在独立 Memo 中构造真实 producer，再搜索完整 CTE；无 SQL order keys。完整图在优化器释放后通过正常 prepared Execute 重复三次，并检查固定根、完整类型/列名和独立十二行常量 oracle。

| producer 对照 | 线程 | 插入保序 | CTE 请求 |
| --- | --- | --- | --- |
| NO_ORDER、无 batch | 2 | 开 | NO_ORDER、无 batch |
| FIXED_ORDER、有 batch | 2 | 开 | FIXED_ORDER、有 batch |
| FIXED_ORDER、有 batch | 1 | 开 | FIXED_ORDER、无 batch |
| INSERTION_ORDER、有 batch | 2 | 关 | NO_ORDER、无 batch |

共八组合、八个独立原生图与 24 次完整 CTE 固定根执行，证明不能把 consumer 的 false batch 要求直接照搬给 producer。结果比较使用完整 bag；原生顺序能力由实际构造检查，不把源顺序声明冒充 SQL 排序键。

最新输出列需求接口已完成 407 目标一致构建；修复增量构建八目标通过。首次完整回归发现一个旧测试合同问题：禁用 FILTER_PUSHDOWN 后，新注册的 COLUMN_LIFETIME 规则仍合法生成候选。测试现按规则身份检查，补两类规则均禁用的控制，并在执行分支明确提取真正的下推候选。只改该测试后两目标重建通过。

最终定向 **3/3、0 跳过**，完整 CBO **622/622、0 跳过、160 秒**；较旧 621 门增加一个真实测试。原生 SQL **23/23、0 跳过、6 秒**在前一阶段通过；后续仅测试源码和 C++ 测试 bundle 改变，生产源码及其他六个运行文件逐一核对不变，保留各自身份，不重写旧证据。

[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_source_requirements_v1/result.json)、[最终身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_source_requirements_v1/identity.json)、[原始失败](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_source_requirements_v1/baseline_red.log)、[可重建原始失败测试的补丁](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_source_requirements_v1/red_test.patch)。最终各门期间 208 源码、7 运行文件、26 参考一致；42 个原始工作文件字节不变，另一个用户头文件的原始改动经三次正常合并保留且可反向恢复。

原始失败补丁采用无上下文格式，在结果记录的 base_commit 上使用 `git apply --unidiff-zero`。

原生重扫/物化的能力边界、所有权及拒绝仍以逐项审计为准。全族/递归/扩展与规则入口属于原 Task 8；完整配置、并行、取消/恢复及资源/性能留出校准仍按原 A6 验收，不由本次通过总数替代。
