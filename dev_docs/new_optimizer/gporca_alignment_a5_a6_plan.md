# A5/A6 Implementation Plan


> 当前执行顺序见[主清单第 3 节](gporca_alignment.md#当前剩余事项的统一执行顺序)。[Recipes R0–R6](../cbo_remove_recipes/r6_acceptance.md) 已验收。[A5.6 表达式与子计划共享](gporca_alignment_a5_6_expression_sharing.md) 全部归入 Task 8，使用现有原生物理树。本计划的 A5/A6/A7 及 Task 1–10 编号和验收范围保留。原 Q16 预算、DISTINCT/AVG 门仍在本计划下跟踪。

> **For agentic workers:** Use `superpowers:executing-plans` in the current checkout. Each implementation slice follows RED → GREEN, scoped regression, isolated commit and push. Keep the full A5/A6 objective active until every gate below is proved.

**Goal:** 在已验收的 A5.1–A5.5 合同上完成 A5.6、其余根因修复及全部算子族迁移，在新核心上完成 A6 的语义、资源、取消、默认路径/配置、候选覆盖和成本校准验收。

**Architecture:** 延用实际 Engine/Group/Expression Job、固定 CostContext 与 DuckDB 原生服务。优先扩展现有 `FinalizePlanCost`、规则注册/匹配/预算、子请求和阶段驱动；相关/CTE/物化在同一 Memo 与依赖队列中接入。原生执行器负责最终计算，候选选择与资源合法性归 CBO。

**Tech Stack:** C++17、DuckDB 原生统计/选中物理参数/固定构造、现有 Catch bundle、sqllogictest 与测量工具。

**Spec:** [主清单 A5/A6](gporca_alignment.md)、[A0 合同](gporca_alignment_a0.md)、[S5 覆盖](acceptance/s5_coverage_integration.md)、[覆盖矩阵](acceptance/s5_coverage_matrix.md)、[S6 正确性](acceptance/s6_correctness.md)、[S6 性能](acceptance/s6_performance.md)、[测量协议](baseline/protocol.md)。上述产品门不因局部切片通过而缩减。

## Global Constraints

- 使用当前 `cbo_20261204` checkout；保留已有未提交工作，不 reset/stash/force push，不另建 worktree。
- GPORCA 经长期生产考验的职责、状态机、所有权及主要流程是默认对齐基准。优先适配已验证机制；必要偏离逐项记录原生差异、合同和证据。短期缓存、检查点或局部修补不关闭尚未解决的根因。
- 沿用仓库风格、原生语义/统计/执行及硬资源证明。固定估计与语义上界分离，不引入完整 ORCA/GPOS、MD 或 DXL。
- 单个重型过程，构建 `-j1`、两 CPU affinity；测试单 worker/max-threads 2，读取温度并使用既有热保护驱动；无 sanitizer。
- 复用现有 guarded_build/guarded_tests 与测试/测量设施；原始构建、测试日志在本计划忽略目录保存，提交小型身份/结果证据。
- 不机械重跑完整领域测试。每次先定向/相邻；广泛修改或定向不能排除的具体风险，在运行前记录全领域范围和去重理由。A6 的完整门在对应源码稳定后统一执行。
- 完成切片及时英文 commit/push；只 stage 本切片路径。所有旧分支/接口退出随替代切片完成。
- 默认切换不在本目标；A7 的独立许可/目标平台关闭不据此自动完成。A6 所引用的既定产品门仍须逐项核对，未决失败不能隐去。

## Task 1 — A5.1a：LIMIT、TopN、UNNEST 固定计划统计定价

**Files:** `src/optimizer/cbo/physical_candidate.cpp`、`test/optimizer/cbo_physical_candidates.cpp`，必要时复用同族统计原语；本计划及主实施记录。

**Interfaces:** 消费 `CostContext.statistics/baseline_statistics/children` 与 `CostRelation::FromSingleHostStatistics`；扩展现有 `FinalizePlanCost(SearchCandidate &, NativePhysicalImplementation, double, NativeCandidateWork &)` 的实际调用，保持原生配方 `GetCardinalityForPlan` 与成本精度的区别。提供这三个算子的固定输入/输出成本及当前配方。

- [x] 写原生六组合测试：5 行、50% BERNOULLI，三种父算子，预算 0/100000；输入成本精确 2.5，LIMIT/TopN 输出 2.5、配方基数 2，UNNEST 的成本输出与独立原生统计服务的完整快照一致、配方沿用原生计划基数。表列没有 list total 证据时不假定估计等于实际两倍；LIMIT/TopN 的数值期望独立给定。
- [x] 构建并运行 `[cbo_a5_plan_cost]`，观察旧冻结输入 2 与期望 2.5 的行为失败；夹具或能力错误不算 RED。
- [x] 复用计划定价服务接入三种算子，保持列坐标、原生算法/物化描述及选定完整统计对，不增加并行定价核心。
- [x] 运行新回归与相邻 SAMPLE/TopN/UNNEST/计划抽取测试，核对源码/运行身份及原有工作保留，格式检查后提交并 push。

已验证切片：[A5.1a 结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_unary_cost_v1/result.json)，六组合 RED→GREEN，定向及相邻共 31 项通过、0 跳过。整项 A5.1 与 A5/A6 仍未完成。

## Task 2 — A5.1b：Aggregate 与去重/集合操作

状态：完成。[逐项核对](gporca_alignment_a5_1b_audit.md)、[最终 520/520 集成证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_task2_closure_v1/result.json)。下列切片段落保留当时的验收范围，最终状态以本行和逐项核对为准。

**Files:** `physical_candidate.cpp`、现有 aggregate/layout 和 relation_statistics 服务、同族测试。

**Interfaces:** 消费 Task 1 同一完整快照与固定 child 选择；扩展现有原生 hash/perfect/partitioned 聚合及 SetOp 内存描述调用。提供按所选输入重算的 groups/宽度/布局/成本，硬资源仍使用独立语义证明。

聚合定价首切片已验证，见 [结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_aggregate_cost_v1/result.json)。先观察 grouped/ungrouped/DISTINCT 的 2 与 2.5 精度失败，再将公共原生聚合准备服务用于固定选择后的实际定价；另对相同行数、不同 NULL/范围统计观察旧配方缓存的失败并修复。新增十二组合固定执行及四组列元数据检查，当次相邻定向合计 48 项通过、0 跳过。

集合操作后续切片见 [结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_setop_cost_v1/result.json)。六种 SetOp 的固定统计/分组/原生 bag Window 物化和比较成本改由公共计划定价服务准备；移除 UNION ALL 的旧成本行数通路，保留无效成本行数拒绝及原生下限/饱和。十二组合固定执行两次，本纪元定向及相邻 49 项通过、0 跳过。仍需受控不同子估计的小空间对照、统计相关候选资格/提前拒绝和其余资源边界；本 Task 保持未完成。

聚合代表统计提前拒绝已修复，见 [结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_aggregate_eligibility_v1/result.json)：四组合观察到 20 项候选/胜者失败，再通过保留待选定输入的描述、按实现种类执行最终原生校验修复。hash/perfect × 三个完整子统计的定价对照及固定执行通过，当次相邻共 44 项通过、0 跳过。暂存描述缺少的聚合程序不得直接发布为可执行 CostContext；现有延后内存标志仅帮助 seed 保留替代机会，选定输入准备前清除暂存资源字段，最终再确定真实准入/拒绝。继续 SetOp 受控替代空间及未知统计、资源、spill/取消边界，不关闭整个 Task。

受控空间验收见 [结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_selected_space_v1/result.json)：六种 SetOp × 两种预算 × 开关剪枝共 24 组合，每组完整枚举两侧三种统计的九个组合，共 216 次原生定价对照，并各固定执行两次；共享夹具的聚合四组合也通过。纯列投影消去后验证的是直接原生 SetOp 子组，不要求零预算遍历任意 SQL 层的可选替代。既有成本/资格缺陷已由前述切片实际 RED→GREEN 证明，本次只补验收与共享测试夹具，不新增生产机制。受控空间条目关闭，未知统计及资源/spill/取消仍未完成。

聚合边界验收见 [结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_resource_contracts_v1/result.json)：四组合未知统计保留 `count(k)` 的 NULL 语义并在严格内存模式拒绝；四组合在第二个选定 SUM/AVG 元数据回调中制造原生异常/取消，父成本/seed/winner 均未发布，失败引擎拒绝重用，同一连接的新 CBO 查询恢复。另在持久源、64MB、单线程条件下执行固定的 500 万组 hash 图两次；Memo/Binder 已销毁，每次查询的实际 spill 计数均大于零，四个结果值正确。现有 256MB/64MB SQL 压力用例也通过，但它本身不证明 spill，二者证据分别记录。生产核心未改；继续 SetOp 未知统计和稳定核心的候选工厂集成验收后再关闭 Task。

收尾集成检查范围（启动前登记）：在稳定生产核心上运行一次完整 `[cbo]`，单 worker、最多两线程、零重试及既有温度保护。本批将四种聚合和六种 SetOp 接入选定统计定价，且延后资格描述会经过规则、客户端及配方消费者；局部标签不能排除这些组合入口的旧假设。A4 的完整 510 项结果早于本批生产改动，只能证明旧纪元；因此需要此次稳定检查，不因新增测试机械重复全量。该范围不代替 A6 的默认路径、配置、完整 SQL 产品门或性能校准；Task 3 后续工作仍有效。

- [x] 用受控不同子估计、相同物理属性/资源与小空间穷举，先复现父层冻结 groups/rows/Window 物化成本的问题。
- [x] 在固定子组合后准备原生函数/布局及完整输入输出；覆盖 grouped/ungrouped/perfect/partitioned、DISTINCT/ALL bag 路径及未知统计。
- [x] 覆盖边界/NULL/字符串和嵌套类型、硬资源拒绝、spill/取消及固定执行；删除被替代的冻结成本路径，定向及必要相邻回归后提交/push。

## Task 3 — A5.1c：其余算子一致性与提前拒绝审计

状态：完成。[逐项审计](gporca_alignment_a5_1c_audit.md)、[最终证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_task3_closure_v1/result.json)。当前完整 `[cbo]` **527/527、0 跳过**；下方切片记录保留当时范围，最终状态以本行和审计为准。

**Interfaces:** 消费前两项的计划统计定价，提供所有已接纳实现的“来源/固定输入/配方/定价/下界”覆盖表。

稳定集成范围（2026-12-09 启动前登记）：通用十形态 × 两预算验收及语句入口/统计对 26 项定向检查通过后，在冻结源码/运行文件上运行一次完整 `[cbo]`。Task 3 已修改 Window、TopKey、Sample 的定价/配方和元数据路径、共享原生 LIST 扫描统计及分区聚合提前资格；这些变化跨候选工厂、客户端和规则消费者，原 Task 2 的完整 520 项结果早于本批源码，局部标签也不能独立排除所有入口组合风险。因此需要这次稳定检查，而非每个切片机械全跑。单 worker、max-threads 2、零重试及既有热保护；不替代 A6 默认/配置、完整 SQL 产品门或性能校准。

首次稳定门为 525 通过、1 份分区聚合 SQL 失败、0 跳过，实际范围包含匹配的 C++ 与 CBO SQL 用例。根因是聚合定价在排序 wrapper 绑定前判断能力，而物理构造在绑定后判断；已统一公共准备顺序并删除 Hash/Perfect 的较晚重复绑定。新增排序准备/通用验收和受影响 SQL、相邻检查共 38 项通过后，再冻结当前源码重跑完整 `[cbo]`。此次重跑由真实集成失败与四种聚合公共准备路径的源码修复触发，不是重复已有绿色结果。



- [x] 检查 Window、Sample、TopKey、UNNEST 的列表来源/倍数、全部通用原生实现和特殊入口，不把已有 finalize 当作完整精度/版本一致的证明。
- [x] 对缺少固定子选择/可信下界的路径先写失败回归，移除不安全的提前拒绝；保留已证明的硬资源和相同完整统计下的有效剪枝。
- [x] 验证真实固定图执行、取消/异常不发布半对，完成全部已接纳实现的 A5.1 覆盖后提交/push。

Window 切片已验证：[审计](gporca_alignment_a5_1c_audit.md)、[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_window_cost_v1/result.json)。八组合保留 2.5 成本与原生计划基数 2，原生函数回调消费固定快照，缺少父/子任一统计对时拒绝；固定图执行两次。新增及相邻共 54 项通过、0 跳过。Task 3 的 TopKey、列表统计来源、其余实现/特殊入口与提前拒绝审计继续推进，不关闭整项。

TopKey 切片已验证：[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_topkey_cost_v1/result.json)。单/双来源 × 零/正常预算四组合保留原生基数、完整统计对和 key 状态容量，固定图各执行两次；新增及相邻 67 项通过、0 跳过。旧 `FinalizeSelectedRows` 已删除。剩余 Sample 配方基数、UNNEST 列表来源及其余实现/入口、提前拒绝和失败发布审计继续有效。

Sample 配方切片已验证：[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_sample_hint_v1/result.json)。十二组合完成输出快照计划基数、原生采样输入/采样率及固定图两次执行验证；新增及相邻 17 项通过、0 跳过。原生采样程序保留独立输入基数合同。继续 UNNEST 列表来源与全族审计，不关闭 Task 3。

UNNEST 扫描来源切片已验证：[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_unnest_source_v1/result.json)。原生 LIST_STATS 接入现有关系统计，保留原生保守估计/复制策略和未知总长度降级，不增加倍数公式。十六组合固定图各执行两次，新增、相邻及三份原生 SQL 共 51 项通过、0 跳过。继续其余实现/入口与提前资格、失败发布审计，不关闭 Task 3。

分区聚合提前资格切片已验证：[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_partitioned_metadata_v1/result.json)。实际 COUNT 统计改写证明原 clustered 回调门过早；移除早期重复准备，保留选定统计后的原生最终校验。八组合固定图各执行两次，未知统计仍拒绝无内核方案；新增及相邻 47 项通过、0 跳过。Task 3 的通用实现/入口与拒绝、失败发布收尾仍有效。

## Task 4 — A5.2：有界变换与有效进展

状态：完成。见 [逐项审计](gporca_alignment_a5_2_audit.md)与 [最终 543/543 证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_2_task4_closure_v1/result.json)。以下集成范围与重冻结理由保留启动前登记，旧切片的日志与身份见各自结果文件。

**Files:** rule_registry、native_rule_adapter、memo_search、native_join_rules 与现有规则测试。

**Interfaces:** 扩展现有规则定义/执行结果，表达 expression Promise、规则局部 binding/work 停止原因与已完成候选；仍消费原子 NativeCandidatePlan 和同一 SearchBudget。局部停止服务供 Task 7 的阶段策略复用。

收尾集成范围（启动前登记）：冻结本批源码、运行文件及 GPORCA 参考身份，运行一次完整 `[cbo]`（匹配的 C++ 与 CBO SQL）。Task 4 跨 `ApplyRule`、共享预算、Job 停止状态、原生 Join 生成与全部注册族分类；119 项定向/相邻标签不能独立排除 TopKey、压缩、分区、Sample 等组合入口的旧假设。Task 3 的 527 门早于这些生产改动，因此需要这次稳定完整门，而非每个切片机械全跑。沿既有单 worker、max-threads 2、零重试与温控驱动；不替代 A6 默认/配置、完整 SQL 产品域、资源或性能门。

最终重冻结理由（启动前登记）：上一稳定门 542 项通过后，负例实际复现“回调非法修改 Memo 后触发局部停止，仍发布候选”的三处行为失败。`native_rule_adapter.cpp` 已让正常返回和局部停止共用不变性检查；这是新的 matcher 生产源码修改，原 542 门不覆盖该修复。因此先运行修复后定向及相邻检查，再在同一最终源码/运行身份上执行完整 `[cbo]`。旧门、失败日志和新门分别保留，不机械重复不变源码。

- [x] 先写绑定前拒绝、正常局部截断保留已完成候选、后续规则及定价仍进展的回归；覆盖递增 Join 和多备选，与小空间穷举对照。
- [x] 接入 cheap Promise、局部限额/停止状态与逐候选原子发布；异常/取消与全局耗尽保持独立，不重置共享总预算，不维护第二套变换控制。
- [x] 核对探索/实现策略消费者并移除无消费者分类；同族/预算/来源及异常回归后提交/push。

最终定向 9 项、相邻 120 项、完整 CBO 543 项均通过，0 跳过，计数重叠。冻结 84 份相关源码、7 份运行文件和 4 份参考在验证期间一致，原有 43 份工作文件保留。局部停止不再绕过 matcher 不变性检查；无用规则分类、旧 bool 接口和整批根缓冲已移除。实际阶段策略、相关/CTE、全族迁移和 A6 仍按 Task 5–10 推进。

## Task 5 — A5.3：子优化顺序

**Files:** search_engine、physical_candidate、原生配方和框架/执行测试。

**Interfaces:** 扩展 SearchCandidate 的子优化顺序合同，seed 与 Expression Job 共用；child_request 消费已选前序属性及统计对；CostContext.children/抽取保持物理槽位。

收尾集成范围（启动前登记）：三项依赖/共享/取消定向检查通过后，在冻结源码、运行文件与实际读取的参考上运行一次完整 `[cbo]`。A5.3 的生产修改跨 Seed、Expression Job 的全部子请求形状、回溯与 Hash Join 原生顺序；旧完整 543 门早于这些修改，先前 90/94 项相邻门不覆盖所有 Sample、TopKey、压缩和分区组合入口。本轮只扩充验证与迁移旧夹具，生产修改与已通过的原生 94 门相同，因此不再额外重复一轮相邻标签；用最终完整门关闭本项集成范围。沿既有单 worker、max-threads 2、零重试及热保护；不替代 A6 的默认/配置、完整 SQL 产品域或性能校准。

- [x] 先写左右顺序、前序选择改变后缀要求、共享请求与取消的失败回归。
- [x] 接入显式排列、次序合法性及后缀失效，原生算子提供次序/请求服务；固定物理方向和原输出坐标不变。
- [x] 框架轨迹、实际固定执行、预算/取消/重复请求验证后提交/push。

显式次序框架切片已验证：[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_3_child_order_v1/result.json)。seed 与 Expression Job 共用排列校验，子请求接收按物理槽位排列的前序选择，未选槽位为空；回溯清除受影响的后缀并重新计算请求，最终 CostContext/抽取保持物理槽位。16 个控制组合覆盖左右次序、零预算、剪枝、非法排列、后缀变化及 seed 不变性，110 处 RED 行为失败修复后通过；新增及相邻共 90 项通过、0 跳过。参考新增两份实际读取文件指纹，不把它们冒充 A0 原冻结文件。该框架切片当时的原生工厂采用自然默认次序；后续原生接入与 Task 5 整体验收见下。

原生 Hash Join 次序切片已验证：[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_3_native_order_v1/result.json)。Hash Join 显式按 `{1,0}` 优化，Nested Loop 保留自然顺序；Seed 和可选 Job 的真实子请求均检查前序选择位于原物理槽、拥有完整统计对。元数据断言先复现 `{0,1}` 的 RED，修复后四种预算/剪枝组合通过；最终定向及相邻 **94 项通过、0 跳过**，包括 21 组固定 Join 根各两次完整结果执行，零预算 7 组明确检查实际 Hash Join 数量为关系数减一。手动调用子请求的测试已统一传入完整物理槽向量，保留原属性/统计断言。此处只接通普通原生 Hash Join 的顺序，不虚构前序统计依赖；该原生切片之后尚缺的反向 current/baseline 依赖、共享请求等待/恢复、取消及 Task 5 总体验收，现由下述收尾证据覆盖。

Task 5 已按 [A5.3 审计](gporca_alignment_a5_3_audit.md)关闭：[收尾结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_3_task5_closure_v1/result.json)。新增/扩展三项检查覆盖 10 个依赖、共享及取消组合，最终完整 `[cbo]` **547/547、0 跳过，119 秒**；相关 84 份源码、7 份运行文件和 7 份实际读取参考在完整门期间保持一致，原有 43 份工作文件保留。参考中 4 份匹配 A0，另 3 份为后续单独冻结读取。移除旧测试中重新捏造请求统计的夹具路径，直接消费选定快照；本轮无额外生产逻辑修改。下一步 Task 6 / A5.4，Task 6–10 与 A5/A6 整体目标仍未完成。

## Task 6 — A5.4：相关输入、CTE 与重扫/物化

Task 6 / A5.4 已按[逐项合同审计](gporca_alignment_a5_4_audit.md)关闭。[原生源能力对照与修复](gporca_alignment_a5_4_cte_source_requirements.md)补齐零预算 producer 备选；最终定向 3、完整 CBO 622/622，0 跳过。以下切片段落保留当时范围，当前状态以本行及逐项审计为准；Task 8–10 与完整 A5/A6 仍开放。

下列切片段落保留各次验收范围；当前状态以最新切片及本节待办边界为准，不将历史段落的剩余项机械重做。

**Interfaces:** 消费 Task 2/3 的完整统计与 Task 5 的次序；同一请求键及 Memo 拥有 producer/consumer 身份，实际派生服务消费 current/baseline 输入。原生物化能力继续作为权威。

首个 Projection 外部统计切片已验证：[说明/能力边界](gporca_alignment_a5_4_outer_statistics.md)、[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_outer_statistics_v1/result.json)。显式快照按 lexical depth 与原始绑定解析，CostContext 分别派生 current/baseline；局部基数保持来自选定孩子，单次参数当前 NDV 至多 1，保留外层总体域/真实域上界并移除不可继承的唯一性。初始作用域元数据检查先 RED，收尾又复现唯一性/单次 NDV 的 26 处行为失败；最终定向 3 项及相邻 106 项通过、0 跳过（计数重叠），相关 89 源码、7 运行文件、9 参考在最终验证期间一致，原有 43 份工作文件保留。没有重复完整 CBO 门；旧 547 门只属于 A5.3 纪元。本切片尚无新增相关 SQL 固定物理执行，其他节点的外部统计、CTE 回推/重优化/等待、重扫物化及完整 Task 6 仍按以下待办推进。

后续 Filter 外部统计切片已验证：[说明](gporca_alignment_a5_4_filter_statistics.md)、[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_filter_statistics_v1/result.json)。本地条件先派生，参数条件消费更新后的局部域；复用原生 NDV、范围/NULL 与 distinct 归一化规则，保留原始输出坐标及真实域上界。初始服务、NULL、null-safe 域外路径分别复现 4 处行为失败后修复；最终定向 3 项及相邻 222 项通过、0 跳过（计数重叠），冻结 96 源码、7 运行文件、11 参考，原有 43 份工作文件保留。相邻门包含原生关系统计及 CBO 消费者，不代替完整产品或 A6；Task 6 继续推进 Join/实际相关执行、CTE 回推/重优化/等待及重扫物化。

后续 INNER Join 统计切片已验证：[说明](gporca_alignment_a5_4_join_statistics.md)、[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_join_statistics_v1/result.json)。本地 Join（无本地条件时为原生 CrossProduct）先派生，再消费外部条件；隐藏谓词列保留在统计查找布局，输出保持原始槽位。定向 3 项及相邻 112 项通过、0 跳过（计数重叠），104 源码、7 运行文件、11 参考身份一致，原有 43 份工作文件保留。未改动原生 helper，核对指纹后复用前一切片 113 项原生统计证据。非 INNER 外部条件、真实相关固定执行/rebind、CTE 及重扫/物化仍未完成。

固定 CTE 构造/执行切片已验证：[说明](gporca_alignment_a5_4_cte_execution.md)、[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_execution_v1/result.json)。当前默认 Planner 将 Delim 改写为物化 CTE，因此先接通实际 producer/consumer 原生构造与作用域预检；HASH/NL 各三次固定根执行核对完整相关元组，双 consumer 序列求值次数与五种非法引用已验证。定向 3 项及相邻 55 项通过、0 跳过（计数重叠），123 源码、7 运行文件、13 参考身份一致，原有 43 份工作文件保留。CTE 统计、要求回推/重优化/等待、成本资源集成、取消/关闭及其他配置形态继续保留，Task 6 未关闭。

CTE Memo 身份及选定统计切片已验证：[说明](gporca_alignment_a5_4_cte_statistics.md)、[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_statistics_v1/result.json)。保存原生 CTE/consumer 字段和策略区分，在既有缓存中登记 producer 依赖；实际计划显式消费 CTE 人口快照，原生重绑定保留完整域/元数据，CostContext 分别派生 3/12 的 current/baseline。两 consumer 组合及 CTE 根为 9 行，producer 置换 9/7 恢复 consumer 7/9，非法/过期输入拒绝。定向 3 项及相邻 152 项通过、0 跳过（计数重叠），125 源码、7 运行文件、13 参考一致，原有 43 份工作文件保留。完整 CTE 工厂/搜索接纳、要求回推/重优化/等待、成本资源及取消/关闭仍未完成；Task 6 保持开放。

CTE 最终提取身份及 producer 布局切片已验证：[说明](gporca_alignment_a5_4_cte_extraction.md)、[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_extraction_v1/result.json)。词法 producer 映射与 consumer 输出别名按提取实例重绑定，保留祖先可见性，清除副本中失效的 filter dependency；选定 producer 槽置换通过既有布局投影恢复。两种固定 Join 内核完整五行结果重复执行，Memo 原始身份/保证字段不变，独立 consumer 拒绝。定向 2 项及相邻 85 项通过，0 跳过、8 秒（计数重叠），125 源码、7 运行文件、13 参考一致，原有 43 份工作文件保留。完整 CTE 工厂/搜索、要求回推/重优化/等待、成本资源及取消/关闭仍未完成。

CTE 原生工厂与实际内部搜索切片已验证：[说明/能力矩阵](gporca_alignment_a5_4_cte_search.md)、[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_search_v1/result.json)。既有工厂/Job 中显式先 producer 后 query，选定统计对传入两 consumer；query 侧输出/顺序/源属性按槽映射，CTE scan 的未知源能力与严格请求保持拒绝。二元成本按 producer 宽度记录一次转移/存储及一次 producer 子成本，原生执行模式未冻结，内存仅为 deferred 估计。零/正常预算 × 普通/序列四组合共 12 次固定根完整五行执行通过，正常预算确认根 Expression Job 实际定价，严格已知及零内存拒绝。定向 2 项、相邻 170 项通过，0 跳过、17 秒（计数重叠），125 源码、7 运行文件、13 参考及原有 43 文件保持。主入口、要求回推/重优化/CTE 等待恢复、模式/资源合同及取消/关闭仍未完成，Task 6 保持开放。

CTE 选定物理上下文与 consumer 属性切片已验证：[说明](gporca_alignment_a5_4_cte_properties.md)、[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_properties_v1/result.json)。独立物理帧进入请求身份并验证人口/阶段/provider，producer 槽映射驱动 consumer 排序，资格延后且保留 Sort fallback。原生源声明由 producer 与冻结保序/线程策略确定，不必等待最终 fanout 模式固定；八配置的声明和 24 次固定根完整结果一致，相同人口下不同方案及 producer 槽置换正确隔离/重绑定，已有排序无额外 enforcer。最终定向 4 项、相邻 200 项通过，0 跳过、36 秒（计数重叠），128 源码、7 运行文件、17 参考及原有 43 文件保持。替代前一切片统一未知的临时源处理；要求回推/producer 重优化/CTE 等待恢复、模式成本/资源、取消/关闭及主入口仍未完成。

CTE 顺序回推与实际重优化 Job 切片已验证：[说明](gporca_alignment_a5_4_cte_reoptimization.md)、[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_reoptimization_v1/result.json)。完整 sequence 定价后，由现有 scheduler 创建有界 CTE 子 Job，覆盖 producer 要求、携新帧重新选择 query，父 Job 等待/恢复；去重并防止自身递归回推，保留基线和共享预算。精确绑定映射不使用跨 consumer Join 等价；提取拒绝混合 producer/query 图。16 组合共 48 次固定根完整执行、序列 6/12/18 计数、原生成本候选对照及子 Job 未完成时的预算截断验证通过。最终定向 3 项、相邻 213 项通过，0 跳过、30 秒（计数重叠），128 源码、7 运行文件、17 参考及原 43 文件保持。完整属性/独立多要求组合、最终模式成本/资源、重扫物化、实际取消/关闭及主入口仍未完成，Task 6 开放。

CTE 选定参数与构造交接切片已验证：[说明](gporca_alignment_a5_4_cte_parameters.md)、[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_parameters_v1/result.json)。最终定价配方携不可变线程/保序/schema/物化策略及已知 producer 源声明，提取后构造按原生服务核对；缺少或夹带参数拒绝，配置/schema/策略变化在依赖回调前拒绝。保持原生自适应三种模式，各固定根重复三次、完整结果及 working table 行数一致；覆盖 nocase 与源声明变化。定向 15 项、相邻 218 项通过，0 跳过、29 秒（计数重叠）。模式对应的成本/资源准入、重扫/物化所有权、未知统计和实际取消/关闭仍未完成，主入口继续关闭，Task 6 开放。

CTE 基础生命周期切片已验证：[说明](gporca_alignment_a5_4_cte_lifecycle.md)、[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_lifecycle_v1/result.json)。测试既有原生实现，未修改生产逻辑：三模式、查询线程 1/2、零/正常预算与两种故障共 24 组合，48 次实际中断/异常；另 6 组合验证 12 次单线程执行中 Close。随后 60 次同图完整恢复执行，核对 NULL/非空字符串、源释放、consumer 注册及物化人口，销毁预备图后 buffer 回基线。最终 CTE 联动 17 项通过、0 跳过、8 秒。该项不代表阻塞 exchange、并发关闭、重绑定或严格资源准入全范围闭合；完整模式成本/资源及其余 Task 6 保持开放。

CTE 条件物化与资源准入切片已验证：[说明](gporca_alignment_a5_4_cte_admission.md)、[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_admission_v1/result.json)。实际固定图在原生 4MB 流式执行成功，而四种预算/剪枝组合的 4MB 搜索原先全部误拒绝。现在独立记录必需/条件峰值，避免饱和相减丢失必需量；祖先硬额度与溢写只消费必需部分，保留条件估计及 deferred/estimate 标记，不给予虚假 spill credit。自身下界不强加可避免的完整 producer/物化开销，frontier 保留不同条件轮廓。严格已知及已知必需超限仍拒绝。定向 7 项、完整当前 CBO 584/584 通过、0 跳过、130 秒；139 源码、7 运行文件、17 参考及原有 43 文件保持。完整模式相关定价、运行时准入/拒绝组合和其余 Task 6–10 仍开放，主入口未开启。

CTE 运行时资源与模式切换切片已验证：[说明](gporca_alignment_a5_4_cte_runtime_memory.md)、[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_runtime_memory_v1/result.json)。三模式 × 两预算的六固定图，在 1MB 且禁用落盘时流式成功两次、物化/hybrid 真实 OOM 四次，随后提高额度同图完整恢复 18 次。另两个宽 producer/双 Hash Join 固定图随 192MB→512MB→192MB 原生重选 streaming→materialized→streaming，各阶段重复两次；失败回归发现最后流式阶段仍留 200000 行，已将 working table 的重置移到模式分支之前。保留原生策略，未伪造模式或估计。最终定向 2 项、完整当前 CBO 586/586、原生 CTE 16 项通过，0 跳过；156 相关源码/测试、7 运行文件、17 参考及原有 43 文件保持。其余并发/重绑定/外存与完整成本及属性范围继续开放，主入口未开启。

非递归 CTE 公共入口切片已验证：[说明](gporca_alignment_a5_4_cte_client.md)、[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_client_v1/result.json)。既有有界遍历加入只读词法作用域、producer 唯一性及布局预检，接纳已支持的 producer/consumer，不开放任意 CHUNK_GET。零/正常预算 × 共享/嵌套四组合经正常客户端各执行三次，完整结果、序列求值次数、规划期不求值和实际接纳均验证；API Prepare 参数及目录重绑定正确。非法作用域、布局、recurring 与递归保持拒绝。定向 3 项、完整当前 CBO 589/589 通过、0 跳过；156 源码/测试、7 运行、17 参考及原有 43 文件保持。原生 ADAPTIVE 工厂无需伪造规划期最终模式；精确定价/性能校准继续归 A6。独立 consumer 完整属性、未知统计、重扫/物化、其他相关形态及其余生命周期边界仍开放，本切片不关闭 Task 6。

独立 consumer 属性切片已验证：[说明](gporca_alignment_a5_4_cte_independent_properties.md)、[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_independent_properties_v1/result.json)。八组合中第二个 consumer 的不兼容排序原先无可执行方案；最终定价按 CTE_REF 逻辑身份错误覆盖同组 Sort 属性，现仅 COLUMN_DATA_SCAN 继承 producer。兼容排序无 Sort、不兼容排序独立补齐，native order/batch 匹配与拒绝、原始帧不可变及三种不支持的重扫请求已验证。另四组合从真实已定价完整候选提取 consumer Sort，12 次同图执行核对五行两列；原共享图另有 24 次八行三列执行。定向 2 项、相邻 148 项通过、0 跳过，156 源码/测试、7 运行、17 参考及原有 43 文件保持；本次未重跑完整 CBO/默认/配置/性能。保留 ORCA query 根交付属性回推流程，不新增任意内部排序枚举。未知统计、其余属性/物化 owner、相关形态与生命周期边界继续开放，Task 6 未关闭。

未知源基数切片已验证：[说明](gporca_alignment_a5_4_cte_unknown_statistics.md)、[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_unknown_statistics_v1/result.json)。真实 200000 行源不提供 cardinality 回调；三模式 × 两预算 × 两线程十二组合中，source/consumer current 与 baseline 行数保持未知，成本保留 unknown/estimated/deferred 标记，严格已知内存请求拒绝。36 次固定图与 12 次正常客户端查询核对完整结果、单次求值、状态释放与最终 buffer 基线。首次测试源遗漏既有 Copy 的能力声明，按保护被拒绝；仅补 fixture 声明，不计生产 RED 或放宽保护。定向 1 项、CTE 联动 37 项通过、0 跳过；156 源码/测试、7 运行、17 参考及原有 43 文件保持，相对前切片仅测试源码/bundle 改变，无生产修改。其余未知列域、物化 owner、相关/特殊入口及生命周期边界仍按矩阵推进，Task 6 与 Task 7–10 保持开放。

空人口与固定图所有权边界已验证：[说明](gporca_alignment_a5_4_cte_empty_population.md)、[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_empty_population_v1/result.json)。三模式 × 两预算 × 两线程 × 已知/未知统计的 24 图，在不改规划元数据、不重规划的条件下依次执行空、2051 行、再空，各两次，共 144 次固定根执行；另有 24 次正常客户端空查询。完整类型/元组、空聚合 NULL、单次 producer、consumer/working table 状态及最终 buffer 基线均正确。首次实际行为运行通过，无生产修改或功能 RED；定向 1 项和不含新用例的既有 CTE 联动 37 项通过、0 跳过，159 源码/测试、7 运行、21 参考及原有 43 文件保持。仅测试源码与 bundle 变化，未重跑完整 CBO/默认/配置/性能。Task 6 其余范围继续审计；Task 7 / A5.5 保持已验收，Task 8–10 开放。

空人口切片的集成证据：[说明](gporca_alignment_a5_4_cte_empty_integration.md)、[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_empty_integration_v1/result.json)。首次 push 因远程继续前进而拒绝；新提交除 Rocks 外还改动通用 OperatorMetrics 布局和 query_profiler.cpp，审阅后正常合并。86 个目标重新构建通过，随后完整当前 CBO 613/613、0 跳过、152 秒；160 源码/测试、7 运行、21 参考前后一致，原有 43 文件保持。此门由实际活跃核心 ABI 变化触发，未因禁用扩展机械重跑，亦未改写原切片 38 项旧身份。其余 Task 6 与 Task 8–10 保持开放。

[Aggregate 外部统计](gporca_alignment_a5_4_outer_aggregate_statistics.md)已接入原生分组、grouping sets 与无分组 first 的选定孩子派生，验证深度 1/2、NULL/空输入及独立 current/baseline；两项测试含 40 个组合，定向和相邻统计/定价门共 163 项通过、0 跳过（计数重叠）。这是统计服务与 CostContext 合同，不新增相关 SQL 准入或物理执行证明；非 INNER 外部 Join、原生重扫/物化与其余 Task 6 边界仍开放。

[SEMI/ANTI 外部统计](gporca_alignment_a5_4_outer_semi_statistics.md)已覆盖左右保留侧，直接复用完整原生 Join 域覆盖及空匹配侧语义；16 个控制组合验证实际双孩子 CostContext 的 current/baseline，定向与相邻共 206 项通过、0 跳过（计数重叠）。不套用 INNER 后置 Filter，不新增 SQL 准入或物理执行证明。LEFT/RIGHT/OUTER/MARK/SINGLE 外部条件及其余 Task 6 边界仍开放。

[Outer/MARK/SINGLE 外部统计](gporca_alignment_a5_4_outer_preserved_statistics.md)已接入其完整原生 Join 服务，40 组合验证深度、双侧空输入、NULL 扩展、输出类型及 CostContext 统计对；定向 4 项、相邻 207 项通过、0 跳过（计数重叠）。普通比较 Join 的十种类型现有统计服务，额外表达式/duplicate-elimination 特殊形态继续拒绝；原生保守估计不冒充精细参数选择率或新增 SQL 准入。Task 6 其余形态与生命周期边界继续审计。

[CTE 外部线程中断](gporca_alignment_a5_4_cte_external_interrupt.md)已补三模式 × 线程 1/2 的等待中 producer 取消及同图恢复，共 12 次取消、12 次完整恢复；核对原生错误、实际活跃源、完整结果和最终 buffer 基线。新增一项及既有 CTE 联动 38 项通过、0 跳过，无生产修改或功能 RED；不宣称所有 I/O/阻塞事件或并发 Fetch/Close 已覆盖。

[默认相关 SQL 客户端](gporca_alignment_a5_4_correlated_client.md)现已通过完整 Planner、实际 CBO 搜索与正常预备图执行：LATERAL、EXISTS/NOT EXISTS、标量 SUM/COUNT × 两预算，共 30 次完整执行。修复纯键 MARK 元数据误拒绝及 COUNT 单行右侧准备缺口，不放宽 raw depth/额外状态能力门；定向 3 项、相邻 29 项及完整当前 CBO **621/621、0 跳过**通过，计数重叠。Task 6 尚待逐项关闭审计，Task 8–10 与 A5/A6 整体继续开放。

[相关量词 MARK](gporca_alignment_a5_4_quantified_mark.md)已将原生 COUNT 分组状态纳入选定右侧统计定价、布局及不可溢写内存描述；接纳类型匹配的 null-safe 相关键加一个标准量词比较。16 客户端组合共 48 次正常执行核对空组/NULL 真值，选定 NDV 与内存边界检查通过；定向 6 项、原生 SQL 23 项、相邻 104 项及完整 CBO **624/624、0 跳过**，计数重叠。该状态仍为资源估计，成本校准和 Task 6 逐项审计继续开放。

- [x] 分 slice 写相关深度/绑定/参数、producer 多 consumer/不同要求回推及重新优化的失败回归。
- [x] 接通相关统计、CTE 要求/统计传播、依赖等待/恢复、重用与重扫物化构造/成本/内存；不以代表统计伪造支持。
- [x] 覆盖完整结果、副作用、重复执行、未知统计、资源拒绝、取消与关闭；复用可用的算子内部物化。无原生执行能力的请求继续明确拒绝。
- [x] 每个能力 slice 验证后提交/push，覆盖 matrix 必须显示实际接纳/拒绝及剩余边界。

[旧 enforcer 退出](gporca_alignment_a5_4_enforcer_exit.md)已验证并删除无生产调用的模拟接口；该验收纪元完整 CBO 621/621、0 跳过。后续[源能力对照](gporca_alignment_a5_4_cte_source_requirements.md)已完成，原 Task 6 合同逐项核对关闭；下一项为 Task 8。

## Task 7 — A5.5：实际阶段策略

状态：**完成**。[逐项审计](gporca_alignment_a5_5_audit.md)、[关闭证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_5_closure_v1/result.json)。下列切片段落保留当时范围，当前状态以本行和逐项审计为准；Task 6、8–10 继续开放。

**Interfaces:** 消费 Task 4 的规则局部控制和现有 OptimizeStages；阶段冻结规则集合、额度与停止条件，探索/实现 Job 消费。有效 incumbent、版本和共享查询总预算保持。

- [x] 先写不同真实规则集合改变搜索内容、先廉价方案后昂贵搜索、局部/总额度及策略快照的失败回归。
- [x] 接入阶段策略与停止条件，保证实现能力不会因配置遗漏而静默消失；保留结果和合法 winner，清理失效请求/统计/配方。
- [x] 覆盖阶段切换、取消、重入及旧 winner 失效，验证后提交/push。

首个阶段规则集合切片已验证：[说明](gporca_alignment_a5_5_stage_rules.md)、[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_5_stage_rules_v1/result.json)。新 SearchStage 替代 ID-only 阶段序列，Engine 在回调前冻结查询级启用规则与阶段集合的交集，并将有效位图绑定阶段身份；MemoSearch 与实际探索 Job 消费，结果记录有效位图，原生实现工厂不受探索集合裁剪。真实三表 Join × 剪枝/查询禁用四组合验证先完整方案、后开放 Join 探索；非法/重复规则及同一身份改换策略拒绝。初始两测试九处 RED，最终定向 2 项、完整当前 CBO 594/594 通过、0 跳过；156 源码/测试、7 运行、20 参考及原有 43 文件保持。旧 ID-only 序列接口及调用已同步替换。该规则切片只验收探索集合，后续局部额度见下一切片；完整策略/产品入口及其余新策略生命周期继续保留，Task 7 未关闭，Task 6 的剩余范围及 Task 8–10 不变。

阶段局部工作额度切片已验证：[说明](gporca_alignment_a5_5_stage_budget.md)、[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_5_stage_budget_v1/result.json)。同一 SearchBudget 新增作用域正常停止模式，默认规则局部 THROW 不变；必需 incumbent 在可选额度之外，局部停止退出作用域后可继续下一阶段或恢复同阶段，查询计数不重置，总预算同时达到时优先按查询停止。独立 STAGE_LIMIT 状态及每阶段工作增量防止把部分搜索伪报完成。阶段额度 0/1/32/256/2048 × 查询额度四档的 20 个真实原生图共 40 次固定执行通过；另验正额度恢复、无 seed 后续发现方案、嵌套规则限额、取消/重入作用域释放和策略额度快照。初始两测试 26 处 RED；最终阶段联动 13 项、完整 CBO 599/599 通过、0 跳过，156 源码/测试、7 运行、20 参考及原有 43 文件保持。该预算切片验收时默认产品仍为单阶段；后续产品接入见下一切片。其余停止/生命周期矩阵保持待办，Task 7 不由本切片关闭。

产品阶段策略切片已验证：[说明](gporca_alignment_a5_5_product_stages.md)、[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_5_product_stages_v1/result.json)。CostBasedOptimizer 默认先无探索实现搜索（局部 min(总可选额度/8,4096)）、后开放查询启用规则，两阶段共享总预算；内部显式策略替换默认，完整预检早于规范化/元数据/seed，初始 incumbent 使用首配置阶段身份。纯值诊断记录阶段状态/额度/有效规则，不借用搜索对象。16 个策略/额度/剪枝组合、32 次固定图与四次正常客户端执行验证完整结果；六类错误均在元数据回调前拒绝，另验局部无方案及查询总预算优先。定向 3 项、完整当前 CBO 602/602 通过、0 跳过；1/8 与 4096 是搜索分配而非性能校准，不新增 SQL 设置或默认启用 CBO。其余停止条件和生命周期/版本矩阵继续待办，Task 7 与 Task 6、8–10 均未关闭。

成本目标切片已验证：[说明](gporca_alignment_a5_5_cost_threshold.md)、[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_5_cost_threshold_v1/result.json)。阶段可选目标在全序列预检中要求有限非负；阶段边界仅当前有效完整 winner 成本不超过目标时结束后续阶段，整体使用独立 COST_THRESHOLD_WITH_PLAN，保留阶段实际结果，查询总预算及异常优先。四个原生图共八次固定执行验证达标停止与未达标继续真实 Join 搜索；有/无 seed、查询零额度、恰等目标、回调修改输入目标及三类非法值已覆盖。初始四测试 17 处 RED，最终定向 4 项、阶段/产品入口相邻 39 项通过、0 跳过；156 源码/测试、7 运行、21 参考及原有 43 文件保持。默认目标未设置，不重复完整 CBO/默认/配置/性能门。时间停止与其余生命周期/版本矩阵继续开放，Task 7 未关闭。

阶段时间限制切片已验证：[说明](gporca_alignment_a5_5_stage_time.md)、[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_5_stage_time_v1/result.json)。time_limit_ms 复用原生 TimePoint 与同一预算作用域，仅显式设置时计时，适配为包含回调等待的经过时间；必需 incumbent 不受可选时间额度限制，在既有工作边界协作停止。独立 STAGE_TIMEOUT 状态、产品无方案诊断与每阶段原状态保留，超时后可继续下一阶段或同阶段恢复；查询总预算及中断优先。八个原生图共 16 次固定执行、真实 100 ms/110 ms 回调等待与冻结后续策略、嵌套规则额度、最大时间值和错误清理均验证。初始四测试 19 处 RED；最终定向 6 项、完整当前 CBO 612/612 通过、0 跳过；159 源码/测试、7 运行、21 参考及原有 43 文件保持。Task 7 进入逐项关闭审计，Task 6、8–10 与完整 A5/A6 仍开放。

## Task 8 — A5：根因修复、全族/规则/入口迁移与退出

本 Task 的 1–5 为稳定工作包编号，实施顺序由[主清单](gporca_alignment.md#当前剩余事项的统一执行顺序)统一维护。第 1、2 项先稳定探索和布局，第 3、4 项分别提供共享模式与执行工作量，第 5 项跟踪全族。新增 A5.6 按下列前置分批交付。参考身份以 A0 指纹和后续实际读取为准。既有局部收益保留，未解决的根因继续开放。

### A5.6 公共表达式与子计划共享

按[实施方案与停止条件](gporca_alignment_a5_6_expression_sharing.md)执行。使用现有规则开关、Memo 身份、预算、选中参数和原生构造。原生库存 38、41 的局部实现、定价、校准与清理均在 A5 完成。

- [x] E2 [分组聚合复用过滤槽](gporca_alignment_a5_6_expression_sharing.md#分组聚合复用过滤槽)，核对分组键、参数与重复过滤的实际调用及二次应用。
- [x] E2 [聚合参数按物理槽识别重复计算](gporca_alignment_a5_6_expression_sharing.md#聚合参数按物理槽识别重复计算)，区分普通参数、DISTINCT 与独立的嵌套计算。
- [x] E2 [按排序聚合的实际投影复用输入](gporca_alignment_a5_6_expression_sharing.md#按排序聚合的实际投影复用输入)，验证不同排序方向、过滤与分组集合的重复输入。
- [x] E1–E3 [公共表达式分析与共享位置的单步恢复](gporca_alignment_a5_6_expression_sharing.md#公共表达式分析与共享位置的单步恢复)。核对分析、收集和发生位置选择的分段工作量及计划。
- [x] E1–E3 [同域与固定候选](gporca_alignment_a5_6_expression_sharing.md#求值域及固定候选复验)、[聚合批次计价](gporca_alignment_a5_6_expression_sharing.md#聚合输入的整批计价)。复用第 2 项的稳定绑定和第 4 项的标量计价。验证同域安全、投影与聚合嵌套 CSE 的调用次数、临时列、原始和共享双候选的实际执行。
- [x] [共享聚合按成员恢复查重](gporca_alignment_a5_6_expression_sharing.md#共享聚合按成员恢复查重)，预算中断后从当前成员继续，查到相同来源和布局即停止。
- [x] [共享聚合恢复归并前的分支列序](gporca_alignment_a5_6_expression_sharing.md#共享聚合恢复归并前的分支列序)。二元 UNION ALL 的分支顶层投影经归并后，整支和紧凑布局均按原始列序构造。
- [x] [多层投影归并后的共享聚合](gporca_alignment_a5_6_expression_sharing.md#多层投影归并后的共享聚合)。连续投影按原始输入边组合槽位，整支匹配同步重绑上层引用，核对单侧和双侧归并。
- [x] [聚合和过滤输入投影归并](gporca_alignment_a5_6_expression_sharing.md#聚合和过滤输入投影归并)后按原始输入列序匹配，核对阶段恢复及独立、整支和紧凑计划重放。
- [x] [过滤输出归并](gporca_alignment_a5_6_expression_sharing.md#过滤输出归并)后按原始槽序恢复透传列，验证谓词和聚合参数不同的分支不共享。
- [x] [按原始成员匹配共享聚合](gporca_alignment_a5_6_expression_sharing.md#按原始成员匹配共享聚合)，区分原始成员与当前代表，验证聚合表号和结果列同时改变后的两种布局。
- [x] [二元集合操作的共享聚合](gporca_alignment_a5_6_expression_sharing.md#二元集合操作的共享聚合)覆盖 EXCEPT ALL 和 INTERSECT ALL，核对重复行、换序、空结果及固定计划重放。
- [x] [多分支 UNION ALL 的共享聚合](gporca_alignment_a5_6_expression_sharing.md#多分支-union-all-的共享聚合)对照独立、整支与紧凑计划，逐支核对列映射和扫描覆盖。
- [x] [部分分支共享与组选择](gporca_alignment_a5_6_expression_sharing.md#部分分支共享与组选择)验证三支中保留一支独立执行，四支同分和五支不同收益的候选选择。
- [x] [共享聚合与非聚合独立分支](gporca_alignment_a5_6_expression_sharing.md#共享聚合与非聚合独立分支)验证零、单、双扫描的独立输入以及五支中非相邻消费者的发布回滚。
- [x] E4 [共享聚合候选的行数排序](gporca_alignment_a5_6_expression_sharing.md#共享聚合候选的行数排序)，验证两种布局、阶段恢复及结构排序保底。该轮每种布局只选一组。
- [x] E4 [紧凑共享与独立聚合分支](gporca_alignment_a5_6_expression_sharing.md#紧凑共享与独立聚合分支)按分支判定紧凑布局，核对分组常量、HAVING 和等宽聚合的原组身份、阶段恢复与固定执行。
- [x] E4 [共享聚合的分支过滤](gporca_alignment_a5_6_expression_sharing.md#共享聚合的分支过滤)在紧凑布局中保留各自谓词，核对多层和单侧过滤、剪枝开关、分段恢复与固定执行。
- [x] E4 [按生产者位置识别聚合共享布局](gporca_alignment_a5_6_expression_sharing.md#按生产者位置识别聚合共享布局)覆盖等宽、隐藏过滤列及多组候选的资格和排序，核对原分支与聚合输出两种布局分别查重。
- [x] E4 [同一集合下的多组共享](gporca_alignment_a5_6_expression_sharing.md#同一集合下的多组共享)沿选定共享候选继续匹配原始分支，验证三个互不重叠的生产者、阶段恢复和固定执行。
- [x] E4 [共享组合的跨布局排序](gporca_alignment_a5_6_expression_sharing.md#共享组合的跨布局排序)按预估重复扫描行数比较首组，交换发布顺序并验证延迟发布、同分和分段恢复。
- [x] E4 [嵌套共享的 Memo 容量和深度](gporca_alignment_a5_6_expression_sharing.md#嵌套共享的-memo-容量和深度)验证原计划和可容纳的共享前缀。
- [x] E4 [共享候选发布前的容量变化](gporca_alignment_a5_6_expression_sharing.md#共享候选发布前的容量变化)验证其他组占用额度后保留已有成员，容量足够时仍可发布。
- [x] E4 [共享候选生成后新增祖先](gporca_alignment_a5_6_expression_sharing.md#共享候选生成后新增祖先)验证整支与紧凑输出在三条发布路径上的准入一致性。
- [x] E4 [嵌套交叉连接的流式批次和右侧物化](gporca_alignment_a6_cte_admission.md#嵌套交叉连接的流式批次和右侧物化)核对十组固定执行、两种剪枝设置和分段成本。
- [x] E4 [同一流水线内的不等宽批次](gporca_alignment_a6_cte_admission.md#同一流水线内的不等宽批次)验证首尾短批、跨段填充、分支交界、偏移和剪枝前沿。
- [x] E4 [小批缓存与流式提前停止](gporca_alignment_a6_cte_admission.md#小批缓存与流式提前停止)验证缓存阈值、生产端 LIMIT、分支拼接、嵌套批次、阶段恢复及剪枝。
- [x] E4 [交叉连接输出的缓存类型检查](gporca_alignment_a6_cte_admission.md#交叉连接输出的缓存类型检查)复用执行器类型规则，核对左右输入、父投影裁剪和宽输出恢复。
- [x] E4 [交叉连接的短尾批与提前停止范围](gporca_alignment_a6_cte_admission.md#交叉连接的短尾批与提前停止范围)验证普通整批与可合并尾批、左右输入和分支独立性。
- [x] E4 [并发缓冲与依赖读者](gporca_alignment_a6_cte_admission.md#并发缓冲与依赖读者)已验证双线程多路消费、交叉连接两侧的交付差异和低内存溢写释放。
- [x] E4 [单读者并发预读](gporca_alignment_a6_cte_admission.md#单读者并发预读)已核对有序和无序生产者、跨水位偏移、读到末尾和过滤回退。
- [x] E4 [嵌套交叉连接的读者依赖](gporca_alignment_a6_cte_admission.md#嵌套交叉连接的读者依赖)已核对三读者的独立构建、受阻探测和工作表与共享存储重叠。
- [x] E4 [交叉连接构建端的列存储块](gporca_alignment_a6_cte_admission.md#交叉连接构建端的列存储块)已覆盖空输入、整块边界、字符串堆、两层构建端与 CTE 条件内存。
- [x] E4 [共享聚合上方的计算投影](gporca_alignment_a5_6_expression_sharing.md#共享聚合上方的计算投影)已验证同一公共聚合的两侧不同计算、单侧跨层计算与上方过滤。
- [x] E4 [保留独立的嵌套集合分支](gporca_alignment_a5_6_expression_sharing.md#保留独立的嵌套集合分支)已核对首、中、末三个位置及易变表达式拒绝。
- [x] E4 [共享多层分组聚合](gporca_alignment_a5_6_expression_sharing.md#共享多层分组聚合)，逐层校验聚合安全性，保留两种生产者布局。
- [x] E4 [嵌套集合的局部共享位置](gporca_alignment_a5_6_expression_sharing.md#嵌套集合的局部共享位置)，对照剪枝、分段恢复、胜者成本与固定树执行。
- [x] E4 [沿集合子边跨层共享聚合](gporca_alignment_a5_6_expression_sharing.md#沿集合子边跨层共享聚合)，覆盖二元集合根、独立输入保留和发布限额。
- [x] E4 [多输入集合的共同祖先与候选排名](gporca_alignment_a5_6_expression_sharing.md#多输入集合的共同祖先与候选排名)，先判定成员分属不同根输入，再比较结构和估算收益。
- [x] E4 [继续共享已改写集合中的剩余聚合](gporca_alignment_a5_6_expression_sharing.md#继续共享已改写集合中的剩余聚合)，已替换的消费者保持原组。
- [x] E4 [集合之间的投影与列绑定](gporca_alignment_a5_6_expression_sharing.md#集合之间的投影与列绑定)，核对多层投影、列宽变化、组别名与易变及可能抛错的反例。
- [x] E4 [交叉连接构建端的整批和短尾批](gporca_alignment_a6_cte_admission.md#交叉连接构建端的整批和短尾批)，核对缓存开关条件和窗口末行及下一行。
- [x] E4 [重复短探测批的缓冲窗口](gporca_alignment_a6_cte_admission.md#重复短探测批的缓冲窗口)，连续短探测批与多批构建端交替时，按周期计算前缀。
- [x] E4 [上层交叉连接的周期输入](gporca_alignment_a6_cte_admission.md#上层交叉连接的周期输入)，核对单批构建端、周期内偏移和末批截短。
- [x] E4 [多批构建端叠加周期输入](gporca_alignment_a6_cte_admission.md#多批构建端叠加周期输入)。等宽探测尾段逐批重扫构建端，核对偏移和窗口边界。
- [x] E4 [重复构建尾批的扫描方向](gporca_alignment_a6_cte_admission.md#重复构建尾批的扫描方向)，覆盖构建尾批小于、等于和大于探测批的窗口交付。
- [ ] E4 核查多层多批构建端及无序缓存跨周期合并对既定验收的影响。先复用现有 CostPipelineLayout、固定 CTE 计划和窗口对照，
  区分交付量估算误差、实际误选和硬资源错误。记录证据与结论。影响原合同的缺口须补齐，额外精度扩展默认登记候选。
  高潜力线索可按主清单先限定投入取证，再决定是否扩展。多层推导试验已[撤出并登记恢复条件](gporca_alignment.md#当前阶段与关闭条件)。
- [x] E4 [嵌套生产者的读者归属与缓冲池](gporca_alignment_a6_cte_admission.md#嵌套生产者的读者归属与缓冲池)，覆盖交换探测与构建端、工作表存活及重复执行。
- [x] E4 [保留嵌套集合运算上方的过滤](gporca_alignment_a6_cte_admission.md#保留嵌套集合运算上方的过滤)，验证绑定、候选竞争和易变谓词屏障。
- [x] E4 [跨嵌套去重分组共享聚合](gporca_alignment_a6_cte_admission.md#跨嵌套去重分组共享聚合)，核对分组位置、独立输入和输出重数。
- [x] E4 [保留集合上方的分组聚合](gporca_alignment_a6_cte_admission.md#保留集合上方的分组聚合)，验证跨层共享、顺序依赖和易变过滤拒绝。
- [x] E4 [穿过连接定位集合输入](gporca_alignment_a6_cte_admission.md#穿过连接定位集合输入)，验证比较连接和交叉连接两侧的嵌套集合路径。
- [x] E4 [在双侧集合输入的连接根发布共享候选](gporca_alignment_a6_cte_admission.md#在双侧集合输入的连接根发布共享候选)，核对调度前排除、绑定和固定树重放。
- [x] E4 [保留连接直接输入的投影绑定](gporca_alignment_a6_cte_admission.md#保留连接直接输入的投影绑定)，验证直接与集合两类输入的四种组合。
- [x] E4 [客户端选中连接共享聚合](gporca_alignment_a6_cte_admission.md#客户端选中连接共享聚合)，验证直接执行与预编译重放。
- [x] E4 [连接两侧独立过滤与投影链](gporca_alignment_a6_cte_admission.md#连接两侧独立过滤与投影链)，验证不同谓词、重排和重复输出列。
- [x] E4 [外连接及半连接和反连接共享聚合](gporca_alignment_a6_cte_admission.md#外连接及半连接和反连接共享聚合)，验证普通与空值安全比较、剪枝和客户端。
- [x] E4 [带过滤半连接和反连接的预算归因](gporca_alignment_a6_cte_admission.md#带过滤半连接和反连接的预算归因)。两种剪枝模式均以计划前沿扫描为主。
- [x] E4 [按可比较计划分组](gporca_alignment_a6_cte_admission.md#按可比较计划分组)，保留顺序和分段恢复。过滤 SEMI、ANTI 在 30 万预算下两种剪枝模式均完成并选中与完整搜索同成本的单扫描共享计划。
- [x] E4 [嵌套连接的直接聚合输入](gporca_alignment_a6_cte_admission.md#嵌套连接的直接聚合输入)。集合根下保留原连接绑定、独立分支和消费侧过滤，验证分段搜索与固定重放。
- [x] E4 [去重差集与交集两侧的聚合共享](gporca_alignment_a6_cte_admission.md#去重差集与交集两侧的聚合共享)。覆盖两侧聚合、空值、重复行与客户端选优。
- [x] E4 [多列非相关 MARK 的共享候选](gporca_alignment_a6_cte_admission.md#多列非相关-mark-的共享候选)。覆盖多列 IN、NOT IN、NULL、空集及开关对照。
- [x] E4 [独立交换的生产者链](gporca_alignment_a6_cte_admission.md#独立交换的生产者链)。覆盖独立输入、转读、依赖对照和分段恢复。
- [x] E4 [区分独立构建输入与交换依赖](gporca_alignment_a6_cte_admission.md#区分独立构建输入与交换依赖)。覆盖两侧扫描、嵌套构建、分段恢复和跨交换回归。
- [x] E4 [单读者全量缓冲与向量容量](gporca_alignment_a6_cte_admission.md#单读者全量缓冲与向量容量)。核对普通读取、过滤、条件峰值和分段恢复。
- [x] E4 [分组聚合直接交付与有序投影](gporca_alignment_a6_cte_admission.md#分组聚合直接交付与有序投影)。验证双路直接读取、混合工作表与有序表达式重放。
- [x] E4 [比较连接两侧的缓冲读者与工作表](gporca_alignment_a6_cte_admission.md#比较连接两侧的缓冲读者与工作表)。统一交叉、哈希和嵌套循环连接的右侧构建依赖，对照实际追加批数。
- [x] E4 [多路 UNION ALL 的共享读者与保留内存](gporca_alignment_a6_cte_admission.md#多路 UNION ALL 的共享读者与保留内存)。按分支恢复，核对单线程 EOF 保留量、较宽消费树及双线程释放。
- [x] E4 [非相关 MARK 连接两侧共享聚合](gporca_alignment_a6_cte_admission.md#非相关 MARK 连接两侧共享聚合)。核对 IN、NOT IN、非等值 ANY、空集和 NULL，保留相关状态边界。
- [x] E4 [按表达式校验共享资格](gporca_alignment_a6_cte_admission.md#按表达式校验共享资格)。验证客户端在原预算下跨嵌套连接选中共享计划及禁用后的独立执行。
- [x] E4 [重复分组输入的投影与裁列](gporca_alignment_a6_cte_admission.md#重复分组输入的投影与裁列)。恢复过滤和嵌套连接的原预算共享，补验 VARIANT 小批交付。[按消费路径保留绑定](gporca_alignment_a6_cte_admission.md#按共享聚合的消费路径保留绑定)已验证无关连接消除，[聚合下方的过滤与投影](gporca_alignment_a6_cte_admission.md#聚合下方的过滤与投影)已核对相同与不同输入。
- [x] E4 [独立裁列与共享聚合竞争](gporca_alignment_a6_cte_admission.md#独立裁列与共享聚合竞争)。核对嵌套连接下三种输入、两种剪枝设置的可执行根和胜者。
- [x] E4 [三级依赖转读的预留与实测峰值](gporca_alignment_a6_cte_admission.md#三级依赖转读的预留与实测峰值)。核对单、双线程工作表、缓冲池、回退预留和释放。[受限内存对照](gporca_alignment_a6_cte_admission.md#两级与三级转读的受限内存对照)记录两入口溢写与未决峰值。[物理顺序对照](gporca_alignment_a6_cte_admission.md#受限内存下的物理输入顺序)已定位全量转读，[缓冲窗口与共享存储](gporca_alignment_a6_cte_admission.md#缓冲窗口与共享存储的提前停止边界)已验证提交批数。
- [ ] E4 继续验证其他小批来源、复杂依赖下的资源峰值及更一般的公共祖先。
- [ ] E4 依赖第 3 项对应模式的准入与固定构造。先收敛重复聚合子计划，剩余适用域在第 5 项逐项核对。
- [x] E5 [整数交换](gporca_alignment_a5_6_expression_sharing.md#整数列加法的交换匹配)与[谓词推导](gporca_alignment_a5_6_expression_sharing.md#公共因子和等值传递)已验证，与第 4 项共用实际工作量，禁止重复扣除聚合、窗口已有复用。
- [ ] E6–E8 逐项验证算子内临时槽、跨算子计算位置和标量 Memo。按限定验收集决定实现或证据充分的退出，保留不确定项。

### 1. 探索生命周期与晚到绑定闭包

- [x] [待派发的晚到成员与在途组任务复用](gporca_alignment_a6_late_binding_barrier_resume.md)已分别通过 118、154 项定向验证。固定预算对照仍失败，下面的整体闭包和原预算要求保留。

- [x] [初始表达式探索复用已完成的孩子闭包](gporca_alignment_a6_expression_child_barrier.md)：所属组新增成员时初始表达式任务执行 4→3，受影响孩子仍等待探索，45 项定向及相邻检查通过。

- [x] [晚到绑定跨无关 Memo 修订继续收尾](gporca_alignment_a6_late_binding_barrier_resume.md)：局部交错的根任务执行 5→3，受影响孩子与全局依赖仍重验，44 项定向及相邻检查通过。

- [x] [统计历史的隐式来源实例](gporca_alignment_a6_statistics_history_identity.md)：失败返回/异常回滚后，CTE producer数字ID复用不能复用旧完成历史；补齐原始组、规范组及代表所属组birth。真实RED只读到7→GREEN重新读取9；包含新控制的110项通过，786项完整CBO为785通过/原Q16失败、0跳过。Q16图/成本保持，实际上下文工作增加1818；全局统计探索保护及完整依赖证明继续待办。
- [x] [查询级统计依赖证明与类型化历史](gporca_alignment_a6_statistics_dependency_handles.md)：查询服务持有精确图身份、回滚实例存活及隐式来源依赖，历史持有引用；移除规则层每绑定统计DFS。新增2项、相邻112项通过，完整788项为787通过/原Q16失败、0跳过。Q16九项图/成本保持，可选工作538765→498772、必需297563→300207；原300000两种剪枝、DISTINCT431及AVG38仍失败。全局探索保护保留，完整第1/2项仍开放。
- [x] [统计探索完成的来源依赖](gporca_alignment_a6_statistics_exploration_completion.md)：完整应用及Memo会话持有辅助来源、父子/成员闭包和查询作用域证明；CTE定义替换不能因旧producer仍存活而复用旧闭包。新控制3、相邻133通过，完整791项789通过/原Q16和历史SYSTEM SAMPLE失败、0跳过。Q16九项图/成本保持，可选减少6511、必需增加8311；原预算、DISTINCT431及AVG38未关闭。其余探索/归并/回滚/阶段与完整第1/2项继续审计。
- [x] [Memo回滚后的状态身份](gporca_alignment_a6_memo_revision_identity.md)：同数字版本不能复用被丢弃临时状态；统一任务/状态/请求身份并传递统计定义所有权，失败归并保留原请求合同保持。新反例两模式10处RED转绿，9项定向、135项相邻通过，完整792项791通过/原预算失败、0跳过；图/成本及工作计数保持。其他实例、活跃任务、全局消费者和完整第1/2项继续审计。
- [x] [物理配方回滚身份](gporca_alignment_a6_physical_revision_identity.md)：共同配方及provider缓存消费当前状态revision，拒绝已退出表达式的旧配方；实际两处RED转绿，23目标构建/3项定向/116项相邻通过。完整793项792通过/原预算失败、0跳过；九项图与工作量保持，原门和包装器前置生命周期等完整范围继续开放。

- [x] 初始变换 Job 排空后由 Group 补齐晚到绑定，已探索孩子不再重建 Expression Job；共享分派、全局规则/动态 Promise、孩子闭包、阶段和局部控制通过；有限空间的六种规则顺序/两入口与串行收敛结果相同。此项只关闭本切片，完整闭包、原预算及以下根因范围仍待验收。
- [x] Memo组维护逻辑依赖版本及反向父依赖，过滤性质保留无关插入前的事实；归并/同余规范化向祖先失效，取消清理父边，原始别名实例进入精确键以防ID复用。45项定向、14份公共SQL/五配置及独立14组/4变动点串行模型通过；完整CBO759通过/1个原Q16失败。只关闭[本生命周期切片](gporca_alignment_a6_group_property_lifetime.md)，统计提供者和其他完整合同仍开放。
- [x] [展开绑定的归并历史与共享坐标事实](gporca_alignment_a6_binding_history.md)：保留重复代表链并原子规范化历史，坐标恒等事实由Memo维护，多级链、部分归并后异常、停止重试及1/64列控制通过；73项相邻、完整CBO772通过/1个原Q16失败。Q16诊断542005、打印图/成本保持，仍比前纪元多17029工作。仅关闭此切片，以下完整生命周期与非恒等/opaque/阶段范围继续开放。
- [x] [应用依赖生命周期切片](gporca_alignment_a6_application_lifetime.md)：Memo区分局部成员与传递性质版本，应用签名按实际依赖复用，完成记录及绑定历史区分回滚实例；76项定向/相邻通过，完整CBO775通过/1个原Q16失败。Q16完整诊断542005→536947、九项打印图/成本对照保持；统计键、来源扫描、完整探索闭包与原预算仍开放。
- [x] [已排空 Group 跨无关修订收尾](gporca_alignment_a6_group_exploration_drain_completion.md)在原 Group 任务上核对成员局部完成证明，根任务执行 3→2，全局规则与可达孩子变化重验继续生效。87 项定向检查通过，Q16 九项诊断对照一致，原预算门继续开放。
- [x] [探索绑定历史按阶段隔离](gporca_alignment_a6_stage_binding_history.md)：第二阶段重新检查实际绑定，历史归并和同阶段恢复保留完成记录。95 项定向及相邻检查通过，Q16 九项诊断对照一致，原预算门仍开放。
- [x] [归并后的输入根算子类型](gporca_alignment_a6_opaque_region_root_type.md)：保留历史观察，归并换类型时补齐绑定与候选，同类型继续复用。86 项定向及相邻检查通过；完整别名范围和原预算门继续开放。
- [x] [阶段预算下复用探索闭包](gporca_alignment_a6_late_binding_barrier_resume.md#阶段预算下的探索复用)。有规则的受限阶段在无关插入后保留已完成的孩子闭包，耗尽额度后可恢复。195 项定向及相邻检查通过，原 Q16 预算门继续开放。
- [x] [根规则匹配在阶段额度停止后继续扫描](gporca_alignment_a6_late_binding_barrier_resume.md#根规则匹配按已检查范围恢复)，保留已检查规则和位置，当前表达式仍独立复核应用历史及动态条件。
- [x] [已匹配规则的派发和补齐按任务位置恢复](gporca_alignment_a6_late_binding_barrier_resume.md#已匹配规则的派发与补齐恢复)，同一 Memo 修订下继续处理尚未完成的规则，修订变化后重验。
- [x] [宽输入和多成员组的探索依赖分段派发](gporca_alignment_a6_late_binding_barrier_resume.md#探索依赖的分段派发)，在同一 Memo 修订内保留已派发位置和已收集的晚到成员。
- [x] [局部探索证明跨预算恢复](gporca_alignment_a6_late_binding_barrier_resume.md#局部探索证明的汇总与验证)，分段汇总孩子与成员依赖，并按逻辑性质版本继续验证已发布的证明。
- [x] [派发与执行复用规则应用预检](gporca_alignment_a6_late_binding_barrier_resume.md#派发与执行之间的规则应用预检)，在 Memo 和查询内应用历史版本一致时复用未完成的判定。
- [x] [任务依赖环检查只遍历仍有可能成环的分支](gporca_alignment_a6_late_binding_barrier_resume.md#任务依赖环检查的遍历边界)，保留每次加边的额度检查，跳过到不了活跃目标的已完成路径。
- [x] [单个绑定游标按匹配和输出位置恢复](gporca_alignment_a6_late_binding_barrier_resume.md#绑定游标的分段匹配与输出)，预算中断后继续展开宽模式、枚举孩子和构造完整绑定。
- [x] [同一探索阶段内的规则应用恢复](gporca_alignment_a6_late_binding_barrier_resume.md#调度任务保管未完成的规则应用)，初始及晚到任务保留枚举进度和待发布候选。单个绑定内部的生成仍以该绑定为重试单位。
- [x] [候选发布跨额度暂停恢复](gporca_alignment_a6_late_binding_barrier_resume.md#候选发布跨阶段额度暂停恢复)，保留候选队列和插入工作量，多节点候选仍以一次 Memo 事务发布。
- [x] [单个绑定按输入位置继续读取依赖](gporca_alignment_a6_late_binding_barrier_resume.md#单个绑定按输入位置继续读取依赖)，保留已完成节点和依赖前缀，按原格式完成历史键。
- [x] [绑定历史跨预算归并](gporca_alignment_a6_late_binding_barrier_resume.md#绑定历史跨预算归并)，在同一 Memo 修订继续重建历史，整表校验完成后发布。
- [x] [单份过滤依赖证明跨预算恢复](gporca_alignment_a6_late_binding_barrier_resume.md#单份过滤依赖证明跨预算恢复)，交错请求保留各自的成员及孩子读取位置，仅发布完整依赖键。
- [x] [单份统计依赖证明跨预算构建](gporca_alignment_a6_late_binding_barrier_resume.md#单份统计依赖证明跨预算构建)，分段读取逻辑输入、输出槽和 CTE 定义，保留完整证明发布及来源检查。
- [x] [已发布统计证明跨预算重验](gporca_alignment_a6_late_binding_barrier_resume.md#已发布统计证明跨预算重验)，存活检查和缓存辅助来源验证各自继续未完成位置，按性质纪元保护发布。
- [x] [探索完成任务分段汇总统计来源](gporca_alignment_a6_late_binding_barrier_resume.md#探索完成任务分段汇总统计来源)，保留当前规则和辅助来源位置，汇总完毕后登记探索闭包。
- [x] [单条规则的应用检查点分段重验](gporca_alignment_a6_late_binding_barrier_resume.md#单条规则的应用检查点分段重验)，按组、槽、成员和证明位置恢复，整键验证后更新完成状态。
- [x] [初始 Job 和晚到绑定收尾](gporca_alignment_a6_group_exploration_completion.md#验证结果与生命周期复核)。对照 `CJobGroupExploration`、`CJobGroupExpressionExploration` 和 `CEngine::FinalizeExploration/CompleteExplorationBindings`，按新增成员、归并和性质依赖补齐探索，无关插入保留已完成的局部孩子闭包。
- [x] [逻辑成员逐个访问和恢复](gporca_alignment_a6_group_exploration_completion.md#逻辑成员逐个访问和恢复)。绑定、探索、实现及应用检查点统一按成员位置继续，跳过物理成员及全组别名计入预算。
- [x] [实现与优化任务的物理成员遍历](gporca_alignment_a6_group_exploration_completion.md#实现与优化任务的物理成员遍历)覆盖叶子模板复查、过期模板跳过、单单位恢复和高低优先级派发。
- [x] [退役父节点的未展开输入](gporca_alignment_a6_binding_history.md#退役父节点的未展开输入)。布局与区域规则已覆盖同坐标、双反转、不同绑定和排序规则、阶段隔离与物理定价。
- [x] [未命中统计边界的绑定历史](gporca_alignment_a6_binding_history.md#未命中统计边界的绑定历史)。未读统计的边沿用布局校验，实际读取统计与过滤性质的别名保留独立检查。
- [x] [连续退役后恢复原输入](gporca_alignment_a6_binding_history.md#连续退役后恢复原输入)。在两次归并之间实际执行规则，核对恢复原列绑定、列序及排序规则时的历史复用。
- [x] [双输入交错归并与统计证明](gporca_alignment_a6_binding_history.md#双输入交错归并与统计证明)。按输入边区分统计读取，核对左右顺序、不同归并顺序、过滤性质和单单位恢复。
- [x] [动态过滤输入与隐式统计来源](gporca_alignment_a6_binding_history.md#动态过滤输入与隐式统计来源)。消费端父组版本不变时，生产者归并仍能重选过滤输入并发布新候选。
- [x] [按源码核对表复核探索闭包与候选成本图](gporca_alignment_a6_exploration_lifecycle_audit.md#恢复后的闭包复核)；保留动态 Promise/MEMO_VERSION 重试、有根可达范围、孩子闭包、失活表达式退出、局部停止/取消/恢复及实现/统计版本保护。不能仅删除全局版本检查或改事件名字来通过测试。
- [x] [按发布顺序独立检查剪枝依据](gporca_alignment_a6_late_binding_barrier_resume.md#按发布顺序独立检查剪枝依据)。手工枚举和 Join 要求实际剪枝，公共成本图逐条核对已剪候选。
- [x] [宽 AVG 交错发布后的物理成本图](gporca_alignment_a6_late_binding_barrier_resume.md#宽-avg-交错发布后的物理成本图)。单步及连续探索后对照剪枝开关、逐条成本重算与胜者重放。
- [x] [聚合列统计证明的单步恢复](gporca_alignment_a6_late_binding_barrier_resume.md#聚合列统计证明的单步恢复)。验证宽别名的非空证明、候选和生成工作量。
- [x] [压缩物化规则的合法性恢复](gporca_alignment_a6_late_binding_barrier_resume.md#压缩物化规则的合法性恢复)。核对三条规则在 1、7、64 单位调度与连续调度下的生成工作及候选。
- [x] [TopN 投影链的合法性恢复](gporca_alignment_a6_late_binding_barrier_resume.md#topn-投影链的合法性恢复)。检查 1、7 单位调度的生成工作、输出计划和拒绝路径。
- [x] [双输入候选进入物理竞争](gporca_alignment_a6_late_binding_barrier_resume.md#双输入候选进入物理竞争)完成受控双输入的晚到成员、归并、串行闭包和成本对照。
- [x] [四种连接图的闭包与定价](gporca_alignment_a6_late_binding_barrier_resume.md#四种连接图的闭包与定价)。覆盖三表链、四表链、星形、环形的逻辑树、两种物理实现、阶段恢复和固定根回放。
- [x] [连接上方的聚合与排序闭包](gporca_alignment_a6_late_binding_barrier_resume.md#连接上方的聚合与排序闭包)。比较连续、分段及切换阶段的成本图，逐行回放两种排序根。
- [x] [聚合上方的双向窗口与排序](gporca_alignment_a6_late_binding_barrier_resume.md#聚合上方的双向窗口与排序)已核对三表链、双向窗口、两种排序根和剪枝开关下的成本图与固定执行。
- [x] [双向窗口生产者与保留重复行的集合运算](gporca_alignment_a6_late_binding_barrier_resume.md#双向窗口生产者与保留重复行的集合运算)。覆盖两类集合运算的生产者绑定、输入分组、下界和固定执行。
- [x] [连接聚合的双分支共享](gporca_alignment_a6_late_binding_barrier_resume.md#连接聚合的双分支共享)已核对两路 CTE 读取的生产者与统计快照、分段搜索、剪枝和两种交付策略的固定执行。
- [x] [Q16 产品候选图与成本重算](gporca_alignment_a6_q16_physical_work_attribution.md#q16-产品候选图与成本重算)。原额度两种模式与宽预算关闭剪枝的 1274 条记录逐条对照，另用确有剪枝的四实现用例核对下界。
- [x] [固定子成本与剪枝下界的分段恢复](gporca_alignment_a6_q16_physical_work_attribution.md#固定子成本与剪枝下界的分段恢复)核对逐子输入暂停、下界复用及可剪与不可剪候选的定价。
- [x] [成本计算中的中断与发布](gporca_alignment_a6_q16_physical_work_attribution.md#成本计算中的中断与发布)核对宽输入轮询、取消不发布、阶段超时后只发布一次。
- [x] [可选子计划的初始定价](gporca_alignment_a6_q16_physical_work_attribution.md#可选子计划的初始定价)核对阶段期限、子上下文可见性和原成本记录的恢复。
- [ ] 保留已有生命周期 RED→GREEN 切片和 AVG 第 38 行原门。双候选已核实，#5/#9 继续复核计划选择及原文件。[原 Q16 300000 预算两种剪枝模式已通过](gporca_alignment_a6_q16_physical_work_attribution.md#复用子组的列校验与输出收集)。分派缓存、完成检查点的局部收益不代替本项关闭。见[源码核对](gporca_alignment_a6_exploration_lifecycle_audit.md)。

### 2. 最高优先：减轻原生适配层，统一 Memo 表达式/性质读取

- [x] [无分组聚合候选的阶段恢复](gporca_alignment_a6_cte_admission.md#无分组聚合候选的阶段恢复)在两种剪枝配置下比较 2、17、48 单位和串行的成本、生成工作量及各上下文候选记录数。
- [x] [DISTINCT 与分组聚合的阶段恢复](gporca_alignment_a6_cte_admission.md#distinct-与分组聚合的阶段恢复)。五种查询覆盖哈希布局、去重回放、分组键请求和紧凑哈希定价。
- [x] [嵌套键宽度与多线程行组统计](gporca_alignment_a6_cte_admission.md#嵌套键宽度与多线程行组统计)。核对嵌套 DISTINCT 回放宽度、重叠行组的状态副本及阶段用量。
- [x] [事务内行组与聚合状态回调](gporca_alignment_a6_cte_admission.md#事务内行组与聚合状态回调)。按选定输入核对状态大小、分区快照枚举次数、锁释放、中断和重试。

- [x] [列生命周期的别名槽位合成](gporca_alignment_a6_late_binding_barrier_resume.md#列生命周期的别名槽位合成)复用 Memo 槽位映射，逐列计入预算。核对 2 列和 65 列反序输入的类型、排序规则及候选发布次数。

- [x] [列裁剪复用未改动的展开分支](gporca_alignment_a6_column_lifetime_candidates.md#未改变的展开分支)（`4d66dc0dc5a`）。原生规则只提交变化路径，候选生成期间未变分支绑定复制为零。152 项定向及相邻检查通过，Memo 登记成本和完整适配层改造仍开放。

- [x] [聚合和 Window 按 Memo 列依赖准备函数统计](gporca_alignment_a6_local_stat_columns.md)只为表达式读到的槽取得统计副本。64 列场景消除 63 个未用列带来的额外生成单位，48 项定向及相邻检查通过。

当前[物理候选工作归因](gporca_alignment_a6_q16_physical_work_attribution.md)以完整诊断和两种原预算截断区分探索适配、物理准备与定价收尾的工作。第 2 项优先推进已量化的物理布局和固定子成本输入，继续保留过滤与列生命周期的证据和门。

- [x] [原生片段复用已解析的子布局](gporca_alignment_a6_q16_physical_work_attribution.md#原生片段的类型与输出绑定读取)，自底向上只解析本节点，并将已选输出绑定随复制结果交给父节点。

- [x] [原生改写片段按节点身份查找边界](gporca_alignment_a6_q16_physical_work_attribution.md#原生改写片段按节点身份查找边界)。直接登记并读取片段边界及分区估计，16 输入候选在 34 个生成单位内完成捕获。Q16 完整诊断少用 488 个可选工作单位，181 项定向及相邻测试通过。

- [x] [固定子计划定价只复制关系统计](gporca_alignment_a6_q16_physical_work_attribution.md#固定子计划定价的关系统计读取)。聚合 FILTER、DISTINCT 与关联 MARK 读取已选孩子的关系域，保持换序别名、唯一键坐标和统计快照隔离。

- [x] [派生阶段接管固定子计划统计](gporca_alignment_a6_q16_physical_work_attribution.md#派生阶段接管固定子计划统计)。复用已重映射的统计坐标，Q16 完整诊断少复制 1802 个视图，少写入 7557 个绑定。71 项定向及相邻测试通过。

- [x] [固定计划派生复用冻结列统计](gporca_alignment_a6_q16_physical_work_attribution.md#固定计划派生复用冻结列统计)。普通孩子和固定 CTE 生产者复用只读列统计，关系统计保留独立所有权。Q16 完整诊断少复制 6053 次原生列统计对象，71 项定向及相邻测试通过。

- [x] [物理候选按请求槽位校验](gporca_alignment_a6_native_request_output_slots.md)：只读请求列及原生分布、重扫能力，64 列场景单列请求至少少 63 个生成单位，69 项定向及相邻检查通过。

- [x] [ROW_NUMBER 扫描候选只构造一次](gporca_alignment_a6_row_number_single_capture.md)：封存原生候选，核对窗口与扫描实例和目标槽映射；拒绝错误同类型置换，保留合法别名。146 项定向及相邻检查通过。

- [x] [TopKey 候选只执行一次原生改写](gporca_alignment_a6_top_key_single_capture.md)：工厂封存唯一候选，Memo 核验来源、输入、输出映射和剪枝器。聚合参数绑定数据复制 4→2，141 项定向及相邻检查通过。

- [x] [范围分区只读输入](gporca_alignment_a6_partition_read_handle.md)：共享原生范围算法与Memo表达式句柄读取，去掉元数据准备的绑定树复制；真实复制RED1→0，普通/换序别名与回调控制通过。69项定向、原生快速4项/慢1项通过，冻结785项完整CBO为783通过/原Q16及历史SYSTEM SAMPLE两项失败、0跳过。Q16九项图/成本对照及工作数保持，原门、其余适配与完整第1–6项继续开放。

- [x] [规则查询级统计服务](gporca_alignment_a6_rule_statistics_service.md)：规则上下文读取查询服务，生产复用物理候选/搜索的既有实例，独立会话按需持有；压缩、分区、CTE键不再逐绑定建服务。4项新控制、111项相邻通过，784项分批为783通过/1个原Q16失败；必需工作减少31993，选定统计隔离与过期/外部实例拒绝保持，下述图遍历及完整职责仍开放。

- [x] [来源登记索引及发布边界](gporca_alignment_a6_source_registry.md)：实际来源由Memo插入/回滚维护，CTE producer别名按实例检查；归并恢复通知临时读者，登记回调修改Memo时拒绝发布。4项新控制、93项相邻通过，780项分批结果779通过/1个原Q16失败。必需工作受控对照减少12252；每绑定统计键和下述完整职责仍开放。

- [x] [组输出布局读取切片](gporca_alignment_a6_output_layout.md)：Memo统一提供当前代表类型/collation、原始绑定和别名排列，原生准备及性质句柄已迁移；实际复制和映射仍计费。20项定向、37项原生相邻通过，Q16诊断535805→524976、九项打印图/成本对照保持。完整CBO769通过/2失败，原Q16及历史SYSTEM SAMPLE不一致保留；仅关闭两处逻辑布局迁移，不关闭以下完整职责。
- [x] [固定子布局按槽位读取](gporca_alignment_a6_projection_omission_cost.md#固定子布局按槽位读取)，物理候选复用选中孩子的布局及 Memo 别名映射，去除逐候选的中间位置数组。

- [x] [只读保证谓词接口切片](gporca_alignment_a6_memo_property_handle.md)：Memo表达式句柄借用冻结算子及组/孩子布局，与原生树共享保证谓词算法；删除已替代的ExpressionFragment树与缓存。冷读取复制1→0，性质14项、原生37项通过，完整CBO768通过/1个原Q16失败；不关闭以下完整接口职责。

- [x] 局部函数统计消费显式绑定/类型/列统计/行数，候选准备和分组统计移除对应Binder/Optimizer与空表载体；Window按冻结布局解析，原生统计规则使用局部入口，候选递归接入同一工作预算。112项定向、原生及公共SQL/五配置通过，完整CBO754通过/1个原Q16失败；只关闭[此接口切片](gporca_alignment_a5_native_function_metadata.md)，以下完整职责与适配范围仍开放。
- [x] [统计依赖的别名映射和输入登记](gporca_alignment_a6_statistics_dependency_handles.md#统计依赖的别名映射和输入登记)按列和输入边恢复，65 列反序与 65 路 UNION 对照串行工作量，39 项定向和相邻测试通过。

- [x] [规则检查点与统计服务共用槽位预算](gporca_alignment_a6_statistics_dependency_handles.md#规则检查点与统计服务共用槽位预算)。原序按路径收费，反序恢复合成及签名登记，连续读取和失败匹配对照通过。

- [x] [过滤性质按成员和槽位恢复](gporca_alignment_a6_memo_property_handle.md#过滤性质按成员和槽位恢复)。依赖、改写安全、蕴含和保证谓词统一读取逻辑成员，核对换序别名、提前命中和阶段工作量。

- [x] [相关 MARK 的分组与状态定价恢复](gporca_alignment_a6_memo_property_handle.md#相关 MARK 的分组与状态定价恢复)。保留固定构建端的分组估计和聚合对象，切换输入时重新推导。
- [x] [集合运算按固定布局恢复定价](gporca_alignment_a6_memo_property_handle.md#集合运算按固定布局恢复定价)。复用绑定类型确定的窗口描述，按选中孩子刷新行数和输入工作量。
- [x] [分阶段扫描与普通过滤的定价恢复](gporca_alignment_a6_memo_property_handle.md#分阶段扫描与普通过滤的定价恢复)。统一固定子计划校验和参数注册，复用输入绑定索引。
- [x] [采样候选与选中输入树的分段恢复](gporca_alignment_a6_memo_property_handle.md#采样候选与选中输入树的分段恢复)。复用布局、注册及固定子计划定价流程，保留实际采样率统计。
- [x] [受限去重的候选和定价恢复](gporca_alignment_a6_memo_property_handle.md#受限去重的候选和定价恢复)。复用公共候选完成流程和固定子计划统计校验，覆盖中断恢复和失效。
- [x] [物理候选按需读取输入绑定](gporca_alignment_a6_memo_property_handle.md#物理候选按需读取输入绑定)。复用统计和列生命周期的首槽索引，验证宽输入、重复投影、长短字符串统计和分段恢复。

- [x] [物理候选的按需成员读取](gporca_alignment_a6_memo_property_handle.md#物理候选的按需成员读取)。统一可暂停和必需工作对逻辑成员及跳过的物理实现的计数，保留版本失效与提前命中。
- [x] [共享连接根的标量性质与分段预算](gporca_alignment_a5_6_expression_sharing.md#共享连接根的标量性质与分段预算)。验证连接条件按根及节点分段恢复，移除重复屏障遍历。
- [x] [共享聚合的输入布局和标量性质](gporca_alignment_a5_6_expression_sharing.md#共享聚合的输入布局和标量性质)。逐槽核对分支输出，在实际读取表达式根和节点时消耗生成预算。
- [x] [统计快照与搜索请求的布局校验](gporca_alignment_a6_output_layout.md#统计快照与搜索请求的布局校验)已核对同序和反序归并、排序规则、列统计类型和原始绑定，保留来源诊断。
- [x] [按槽位恢复组输出布局](gporca_alignment_a6_output_layout.md#按槽位恢复组输出布局)统一孩子及未展开输入的布局读取，核对反序和反序抵消时的工作量与列坐标。
- [x] [过滤性质共享组输出布局](gporca_alignment_a6_output_layout.md#过滤性质共享组输出布局)已验证重复请求、换序和暂停恢复，区分借用布局有效期与组性质有效期。
- [x] Join 绑定片段的统一准备与恢复上限（2026-12-20，基线 e69a491f22d）。
  核对 NativeJoinEnumeration、NativeRuleFragment、MemoExpressionHandle 与现有 cbo_fragments 对照。
  Join 枚举的原生图需要可变片段和跨暂停存活的输入，沿用 ResumeBindingCopy，删除按 emit.CanResumeBatch 分开的直接复制分支。
  CanResumeBatch 仅决定生成器能否保存进度。直接 CopyBinding 仍用于独立的测试对照。
  暂停后将节点上限从 64 缩至 1，旧实现沿用原额度，cbo_join_copy_resume 在期望异常处失败。
  现在校验实际节点和深度上限，拒绝两种变化后可按原参数继续。Linux reldebug 单任务构建，136 项通过，
  0 跳过，最高 76°C。覆盖别名归并、布局、Join 闭包、Q16 和相邻接口，未跑全量。
- [x] 输出别名与声明成员分离（2026-12-20，验证基线 2e511d31006）。
  原 cbo_alias_interning 在父投影遇到只保存原始列名的别名组时抛出 Memo group has no representative，90 项中 1 项失败。
  对照 Memo::InsertGroupExpression、GetOutputLayout、MemoExpressionHandle::Attach 与共享扫描的声明身份要求，
  复用现有组及代表字段。TryGetOriginalRepresentativeExpressionId 允许仅布局别名没有声明成员，
  不用归并后的代表假冒原始声明。无效组和损坏的代表仍报错。共享规则不能据此证明原始路径，普通候选保留。
  取消后重试验证别名列号、规范代表和严格访问拒绝。Linux reldebug 单任务重建，检查 22 个依赖公共头的对象、
  命令和时间戳。含原失败、共享路径和 Q16 成本图的 131 项通过，0 跳过，最高 81°C。未跑全量。
- [x] 组事实与固定统计来源复核。MemoExpressionHandle 校验逻辑属性版本和列布局，NativeFilterProperties 读取组布局，
  原生过滤改写只在可变片段上执行。GetPlanStatisticsSnapshot 复用代表扫描时排除外部人口和分区估计，
  一元算子复用要求同服务的规范孩子。CostContext 检查阶段、统计版本和坐标后发布 current/baseline，
  FinalizePlanCost 按选定孩子替换准备阶段的代表输入，投影和聚合再用实际孩子定价。
  已核对 cbo_rule_statistics_service、cbo_plan_statistics、cbo_cost_statistics、cbo_input_contexts 等，
  包括基线成功后当前统计失败不得发布半对快照。
- [x] [局部准备与全区域列生命周期对照](gporca_alignment_a6_column_locality.md#局部准备与全区域列生命周期对照)。核实 `CBinding`/`PatternLeaf`、`CExpressionHandle` 和逻辑性质/统计派生的职责：局部算子消费组引用、输出布局、统计及求值性质，清楚区分 group 事实与固定 CostContext 的 current/baseline。
- [x] 改造过滤、列生命周期及函数/成本准备的原生接口，复用 DuckDB 算法与选中物理参数，减少每绑定复制片段、重建 Binder/Optimizer/StatisticsPropagator 和重新捕获的工作。明确真正需复制的可变节点与 opaque 输入边界，不复制第二套 SQL 语义。
- [ ] 随 #6/#8 在完整候选域下对照原生准备与 Memo 局部变换闭包，覆盖别名/布局/collation、NULL 扩展、volatile/副作用、求值身份、预算和异常恢复；移除已被替代的往返适配及构建引用。现有只读片段缓存、依赖 DAG、恒等映射跳过仅证明对应切片，不能关闭本项。

### 3. 高优先：CTE/共享输入模式贯穿定价、准入与构造

- [x] [直接消费与混合读取](gporca_alignment_a5_6_expression_sharing.md#直接消费与混合读取)在同一输入上对照固定物化与自适应双消费者，验证独立过滤、整批读取及重复执行。
- [x] [定长交换复制量](gporca_alignment_a5_6_expression_sharing.md#定长交换复制量)核对双直接、单缓冲、双缓冲、直接加缓冲和缓冲加物化的交换写入。
- [x] [可空字符串的交换与驻留采样](gporca_alignment_a5_6_expression_sharing.md#可空字符串的交换与驻留采样)核对非内联字符串复制、两批前缀、固定重放及结果释放后的列存储。
- [x] [等长可空字符串堆定价](gporca_alignment_a6_cte_admission.md#等长可空字符串堆定价)验证固定与自适应的工作表预留，保留完整扫描来源检查和估计标记。
- [x] [直接聚合的共享输入定价](gporca_alignment_a6_cte_admission.md#直接聚合的共享输入定价)在已选物理分支上识别全直接消费，保留自适应条件内存和剪枝下界。

- [x] [嵌套 CTE 的初始计划与排序回推](gporca_alignment_a6_cte_admission.md#嵌套-cte-的初始计划与排序回推)。按已选生产者复用安全检查，验证普通准入下的初始计划、可选模式竞争和低内存回退。
- [x] [深层 CTE 连续延迟准入](gporca_alignment_a6_cte_admission.md#连续延迟准入的嵌套种子)已核对三档内存上限的初始上下文增长、固定树执行及两层物化竞争，保留严格内存及来源要求。
- [x] [物化 CTE 的首块预留](gporca_alignment_a6_cte_admission.md#物化-cte-的首块预留)。固定物化和自适应模式把同一 BufferManager 的块分配分别计入必需和条件内存，空生产者保留零预留。
- [x] [有序物化的留存块计量](gporca_alignment_a6_cte_admission.md#有序物化的留存块计量)。按唯一分配器计量三个扫描批次，在固定根回放中用缓冲池实际留存校验。
- [x] [按有效载荷计算物化块数](gporca_alignment_a6_cte_admission.md#按有效载荷计算物化块数)。定价按实际分配块进位，双块回放按 524,288 字节准入，少 1 字节拒绝。71 项定向及相邻测试通过。
- [x] [定长向量和有效位的块容量](gporca_alignment_a6_cte_admission.md#定长向量和有效位的块容量)。修复部分填充向量跨块时严格准入少计一块的问题，验证单列、混合列及自适应回退。
- [x] [按列向量跨块追加](gporca_alignment_a6_cte_admission.md#按列向量跨块追加)。用单分配器逐向量对照替代整批容量近似，验证两列误拒和宽批次少计。
- [x] [字符串描述符和外置数据](gporca_alignment_a6_cte_admission.md#字符串描述符和外置数据)。核对内联边界两侧及[等长字符串的跨块分配](gporca_alignment_a6_cte_admission.md#等长字符串的跨块分配)和[单条超块的独占分配](gporca_alignment_a6_cte_admission.md#单条超块的独占分配)的物化块数和自适应条件峰值，保留变长估计标记。
- [x] [固定构造校验选中的 CTE 策略](gporca_alignment_a6_cte_admission.md#固定计划校验选中的-cte-策略)。在依赖回调前拒绝物理实现标识与冻结策略错配，原生构造直接消费策略枚举。52 项定向及相邻测试通过。
- [x] [短前缀缓冲与混合交付定价](gporca_alignment_a6_cte_admission.md#短前缀缓冲与混合交付定价)。单线程对照单缓冲、双缓冲、直接加缓冲及缓冲加物化的写入，核对条件峰值模型与阶段恢复。

- [x] [长前缀与常量偏移的缓冲交付](gporca_alignment_a6_cte_admission.md#长前缀与常量偏移的缓冲交付)。单线程 64 次固定回放核对累计追加批次和工作表，分开计算累计复制和单轮峰值。

- [x] [小批交叉连接的交付与候选保留](gporca_alignment_a6_cte_admission.md#小批交叉连接的交付与候选保留)。按选中孩子的交付批量计算投影和交换成本，验证父计划反转孩子排名时的候选保留。
- [x] [流式 LIMIT 与 UNION ALL 的交付批量](gporca_alignment_a6_cte_admission.md#流式-limit-与-union-all-的交付批量)核对六种固定计划、分段恢复及相同批量的首分支长度反转父级排名。
- [x] [跨越首条生产流水线的长前缀](gporca_alignment_a6_cte_admission.md#跨越首条生产流水线的长前缀)已核对两种首分支长度、五个消费位置、单缓冲和混合读取。
- [x] [多分支流水线的交付成本](gporca_alignment_a6_cte_admission.md#多分支流水线的交付成本)已核对后续分支的换批、分段恢复及首分支相同但父级排名反转的剪枝对照。
- [x] [首批偏移与缓冲前缀](gporca_alignment_a6_cte_admission.md#首批偏移与缓冲前缀)已核对直接、跨分支、分支内及嵌套 OFFSET 的交付量和候选保留。

- [x] [嵌套聚合的直接交付与留出准入](gporca_alignment_a6_cte_admission.md#嵌套聚合的直接交付与留出准入)。修复重复聚合边界上的读者识别。
- [x] [独立分组留出](gporca_alignment_a6_cte_admission.md#固定分组输入的验收)与[本地峰值复验](gporca_alignment_a6_cte_admission.md#固定分组输入的峰值复验)。仅全部读者满足固定直接交付合同时免除回退预留。
- [x] [双分组中断恢复](gporca_alignment.md#4-双分组直接交付中断恢复)和[双连接模式共存](gporca_alignment_a6_cte_admission.md#固定分组与混合自连接并发)。源内和外部取消后缩短输入，检查旧组退出。并发采样只支持交付与释放结论。
- [x] [递归步骤内重扫](gporca_alignment.md#4-递归步骤内重扫)。验证物化工作表多批次探测与单次生产，保留通用重扫属性限制。
- [x] [调度回退与峰值复核](gporca_alignment_a6_cte_admission.md#调度回退与峰值复核)。其余自适应模式保留条件预留，严格并发上界及 H>1 随 #9 核对。
- [ ] 参考 `CPhysicalCTEProducer::FMaterialize` 与 `CCostModelGPDB::CostCTEProducer` 的明确物理模式职责，在 DuckDB 中表达流式共享、缓冲、物化和重复执行的适用条件、重扫要求、执行次数、读写量及资源生命周期。
- [ ] 候选、要求/派生属性、成本输入、资源准入和最终固定构造消费同一模式合同；自适应执行分清必需/条件内存与对应成本，不统一按完整物化估价，也不绕过硬内存约束。
- [ ] 复用[条件内存排名修复](gporca_alignment_a6_cte_admission.md)，不重新定位已修复的比较错误；用留出样本、消费者阻塞/取消/重扫及实际峰值关闭剩余模式与资源估价缺口。单次执行成功不等于峰值边界证明，A5.4 已验收的基础 CTE 流程保持关闭。

### 4. 高优先：聚合/标量执行工作量模型

- [x] [完美哈希聚合复用已传播的分组键范围](gporca_alignment_a6_aggregate_dense_range_reuse.md)：稳定直接键消费已传播的当前或选中子统计，关闭传播或存在分组集合修饰时保留原始范围路径，45 项定向及相邻检查通过。
- [x] [聚合投影的列引用和定长常量按批计价](gporca_alignment_a6_aggregate_projection_work.md#列引用和定长常量按批计价)，复用原生槽位规则，保留 FILTER 和 DISTINCT 的按行工作。
- [x] [分区聚合的基础状态初始化与合并计价](gporca_alignment_a6_grouped_aggregate_state_work.md#分区聚合的初始化与合并工作)，按输出组估计补齐每组首份局部状态和全局状态的工作。
- [x] [无分组聚合的状态初始化](gporca_alignment_a6_ungrouped_aggregate_state_work.md#无分组聚合的状态初始化)。区分全局、局部 sink 与 DISTINCT 回放的初始化，普通和混合固定计划分别验证 2 次和 6 次。77 项定向及相邻测试通过。
- [x] [普通哈希聚合的外部归并计价](gporca_alignment_a6_hash_aggregate_runtime_work.md#外部归并的键查找与状态工作)，分开估价归并键查找、重复状态合并与显式导出后的初始化。
- [x] [原生扫描的有界分区统计](gporca_alignment_a6_hash_aggregate_runtime_work.md#原生扫描的有界分区统计)，提供常驻归并估价需要的扫描统计入口。
- [x] [常驻归并消费所选扫描的分区范围](gporca_alignment_a6_hash_aggregate_runtime_work.md#常驻归并的局部状态行数)，为单整数键拆分键查找和重复状态工作。
- [x] [普通哈希聚合的首批归并成本](gporca_alignment_a6_hash_aggregate_runtime_work.md#首批输出前的归并工作)，单独计入首个产出分区的键查找、状态导入、合并和结果终结。
- [x] [显式状态导出复用所选扫描的分区范围](gporca_alignment_a6_hash_aggregate_runtime_work.md#显式状态导出的局部状态行数)，用同一局部状态行数估计导入、键查找和重复状态合并。

- [x] [按选中输入批量计算聚合工作](gporca_alignment_a5_limited_distinct.md#按选中输入批量计算聚合工作)。普通聚合和受限 DISTINCT 共用选中输入的批量，分开计算每批投影和逐行哈希，保留容量上界。
- [x] [切片输入的聚合批数](gporca_alignment_a5_limited_distinct.md#切片输入的聚合批数)已核对分组键投影工作、受限停止估算及两种 SQL 输入的执行剖析。
- [ ] 参考本地 `AggregateExtraCost`、`AggregateUpdateWork` 和聚合阶段工作描述，从选中物理参数分别描述参数/FILTER 求值、raw update、combine、finalize、DISTINCT 去重及输出投影；保留已完成的去重表/内部读取/状态内存修复。
- [ ] 用函数能力、类型与执行机制建立通用工作量参数，减少按表达式节点数乘行数的粗代理；参数在 DuckDB 固定候选上校准，不直接搬 GPDB 系数，不针对 SQL 或原计划断言强选方案。
- [ ] 联动 Task 10 的平衡重放、留出、偏斜及资源测量，验证完整产品选择；原 DISTINCT 文件已通过，[AVG 原文件及 12 处计划断言复验](gporca_alignment_a5_avg_sum_cost_audit.md#聚合工作量及原门复核)仍失败，保留原门。已有 AVG 证据只证明候选已定价/执行正确，不证明共享必然更快。

### 5. 全族、规则与入口的原有剩余范围

- [ ] 依主覆盖矩阵迁完 Join、Aggregate、Order/TopN、SetOp、Window、Sample、TopKey，以及相关/CTE/递归/共享状态和原生扩展/特殊入口的既定能力；逐项消费所需合同，不按单个成功 SQL 关闭一族。
- [ ] 核对全部规则与后处理成本依赖、完整函数/类型/策略、发生身份/列映射/volatile 与副作用、绑定/求值/资源恢复；其余候选准备和预算路径保留完整合法候选域，未完成门保持活跃。
- [ ] 随每个替代 slice 移除旧适配、接口与构建引用；全部族、规则和入口的验收证据匹配当前源码后才关闭 A5。清理随前四项实施，不拖到 A7。

### 已完成切片与历史诊断

以下文字保留各自纪元；其中“下一步”、待完成组合或通过数不改变以上执行顺序及主清单当前状态。无分组 DISTINCT 后续准入排名已由[CTE 准入切片](gporca_alignment_a6_cte_admission.md)修复，剩余模式/留出问题归第 3 项。

> [Memo 输入性质与局部过滤检查点](gporca_alignment_a6_filter_memo_locality.md)已实现局部绑定、有限等价别名与较早驻留组复用，修复重复投影拆分及阶段种子成本回退。27项原生过滤、53项相邻控制、公共SQL默认/五配置及额外原生SQL通过；完整CBO **721通过/1个已知Q16失败、0跳过**。原CBO DISTINCT现为 **21通过/2失败**，新增过滤计划误排名已定位到被原生构造省略的恒等投影仍计价，优先继续修复；AVG、全族迁移及A5/A6仍开放。


[无分组 DISTINCT 工作量/状态切片](gporca_alignment_a6_ungrouped_distinct_work.md)已通过实际 RED→GREEN、八组合固定重放、12 项定向、三种配置及完整 CBO 698/698（0 跳过）。限定聚合搜索中的两组低基数共享成本已低于原始，但完整产品仍报告完成并返回原始；优先核对候选准入、阶段及父组恢复差异。原 DISTINCT 22 通过/1 个计划失败及 AVG 门继续保留，不关闭 A5/A6。

前一轮[八组聚合实测](gporca_alignment_a5_aggregate_ranking_v2.md)保留 1040 次固定执行、896 次计时及两组低基数 DISTINCT 误排名证据；本轮工作量修复与联合流程诊断见上段，原测量纪元不改写。

前一轮[六组聚合实测](gporca_alignment_a5_aggregate_ranking.md)的 780 次固定执行及 672 次计时均未分辨排名；更大输入的后续证据见上段。该历史结果不关闭原小夹具计划门。

[分组输出统计与压缩子组边界](gporca_alignment_a5_group_metadata.md)已验证：复用原生分组键 metadata，正确保留外部/本地作用域与 grouping-set NULL；压缩变换保留原输入子组，统计来源键避免无关重生成，TopKey 读取已有根证书防止重复配对。25 项定向、完整 CBO 696/696（0 跳过）；两份公共 SQL 在默认及 disabled/warnings/serializer 各完整通过，新文件含 13 条查询。原 DISTINCT 当前 22 通过/1 个共享输入计划失败，AVG 盈利性仍失败；原断言保留，失败文件后续语句不冒称已验证。下一步先做这两个实际成本/计划门，再继续本 Task 原有全族/规则/入口范围及 Tasks 9–10。以下切片段落保留各自历史纪元。

[LIMITED_DISTINCT 上下文与原生候选](gporca_alignment_a5_limited_distinct.md)切片已验证：常量 LIMIT 许可、部分结果隔离、选定子统计/定价、原生分组与计算列范围、稠密资格及零额度备选、冻结构造和空输入行数修复。36 个固定图共 72 次重放；完整 CBO 689/689、0 跳过，445 个相邻默认 SQL 为 437 通过/8 条件跳过，另 1 项部分跳过。原 `distinct_limit.test` 在 CBO/默认原生均整份通过；原 DISTINCT 当前 21 通过/2 计划失败，AVG 盈利性仍失败。下一步继续这些计划/成本门及完整聚合、表函数和其他族/规则/入口；不据此关闭 Task 8、A5 或 A6。

[原生 table-in-out 输入与常量参数源](gporca_alignment_a5_table_in_out.md)定向及相邻 11/11 已通过，包含 17 类形态的固定物理重放、选定子统计/剪枝、冻结 CAST、空输入 finalize、源能力和未知内存拒绝；稳定完整 CBO 684/684、0 跳过；原生相邻 21/21、三配置各 1/1。DISTINCT 为 20 通过/3 个计划门失败，该纪元新增 LIMITED_DISTINCT 候选缺口已由上述后续切片修复，原断言与默认原生阳性均保留。raw Delim/LATERAL、完整函数/类型/策略及其余族/规则/入口仍按本 Task 推进，不据此关闭 A5 或 A6。

[VOLATILE 聚合发生身份后续切片](gporca_alignment_a5_intrinsic_volatile_aggregate.md)已修复共享 Binder 的过早去重，同时保留别名引用同一个原发生；不改 Memo/token/校验。实际注册函数、14 类上下文的 CBO Can/Should 与 56 次双配置 PREPARE 重放、真实固定物理根两状态/准确求值次数通过；稳定 COUNT 继续共享。定向 63/63、当前完整 CBO 674/674、0 跳过；扩大默认 SQL 386 通过，7 条件跳过及 1 部分跳过保留。其他 Window/相关/扩展等 VOLATILE 上下文、完整函数/类型/策略及其余全族/规则继续开放。

[聚合消费者投影清理后续切片](gporca_alignment_a5_aggregate_projection_slots.md)已补状态数不变时原生裁剪的投影槽候选：有效进展计数扩为 Aggregate+Projection 总槽数严格下降，其余合法性/冻结策略/预算合同保持。九入口实际定价、固定物理投影槽及各裁剪根两次完整执行通过，定向/相邻 58/58，该切片纪元完整 CBO 669/669，均 0 跳过。此前四个消费者搜索范例的完整工作量与候选规模未变；其余操作数/关系/上下文及完整规则/族范围继续开放。

[HAVING 消费者引用后续切片](gporca_alignment_a5_aggregate_output_context.md)已接通 Projection/Filter 到 Aggregate 的有界模式，复用原生列裁剪；九入口实际搜索、COUNTstar 单状态固定物理图重复执行、真实 volatile 保护、三档局部停止/重试及四种引用语义通过。定向/相邻 57/57，该切片纪元完整 CBO 668/668，均 0 跳过。完整空间对照使用测试专用预算并记录实际工作量，不代表生产默认预算穷尽；生产预算未变。其他消费者/输入上下文、状态数不下降的列/操作数清理及以下原范围继续开放。

[未使用聚合状态切片](gporca_alignment_a5_unused_aggregate.md)已接入独立 UNUSED_COLUMNS 候选，复用原生列裁剪、保留 opaque 输入，只在状态数下降时发布。实际单 LIST/零 COUNT 固定内核与两次完整执行、volatile 同图求值次数、七种布局语义、独立策略及工作额度/中断恢复已验证；该切片纪元完整 CBO 663/663。状态数不下降的操作数/投影清理、其他消费者上下文及完整 UNUSED_COLUMNS/聚合族仍开放，跨 HAVING 的具体缺口及后续证据见上，不把该形态扩大为所有消费者上下文已关闭。

[递归统计表达式 checkpoint](gporca_alignment_a5_count_statistics_bounds.md)已补齐：实际 COALESCE 512 子表达式在局部额度 128 下从错误完成/插入候选改为原子停止，同预算重试、真实第 100 个 checkpoint 中断/恢复及默认原生统计 14 项通过。该递归统计切片纪元完整 CBO 655/655；本门不代表所有内建回调自身计算均已获得硬额度，完整资源/规则边界审计仍保留。未使用聚合状态的后续切片见上；其他完整规则/资源边界继续审计。

[COUNT 统计规范化/状态共享](gporca_alignment_a5_count_statistics.md)已复用原生回调接入独立统计传播规则；真实固定物理图确认单状态、重复执行和完整输出，44 定向/相邻与完整 CBO 654/654 通过。原生 metadata-only 回调结果不发布逻辑候选，旧溢出断言保持不变。递归表达式粒度已由上述后续切片补验证；继续未使用状态清理及其余函数/类型/上下文，不以三个局部额度用例关闭全部预算路径。

[AVG+SUM 实际成本审计](gporca_alignment_a5_avg_sum_cost_audit.md)确认共享候选已进入真实定价并通过固定图执行，当前模型以 45.01953125 对 61.033203125 选择原始方案；未改系数或强选赢家。该成本审计纪元完整 CBO 649/649。盈利性计划断言继续开放，后续按 COUNT 统计准备及真实成本/资源校准推进。

[原生公共聚合候选](gporca_alignment_a5_common_aggregate.md)已接入：父投影保留输出槽，原生状态合并与 WasChanged/无变化发布控制通过；公共聚合切片纪元完整 CBO 648/648。非空 COUNT/COUNT(*) 规范化已有上述后续切片；递归回调预算/取消、其余统计准备、未使用状态清理、完整函数/类型/策略及 AVG 盈利性配置门继续开放。下段上下文切片 642 为其历史纪元。

[选定聚合输入上下文](gporca_alignment_a5_aggregate_contexts.md)已验证：额外有界 Binding 复用原生函数/排序服务，真实非空证明、冻结策略、预算/取消及固定图执行通过；输入上下文切片纪元完整 CBO 642/642、0 跳过，原冗余排序文件整份通过。[准备入口](gporca_alignment_a5_distinct_entry.md)、[基础聚合候选](gporca_alignment_a5_aggregate_alternatives.md)及[生成边界](gporca_alignment_a5_aggregate_generation_bounds.md)按各自范围保留验收证据。

原 DISTINCT 最新为 22 通过/1 个共享输入计划断言失败；完整函数/类型/策略、聚合状态共享与统计相关准备、其他上下文及以下入口范围仍开放，不据这些切片关闭全族、Task 8 或 A6。

[mandatory 准备入口切片](gporca_alignment_a5_mandatory_entry.md)已完成；原有下列三项全族/规则/退出合同继续开放，不以该入口或通过数关闭 Task 8。

当前[全族审计与源码库存](gporca_alignment_a5_family_audit.md)已核对 68 原生分派、20 类直接工厂及 30 项实现描述，并列出关系准备、其他 Join、递归、动作/扩展和规则的具体缺口；这些均继续归原有 Task 8。

- [x] 范围分区匹配复用原生键追踪输入边界；原 Q16 完整搜索门在原预算、全部规则和两种剪枝模式下通过，固定根重复执行正确。见[结果](gporca_alignment_a6_partition_binding.md)。
  [历史绑定依赖诊断](gporca_alignment_a6_binding_repeat_diagnosis.md)的290208/291342为当时原型工作量；[正式实现与恢复验收](gporca_alignment_a6_binding_checkpoints.md)已完成本切片，完整候选域对照及本项全族范围继续开放。
  [原生输入性质接口](gporca_alignment_a6_filter_input_properties.md)已验证同步回调、子工作器继承及异常恢复，原生保证谓词算法不复制；26项原生过滤/34项相邻控制通过，完整CBO711通过/1已知Q16失败。Memo性质派生、依赖身份与局部匹配已在上述检查点接入，七种局部闭包通过；完整产品候选覆盖与Q16工作仍开放。
  [布局载体修复](gporca_alignment_a6_opaque_input.md)已验证；下一步必须提供原生保证谓词与求值性质的准确依赖，或由等价子变换暴露所需结构，并做完整候选覆盖对照；不能将不透明节点直接视为无副作用或空关系。
  [列生命周期局部化](gporca_alignment_a6_column_locality.md)已替换该规则的整区域路径，完整候选闭包、其他边界与生命周期对照继续按Task8/9验收。
  最新[固定图绑定与回调开销审计](gporca_alignment_a6_filter_binding_audit.md)：340个完整绑定、匹配7827工作；两条过滤规则合法性/生成合计175774工作。优先为列生命周期及过滤下推建立显式局部依赖与不透明边界，先做候选闭包对照，不将已停止图规模视为最终闭包证明。
- [x] [Memo 同余重建去重](gporca_alignment_a6_memo_congruence.md)：重复表达式退出活动成员，保留稳定 ID、代表表达式和原始输出槽；独立完整 CBO 与 Q16 原预算门通过，不代替本 Task 的全族/规则验收。
- [x] [等待中的探索 Job 生命周期](gporca_alignment_a6_inactive_expression.md)：退出活动成员的旧表达式 Job 在版本恢复时结束；两种真实等待/合并顺序及独立 CBO 验证通过。过滤准备组合与完整候选覆盖继续开放。
- [x] [原生性质只读片段复用](gporca_alignment_a6_filter_property_fragments.md)：同一 Memo 版本内共享只读适配片段；原始槽、别名/合并、局部停止与重试控制及独立完整 CBO 通过。过滤准备组合的严格预算回归继续开放。
- [x] [绑定完成依赖与原生过滤准备](gporca_alignment_a6_binding_checkpoints.md)：正式实现完整读依赖、暂停恢复、纯合取身份及映射过滤准备；INNER ON性质与声明式输入依赖修复阶段间接环，原Q16严格预算及完整CBO通过。其余候选覆盖、原DISTINCT/AVG和全族范围继续开放。
- [x] [精确过滤依赖子图复用](gporca_alignment_a6_filter_dependency_dag.md)：迭代后序派生并复用完整子图身份，保留原始别名槽和全部逻辑替代；含待完成 Join 元数据的严格预算回归与全族范围仍开放。
- [x] [布局规则完成与根匹配复用](gporca_alignment_a6_exploration_reuse.md)：精确匹配读集复用于布局规则；阶段内根分派复用类型/孩子数量匹配序列，局部额度与阶段掩码保持。待完成Join统计组合的Q16预算及全族范围继续开放。
- [x] [只读过滤片段生命周期](gporca_alignment_a6_property_fragment_lifetime.md)：跨版本复用私有冻结读取片段，实际孩子布局/collation变化仍重新复制并保留拒绝；事实失效和通用候选版本保护不变。待完成Join统计的严格预算及全族范围仍开放。
- [x] [规则完成检查前移](gporca_alignment_a6_dispatch_precheck.md)：精确应用检查点在Job创建前验证；列生命周期静态根类型参与分派。动态Promise、局部限额、阶段和新成员控制保持；原Join预算及全族范围开放。
- [x] [Join输出元数据与片段坐标适配](gporca_alignment_a5_join_output_metadata.md)：原生NULL/范围事实进入侧表，保留扩展侧/标记未知；准确复用同组及未变输出坐标。Join三份文件已纳入提交，Q16严格预算失败保留，完整Join族与Task8–10继续开放。
- [x] [未变输入坐标与同组映射](gporca_alignment_a6_input_coordinates.md)：准确省去恒等输入重绑定及同组往返映射，保留通用回退和类型/歧义/版本保护；原预算和完整Task8–10仍开放。

## Task 9 — A6：完整语义/资源/取消与配置验收

- [x] [TopKey 取消交付与恢复](gporca_alignment_a6_source_registry.md#topkey-中断交付复核)已核对边界更新、任务间见证、跨线程请求、中断状态、指定错误及固定根恢复。单、双 CPU 定向及 [1304 项分批选择](gporca_alignment.md#9-分批集成结果03610368d65)中的原例通过，零重试。保留历史热中止前的断言失败，原因未确定。其他三项集成失败仍开放。

本 Task 随 Task 8 各项提供证明，源码稳定后统一关闭；优先证明前两项职责/流程修复的候选完整性，已有局部 GREEN 不替代完整门。

- [x] [已选孩子的成本下界与生产者重优化](gporca_alignment_a6_late_binding_barrier_resume.md#已选孩子的成本下界与生产者重优化)。对照关闭剪枝的记录逐条重算，保留有序生产者的后续请求。
- [x] [受控搜索联合验收](gporca_alignment_a6_late_binding_barrier_resume.md#受控搜索联合验收2026-12-23)。统一做框架流程与小候选空间穷举对照，证明候选覆盖、子顺序/统计传播、阶段策略、属性及剪枝安全。
- [ ] 按 S5/S6 活跃矩阵冻结当前代码，安排对应完整 CBO、默认/配置与产品语义、资源、并行、取消、重绑定及错误恢复门。启动前记录范围、影响面和旧证据不足的理由。
- [ ] 所有失败/条件跳过逐项处理或保留为未完成，不能用通过总数代替范围证明；与独立存储任务的交互按实际证据归属。

## Task 10 — A6：原生成本校准与最终审计

先消费 Task 8 第 3、4 项的模式与工作量合同及 A5.6 的固定候选、计数和留出证据，再按实际影响面复核校准；以下 LIMITED_DISTINCT、偏斜、峰值、留出与最终审计范围全部保留。

- [x] 修复原生恒等投影省略与固定子计划计价的一致性，覆盖实际换序别名、列数/类型/collation、重复列、常量/计算及固定物理图执行；过滤 DISTINCT 原计划门已恢复通过。见[结果](gporca_alignment_a6_projection_omission_cost.md)。本项不关闭其余成本校准、Q16 或 Task 8–10。

- [x] [DISTINCT 回灌读取成本](gporca_alignment_a6_distinct_replay_reads.md)：补齐分组/标量去重 source 的内部读取，按真实聚合和 grouping set 记录，保留外部孩子一次计价；CPU 阶段及实际峰值校准继续开放。

- [x] LIMITED_DISTINCT 已核对[排列与偏斜下的停止位置](gporca_alignment_a5_limited_distinct.md#同基数输入的停止位置)，[并发消费和原生峰值](gporca_alignment_a5_limited_distinct.md#并发消费和原生峰值)已复核；已修正[固定 STRUCT 子向量容量](gporca_alignment_a5_limited_distinct.md#固定分组向量容量)并核对 global/local 状态，不能把当前分量预估当成已校准峰值。

- [ ] 复用既有固定候选原生执行/完整元组校验、资源测量及平衡重放协议；先核对当前标准/硬件/源码身份与适用门，不照搬过时固定性能阈值。
- [ ] 按族定位成本组成与留出误排名，修通用统计/模型机制；每次变更只重验受影响批次及必要对照，不以 mock 成本、强选算法或重规划替代固定根执行。
- [ ] 核对 Spec 全部要求、matrix 每项状态/证据与旧代码退出，并验证完整提交树可独立构建/测试；不能把含已有未提交工作的工作区门外推为干净提交证明。一次 fresh whole-branch review 后处理 Important，最终提交/push并核对远程。A5/A6 全部闭合才能完成用户目标。

## Review Focus

- 估计变小或小于 1、超 double 缩放统计、语义上界未知时，完整快照、定价与硬资源证明不能混用。
- 子优化顺序和前序变化不能重排物理孩子，不能复用旧后缀/绑定/参数/CTE producer 的快照。
- 局部变换/阶段停止必须保留完整合法进展，异常/取消不能发布半图或把未完成伪造成全搜索成功。
- 原生函数/表函数的复制、特殊入口与 volatile/副作用保护不能因框架统一而减弱。
- 共享图、资源租约、重复执行与中途取消不能提前释放 owner、重复计费或丢弃可用低内存方案。

## Historical Slice Updates

以下为旧切片更新，只证明各自纪元；其中“构建中”与“下一步”已由当前集成结果及主清单执行顺序取代。

> 历史交接记录（当时状态）：[探索生命周期与晚到绑定核对](gporca_alignment_a6_exploration_lifecycle_audit.md)已确认本地参考的显式探索收尾流程及当前全局版本重启差异；只完成源码核对，尚未实现。优先完成正在运行的文件系统 ABI 集成重建/验证，再推进同一 Task 8/9 的生命周期对齐，保留动态 Promise、孩子闭包和有根范围。下列通过数属于各历史切片，当前原 Q16 300000预算、DISTINCT/AVG及 Task 8–10仍开放。

> [范围分区绑定与原生追踪边界](gporca_alignment_a6_partition_binding.md)已对齐：匹配器与原生服务共享输入链谓词，避免先展开原生不支持的区域。原Q16严格300000预算门在两种剪枝模式下通过，当前诊断用量269658/270452；完整CBO **725通过、0失败、0跳过**。原DISTINCT第431行、AVG第38行及完整Task8–10/A5/A6继续开放。


> [原生投影省略与固定子计划计价](gporca_alignment_a6_projection_omission_cost.md)已修复：定价与物理工厂共用原生省略条件，消费选定孩子的实际列布局；换序、重复列、常量、计算及 collation 控制保持。首纪元65项控制、公共SQL默认/五配置及24项默认聚合通过；最终纪元8项控制通过，完整CBO **723 passed, 1 failed, 0 skipped in 187s**。过滤 DISTINCT 原计划门恢复通过，原CBO DISTINCT为 **22通过/1失败**；原第431行、AVG第38行、Q16及完整A5/A6继续开放。


> [不透明输入语义边界](gporca_alignment_a6_opaque_input.md)已移除片段中的假空表载体，布局输入不能伪造零基数或成为物理计划。八种SQL形态16次导出执行、33项控制及五份SQL的默认/五配置通过；切片纪元完整CBO **710通过/1失败、0跳过**，Q16搜索完成门及原DISTINCT/AVG计划门继续保留。关系过滤的局部依赖和原生性质输入仍待完成，不据此关闭Task8–10或A5/A6。


> [列生命周期局部变换](gporca_alignment_a6_column_locality.md)已通过23项定向/相邻控制，五份SQL的默认及五配置检查；切片纪元完整CBO **708通过/1失败、0跳过**，Q16搜索完成门仍失败；后续远程集成重建及23项控制见同页记录。原生列分析器不变，父层保留Filter/Join投影，独立子树由子Job探索；固定物理图证明volatile输入求值屏障保持。下一步继续原生过滤下推边界及候选准备工作，原计划/成本门、全族迁移与A6整体仍开放。


> [冻结扫描、规则完成记录与绑定别名切片](gporca_alignment_a6_scan_search_progress.md)已补四处真实缺口；18项底层及相邻控制、三份公共SQL的默认/三配置检查通过。完整CBO **705通过/1失败、0跳过**：原有702项及三个新底层测试通过，新增Q16完整搜索门仍红，原Q16第431行和AVG第38行计划门也保留。优先评估完整FilterRegion绑定乘积与原生全片段遍历的控制流程，保持原合法候选域，再继续原定成本校准、全族/规则/入口及A6验收；完整A5/A6未关闭。

> [分组输出统计与压缩子组边界切片](gporca_alignment_a5_group_metadata.md)已通过 25 项定向合同、完整 CBO 696/696（0 跳过）及两份公共 SQL 的三配置检查。过滤 DISTINCT 原文件整份通过；原 DISTINCT 当前 22 通过/1 个共享输入计划失败，AVG 盈利性、全族/规则/A6 继续开放。
