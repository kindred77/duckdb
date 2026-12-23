# A0–A4 独立 review 与修复门

状态：一次 fresh whole-branch review 及同一轮修复已完成。**7 项 Important 均已修复，无 Critical、无待处理 Minor**；每项发现均有实际失败/修复证据，最终完整 CBO **510/510、0 跳过**。review 本身为只读分析，RED/GREEN 由实施阶段另行观察。五项交付物的关闭依据见 [最终审计](gporca_alignment_a4_audit.md)。

范围：`4a5ede4633d3ffc41012b1c4238ec52d9ae04ad6` → `60a56c33a3a05ff892dcdf86224c167ee0a3461d`，覆盖整个 A0–A4，而非最后一次提交。reviewer 核对 73 个冻结参考指纹，均与 A0 一致。依据 [主计划](gporca_alignment.md)、[A0 合同](gporca_alignment_a0.md)、[A4 计划](gporca_alignment_a4_plan.md)和[逐项审计](gporca_alignment_a4_audit.md)。review 前的 501/501 仅是历史基线；下表记录发现时的缺口及后续修复。

## Important 修复清单

| 编号 | review 时发现的缺口及影响 | 必须取得的失败/修复证据 | 状态 |
| --- | --- | --- | --- |
| R1 | `search_engine.cpp` 的 frontier dominance 与 lower-bound pruning 只比较属性、内存和价格，忽略完整 current/baseline 输出统计。即使关闭 pruning，也可能淘汰局部较贵但使父节点更便宜或唯一可行的子计划。 | 相同属性和资源，仅 current 或仅 baseline 不同；父节点消费固定统计对。在 pruning 开/关两档与无淘汰穷举比较，保留父层胜者及唯一可行父计划；同时保护等价统计时的有效淘汰。两个淘汰位置均比较完整 current/baseline 快照，保留指针等价快速路径。 | 已修复；[八组合 RED→GREEN、专项 1/1、CBO 506/506](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r1/result.json) |
| R2 | Group 提前统一请求 enforcer，并一次性收集物理表达式；Expression 固定子组合后的属性检查不能驱动插入，随后 Group 也无新成员游标。与参考 `EevtAddEnforcers` 的所有者和顺序不一致，并浪费共享预算。 | 有序/无序固定子组合；自然满足时不生成 Sort，缺序时在选定子之后请求、插入并去重，由恢复的 Group 收取/优化新增物理成员，覆盖 HIGH/LOW；零预算 incumbent 保持独立例外。实际 Expression 传入固定 CostContext，Group 用成员/激活游标恢复收取；原生 PrepareCandidate 支持已激活 Sort，旧按组提前请求接口移除。 | 已修复；[四组合 RED→GREEN、原生两预算、专项 2/2、CBO 510/510](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r2/result.json) |
| R3 | 排队 TransformationJob 不校验入队 Memo epoch。规则 A 插入备选后，旧任务 B 在新 epoch 执行，父 Job 重排时又执行一次，也可能早于新版本子闭包。 | 同根两条 MEMO_VERSION 规则，A 只插一次，B 按实际 expression/rule/epoch 计数；每版只执行一次，且子闭包先完成。旧 epoch 任务交还父 Job 重排。 | 已修复；[epoch/候选规则 RED→GREEN、专项 2/2、UNION 1/1、CBO 503/503](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r3/result.json) |
| R4 | Engine 将 provider 永久借用挂到外部 MemoSearch，且早于构造参数校验；析构不解除。外部规则服务可在 provider 死亡后访问它；未核对规则服务的 Memo/预算与 Engine 相同。 | 正常析构及构造失败后，外部规则服务可独立探索、绑定新 provider；不同 Memo/预算在开工前拒绝，状态/工作量不污染。Engine 实际拥有 MemoSearch；规则服务的独立入口复用同类工厂，不持有物理 provider。移除永久 SetImplementations 接口。 | 已修复；[会话 RED→GREEN、专项 2/2、CBO 505/505](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r4/result.json) |
| R5 | SAMPLE 的完整快照 global_rows 与子成本的整数 local_rows 混用。单机精确相等约束下，合法 `Sample → Limit → Sample` 的 2.5/2 输入会失败。 | 真实五行输入、50% 样本、LIMIT 10、外层 SAMPLE，完整快照保留 2.5；输入 local/global 同源且正常完成定价。单机转换明确同源，SAMPLE 的 CPU 与内存工作量同步使用完整精度，保留 H=1 检查。 | 已修复；[两档预算 RED→GREEN、专项 1/1、CBO 507/507](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r5/result.json) |
| R6 | 合法缩放 CardinalityValue 在成本转换边界直接 GetDouble，可成为无穷；大乘积在 mandatory seed 中被有限数约束拒绝，即使上层 LIMIT 1。 | 超出 double 范围的真实原生乘积：完整快照保留缩放表示，成本输入/输出有限饱和，随后下游仍能恢复小基数，不能修改原生统计算术语义。十八个原生扫描仅在测试源元数据中扩大估计，原生乘积保持缩放表示；单机输入/输出统一在 CostRelation 边界饱和，随后 LIMIT 1 恢复 1。 | 已修复；[原生乘积 RED→GREEN、专项 1/1、CBO 508/508](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r6/result.json) |
| R7 | `MemoRequestRegistry::Lookup` 新增 function-static vector，产生退出时析构，违反现有 Clang static lifetime 编译门。 | 定向 Clang `-Werror=exit-time-destructors` 观察失败；改为会话拥有的空桶或现有无析构设施后通过，保留缺桶行为。 | 已修复；[Clang RED→GREEN、专项 5/5、CBO 501/501](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r7/result.json) |

同一次最终 review 的修复 pass 已完成：逐项观察 RED→GREEN，最终完整 CBO 510/510；66 个源码/构建输入、7 个运行文件及原有工作区保留均已核对。没有用第二个 reviewer 替代失败回归。各修复提交和证据随当前分支持续 push。

## 未纳入本次判断的边界及处置

1. 相关/CTE 具体估计器、全算子迁移、成本校准、完整产品和目标平台门仍归 A5–A7。沿用 A0 的明确能力拒绝；代价是这些能力仍未获得本次验收，不能据此宣称产品完整。
2. 可选 Rocks 与文件系统改动仅核对公共复制能力、CBO 接入和工作区保留的交互；其存储产品行为归独立任务。代价是本次不提供其产品正确性结论。
3. 原有 bounded partition metadata 七项 RED 保留独立状态。代价是这些既有失败仍需原专项处理，不与首批路径通过数混合。
4. 原子提交单位沿用单个 NativeCandidatePlan，不扩为一个绑定下多个独立候选的共同事务。单棵候选/暂存失败的既有回滚合同保持，异常仍使本次搜索失败而非返回部分成功；代价是若后续要求整批原子性，需要单独扩展接口和测试。
