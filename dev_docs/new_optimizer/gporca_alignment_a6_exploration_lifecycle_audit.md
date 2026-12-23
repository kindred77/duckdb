# 探索生命周期与晚到绑定源码核对

后续[Group 探索收尾切片](gporca_alignment_a6_group_exploration_completion.md)已实现并验证初始 Job 排空、已探索表达式的晚到绑定处理及有限候选空间对照；本页以下状态保留初次核对及 RED 纪元，完整第 1 项及第 6 项仍待关闭。

初次核对/RED 纪元状态：已实际复现两处重复孩子探索 Job 的断言失败，当时尚未实施生产修复或提交测试；后续实现与提交范围见本页首部切片。归属 A5 Task 8 第 1 项及 A6 Task 9。文件系统 ABI 集成重建/验证已经完成，见[集成结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_input_coordinates_remote_integration_v1/status.json)。原只读核对身份见[记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_exploration_lifecycle_audit_v1/source_review.json)。

## 实际参考流程

本地 `../yihudb/optimizer` 所属仓库 HEAD 为 `af834b1187d219fbdaffe86ffe7f35c1d03c6a23`。本次核对的 Engine、Memo、Group、Expression 与三个探索/变换 Job 共16份头文件/源码，在读取前后均与 A0 冻结哈希相同，optimizer 工作区干净；以下结论针对这份本地参考，不外推为任意上游 GPORCA 版本。

- `CJobGroupExploration::FScheduleGroupExpressions` 从上次调度位置继续遍历，只调度尚未探索且无循环依赖的表达式；表达式 Job 先等待孩子，再执行变换。
- `CMemo::PgroupInsert` 在已探索组收到逻辑成员时标记晚到绑定；组归并也会记录需要补齐的绑定。
- `CEngine::FinalizeExploration` 先归并组，再按晚到绑定/探索环标记调用 `CompleteExplorationBindings`。后者按逻辑表达式快照调用同一注册变换路径，每轮完成状态、组归并和历史规范化，直到 Memo revision 不再变化或阶段超时。
- `SExplorationHistory` 按根表达式、规则、阶段及绑定节点身份记忆成功变换；opaque 节点使用规范组身份，展开节点使用规范表达式身份。归并后规范化重复代表，不保存整棵复制树或统计。
- `CGroupExpression::Transform` 仍先计匹配次数，再检查历史；仅产生结果时记忆成功绑定，保留 apply-once/停止规则和绑定阈值。`FinalizeSearchStage` 清历史并重置组状态。
- 参考也支持变换前派生统计和变换后重置统计，不能将它简化为所有统计一律延迟到探索结束。

## 当前实现的实际差异

`MemoSearchRegistry::ReadState` 在全局逻辑 Memo version 改变后，将本 session 的组和表达式状态视为未探索。`MemoSearch::State::Revision` 同样取全局版本；Group/Expression Job 据此重新调度成员、孩子和规则，`AllExplorationJob` 重扫所有规范组。已有精确应用检查点能减少重复回调，但尚未消除上述全局生命周期重启。

这使参考的“初始 Job → 晚到绑定收尾 → 实现”边界值得继续对齐。当前生产搜索由 `GroupOptimizationJob` 请求组实现，表达式实现又等待探索；独立 `NativeRuleSearch::Explore(root)` 则有只探索可达子图的合同。后续改动必须同时明确这两个入口的闭包责任，不能直接把全 Memo 快照扫描接到有根 API。

另有两项必须区分的语义差异：

- 当前 `TransformationJob` 会丢弃旧版本任务，这与孩子闭包保护有关，不能仅为减少工作删除版本检查。
- 阶段切换原先仅清除 completed applications，两个阶段会共享 generated bindings 的查找结果。[阶段绑定历史修复](gporca_alignment_a6_stage_binding_history.md)已复现第二阶段跳过绑定回调，并让历史按阶段判等，同阶段继续复用。

## 后续实现必须保留的控制

以下保留原源码核对时列出的合同；后续新增生命周期测试的实际 RED 只证明无关插入触发重复孩子 Job，全域控制仍须随生产修复重验：

