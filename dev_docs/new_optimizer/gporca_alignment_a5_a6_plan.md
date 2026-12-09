# A5/A6 Implementation Plan

> **For agentic workers:** Use `superpowers:executing-plans` in the current checkout. Each implementation slice follows RED → GREEN, scoped regression, isolated commit and push. Keep the full A5/A6 objective active until every gate below is proved.

**Goal:** 完成主清单 A5 的五项框架合同及全部算子族迁移，在新核心上完成 A6 的语义、资源、取消、默认路径/配置、候选覆盖和成本校准验收。

**Architecture:** 延用实际 Engine/Group/Expression Job、固定 CostContext 与 DuckDB 原生服务。优先扩展现有 `FinalizePlanCost`、规则注册/匹配/预算、子请求和阶段驱动；相关/CTE/物化在同一 Memo 与依赖队列中接入。原生执行器负责最终计算，候选选择与资源合法性归 CBO。

**Tech Stack:** C++17、DuckDB 原生统计/配方/物理构造、现有 Catch bundle、sqllogictest 与测量工具。

**Spec:** [主清单 A5/A6](gporca_alignment.md)、[A0 合同](gporca_alignment_a0.md)、[S5 覆盖](acceptance/s5_coverage_integration.md)、[覆盖矩阵](acceptance/s5_coverage_matrix.md)、[S6 正确性](acceptance/s6_correctness.md)、[S6 性能](acceptance/s6_performance.md)、[测量协议](baseline/protocol.md)。上述产品门不因局部切片通过而缩减。

## Global Constraints

- 使用当前 `cbo_20261204` checkout；保留已有未提交工作，不 reset/stash/force push，不另建 worktree。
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

已验证切片：[A5.1a 结果](acceptance/artifacts/alignment/a5_1_unary_cost_v1/result.json)，六组合 RED→GREEN，定向及相邻共 31 项通过、0 跳过。整项 A5.1 与 A5/A6 仍未完成。

## Task 2 — A5.1b：Aggregate 与去重/集合操作

状态：完成。[逐项核对](gporca_alignment_a5_1b_audit.md)、[最终 520/520 集成证据](acceptance/artifacts/alignment/a5_1_task2_closure_v1/result.json)。下列切片段落保留当时的验收范围，最终状态以本行和逐项核对为准。

**Files:** `physical_candidate.cpp`、现有 aggregate/layout 和 relation_statistics 服务、同族测试。

**Interfaces:** 消费 Task 1 同一完整快照与固定 child 选择；扩展现有原生 hash/perfect/partitioned 聚合及 SetOp 内存描述调用。提供按所选输入重算的 groups/宽度/布局/成本，硬资源仍使用独立语义证明。

聚合定价首切片已验证，见 [结果](acceptance/artifacts/alignment/a5_1_aggregate_cost_v1/result.json)。先观察 grouped/ungrouped/DISTINCT 的 2 与 2.5 精度失败，再将公共原生聚合准备服务用于固定选择后的实际定价；另对相同行数、不同 NULL/范围统计观察旧配方缓存的失败并修复。新增十二组合固定执行及四组列元数据检查，当次相邻定向合计 48 项通过、0 跳过。

集合操作后续切片见 [结果](acceptance/artifacts/alignment/a5_1_setop_cost_v1/result.json)。六种 SetOp 的固定统计/分组/原生 bag Window 物化和比较成本改由公共计划定价服务准备；移除 UNION ALL 的旧成本行数通路，保留无效成本行数拒绝及原生下限/饱和。十二组合固定执行两次，本纪元定向及相邻 49 项通过、0 跳过。仍需受控不同子估计的小空间对照、统计相关候选资格/提前拒绝和其余资源边界；本 Task 保持未完成。

聚合代表统计提前拒绝已修复，见 [结果](acceptance/artifacts/alignment/a5_1_aggregate_eligibility_v1/result.json)：四组合观察到 20 项候选/胜者失败，再通过保留待选定输入的描述、按实现种类执行最终原生校验修复。hash/perfect × 三个完整子统计的定价对照及固定执行通过，当次相邻共 44 项通过、0 跳过。暂存描述缺少的聚合程序不得直接发布为可执行 CostContext；现有延后内存标志仅帮助 seed 保留替代机会，选定输入准备前清除暂存资源字段，最终再确定真实准入/拒绝。继续 SetOp 受控替代空间及未知统计、资源、spill/取消边界，不关闭整个 Task。

