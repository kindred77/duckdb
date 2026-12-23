# Task 8：接入原生冗余排序准备

状态：共享规则接入已验证；**全部聚合前置规则、Task 8 和完整 A5/A6 仍开放**。
后续[聚合基础候选与输入准备](gporca_alignment_a5_aggregate_alternatives.md)已接入，完整 CBO 632/632；当前原排序 SQL 仍在第 29 行失败，AVG 的有界排序上下文尚未闭合。本文其余证据保持原切片纪元。
基线 `b1a597d208a`；[结果、失败日志与可还原身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_native_redundant_order_v1/result.json)。

## 生产流程

`NativeRuleAdapter::NormalizeInput` 在原生表达式简化之后、入 Memo 之前调用现有 `RemoveRedundantOrder`。
沿用 EnableOptimizer 和 REDUNDANT_ORDER 禁用策略、已有有界遍历与中断检查；不消耗可选搜索额度。
普通 DISTINCT/SUM 上方已不读取的子排序，以及被外层排序替换的排序可按原生语义去除；DISTINCT ON 的 preserve_input_order、无分组 FIRST、LIMIT、window 和结果排序屏障继续由同一原生规则判断。
不新增 CBO 排序语义，不改成本、属性事实、物理算法或固定构造。

## 验证

先用七个实际绑定 SQL × 三种策略（启用、单独禁用 REDUNDANT_ORDER、关闭优化器）验证 21 个组合。
每组先以实际原生规则作阳性对照，再检查 CBO 准备结果、输出绑定/类型及零可选额度。
生产修改前只有启用策略下普通 DISTINCT、SUM 和外层 ORDER 三处排序计数失败；其余顺序消费者及禁用对照通过。

生产接入后，一致构建七个目标通过（保留既有 physical_candidate.cpp 匿名命名空间捕获 linkage 编译警告的说明）；定向一项含全部 21 组合通过。
相邻 normalization/rule/native-rule 44/44 和完整 CBO **625/625、0 跳过**通过。
公共 DISTINCT 原文件 `distinct_planned_as_aggregate.test` 完整通过，之前失败的去排序断言已修复。
当前验证冻结 723 源码/测试/配置、8 运行文件、26 参考文件；原有文件及三个合并的用户差异保留合同通过。
没有因本次 CBO 专用流程接入重跑不受影响的 API 或默认原生全门，旧门仍只证明旧纪元。

## 必须继续处理的实际失败

- 完整原 DISTINCT SQL 在额外 CBO 配置下为 **21 通过、2 个计划断言失败**：`distinct_aggregate_rewrite.test:36` 的多阶段 CTE/fanout 和 `distinct_ungrouped_filter_plan.test:13` 的过滤/去重形态。原始断言未修改，失败后的语句不能计已验证。
- 更广的 `test/optimizer/remove_redundant_order.test` 在 CBO 配置下于第 29 行失败：原生流程在排序消除前将 AVG 转为 SUM/COUNT；CBO 尚缺 AggregateFunctionRewriter，而原 AVG 声明依赖输入顺序，因此本次共享排序规则正确地保留其排序。该文件后续语句尚未全部执行，不宣称该门通过。

下一批应迁移原生聚合函数和多阶段 DISTINCT 改写的真实等价候选，保留原始候选、禁用策略、绑定与发生身份，让实际选定子统计、成本、资源和固定执行进入比较。
直接套用 RBO 胜者或把原 AVG 改成无序依赖来满足 EXPLAIN 断言，都不能代替该工作。
还须覆盖 NULL/空输入、grouping、filter/order/collation、volatile 求值次数与资源恢复；不因本次共享规则接入关闭完整聚合域或全族迁移。
