# A5.4：Projection 外部统计切片

范围：Task 6 的首个统计服务切片，Task 6 / A5.4 继续进行。这里验证统计派生与 CostContext 传播；相关 SQL 的原生固定物理执行、CTE 和重扫/物化仍须后续实现。

## 当前能力边界

| 能力 | 当前状态 |
| --- | --- |
| Projection 的外部列统计 | 接收显式快照与 lexical depth；同名本层列、外层 1、外层 2 分别解析。 |
| current/baseline 输出统计 | CostContext 分别传递两组外部输入与选定孩子；派生完整快照对，请求键继续拥有输入身份。 |
| Filter 外部条件 | [后续切片](gporca_alignment_a5_4_filter_statistics.md)已接入本地/参数两阶段原生统计、NULL/null-safe 及成对派生；相邻 222 项通过。 |
| INNER Join 外部条件 | [后续切片](gporca_alignment_a5_4_join_statistics.md)已接入本地 Join/CrossProduct → 外部参数条件的原生派生；隐藏谓词列、原始输出槽位及成对统计已验证。 |
| Aggregate 外部统计 | [后续切片](gporca_alignment_a5_4_outer_aggregate_statistics.md)已验证原生分组/grouping sets、空输入与 first 参数域及 CostContext 统计对；不扩展相关 SQL 准入。 |
| SEMI/ANTI 及右侧形式外部条件 | [后续切片](gporca_alignment_a5_4_outer_semi_statistics.md)按保留侧绑定参数，复用完整原生 Join 派生；不使用 INNER 后置 Filter。 |
| LEFT/RIGHT/OUTER/MARK/SINGLE 外部条件 | [后续切片](gporca_alignment_a5_4_outer_preserved_statistics.md)保留完整原生 Join 的 NULL 扩展、保留侧与上界；估计仍为原生保守策略。 |
| 其他含外部引用节点/特殊 Join 形态 | 尚未接通的原生服务继续明确拒绝；不能用 canonical group 统计替代必要输入。 |
| 相关固定物理执行 | [CTE 后续切片](gporca_alignment_a5_4_cte_execution.md)已验证默认去相关化形态的固定构造、完整结果与重复执行；[非递归 CTE 主入口](gporca_alignment_a5_4_cte_client.md)已接通其支持子集，不宣称覆盖整类相关 SQL。 |
| 默认相关客户端执行 | [后续切片](gporca_alignment_a5_4_correlated_client.md)验证五种相关形态的完整 Planner、真实 CBO 选择及正常预备图三次执行；raw depth、额外状态及未覆盖形态仍不据此开放。 |
| 相关量词 MARK | [后续切片](gporca_alignment_a5_4_quantified_mark.md)接纳已定价的分组计数状态，验证选定右侧 NDV、不可溢写内存及正常量词客户端执行；不扩大其他特殊状态能力。 |
| CTE producer/consumer 回推与重优化 | 固定原生构造及[选定人口统计](gporca_alignment_a5_4_cte_statistics.md)已接通；[要求回推、重优化和依赖等待/恢复](gporca_alignment_a5_4_cte_reoptimization.md)已有实际 Job 验证；其余能力边界以最新 Task 6 为准。 |
| rescan/replay/物化 | CTE 内部物化的构造、条件成本与 owner 已有切片证据；通用重扫/replay 仍待原生能力审计，现有请求拒绝保留。 |
| 分布式、mark/restore | 没有对应原生执行能力时继续明确拒绝。 |

## 实现合同

`NativeStatisticsScope` 表示一个深度上可见的不可变统计。服务校验查询、事务、参数、Memo 和会话版本、原始输出绑定、类型/排序规则及 scope 歧义。重复的同深度绑定、缺少所需深度/列、空或外来快照均拒绝。

原生关系统计 helper 按列绑定查找域。适配层只在节点副本中为外部引用分配独立临时绑定，并扩展统计域查找；不会增加执行孩子或修改 Memo。原始选定孩子和外部输入先验证，再调用原生显式输出布局服务，结果重新冻结为原始输出坐标。没有引入另一套 Projection 估计器。

局部行数与语义行数上界来自选定孩子，不乘外层总体行数。单次调用中的一个外部值可以在所有局部行上重复：当前 NDV 按最多一个值估计，外层总体域和真实域上界仍保留；外层唯一性和 unique keys 不继承。标量范围/NULL/嵌套元数据继续按原生表示保存，列表总量缩放复用原生规则，源快照保持不变。

group canonical 的未知外部列只供无输入的逻辑统计布局；有外部要求的计划必须消费显式输入重新派生。完整结果等价时可以共享快照，请求键仍保留 current/baseline 输入身份。未接通的节点不会因此获得统计或执行支持。

## 验证记录

- 初始作用域检查先 RED：两种帧顺序都丢失外部 101/201 统计，1 项测试、2 处行为失败。
- 首轮实现触发通用 helper 的孩子布局检查；定位后在已验证布局的路径使用既有显式输出接口，保留通用原生检查。
- 唯一性负回归先出现 18 处失败；加入三值外层总体与单值参数调用后，共 26 处失败。修复分别保留总体域、限制当前 NDV、清除唯一性并保留真实域上界。
- 最终定向 **3 项**、相邻 **106 项通过，0 跳过**（计数重叠），最终验证期间相关 89 份源码、7 份运行文件与 9 份参考指纹一致，原有 43 份工作文件保留；见 [验证证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_outer_statistics_v1/result.json)。较早一次 106 项通过发生在上述语义修复之前，只证明当时源码。

定向测试调用真实 `NativeStatisticsProvider` 和原生 helper；Engine 用例仍是框架可行性夹具。列表长度 2/5 的受控统计验证 12 外层行到 24 局部行的原生总量缩放，实际行数上界不被外部总体替换。普通固定 Join 根执行回归只证明原有路径未回退，不作为新增相关执行证据。

参考流程读取 `CExpressionHandle::PdrgpstatOuterRefs` 与成对 `DerivePlanStats`，以及 `CLogicalProject` / `CLogicalSelect` 的原生服务分工；具体统计算法使用 DuckDB helper。后两份文件为本轮单独冻结读取，不冒充 A0 原参考或上游版本。最终身份清单是相关源码与运行文件的指纹，不是整个工程依赖闭包。

## 按引用列读取外层快照

`IndexOuterStatistics` 仍验证全部输入的版本、组证明、别名映射、绑定、类型和深度，
拒绝有歧义的作用域。此前 `BindOuterStatistics` 首次引用任意列便调用 `CopyStatistics`
复制整个作用域。现在由统计服务在绑定期间借用冻结视图，沿原索引找到实际槽位。
复用 `FreezeRelationColumns` 的单列复制逻辑，隔离列表、基础统计和值域边界。
只读列元数据继续使用不可变引用，放大嵌套总量时由 `ScaleOuterMetadata` 单独复制。
同一深度和绑定的重复引用沿用已有临时列。未增加对外可变访问接口或跨请求缓存。

`[cbo_outer_slot_work]` 固定两个外层作用域，分别含 1 和 65 列。两次推导都索引全部
66 列，局部输入均为 12 行，分别读取深度 1 的首列与深度 2 的末列并核对数值 0 和 64。
旧实现的必需工作计数分别为 163 和 291，相差 128，来自额外 64 列的两次遍历。
回归要求读取宽作用域一列的工作量不超过窄作用域。该对照隔离复制成本，
并未消除作用域索引的线性工作，也未测量客户端耗时。
修复后上述工作量对照通过。统计、输入上下文、相关算子和 Q16 原预算门共 54 项通过，无跳过。
