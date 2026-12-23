# A5.5：阶段局部工作额度与正常停止

更新：2026-12-10。当前状态：本切片已验证；Task 7 / A5.5 已按[逐项审计](gporca_alignment_a5_5_audit.md)验收，A5/A6 整体未完成。

## 预算所有权与停止合同

复用同一个 SearchBudget 工作计数，不为每阶段创建预算对象，也不重置查询已经消耗的工作。
SearchStage 的 optional_work_limit 是本阶段可选工作上限；Engine 在回调前复制整个策略序列，额度与规则集合一起冻结。
必需 incumbent 的构造仍在可选额度之外，并持续检查中断，因此本阶段额度 0 仍可保留完整原生方案。

既有规则局部 WorkScope 默认 THROW，仍抛带拥有者的 WorkLimitReached，由规则自身判断局部停止并保留合法进展。
阶段使用新 STOP_SEARCH 模式：达到本阶段额度后 TryConsumeWork 返回 false，在作用域内 IsExhausted 为 true，
复用各候选工厂、原子 Memo 提交和 scheduler 已有的预算停止流程，不把外部 WorkLimitReached 异常扔进候选提交中途。
GetRemainingWork 在阶段作用域内取查询剩余额度与阶段剩余额度的较小值，规则局部比例限额因此也遵守阶段约束。

作用域退出后只移除局部停止标记，查询工作计数不变、剩余额度仍可供下一阶段使用。
查询总预算先于阶段额度检查，同时达到时按查询耗尽处理；中断检查仍先执行，取消不能伪装为预算停止。

## 结果与生命周期

| 情况 | 结果 | 后续 |
| --- | --- | --- |
| 阶段额度用尽，有/无完整方案 | STAGE_LIMIT_WITH_PLAN / STAGE_LIMIT_WITHOUT_PLAN | 记录阶段结果和工作增量，继续后续阶段 |
| 查询总额度用尽 | BUDGET_WITH_PLAN / BUDGET_WITHOUT_PLAN | 结束阶段序列，保留仍有效的完整 winner |
| 阶段工作完成 | COMPLETED / NO_FEASIBLE_PLAN | 正常进入下一阶段 |
| 取消或其他异常 | 原异常 | 清理失败搜索，局部额度作用域正常释放 |

若序列中有阶段因局部额度停止，整体结果保留 STAGE_LIMIT 状态，即使后续阶段正常完成也不把所有请求过的阶段伪报为完整搜索。
每阶段 optional_work 记录同一查询计数的增量；各阶段之和等于本次序列实际消耗的可选工作。
完整已发布的 cost contexts 和 Memo 结果保留，未完成 Job 不被标记为完成，未提交候选不冒充结果。
规则探索造成 Memo 版本变化时，沿原有 RefreshRoot/必需 seed 流程恢复当前版本的完整方案；旧 winner 仍须通过统计和实现版本检查。

在同一会话的同一阶段 ID 下，规则集合仍不可改换；两次调用之间调整工作额度属于搜索停止控制，允许对局部停止的同一阶段继续搜索。
每次接受的额度在其调用期间冻结。真正取消/重入失败后的 Engine 仍不可重用，不与正常局部停止混淆。

## 验证

初始只补类型/状态与测试、尚未消费阶段额度时，两项测试共 26 处功能失败：0 额度仍消耗 55 工作并报告 COMPLETED，
阶段工作增量未记录，局部额度被忽略导致后续阶段受查询总预算阻断，或把局部停止伪报为完成。

- 实际三表 Join 的阶段额度 0/1/32/256/2048 × 查询总额度 0/1/64/500000，共 20 组合。核对额度上限、总预算优先级、后续阶段继续、各阶段工作增量及最终版本；较大额度用例确认第一阶段实际启动 Transform。允许阶段在额度内先完成，不伪造额外工作以强求停止。
- 每组合从最终选定 cost graph 提取并固定构造，在释放 Memo/Engine/绑定对象后同一物理根执行两次，共 40 次；完整三行三列与手算 oracle 一致，验证重复 Join 元组与 NULL 不匹配的语义。
- 同阶段额度 0/1/16 停止后再无局部额度搜索，核对完整结果及共享计数继续增长，覆盖已启动 Job 的恢复。
- 控制框架无 seed 的场景验证 STAGE_LIMIT_WITHOUT_PLAN 后仍可在下一阶段发现方案；该项为框架可行性，不冒充原生执行。
- 嵌套规则 THROW 与阶段 STOP_SEARCH 验证 2+3 的共享计数、退出后剩余额度和查询/局部同时为 0 的优先级。
- 有限局部额度下实际中断和重入错误保持原异常，已有完整 seed 不变，退出后查询剩余额度不再受局部 scope 限制；这不是失败 Engine 重用。
- 既有策略快照回归增加回调修改后续输入额度，仍消费已冻结的原策略。

[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_5_stage_budget_v1/result.json)与[身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_5_stage_budget_v1/identity.json)。
新增五项预算用例及阶段联动共 13 项通过、0 跳过、2 秒；完整当前 CBO **599/599、0 跳过、126 秒**，计数重叠。
156 份相关源码/测试、7 运行文件、20 参考在完整门前后相同，原有 43 份工作文件保留；范围格式及 diff 检查通过。
本次修改共享预算及 Engine 正常停止语义，影响所有候选工厂、规则、原子提交、Job、剪枝及客户端，旧 594 门早于本批核心；因此运行一次当前完整门，没有重复 148/37 等相邻门或默认/配置/性能门。
参考沿用前一切片的 20 份读取快照，不宣称统一上游版本或完整依赖闭包。

## 切片验收时的剩余范围

以下保留本切片当时的推进边界；Task 7 当前状态以[逐项审计](gporca_alignment_a5_5_audit.md)为准，不重新开启已完成项。

本预算切片验收时产品仍为单阶段；后续[产品阶段策略切片](gporca_alignment_a5_5_product_stages.md)已接入默认两阶段及内部显式配置，未新增 SQL 设置，debug_enable_cbo 默认 false。
Task 7 仍需其余停止条件及覆盖矩阵中的生命周期/版本组合核对。
Task 6 的其余能力、Task 8 全族/规则/入口与旧代码退出、Task 9–10 完整语义/资源/配置、剪枝与成本校准以及最终整分支 review 继续有效。