受控空间验收见 [结果](acceptance/artifacts/alignment/a5_1_selected_space_v1/result.json)：六种 SetOp × 两种预算 × 开关剪枝共 24 组合，每组完整枚举两侧三种统计的九个组合，共 216 次原生定价对照，并各固定执行两次；共享夹具的聚合四组合也通过。纯列投影消去后验证的是直接原生 SetOp 子组，不要求零预算遍历任意 SQL 层的可选替代。既有成本/资格缺陷已由前述切片实际 RED→GREEN 证明，本次只补验收与共享测试夹具，不新增生产机制。受控空间条目关闭，未知统计及资源/spill/取消仍未完成。

聚合边界验收见 [结果](acceptance/artifacts/alignment/a5_1_resource_contracts_v1/result.json)：四组合未知统计保留 `count(k)` 的 NULL 语义并在严格内存模式拒绝；四组合在第二个选定 SUM/AVG 元数据回调中制造原生异常/取消，父成本/seed/winner 均未发布，失败引擎拒绝重用，同一连接的新 CBO 查询恢复。另在持久源、64MB、单线程条件下执行固定的 500 万组 hash 图两次；Memo/Binder 已销毁，每次查询的实际 spill 计数均大于零，四个结果值正确。现有 256MB/64MB SQL 压力用例也通过，但它本身不证明 spill，二者证据分别记录。生产核心未改；继续 SetOp 未知统计和稳定核心的候选工厂集成验收后再关闭 Task。

收尾集成检查范围（启动前登记）：在稳定生产核心上运行一次完整 `[cbo]`，单 worker、最多两线程、零重试及既有温度保护。本批将四种聚合和六种 SetOp 接入选定统计定价，且延后资格描述会经过规则、客户端及配方消费者；局部标签不能排除这些组合入口的旧假设。A4 的完整 510 项结果早于本批生产改动，只能证明旧纪元；因此需要此次稳定检查，不因新增测试机械重复全量。该范围不代替 A6 的默认路径、配置、完整 SQL 产品门或性能校准；Task 3 后续工作仍有效。

- [x] 用受控不同子估计、相同物理属性/资源与小空间穷举，先复现父层冻结 groups/rows/Window 物化成本的问题。
- [x] 在固定子组合后准备原生函数/布局及完整输入输出；覆盖 grouped/ungrouped/perfect/partitioned、DISTINCT/ALL bag 路径及未知统计。
- [x] 覆盖边界/NULL/字符串和嵌套类型、硬资源拒绝、spill/取消及固定执行；删除被替代的冻结成本路径，定向及必要相邻回归后提交/push。

## Task 3 — A5.1c：其余算子一致性与提前拒绝审计

状态：完成。[逐项审计](gporca_alignment_a5_1c_audit.md)、[最终证据](acceptance/artifacts/alignment/a5_1_task3_closure_v1/result.json)。当前完整 `[cbo]` **527/527、0 跳过**；下方切片记录保留当时范围，最终状态以本行和审计为准。

**Interfaces:** 消费前两项的计划统计定价，提供所有已接纳实现的“来源/固定输入/配方/定价/下界”覆盖表。

稳定集成范围（2026-12-09 启动前登记）：通用十形态 × 两预算验收及语句入口/统计对 26 项定向检查通过后，在冻结源码/运行文件上运行一次完整 `[cbo]`。Task 3 已修改 Window、TopKey、Sample 的定价/配方和元数据路径、共享原生 LIST 扫描统计及分区聚合提前资格；这些变化跨候选工厂、客户端和规则消费者，原 Task 2 的完整 520 项结果早于本批源码，局部标签也不能独立排除所有入口组合风险。因此需要这次稳定检查，而非每个切片机械全跑。单 worker、max-threads 2、零重试及既有热保护；不替代 A6 默认/配置、完整 SQL 产品门或性能校准。

首次稳定门为 525 通过、1 份分区聚合 SQL 失败、0 跳过，实际范围包含匹配的 C++ 与 CBO SQL 用例。根因是聚合定价在排序 wrapper 绑定前判断能力，而物理构造在绑定后判断；已统一公共准备顺序并删除 Hash/Perfect 的较晚重复绑定。新增排序准备/通用验收和受影响 SQL、相邻检查共 38 项通过后，再冻结当前源码重跑完整 `[cbo]`。此次重跑由真实集成失败与四种聚合公共准备路径的源码修复触发，不是重复已有绿色结果。



