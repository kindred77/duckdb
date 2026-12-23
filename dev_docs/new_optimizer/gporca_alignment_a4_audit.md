# A0–A4 逐项技术验收与 review 门

状态：**当前授权的五项任务与 A4 已完成**。初次技术验收后的独立全分支 review 发现 7 项 Important，均已观察失败、修复并重验；最终完整 CBO **510/510、0 跳过**。本表覆盖完整 selected/baseline 原生统计与定价、实际 Group/Expression FSM 和 Job、首条原生路径、等待/级别/阶段/预算/取消及旧代码清理、最终审计与 review。A5–A7 的全算子迁移、完整产品/性能及目标平台门仍待后续验收。

审计基线为 A0 开始前 `4a5ede4633d3ffc41012b1c4238ec52d9ae04ad6`。参考采用 [A0 冻结清单](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a0_reference_v1.json)；实施切片和失败过程见 [实施记录](gporca_alignment_execution.md)。本表以实际生产调用和行为证据为依据，不把新增类型、枚举或单一成功查询当作整体完成证明。

## 五项交付物

| 要求 | 当前生产路径与所有权 | 行为证据及结论 |
| --- | --- | --- |
| 1：完整原生统计、baseline 与实际定价 | OptimizationContext 拥有请求状态及完成成本；CostContext 固定 child costs、实际定价输入及完整 current/baseline 输出快照。NativeStatisticsProvider 使用原生派生服务，PhysicalCandidateProvider 的子统计需求沿原坐标映射。 | A3.4a–d 的深克隆、完整原生 domain/evidence、固定 current/baseline、前缀变化重算后缀、原子统计对发布、raw/canonical 槽测试均在当前完整 CBO 中通过。`CBO tiny estimated retention cannot establish aggregate hard memory admission` 实际将估计降至小于 1，仍拒绝 1 字节硬额度。缺 baseline 和未完成统计对不能执行/抽取。技术门通过；review 后由最终 510/510 重验。 |
| 2：实际 FSM 和 typed Job | Memo 的 Group/GroupExpression 按会话与逻辑版本拥有生命周期；Main → GroupOptimization → GroupImplementation → GroupExploration，经 expression/transform Job 完成子组及自身工作。优化 Job 分别持有级别和固定子选择组合状态；Expression 在固定子计划后检查/请求 enforcer，Group 恢复后通过动态成员和请求激活游标收取，当前级别完成后才降级。 | 指定表达式根的匹配 RED、子先于自身的闭包 RED、优先级 LOW/HIGH 顺序 RED、实际依赖等待/恢复、属性失败无 SelfOptimized、生命周期/共享任务审计均已验证；见 [优化 Job](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_optimization_jobs_v1/result.json)与[生命周期审计](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_lifecycle_audit_v1/result.json)。技术门通过；review 后由最终 510/510 重验。 |
| 3：首条 Scan/Filter/Project/Join + Sort 路径 | CostBasedOptimizer 直接使用 SearchEngine 的统一 Main/Job；物理模板入同一 Memo，按请求准备固定配方；NativePlanSelection 沿 winner 的 children 抽取，NativePhysicalPlanBuilder 构造所选算法。 | [组合执行](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_first_native_path_v1/result.json)在 0/200000 两档预算验证实际 Scan2、Filter、Project、Join、Sort。每个固定物理根在所有搜索对象销毁后执行三次，逐格比较重复、NULL、名称、类型；另有实际 Join winner 算法及 Sort enforcer 构造测试。技术门通过；review 后由最终 510/510 重验。 |
| 4：恢复、级别、阶段、预算、取消和清理 | SearchScheduler 拥有 Job 与依赖，单队列共享 SearchBudget。Engine 冻结阶段列表、记录阶段结果、选择当前版本有效 winner；无预算重置。选定 CostContext 不可变。 | [阶段序列](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_stage_sequence_v1/result.json)的实际阶段结果、预算停止和调用者列表变动均有 RED→GREEN；[阶段边界](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_stage_boundaries_v1/result.json)覆盖延迟到第二阶段的真实 Memo 变换、root ID 复用、吞掉重入异常及成本准备后取消。旧控制删除见下表。技术门通过；review 后由最终 510/510 重验。 |
| 5：最终审计、独立 review、提交/push | 本表核对主计划、A0 状态合同和每个技术门；各完成切片已经独立提交，最后 review 针对整个 A0–A4 范围。 | 独立 review 的 7 项 Important 已全部修复；最终完整 CBO 510/510，0 跳过。源码/运行身份和工作区保留证据如下；本项通过。 |

## 生命周期与异常门

