# Expression 在变换排队前复用已探索孩子

定向回归在子组首次探索完成后、父 Expression 排队变换之前插入无关逻辑计划。原实现为仍有当前完成记录的子组再次创建探索任务。局部父规则和全局父规则的对照均复现了重复调度。

GPORCA 的 `CJobGroupExpressionExploration::EevtExploreChildren` 在子组任务结束后进入 `EevtExploreSelf`。DuckDB 在首次排队孩子时记录源组的逻辑性质版本，修订变化后校验该版本及各个子组当前的探索状态。证据有效时，原 Expression 继续在当前修订下排队变换。真实的孩子变化、失效的全局孩子探索记录和局部阶段额度仍触发重验。证据检查耗尽预算时由调度器停止。

9 步单并发构建和 69 项定向检查通过。局部、全局父规则的对照均只创建一次子组探索任务，真实孩子变化、全局子组证明失效和启用局部额度的对照均创建两次。五种情况下父规则各执行一次。

完整搜索诊断的 126 个活跃组和 215 个活跃表达式、局部成本记录、规则触发总量及打印根计划一致。分配槽位减少 1 个组和 1 个表达式。两个中间成本记录在同一优化上下文中由成本记录 1112 改用 1101。前后两次搜索都包含这两条候选，所打印的成本与统计一致。这个替换向上传播到第三条记录。可选工作从 473071 降至 472394，必需工作从 305203 降至 305097。两种剪枝模式仍耗尽原 300000 预算。

完整 CBO 按准确测试名分九批执行 810 项，809 项通过、1 个原预算用例失败、0 项跳过。

原 DISTINCT 与 AVG 验收分别在第 431 行和第 38 行失败，失败后的语句未计入覆盖。完整运行后快进同步了 RocksDB 源码、测试及存储文档。六个 CBO 构建目标预演无需重建，10 项运行文件及 25 份 GPORCA 参考一致。第 1–6 项整体验收继续开放。[验收记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_inflight_child_continuation_v1/result.json) · [同步校验](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_inflight_child_continuation_v1/integration/result.json)
