# A0 至 A7 的阶段要求及验收记录

[主清单与当前顺序](../../gporca_alignment.md#当前剩余事项的统一执行顺序) · [对齐资料索引](../README.md)

## A0：参考与对应表

- [x] 固定参考身份及 73 个实际读取文件的原始字节 SHA-256；见 [参考指纹](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a0_reference_v1.json)。不是上游版本证明；后续参考更新按差异重新登记。
- [x] 登记选定子 cost context、统计基线和子计划枚举的本地来源及保留范围；见 [A0 §1、§2](../a0_a4/a0.md)。
- [x] 扩展迁移映射，增加类/方法职责、状态转换、调用顺序、所有权、适配例外和验证位置；见 [A0 §2–4](../a0_a4/a0.md)。尚非实现等价证明。
- [x] 更新 `interface_contracts.md` 的目标合同，标明旧 API 的迁移地位；旧生产接口的实际迁移与删除见 A4 审计。
- [x] 分类当前未提交代码和材料；见 [A0 §5](../a0_a4/a0.md)与工作区指纹。bounded statistics 保留至 A3，Catalog/事务改动独立，混合文件须按差异切片提交。

## A1–A3：建立一致的核心数据合同

- [x] 确定原生快照、匹配视图、输出槽和列绑定边界；补齐 Memo/snapshot 稳定拥有关系和 Job 生命周期合同，复用现有只读访问，见 A1 实施记录。可恢复 Binding、统一物理 Memo 和逻辑来源已完成对应 A2 切片；完整生命周期及 Job 接入已由 A4 验收。
- [x] 逻辑/物理描述进入统一 Memo；保留原生配方，完成组成员、合并/回滚、逻辑 epoch 失效和逻辑来源切片。完整生命周期已由实际 Job 驱动。
- [x] 接入 OptimizationContext/CostContext、固定子成本选择、阶段/版本身份及 Group 请求注册；required relational properties、相关/CTE 输入身份已纳入请求键。
- [x] 冻结完整原生统计，接入固定子快照的原生派生服务；对应合同测试与完整 CBO 回归见 A3.4a/b 实施记录。
- [x] 实际 CostContext 成对拥有 current/baseline 输出统计，接入首批原生定价与固定物理程序细化；缺少必要子 baseline 时拒绝，不回退代表统计。见 A3.4c。
- [x] 显式分解原生子统计需求，验证 raw/canonical 列坐标、完整统计对的执行/抽取门及低估计不授予硬内存准入；见 A3.4d。
- [x] 保持估计统计、baseline 和语义上界独立；低估计不授予聚合硬内存额度，固定配方前无可信下界不剪枝。A3.4d 的 tiny retention 硬额度拒绝及现有 unknown-memory/lower-bound 回归在当前完整 CBO 通过，见 A4 审计。
- [x] 首批路径的请求/派生/定价、取消与原子发布回归见 A3.4c/d；Group/Expression 状态与物理变换 Job 已在 A4 接入并验收。

## A4：第一条端到端路径

- [x] 以 Scan/Filter/Project/Join 与排序属性需求为首批范围，贯通逻辑变换、物理实现入 Memo、子请求、属性补齐、成本比较和固定计划执行。
- [x] 按参考 Job 的职责实现探索、实现、group 优化和 expression 优化状态转换；记录任务创建、等待、恢复、完成以及阶段结束轨迹。单线程执行不省略这些状态语义。
- [x] 验证新增表达式触发后续探索/优化、相同请求合并等待、环处理、搜索阶段、预算耗尽及取消。已经选中的子 cost context 不因其他候选更新而变化。
- [x] 从 root winner 沿选中的 child contexts 抽取，交给 `native_physical_plan_builder.*`；实际算法、方向和 enforcer 必须与定价记录一致。
- [x] 扩充 `test/optimizer/cbo_scheduler.cpp`、`cbo_search_engine.cpp` 和原生执行测试；通过仅关闭首批路径，不宣称全框架或全算子完成。

独立 review 及重要发现修复已按 [A4 实施计划](../a0_a4/a4_plan.md)完成；最终 510/510 及逐项审计关闭本阶段。

## A5：后续框架对齐与算子迁移（进行中）

用户已授权完成 A5、A6，按 [A5/A6 实施计划](../../plans/a5_a6.md)逐切片推进。Task 1–5（A5.1–A5.3）已验收，A5.3 验收纪元完整 `[cbo]` 为 547/547、0 跳过，见 [A5.1 审计](../a5/a5_1c_audit.md)、[A5.2 审计](../a5/a5_2_audit.md)和 [A5.3 审计](../a5/a5_3_audit.md)。Task 6 / A5.4 已验收，当前按本节统一顺序推进 Task 8 根因修复及全族迁移，Projection/Filter/INNER Join 外部统计切片见[能力边界](../a5/cte_and_correlation/outer_statistics.md)、[Filter 说明](../a5/cte_and_correlation/filter_statistics.md)、[Join 说明](../a5/cte_and_correlation/join_statistics.md)、[固定 CTE 执行](../a5/cte_and_correlation/cte_execution.md)及[CTE 统计](../a5/cte_and_correlation/cte_statistics.md)及[CTE 提取](../a5/cte_and_correlation/cte_extraction.md)及[CTE 内部搜索](../a5/cte_and_correlation/cte_search.md)及[CTE 物理上下文](../a5/cte_and_correlation/cte_properties.md)及[CTE 重优化](../a5/cte_and_correlation/cte_reoptimization.md)；A5.5 已按[逐项审计](../a5/stages/audit.md)完成；全产品族迁移和 A6 仍未完成。

复核来源：2026-12-09 以 `72a991d1305` 的 CBO 实现为基线，核对当时 73 个冻结 GPORCA 参考文件指纹。这是当时的静态审查记录；A5.1–A5.3 的后续实现与运行证据以各自审计为准。本节继续跟踪未闭合事项，不重复开启已关闭的 R1–R7。

| 顺序/优先级 | 编号 | 待办 | 前置与作用范围 |
| --- | --- | --- | --- |
| 已完成 | A5.1 | 当前已接纳实现的固定子统计、计划统计与定价合同 | Task 1–3 及逐项审计已关闭，A5.1 验收纪元 CBO 527/527；不代替 S5 全产品域或 A6 |
| 已完成 | A5.2 | 规则 Promise、局部限额与正常截断结果发布 | Task 4 审计及其验收纪元完整 CBO 543/543；共享预算、原子候选和实际 Job 消费者已验证 |
| 已完成 | A5.3 | 显式子优化顺序及前序固定选择消费 | Task 5 审计及其验收纪元完整 CBO 547/547；原生 Hash Join 顺序、固定槽位、统计对、共享及取消已验证 |
| 已完成 | A5.4 | 相关统计、CTE producer/consumer、重扫/物化的实际流程 | A5.1、A5.3；能力未接通前继续明确拒绝，不伪造支持 |
| 已完成 | A5.5 | 搜索阶段的规则集合、局部额度、成本目标与时间停止 | Task 7 逐项审计通过，其验收纪元 CBO 612/612；不代替 A5.4 或 A6 |
| 待办 | A5.6 | [表达式与子计划共享](../../plans/a5_6_expression_sharing.md) | Task 8，按 E1–E8 验收，复用 A5.1–A5.5 及原生算子合同 |

### A5.1：固定子统计与实际定价（已验收）

Task 1–3 已按[逐项审计](../a5/a5_1c_audit.md)关闭：当前 26 个原生工厂、ORDER enforcer 和 3 个固定语句包装的统计/定价合同已核对。A5.1 验收纪元的稳定 `[cbo]` 为 **527/527、0 跳过**，包含匹配的 C++ 和 CBO SQL 用例；不替代 S5 完整产品域迁移或 A6 默认/配置、完整 SQL、资源和性能验收。

- [x] 固定子选择后派生完整 current/baseline，再准备原生函数、排序/物化/状态描述并定价；成本和配方消费该选择，不读代表组的冻结行数。
- [x] 行数、分组、宽度及内存估计进入父算子；原生点估计、成本下限、计划整数 hint 和语义上界保持分离，低估计不新授予硬内存准入。
- [x] 检查子选择前的拒绝与定价后的下界剪枝；修复统计相关聚合资格和排序 wrapper 顺序，保留原生结构/能力及完整统计对相同条件下的有效剪枝。受控空间与完整门证明对应范围。
- [x] 固定图执行、完整统计对原子发布、异常/取消及恢复检查通过；删除旧 `FinalizeSelectedRows`、过早资格准备及 Hash/Perfect 的重复排序绑定。

| 已完成任务 | 交付与证据 |
| --- | --- |
| Task 1：一元算子 | LIMIT/TopN/UNNEST 固定输入精度，见[记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_unary_cost_v1/result.json) |
| Task 2：聚合与 SetOp | 四种聚合、六种集合操作的完整统计、原生准备、受控组合、未知统计及实际 spill/取消；见[审计](../a5/a5_1b_audit.md) |
| Task 3：全当前实现审计 | Window、TopKey、Sample、UNNEST 来源、聚合资格/排序准备、其余通用实现和语句包装；见[审计](../a5/a5_1c_audit.md)及[最终证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_task3_closure_v1/result.json) |

最终完整门首轮发现有序 list 的分区配方构造失败；公共准备顺序修复后重新冻结验证为 527/527。失败日志、原生回调及有序 wrapper RED→GREEN、每批验证范围和旧路径退出均保留在上述证据中。下一项为 A5.2。

### A5.2：规则 Promise、局部限额与有效进展（已验收）

Task 4 已按[逐项审计](../a5/a5_2_audit.md)关闭；[最终证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_2_task4_closure_v1/result.json)绑定当前源码与运行身份，完整 CBO 为 **543/543、0 跳过**。参考 `CGroupExpression::Transform` 的绑定前 Promise/绑定限额和 `CJobTransformation` 的正常结果发布，保留原生服务与单一查询预算。

- [x] 表达式 Promise 在绑定枚举前执行，具体合法性和生成仍由原生规则承担；冻结规则/策略绑定与工作额度生效。
- [x] 区分正常局部停止、全局耗尽、异常和取消；保留完整候选、允许后续规则/实现/定价推进，不记忆未完成绑定，不发布半个计划。
- [x] 完成递增 Join、多备选绑定、独立小空间穷举与固定物理根执行；发布仍消费同一查询总预算，局部停止也验证 Memo 不变性。
- [x] 核对实际探索/实现 Job、冻结配置与共享预算消费者，删除无用分类和旧接口/根缓冲。必要物理工厂继续作为原生适配；阶段实际规则/工厂集合选择仍由 A5.5 完成。

### A5.3：子优化顺序与前序选择（已验收）

[ExpressionOptimizationJob](../../../../src/optimizer/cbo/engine/search_engine.cpp)与 seed 已接入显式子优化排列，子请求接收按物理槽位保存的已选前序属性和统计对；框架切片 [90 项定向及相邻检查](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_3_child_order_v1/result.json)通过。原生 Hash Join 现声明右孩子优先，真实 Seed/Job 请求和固定执行的[后续 94 项检查](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_3_native_order_v1/result.json)通过，手动请求消费者已迁移到完整物理槽向量。反向 current/baseline 精确快照依赖、共享请求等待/恢复及 Seed/可选 Job 取消已补齐，最终完整 `[cbo]` **547/547、0 跳过**，见 [A5.3 审计](../a5/a5_3_audit.md)。普通 Join 不因此宣称已有相关统计服务。参考 `CPhysical::Eceo`、`UlFirstOptimizedChildIndex` 和 `ComputeChildReqdProps`，分别建模优化顺序与最终物理孩子位置。

- [x] 为候选建立显式、可验证的子优化顺序，seed 与可选 Job 共用同一合同；支持前序派生属性和 current/baseline 统计影响后续请求。
- [x] 优化次序改变不改变 CostContext.children/抽取的物理位置；固定前缀变化时重算后缀请求与统计，不改写已冻结子选择。
- [x] 覆盖左右两种顺序、前序选择改变后续请求、共享子请求等待/恢复，以及取消/预算边界；在相关/依赖型 Join、CTE 接纳前验证此合同。

### A5.4：相关输入、CTE 与重扫/物化

Task 6 / A5.4 已按[逐项合同审计](../a5/cte_and_correlation/audit.md)关闭。[原生源能力对照与修复](../a5/cte_and_correlation/cte_source_requirements.md)补齐零预算 producer 备选；最终定向 3、完整 CBO 622/622，0 跳过。以下切片段落保留当时范围，当前状态以本行及逐项审计为准；Task 8–10 与完整 A5/A6 仍开放。

outer/CTE 统计身份已进入请求键，Projection/Filter/INNER Join 外部统计、CTE 固定构造执行、选定人口统计、最终提取及内部原生搜索已有切片证据。
[选定物理上下文](../a5/cte_and_correlation/cte_properties.md)现区分相同人口下的不同 producer 方案，并将经过验证的排序/源属性映射到 consumer。
[顺序回推与重优化 Job](../a5/cte_and_correlation/cte_reoptimization.md)已验证 producer 重新优化、query 新上下文和实际依赖等待/恢复；
[选定构造参数](../a5/cte_and_correlation/cte_parameters.md)已贯穿配方/提取/原生构造，校验配置/schema/策略与已知源声明，并验证三种模式的重复固定执行；
[基础生命周期](../a5/cte_and_correlation/cte_lifecycle.md)已验证实际中断/异常、单线程提前关闭与同图恢复。
[条件物化与准入](../a5/cte_and_correlation/cte_admission.md)已区分必需峰值与条件估计，修复流式路径的硬额度误拒绝，保留运行时准入与严格已知请求拒绝；
[运行时资源与模式切换](../a5/cte_and_correlation/cte_runtime_memory.md)已验证真实 OOM 后同图恢复及随预算重选模式，修复切回流式时旧物化集合残留。[非递归 CTE 客户端入口](../a5/cte_and_correlation/cte_client.md)已接通，验证共享/嵌套求值次数、参数及目录重绑定，非法作用域/布局与递归继续拒绝；该入口切片完整 CBO 589/589 通过。[独立 consumer 属性](../a5/cte_and_correlation/cte_independent_properties.md)已验证兼容排序直接继承、不兼容排序独立 Sort、native batch 声明及 rescan/replay/mark_restore 明确拒绝；修复 CTE scan 派生覆盖 Sort 交付属性的问题，定向 2 项及相邻 148 项通过。[未知源基数](../a5/cte_and_correlation/cte_unknown_statistics.md)已验证三模式 × 两预算 × 两线程的统计未知标记、严格已知内存拒绝及 48 次实际执行/最终释放，CTE 联动 37 项通过。其余完整属性组合、重扫物化 owner、其他未知列域及相关形态，以及阻塞/并发关闭等其余生命周期范围仍未完成；原生自适应模式的精确定价与性能校准继续归 A6。
[固定图空人口](../a5/cte_and_correlation/cte_empty_population.md)已补空→2051 行→再空的重复执行：24 图共 144 次固定根和 24 次正常客户端查询，验证三模式、已知/未知统计、两预算/线程、完整结果与最终 owner 释放；定向 1 项及既有 CTE 联动 37 项通过、0 跳过，无生产修改。该边界不关闭 Task 6，也不重新开启已验收的 A5.5。 合并通用 profiler 布局更新后，86 个目标重新构建并完成[613/613 集成验证](../a5/cte_and_correlation/cte_empty_integration.md)，0 跳过。
[Aggregate 外部统计](../a5/cte_and_correlation/outer_aggregate_statistics.md)已接入原生分组、grouping sets 与无分组 first 的选定孩子派生，验证深度 1/2、NULL/空输入及独立 current/baseline；两项测试含 40 个组合，定向和相邻统计/定价门共 163 项通过、0 跳过（计数重叠）。这是统计服务与 CostContext 合同，不新增相关 SQL 准入或物理执行证明；非 INNER 外部 Join、原生重扫/物化与其余 Task 6 边界仍开放。
[SEMI/ANTI 外部统计](../a5/cte_and_correlation/outer_semi_statistics.md)已覆盖左右保留侧，直接复用完整原生 Join 域覆盖及空匹配侧语义；16 个控制组合验证实际双孩子 CostContext 的 current/baseline，定向与相邻共 206 项通过、0 跳过（计数重叠）。不套用 INNER 后置 Filter，不新增 SQL 准入或物理执行证明。LEFT/RIGHT/OUTER/MARK/SINGLE 外部条件及其余 Task 6 边界仍开放。
[Outer/MARK/SINGLE 外部统计](../a5/cte_and_correlation/outer_preserved_statistics.md)已接入其完整原生 Join 服务，40 组合验证深度、双侧空输入、NULL 扩展、输出类型及 CostContext 统计对；定向 4 项、相邻 207 项通过、0 跳过（计数重叠）。普通比较 Join 的十种类型现有统计服务，额外表达式/duplicate-elimination 特殊形态继续拒绝；原生保守估计不冒充精细参数选择率或新增 SQL 准入。Task 6 其余形态与生命周期边界继续审计。

[CTE 外部线程中断](../a5/cte_and_correlation/cte_external_interrupt.md)已补三模式 × 线程 1/2 的等待中 producer 取消及同图恢复，共 12 次取消、12 次完整恢复；核对原生错误、实际活跃源、完整结果和最终 buffer 基线。新增一项及既有 CTE 联动 38 项通过、0 跳过，无生产修改或功能 RED；不宣称所有 I/O/阻塞事件或并发 Fetch/Close 已覆盖。

[默认相关 SQL 客户端](../a5/cte_and_correlation/correlated_client.md)现已通过完整 Planner、实际 CBO 搜索与正常预备图执行：LATERAL、EXISTS/NOT EXISTS、标量 SUM/COUNT × 两预算，共 30 次完整执行。修复纯键 MARK 元数据误拒绝及 COUNT 单行右侧准备缺口，不放宽 raw depth/额外状态能力门；定向 3 项、相邻 29 项及完整当前 CBO **621/621、0 跳过**通过，计数重叠。Task 6 尚待逐项关闭审计，Task 8–10 与 A5/A6 整体继续开放。

参考 `CStatsContext` 的统计对传播，以及 `FScheduleCTEOptimization` 与 `PrppCTEProducer` 的要求映射、重优化及等待流程。

- [x] 接入实际相关输入的 current/baseline 原生派生服务，验证深度、绑定、参数和发生身份，不以 canonical group 统计代替必要输入。
- [x] 建立 CTE producer/consumer 请求、统计、要求回推、重优化及等待/恢复流程，验证共享 producer 与不同 consumer 要求的正确性。
- [x] 按 DuckDB 原生执行能力接通重扫/物化的属性请求、构造、成本与内存所有权；可以复用算子内部已有物化，不强制复制 ORCA 物理节点布局。
- [x] 覆盖重用、取消、关闭和资源拒绝；未具备原生执行能力的分布式或 mark/restore 等请求继续明确拒绝。

### A5.5：阶段持有实际搜索策略（已验收）

Task 7 已按[逐项审计](../a5/stages/audit.md)关闭：阶段冻结实际规则、共享工作额度、成本目标和原生经过时间，产品入口先取得完整方案再开放探索；各阶段结果、当前版本 winner、正常停止与失败生命周期均已核对。
最新完整 CBO **612/612、0 跳过**，159 源码/测试、7 运行、21 参考身份匹配。具体演进见[规则](../a5/stages/stage_rules.md)、[额度](../a5/stages/stage_budget.md)、[产品入口](../a5/stages/product_stages.md)、[成本目标](../a5/stages/cost_threshold.md)及[时间限制](../a5/stages/stage_time.md)。

- [x] 阶段持有冻结的规则集合、局部工作额度与结束条件，探索/实现 Job 实际消费策略；实现能力不能因阶段配置缺失而被静默遗漏。
- [x] 支持先取得廉价完整方案、再开放昂贵变换，保留各阶段结果和有效 incumbent；阶段切换不重置查询总预算，不复用失效 context/统计/配方。
- [x] 用真实不同策略验证阶段改变搜索内容及停止时机，覆盖策略快照、切换、预算、取消和旧阶段 winner 失效；不用只更换编号或运行中修改回调代替。

### A5.6：重复与等价表达式、公共子计划共享（待办）

- [ ] 按[实施方案](../../plans/a5_6_expression_sharing.md)逐项验收 E1–E8。区分 Memo 匹配、运行时计算共享与物化收益，单独验证原方案、共享方案和正常选中方案。A5 负责局部交付，A6 复核全局影响。

### 按族迁移与同步清理

- [ ] 先迁通用 Join、Aggregate、Order/TopN，再按已有覆盖清单迁 SetOp、Window、Sample、TopKey；每族消费其所需 A5.1–A5.5 合同，保留绑定、求值、恢复与资源拒绝测试，已有迁移资产继续复用。
- [ ] 各族替代实现验证后，同步删除过渡适配、失效接口及构建引用；A4 的旧核心控制路径保持已删除状态，不把清理统一拖到 A7。

本轮不新增机械对齐任务：RAII/原生容器、单线程调度、CostContext 的具体容器位置及原生 provider 工厂布局可以保留。必要对齐依据是职责、数据依赖、控制流程和有界进展，而非同名类或存储位置。

## A6：完整验收与成本校准（待办）

- [x] [受控搜索联合验收](../a6/search/late_binding_barrier_resume.md#受控搜索联合验收2026-12-23)。使用受控成本的小候选空间对照参考流程和穷举结果，统一验证 A5.1–A5.6 的候选覆盖、顺序/统计传播、阶段策略、属性满足及剪枝安全；不要求不同成本模型下任意查询的物理计划完全相同。
- [ ] 复验完整 CBO、默认路径、配置及既定产品门；成本校准使用原生固定候选的实际执行数据，不能以框架结构对齐代替性能验收。

## A7：来源、平台与依赖收尾（待办）

- [ ] 每批实际迁入同步登记来源、修改和适用版权声明，验证 DuckDB C++17 构建与依赖闭包；完成目标平台检查后再关闭对应产品门。
- [ ] 核对各迁移切片的旧代码/接口退出项与产品状态；相关检查随切片推进，最终关闭依赖 A5、A6，不自动触发默认切换。