| 门 | 实际检查与证据 |
| --- | --- |
| 新表达式继续探索/实现/优化 | `CBO rule scheduling revisits work after late alternatives` 继续处理新增候选；原生 root rebind 测试实际插入等价表达式，闭包后重绑当前统计，再完成优化。实现测试要求父请求准备前子模板已存在，不能只生成未使用描述。 |
| 共享子组与相同请求 | 原生两个独立 Projection 共用同一 Dummy 组。共享组只有一个探索、实现、优化任务，一个请求和同一 selected child CostContext；两个真实 WAITING 事件指向同一探索任务。 |
| 插入/成功 merge | 已完成 Engine 请求的状态先为 Optimized，逻辑插入及 merge 后为 Unexplored；下一次有第二组实际 Main/探索完成事件和当前版本请求。物理模板插入不改变逻辑统计 epoch。 |
| 拒绝/回滚 | 同列数祖先与后代的环合并被拒绝，版本/Optimized 状态不变；重复搜索不增加可选工作或事件。规则生成在 staged candidate 后抛错，Memo 及来源不部分提交，Job 状态清空且会话不可复用。 |
| 策略/阶段 | 既有规则选项切换测试经过同一 MemoSearch Job 工厂；Prepare 在启用规则集、阶段或同 Memo 的 provider 语义变化时清理闭包。Engine 冻结当前查询配置，运行中更改配置/工厂语义明确失败。阶段结果和跨阶段 Memo epoch 用实际 Engine 序列验证。 |
| 环/等待/恢复 | Scheduler 的依赖环拒绝、晚插子任务唤醒、重复任务合并及 typed Job 生命周期测试仍使用实际队列；Main/GroupOptimization 的事件证明等待后恢复原任务。 |
| 预算与资源 | 零可选预算只返回完整 incumbent，没有虚构执行事件；无 incumbent 返回 BudgetWithoutPlan，与完整不可行区分。子前沿保留更慢但更省内存方案；未知/低估计不授予硬内存，finalizer 前不使用未固定的下界。 |
| 取消与发布 | 两个真实表达式任务中，第一个已准备完整统计/属性并让出，第二个触发中断。无 SelfOptimized、无已发布成本或 best，搜索失败后不可复用。统计派生单独验证 baseline 成功后 current 失败也不发布半对。 |
| 抽取完整性 | 同 provider 下混入不同阶段的 child 或外来 current/baseline 统计快照的三项 section 观察到失败后修复；抽取逐节点校验阶段、统计版本/组/坐标、固定物理模板与配方，拒绝循环、缺子、uncosted/pruned 及旧 provider 图。 |

## 旧控制与适配决定

- 已删除生产 `ScheduleTask`、`CallbackJob`、私有 Context/Evaluation 控制结构及 `StepContext/StepEvaluation`；闭包 Job 便利函数只在测试头文件中。
- 生产按组 `GetCandidates` 与独立全局 Explore 调用已移除。NativeRuleSearch 保留原生规则服务；其独立探索便利入口也调用同一 MemoSearch Job 工厂，不保留第二份饱和算法。测试组收集在测试工具中。
- 阶段结果在 Engine 驱动中完成记录；下一不同阶段由 `MemoSearch::Prepare` 使生命周期失效。末阶段的有效完成状态仍可供同阶段重复请求复用，保持不重复花费可选工作的既有合同。此项是相对参考立即 ResetGroupStates 的显式适配，代价是必须保证阶段/策略/逻辑版本失效完整；相应门已验证，已纳入最终 review 及阶段回归。
- GPOS 内存/容器/调度设施由 DuckDB RAII、容器、单线程 Job 队列、中断与预算替代。没有导入完整 CLogical/CPhysical、MD、DXL 或 GPDB 成本公式；标量、统计、配方与执行继续使用原生服务。A0 的 E1–E7 边界仍有效。

## 当前验证身份及限制

review 前基线[构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_lifecycle_audit_v1/green_cycle_fixture/build_result.json)和[完整 CBO](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_lifecycle_audit_v1/green_cycle_fixture/cbo/tests.log)：501/501，0 失败、0 跳过，117 秒；生命周期专项 3/3。当前生成构建使用 C++17，无 sanitizer；构建 `-j1`、测试单 worker、两 CPU affinity，并由既有温控驱动保护。66 个源码/构建输入及 7 个运行文件在测试前后身份一致，见[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_lifecycle_audit_v1/result.json)。

最终验证为 [R2 完整 CBO 510/510](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r2/green_native/cbo/tests.log)，0 跳过、107 秒；R1–R7 全部关闭，详见 [review 记录](gporca_alignment_a4_review.md)。R2 专项 2/2 覆盖 LOW/HIGH、两种固定子统计、自然顺序及原生 seed Sort 模板在 0/100000 预算下的实际激活/准备/Job 完成。66 个源码输入与 7 个运行文件在测试前后完全一致，原有 41 路径保留检查通过；73 个冻结参考指纹全部一致。

原有 41 路径工作保持：公共 `table_function.hpp` 的原有未提交 diff 与[合并前记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_optimization_jobs_v1/post_merge_table_function_v1/preservation.json)相同，其余 40 路径字节指纹相同。没有 reset、stash、强推或另建 worktree，完成切片仅显式暂存本任务路径。

本次不是全产品/全算子、完整默认/配置 CI、性能校准或目标平台验收；这些仍在 A5–A7。相关输入/CTE 的身份合同已建立，但没有原生能力的相关派生明确拒绝，不以代表统计伪造支持。原有 bounded partition metadata RED、Catalog/事务及其他产品任务保留原边界，未纳入首批路径的通过结论。`debug_enable_cbo=false` 保持。

## 后续框架复核与待办归属

2026-12-09 对当前框架的后续静态复核已并入[主清单 A5.1–A5.5](gporca_alignment.md#a5后续框架对齐与算子迁移进行中)：全部已支持算子的固定子统计定价、规则 Promise/局部限额/有效结果发布、子优化顺序、相关/CTE/重扫物化实际流程，以及阶段搜索策略。前两项优先，第三、四项是扩展相关能力的前置，第五项随规则规模增长接入。

这些条目尚未实现或取得运行时失败/修复证据。A4 的 510/510 保留其原源码纪元和首批路径范围，不作为这些后续能力已完成的证明；已关闭的 R1–R7 仍按原发现和修复证据管理，后续待办统一在主清单跟踪。

## 独立 review

一次 fresh whole-branch review 已完成，覆盖上述完整范围，发现 7 项 Important、无 Critical。发现及未纳入判断的边界见 [review 记录](gporca_alignment_a4_review.md)。七项发现均已通过失败回归、修复和完整 CBO 重验，修复结论及提交证据已补齐。最终范围核对见 [关闭记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_completion_v1/result.json)，实施中的全部适配决定及其代价见 [决定记录](gporca_alignment_decisions.md)。
