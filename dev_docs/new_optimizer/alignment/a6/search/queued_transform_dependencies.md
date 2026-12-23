# 跨 Memo 修订的局部变换任务

在表达式完成孩子探索并入队变换后，插入一个无关组。Memo 修订改变，源组性质保持。旧路径直接结束队列中的局部变换，组任务在晚到绑定阶段代为执行。规则调用次数在两条路径上可能相同，回归使用原变换任务的状态事件验证执行归属。

GPORCA 的 `CJobTransformation` 在保留的表达式成员上执行变换，组探索任务在后续处理集合变化。DuckDB 的变换任务继续核对逻辑成员实例。若查询内 Memo 修订发生变化，局部任务还须确认源组性质仍匹配且每个孩子仍处于已探索状态，才会消费当前绑定输入。源组性质变化或孩子证明失效时，组任务继续处理晚到的绑定。依赖全局状态、外部统计、动态 Promise 或局部额度的任务沿用既有版本保护。

这次改动覆盖队列中任务的重新入场。组级完整探索闭包、规则完成读集与多阶段验收仍按第 1 项推进。

11 步单并发构建和 77 项定向及相邻检查通过。无关插入后，局部规则由原队列任务执行一次；全局规则和孩子性质变化的控制由组任务重验。完整 CBO 分八批执行 800 项，799 通过、0 跳过，唯一失败为原预算门。

完整搜索的九项诊断对照一致，成本 DAG 差异为零。可选工作从 476389 增至 476455，差异为 66 项上下文工作。必需工作从 305212 增至 305217。两种剪枝模式仍耗尽原 300000 预算。

原 DISTINCT 第 431 行和 AVG 第 38 行仍失败，失败后的语句未纳入覆盖。验证前后及快进同步两份远程存储迁移文档后，20547 项源码、10 项运行输入、16 份参考和原有 290 项内容均一致。快进后六目标构建预演无工作。第 1–6 项整体验收继续开放。[验收记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_queued_transform_dependencies_v1/result.json) · [快进核对](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_queued_transform_dependencies_v1/integration.json)