- [x] 检查 Window、Sample、TopKey、UNNEST 的列表来源/倍数、全部通用原生实现和特殊入口，不把已有 finalize 当作完整精度/版本一致的证明。
- [x] 对缺少固定子选择/可信下界的路径先写失败回归，移除不安全的提前拒绝；保留已证明的硬资源和相同完整统计下的有效剪枝。
- [x] 验证真实固定图执行、取消/异常不发布半对，完成全部已接纳实现的 A5.1 覆盖后提交/push。

Window 切片已验证：[审计](gporca_alignment_a5_1c_audit.md)、[结果](acceptance/artifacts/alignment/a5_1_window_cost_v1/result.json)。八组合保留 2.5 成本与原生计划基数 2，原生函数回调消费固定快照，缺少父/子任一统计对时拒绝；固定图执行两次。新增及相邻共 54 项通过、0 跳过。Task 3 的 TopKey、列表统计来源、其余实现/特殊入口与提前拒绝审计继续推进，不关闭整项。

TopKey 切片已验证：[结果](acceptance/artifacts/alignment/a5_1_topkey_cost_v1/result.json)。单/双来源 × 零/正常预算四组合保留原生基数、完整统计对和 key 状态容量，固定图各执行两次；新增及相邻 67 项通过、0 跳过。旧 `FinalizeSelectedRows` 已删除。剩余 Sample 配方基数、UNNEST 列表来源及其余实现/入口、提前拒绝和失败发布审计继续有效。

Sample 配方切片已验证：[结果](acceptance/artifacts/alignment/a5_1_sample_hint_v1/result.json)。十二组合完成输出快照计划基数、原生采样输入/采样率及固定图两次执行验证；新增及相邻 17 项通过、0 跳过。原生采样程序保留独立输入基数合同。继续 UNNEST 列表来源与全族审计，不关闭 Task 3。

UNNEST 扫描来源切片已验证：[结果](acceptance/artifacts/alignment/a5_1_unnest_source_v1/result.json)。原生 LIST_STATS 接入现有关系统计，保留原生保守估计/复制策略和未知总长度降级，不增加倍数公式。十六组合固定图各执行两次，新增、相邻及三份原生 SQL 共 51 项通过、0 跳过。继续其余实现/入口与提前资格、失败发布审计，不关闭 Task 3。

分区聚合提前资格切片已验证：[结果](acceptance/artifacts/alignment/a5_1_partitioned_metadata_v1/result.json)。实际 COUNT 统计改写证明原 clustered 回调门过早；移除早期重复准备，保留选定统计后的原生最终校验。八组合固定图各执行两次，未知统计仍拒绝无内核方案；新增及相邻 47 项通过、0 跳过。Task 3 的通用实现/入口与拒绝、失败发布收尾仍有效。

## Task 4 — A5.2：有界变换与有效进展

**Files:** rule_registry、native_rule_adapter、memo_search、native_join_rules 与现有规则测试。

**Interfaces:** 扩展现有规则定义/执行结果，表达 expression Promise、规则局部 binding/work 停止原因与已完成候选；仍消费原子 NativeCandidatePlan 和同一 SearchBudget。局部停止服务供 Task 7 的阶段策略复用。

收尾集成范围（启动前登记）：冻结本批源码、运行文件及 GPORCA 参考身份，运行一次完整 `[cbo]`（匹配的 C++ 与 CBO SQL）。Task 4 跨 `ApplyRule`、共享预算、Job 停止状态、原生 Join 生成与全部注册族分类；119 项定向/相邻标签不能独立排除 TopKey、压缩、分区、Sample 等组合入口的旧假设。Task 3 的 527 门早于这些生产改动，因此需要这次稳定完整门，而非每个切片机械全跑。沿既有单 worker、max-threads 2、零重试与温控驱动；不替代 A6 默认/配置、完整 SQL 产品域、资源或性能门。

- [ ] 先写绑定前拒绝、正常局部截断保留已完成候选、后续规则及定价仍进展的回归；覆盖递增 Join 和多备选，与小空间穷举对照。
- [ ] 接入 cheap Promise、局部限额/停止状态与逐候选原子发布；异常/取消与全局耗尽保持独立，不重置共享总预算，不维护第二套变换控制。
- [ ] 核对探索/实现策略消费者并移除无消费者分类；同族/预算/来源及异常回归后提交/push。

