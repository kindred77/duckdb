# A5.5：阶段冻结实际探索规则集合

更新：2026-12-10。当前状态：本切片已验证；Task 7 / A5.5 已按[逐项审计](gporca_alignment_a5_5_audit.md)验收，A5/A6 整体未完成。
A5.4 剩余事项继续保留，推进本项不表示 A5.4 已关闭。

## 框架合同

参考 `CSearchStage` 持有 xform 集合，以及探索/实现 Job 将候选集合与当前阶段集合求交的流程。
DuckDB 的逻辑探索规则与原生物理实现工厂分离：本切片先冻结探索集合，物理工厂始终保留已有实现能力，避免配置空探索集合时连完整方案也消失。
局部工作额度与正常停止已由后续[额度切片](gporca_alignment_a5_5_stage_budget.md)验证；本规则切片只验收探索集合，默认多阶段策略仍待接入。

`OptimizeStages` 现在消费 `SearchStage`，替代只接受 ID 的序列；已有调用者同步迁移，没有保留旧序列重载。
单阶段 Optimize 仍是自然的默认入口，使用该阶段全部查询级启用规则。

| exploration_rules | 实际探索集合 |
| --- | --- |
| 未设置 | 全部查询级启用规则 |
| 显式空集合 | 不执行逻辑探索规则；仍可实现、定价和选取完整原生方案 |
| 显式 RuleId 集合 | 与查询级启用规则求交，不能重新启用查询已禁用的优化器 |

Engine 在任何任务/回调前复制整个阶段序列，验证全部阶段和规则 ID，生成全部阶段的有效位图。
非法/重复规则及后续阶段中的非法配置均在调度和可选工作之前拒绝。
同一查询搜索会话中，阶段 ID 与有效位图绑定；用同一 ID 改换规则集合拒绝，避免复用旧 context 的完成状态。
输入 RuleId 的排列不改变有效位图；不能用不同排列绕过该身份约束。

`MemoSearch::Prepare` 接收冻结位图，GroupExpression 探索 Job 据此选择实际变换；阶段切换保留原有闭包清理与请求隔离。
各阶段结果记录实际有效位图；共享 SearchBudget、已有完整 incumbent、版本校验和固定子 CostContext 流程保持。
没有新增调度器、并行框架或 GPORCA 依赖。

## 验证

功能 RED 为两项测试九处失败：两个剪枝组合的第一阶段虽指定空集合仍创建 Join Transform；
未知/重复规则 ID 没有拒绝并实际启动任务、消耗 56 可选工作；同一阶段 ID 改换策略也没有拒绝。
最初只加入类型及调用迁移骨架，阶段仍忽略规则字段，之后才接入行为。

真实三表 Join 使用既有 `RegisterNativeJoinRules`，不以 mock 成本或运行中更换规则回调驱动阶段。
剪枝开关 × 查询级 Join 启用/禁用，共四组合，验证：

- 第一阶段空集合无 Transform，仍有原生 implementation Job 和可执行完整 winner。
- 第二阶段只选择已注册 Join 规则；查询允许时实际创建 Transform 并产生 Memo 候选，查询禁用时保持不执行。
- 记录的有效位图与实际事件一致；最终 winner 的统计版本有效，查询总预算未重置或耗尽。
- 无效 RuleId、未知 RuleId、重复 RuleId 和同一 ID 改换策略均拒绝；后续阶段无效也不能先运行第一阶段。

[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_5_stage_rules_v1/result.json)与[身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_5_stage_rules_v1/identity.json)。
最终两项定向通过、0 跳过、1 秒；完整当前 CBO **594/594、0 跳过、114 秒**，计数重叠。
156 份相关源码/测试、7 运行文件、20 参考在完整门前后相同，原有 43 份工作文件保留；范围格式及 diff 检查通过。
本次修改通用 Engine/MemoSearch 与阶段接口，旧 589 门早于本次核心及 CTE Sort 修复，因此需要当前完整门；该门已包含相邻阶段、上下文、规则、取消和重入检查，没有重复一轮相邻标签。
参考保留前 17 份快照，新增阶段头文件与探索/实现 Job 三份；两个 Job 源码匹配 A0，阶段头文件为本次独立冻结版本，不宣称统一上游版本或完整依赖闭包。
这些检查不代替 A6 完整默认/配置、产品范围及性能校准。

## 切片验收时的剩余范围

以下保留本切片当时的推进边界；Task 7 当前状态以[逐项审计](gporca_alignment_a5_5_audit.md)为准，不重新开启已完成项。

[阶段局部额度切片](gporca_alignment_a5_5_stage_budget.md)已补正常停止原因、作用域释放与局部恢复；不重复实现这些已验收部分。
[产品阶段策略切片](gporca_alignment_a5_5_product_stages.md)已接入默认先无探索、后查询启用规则的两阶段与内部显式配置，沿用同一总预算。
Task 7 仍需覆盖矩阵中的其余停止/生命周期/版本组合；现有回归不能代替全部新策略验收。debug_enable_cbo 默认仍为 false。
Task 6 的剩余能力、Task 8 全族迁移和旧代码退出、Task 9–10 完整 A6 与最终整分支 review 不变。