| 控制 | 现有证据入口/后续验证要求 |
| --- | --- |
| 孩子闭包先于父变换 | `cbo_rules.cpp` 的 `CBO exploration waits for child closure before parent transformation`；加入晚到孩子成员和别名归并顺序后仍须成立 |
| 动态 Promise 与全局依赖 | `CBO rule promise is reconsidered after late Memo alternatives`；任意 `MEMO_VERSION`/动态回调不能被局部完成状态永久跳过 |
| 有根与全 Memo 探索范围 | `CBO rooted exploration excludes unrelated Memo groups`；有根闭包不得触发无关组规则 |
| 会话、物理插入与逻辑变化 | `CBO exploration state follows logical epochs and session ownership`；状态测试需随新生命周期合同调整，保留会话隔离及物理插入不重开探索 |
| 归并和失活表达式 | 保留原始输出槽、重复表达式代表及等待 Job 退出；不能重新发布失活成员 |
| 局部停止、取消、恢复和阶段 | 未完成绑定不能标记完成；共享查询预算不重置，阶段掩码和 provider 身份仍隔离 |

实施时先用相同注册规则及小空间完整候选集合对照证明覆盖，再比较完整 Q16 图、成本和工作量。原生产300000预算、两种剪枝模式、DISTINCT 第431行及 AVG 第38行原门保持；减少 Job 次数不能替代这些门通过。具体机制仍待实现与 RED→GREEN 证明，本核对不预先宣称任何工作量或时间收益。

后续实施优先级统一见[主清单](gporca_alignment.md#当前剩余事项的统一执行顺序)及[Task 8](gporca_alignment_a5_a6_plan.md)。以 GPORCA 长期生产验证的流程为默认基准，已有缓存和检查点只关闭对应局部问题；本项须完成生命周期根因修复及候选闭包证明后才能关闭。

## 恢复后的闭包复核

2026-12-20，源码基线 cc28f5aa79a 加保留的工作区，已撤出多层批次试验。验证在合并后续解码与窗口改动前结束。
Linux reldebug 单任务重建含 CBO、执行器和测试对象，最高 79°C。仅核对上表及关联产品门，未做完整产品回归。

| 合同 | 当前实现与复核 |
| --- | --- |
| 初始、晚到及孩子闭包 | memo_search.cpp 的 ExpressionExplorationJob 和 GroupExplorationJob 都先等待孩子。后者再按 VisitMatchingRules 检查应用历史，版本未变且 CompleteGroup 成功才结束。对照 exploration_jobs、late_binding_resume、exploration_closure。 |
| Promise、统计与全局依赖 | CompleteExpression 区分全局规则和统计依赖，CompleteGroup 合并成员证明。覆盖 rule_promise、statistics_exploration_completion、statistics_dependency_handles。 |
| 可达范围、会话与失活 | RequireExploration 按请求组调度，AllExplorationJob 遍历全域。exploration_jobs 核对有根排除与物理插入，retired_expression_job、stage_merge_closure 核对失活与归并。 |
| 阶段、取消与版本 | MemoSearch::Prepare 校验掩码并在阶段或语义变化时清理。SearchEngine 的 CheckStable 检查中断及两类版本，Synchronize 清旧上下文。对照 stage_binding_history、stage_sequence、stage_retry、search_engine。 |

- 上表标签均加 cbo_ 前缀，另含 lifecycle_audit、application_dependencies、pruning_prices、avg_graph。
  合计 131 项通过。另跑 cbo_filter_search_progress 和 cbo_a58_avg_sum_cost 两项通过，零跳过。
  Q16 保留 300000 及两种剪枝模式，成本图和固定重放纳入核对。
- 使用 original_cbo_config.json 的开发 CBO 原预算，DISTINCT 23 份通过，AVG 原文件在第 38 行失败。
  相同五行分组查询的无剪枝审计有五条成本记录，原生 AVG+SUM 最低 37.01953125，共享 SUM+COUNT 最低 45.033203125。
  两种方案均可固定执行。[既有平衡重放](gporca_alignment_a5_avg_sum_cost_audit.md)支持小输入保留 AVG。
  这项差异没有显示漏候选，不据此强制分解或改断言。失败后的语句本轮未验。
- 结束本轮生命周期排查。第 38 行及后续计划差异交 #5/#9 继续核对，原门未通过，#1 仍保留该关联未决项。
  新的漏候选、错误剪枝、恢复不一致或旧门回退可重开对应机制排查。