Promise 首切片已验证：[结果](acceptance/artifacts/alignment/a5_2_promise_v1/result.json)。绑定枚举前执行根模式与可选表达式 Promise，迁入聚合根条件、SetOp ALL 和 Join INNER 的原有判断；保留绑定相关合法性检查。两项框架回归 RED→GREEN，另验证原生有序输入聚合零预算拒绝；新增及相邻共 53 项通过、0 跳过。Memo 新备选触发重新判断，禁用规则不调用 Promise。局部限额、正常截断保留候选、停止诊断和策略消费者仍待完成，Task 4 保持进行中。

局部绑定限额切片已验证：[结果](acceptance/artifacts/alignment/a5_2_binding_limit_v1/result.json)。四种上限与两个实际子备选对照，正常截断保留完整候选，后续规则继续消费同一查询预算；原生 Engine 联测完成实现、定价并保留可执行胜者。停止结果已进入实际变换 Job 轨迹，旧 bool 接口已替换。定向及相邻 60 项、实现 Job 3 项通过，0 跳过。尚未启用生产规则阈值；工作量限额、生成中途截断、多节点原子发布与递增 Join/策略消费者核对继续推进，Task 4 不关闭。

工作量限额切片已验证：[结果](acceptance/artifacts/alignment/a5_2_work_limit_v1/result.json)。同一 SearchBudget 计数器上的局部作用域覆盖匹配与生成，正常停止在发射器销毁前保留完整候选；发布仍消费查询总预算。不完整绑定不记为全部生成，异常和取消继续传播。覆盖 0/1 局部与全局边界、绑定重试、未完成片段及 64 节点候选提交中途停止、原生实现/定价和作用域恢复。修正夹具后的 RED 为 4 项功能失败、1 项异常回归通过；重新启用限额后定向 5 项通过，包含这些用例的相邻验证共 81 项通过、0 跳过。生产阈值、递增 Join/穷举及探索/实现策略消费者核对仍待完成，Task 4 不关闭。

生产 Join 有界枚举切片已验证：[结果](acceptance/artifacts/alignment/a5_2_join_bound_v1/result.json)。接入 32 个绑定、65536 工作量及当前剩余预算四分之一的上限，冻结策略可进一步收紧；完整根候选一形成便生成、暂存并释放临时根树形，删除整批根树形缓冲和延后生成循环。14 组规模/预算验证保留后续工作额度，2/3/4 表的 Memo 空间与独立穷举 2/8/40 对齐。另对 2–8 表 × 三档预算的 21 组固定原生根各执行两次，采用不同输入表值检测输出映射，完整类型与元组集一致。同一生产源码通过 116 项相邻回归；加强夹具后仅测试文件和 C++ 测试 bundle 改变，最终定向 3 项及受影响 Join/客户端 16 项通过（计数重叠），0 跳过。多绑定策略/来源/实现消费者核对和无消费者分类清理仍待收尾，Task 4 保持进行中。

冻结绑定策略与分类清理切片已验证：[结果](acceptance/artifacts/alignment/a5_2_policy_v1/result.json)。真实孩子 Join 两个备选进入根绑定乘积，0/1/2/3 策略额度生效且外部修改不影响已创建会话；已完成绑定保留候选、来源与输出映射。活跃代码的 `NativeRuleClass`、category 字段及无效赋值已删除；必要物理工厂仍经实现 Job、冻结配置与共享总预算消费，阶段规则/工厂选择仍属 Task 7。定向 3 项、相邻 119 项及当前完整 CBO 542 项均通过，0 跳过。收尾检查发现局部停止异常可能绕过 matcher 回调后的 Memo 版本/数量校验，需补回归确认和修复，Task 4 暂不关闭。

## Task 5 — A5.3：子优化顺序

**Files:** search_engine、physical_candidate、原生配方和框架/执行测试。

**Interfaces:** 扩展 SearchCandidate 的子优化顺序合同，seed 与 Expression Job 共用；child_request 消费已选前序属性及统计对；CostContext.children/抽取保持物理槽位。

