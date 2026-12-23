# Group 在成员探索排空后跨无关修订收尾

固定调度回归在初始 Expression 任务完成后、父 Group 恢复前插入无关逻辑计划。父 Group 的成员及孩子依赖都没有变化，旧路径仍重新扫描成员并额外让出一次执行。Group 根任务执行次数由 3 降到 2，孩子探索任务数和规则回调数一致。

GPORCA 的 `CJobGroupExploration::EevtExploreChildren` 在检查剩余成员后发布已探索状态，由 `CEngine::FinalizeExploration` 处理归并和实际晚到绑定。DuckDB 的原 Group 任务在成员轮次排空后读取本地完成证明，核对当前组性质和所有成员的辅助依赖。证明有效时直接进入当前修订并发布收尾。全局规则、局部额度、孩子实际变化或证明缺失时继续原有重验。

现有回归补上 Group 任务次数断言，旧实现得到 3 次，修复后为 2 次；全局规则和可达孩子变化仍触发重验。构建以单作业完成，规则、探索 Job、探索闭包、调度和 Memo 共 87 项通过、0 跳过，温度监控未触发中止。

Q16 完整搜索诊断的九项对照一致，活跃 Memo 均为 126 组和 215 个表达式，选中计划成本均为 164.991455078125。可选工作从 366638 增至 366651，其中上下文检查增加 14、调度减少 1；必需工作从 279242 降至 279241。原 300000 门在两种剪枝模式下均耗尽且未完成搜索。完整探索生命周期和原预算验收继续开放。[运行结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_group_exploration_drain_completion_v1/result.json)