- [ ] 先写左右顺序、前序选择改变后缀要求、共享请求与取消的失败回归。
- [ ] 接入显式排列、次序合法性及后缀失效，原生算子提供次序/请求服务；固定物理方向和原输出坐标不变。
- [ ] 框架轨迹、实际固定执行、预算/取消/重复请求验证后提交/push。

## Task 6 — A5.4：相关输入、CTE 与重扫/物化

**Interfaces:** 消费 Task 2/3 的完整统计与 Task 5 的次序；同一请求键及 Memo 拥有 producer/consumer 身份，实际派生服务消费 current/baseline 输入。原生物化能力继续作为权威。

- [ ] 分 slice 写相关深度/绑定/参数、producer 多 consumer/不同要求回推及重新优化的失败回归。
- [ ] 接通相关统计、CTE 要求/统计传播、依赖等待/恢复、重用与重扫物化构造/成本/内存；不以代表统计伪造支持。
- [ ] 覆盖完整结果、副作用、重复执行、未知统计、资源拒绝、取消与关闭；复用可用的算子内部物化。无原生执行能力的请求继续明确拒绝。
- [ ] 每个能力 slice 验证后提交/push，覆盖 matrix 必须显示实际接纳/拒绝及剩余边界。

## Task 7 — A5.5：实际阶段策略

**Interfaces:** 消费 Task 4 的规则局部控制和现有 OptimizeStages；阶段冻结规则集合、额度与停止条件，探索/实现 Job 消费。有效 incumbent、版本和共享查询总预算保持。

- [ ] 先写不同真实规则集合改变搜索内容、先廉价方案后昂贵搜索、局部/总额度及策略快照的失败回归。
- [ ] 接入阶段策略与停止条件，保证实现能力不会因配置遗漏而静默消失；保留结果和合法 winner，清理失效请求/统计/配方。
- [ ] 覆盖阶段切换、取消、重入及旧 winner 失效，验证后提交/push。

## Task 8 — A5：全族/规则/入口迁移与退出

- [ ] 依主覆盖矩阵迁完 Join、Aggregate、Order/TopN、SetOp、Window、Sample、TopKey，以及相关/CTE/递归/共享状态和原生扩展/特殊入口的既定能力；逐项消费所需合同，不按单个成功 SQL 关闭一族。
- [ ] 核对全部规则与后处理成本依赖、发生身份/列映射/volatile 与副作用、绑定/求值/资源恢复；未完成门保持活跃。
- [ ] 随每个替代 slice 移除旧适配、接口与构建引用；只有全部族、规则和入口的验收证据匹配当前源码后关闭 A5。

## Task 9 — A6：完整语义/资源/取消与配置验收

- [ ] 统一做框架流程与小候选空间穷举对照，证明候选覆盖、子顺序/统计传播、阶段策略、属性及剪枝安全。
- [ ] 按 S5/S6 活跃矩阵冻结当前代码，安排对应完整 CBO、默认/配置与产品语义、资源、并行、取消、重绑定及错误恢复门。启动前记录范围、影响面和旧证据不足的理由。
- [ ] 所有失败/条件跳过逐项处理或保留为未完成，不能用通过总数代替范围证明；与独立存储任务的交互按实际证据归属。

## Task 10 — A6：原生成本校准与最终审计

- [ ] 复用既有固定候选原生执行/完整元组校验、资源测量及平衡重放协议；先核对当前标准/硬件/源码身份与适用门，不照搬过时固定性能阈值。
- [ ] 按族定位成本组成与留出误排名，修通用统计/模型机制；每次变更只重验受影响批次及必要对照，不以 mock 成本、强选算法或重规划替代固定根执行。
- [ ] 核对 Spec 全部要求、matrix 每项状态/证据与旧代码退出；一次 fresh whole-branch review 后处理 Important，最终提交/push并核对远程。A5/A6 全部闭合才能完成用户目标。

## Review Focus

- 估计变小或小于 1、超 double 缩放统计、语义上界未知时，完整快照、定价与硬资源证明不能混用。
- 子优化顺序和前序变化不能重排物理孩子，不能复用旧后缀/绑定/参数/CTE producer 的快照。
- 局部变换/阶段停止必须保留完整合法进展，异常/取消不能发布半图或把未完成伪造成全搜索成功。
- 原生函数/表函数的复制、特殊入口与 volatile/副作用保护不能因框架统一而减弱。
- 共享图、资源租约、重复执行与中途取消不能提前释放 owner、重复计费或丢弃可用低内存方案。
