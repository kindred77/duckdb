# GPORCA 核心框架对齐与优先级

- 更新：2026-12-26。
- 状态：**A0–A4、A5.1–A5.5 已验收**。早期核心和独立 review 见 [A4 审计](alignment/a0_a4/a4_audit.md)及[修复](alignment/a0_a4/a4_review.md)，阶段策略见 [A5.5 逐项审计](alignment/a5/stages/audit.md)。历史[量词 MARK 集成纪元](alignment/a5/cte_and_correlation/quantified_mark.md)完整 CBO **624/624、0 跳过**，只证明对应纪元覆盖范围。A5.4 已按逐项审计关闭。新增 [A5.6 表达式与子计划共享](plans/a5_6_expression_sharing.md)、全产品族迁移和 A6 尚未完成，整体顺序仍为 A5 → A6 → A7。
- 用户方向：GPORCA 的设计和实现已经过长期生产考验；尽量对齐其职责、状态机、所有权及调用流程，沿用 DuckDB 风格和原生能力，不原样搬入全部依赖。
- 关联：[设计](design.md)、[机制映射](reference/migration_map.md)、[历史实施方案](history/implementation_plan.md)、[S5/S6 产品待办](plans/s5_s6.md)。

[源码目录](#cbo-源码目录) · [物理算子五阶段进度](#物理算子架构改造) · [执行顺序](#当前剩余事项的统一执行顺序) · [实施方案](plans/README.md) · [工作包证据](alignment/records/work_packages.md) · [阶段验收](alignment/records/milestones.md) · [对齐资料索引](alignment/README.md)

## CBO 源码目录

2026-12-24。对照本地 GPORCA `af834b1187d` 的 libgpopt/src 和 include/gpopt，按所有权组织[实现](../../src/optimizer/cbo)和[公开头](../../src/include/duckdb/optimizer/cbo)。以 DuckDB 的 snake_case、模块 CMake 和显式源清单为准。每个子目录独立编译，模块内部的辅助头与实现放在一起。根目录负责汇总构建目标。

| 模块 | 职责 | 入口 |
| --- | --- | --- |
| [optimizer](../../src/optimizer/cbo/optimizer) | DuckDB 优化入口、接管范围、查询生命周期 | [CostBasedOptimizer](../../src/optimizer/cbo/optimizer/cost_based_optimizer.cpp) |
| [engine](../../src/optimizer/cbo/engine) | 搜索驱动、子请求、种子、胜者提取 | [SearchEngine](../../src/optimizer/cbo/engine/search_engine.cpp) |
| [search](../../src/optimizer/cbo/search) | Memo、等价组、搜索任务、调度与恢复 | [Memo](../../src/optimizer/cbo/search/memo.cpp) |
| [xforms](../../src/optimizer/cbo/xforms) | 探索与实现规则、绑定、候选生成及发布快照 | [规则注册](../../src/optimizer/cbo/xforms/rule_registry.cpp) |
| [operators](../../src/include/duckdb/optimizer/cbo/operators) | 逻辑快照、物理算子族、物理表达式及计划 | [算子合同](../../src/include/duckdb/optimizer/cbo/operators/physical_operator.hpp) |
| [base](../../src/optimizer/cbo/base) | 属性、唯一键及通用表达式辅助逻辑 | [属性](../../src/optimizer/cbo/base/properties.cpp) |
| [metadata](../../src/optimizer/cbo/metadata) | 统计提供者、数据源统计及成本输入元数据 | [统计](../../src/optimizer/cbo/metadata/statistics_provider.cpp) |
| [cost](../../src/optimizer/cbo/cost) | 成本模型、分算子计价与成本证据 | [成本模型](../../src/optimizer/cbo/cost/cost_model.cpp) |
| [translate](../../src/optimizer/cbo/translate) | 已选计划封口、绑定校验和到 DuckDB 执行算子的映射 | [执行映射](../../src/include/duckdb/optimizer/cbo/translate/execution_mapping.hpp) |

新增算子按职责分别放置定义、实现变换、成本和执行映射。SelfEvol 通过 [xforms 发布快照](../../src/optimizer/cbo/xforms/publication_snapshot.cpp)接入，沿用 [operators 发布算子](../../src/include/duckdb/optimizer/cbo/operators/published.hpp)和 [translate 发布映射](../../src/optimizer/cbo/translate/published_execution.cpp)。DuckDB 侧的 [Translator 入口](../../src/include/duckdb/execution/cbo_plan_translator.hpp)保留在执行层。

本次只整理代码位置、依赖及构建边界，不改变算法、搜索阶段、成本或发布协议。验收要求为 70 个实现文件各编译一次，全部头文件和文档引用可解析，旧平铺路径不再用于构建，回归通过。全部 CBO 编译单元及外部调用方的头路径改变，影响超过域内 10%，前一轮二进制无法验证新链接边界。串行重建后分别跑完整 [cbo]、[selfevol] 和 RocksDB staged/lookup 定向测试，不跑 sanitizer。

验收通过。相对于 `0082193ae4f`，140 个文件迁移，C++ 正文保持一致。9 个模块各有独立的 `duckdb_optimizer_cbo_<模块名>` 构建目标。核对 CMake 清单、生成的合并编译单元与 Ninja 依赖，70 个实现各出现一次，79 个头全部纳入。S6 审计脚本改为递归收集源文件和公开、私有头文件。Linux RelWithDebInfo 单 worker，CBO 1405 项、SelfEvol 39 项、RocksDB staged/lookup 11 项通过，零跳过。RocksDB 沿用 P5 的只读诊断库。

## 1. 决策与适用范围

**长期对齐原则：以 GPORCA 经长期生产验证的设计和实现为默认基准。** 每个修复先核对实际参考类、方法、状态与依赖，再决定 DuckDB 适配；确有执行模型或原生接口差异时，记录偏离原因、合同和验证证据。类名相似、局部测试通过或新增缓存均不足以证明对齐。短期修复已有收益但根因未解的事项继续待办，按根本职责和流程修复后才能关闭。

采用“保留参考核心职责、状态机和主要调用流程，以 DuckDB 原生能力替换语义及基础设施依赖”的路线。首批原生路径的搜索核心已按该路线调整；完成依据是实际状态、所有权、调用和执行回归。

对齐对象包括 `CMemo`、`CGroup`、`CGroupExpression`、`CBinding`、`CEngine`、`CJob*`、`CScheduler`、`COptimizationContext`、`CCostContext` 及属性请求/推导的协作方式。允许遵循 DuckDB 命名风格，但须保留清楚的类、方法和状态对应关系。优先对齐主 Job 调度路径；参考代码也存在递归优化路径，不能将任一高层阶段顺序当作完整的框架等价证明。

DuckDB 的 Catalog、类型、函数、表达式、逻辑算子、最终物理执行算子、基础统计来源和执行能力继续作为权威。CBO 自有物理算子体系对齐 GPORCA 的算子、表达式、上下文与翻译职责。按 DuckDB 基础设施实现，不直接依赖 ORCA 类库、MD、DXL、GPDB 成本系数或完整 GPOS。原生转换规则后续逐步迁入 CBO，保留同一套 SQL 语义。

本文件的 `A0`–`A7` 是框架对齐工作包编号。当前执行顺序统一由第 3 节阶段表规定，历史切片中的“下一步”仅描述当时纪元。表中优先级只描述这些工作包的先后，与既有 P0–P4 产品验收编号分别管理；原产品待办仍有效。后续实施顺序以本文件为准，历史 GREEN 仍只证明对应源码纪元和验收范围，不能自动证明新框架已通过。

## 2. 当前差异与资产处置

| 部分 | 当前实现 | 处置 |
| --- | --- | --- |
| Memo | 逻辑/物理表达式进入统一存储；Group 持有成员和按搜索会话隔离的请求注册，Binding 使用持久游标；逻辑表达式保存首次变换来源，搜索/抽取引用物理 ID | 首批状态、实现变换 Job 和上下文归属已验收；后续迁移保持同一核心 |
| 搜索 | 请求按阶段隔离；OptimizationContext 持有生命周期、胜者及 CostContext 定价记录；frontier 按完整统计对安全淘汰，首批算子的 finalize 消费固定子选择 | 已接纳范围的固定子统计与定价合同已验收；继续全族覆盖和模式/工作量根因修复，旧步进器和生产回调调度保持删除 |
| 调度 | Main、探索/实现/优化 Job 共享依赖队列并可追踪等待/恢复；阶段身份/隔离已接入 | A5.2–A5.5 基础合同已验收；当前优先对齐初始探索与晚到绑定收尾，消除全局版本驱动的重复 Job；保留单线程调度 |
| 属性与统计 | CostContext 拥有固定子选择、完整 current/baseline 及定价输入；Expression 检查属性后请求 enforcer | 全算子及相关/CTE 估计器能力继续按 A5 迁移，不伪造支持 |
| 原生接入 | 原生规则、绑定保护、能力检查、固定物理构造已有实现 | 复用语义与构造能力；当前优先统一 Memo 性质读取、减轻树往返适配，保留 exploration/implementation/extraction 边界 |
| 证据 | SQL、框架单测、固定候选执行及成本测量已有积累 | 保留历史材料；迁移后按新源码身份复验，增加框架流程证据 |

物理表达式进入 Memo 指优化描述进入 Memo，不是共享或反复改写带运行时状态的 `PhysicalOperator`。列映射、出现身份、volatile/副作用、所有权和资源合法性保护必须保留。TopKey/partition 等规则专有证明应通过原生适配接口提交，避免继续扩散到通用搜索核心。

## 3. 按优先级排列的工作包

### 当前剩余事项的统一执行顺序

**最新完成（2026-12-26）**　[R6–R9 CBO 调用流程与中间转换精简](plans/cbo_pipeline_simplification.md)已完成[专项复核](#r6r9-整体复核)。每个替换切片必须在同一提交切换调用方并删除旧代码、流程、对象、变量及失效引用，禁止新旧并存或遗留过渡层。清理未完成不得合入。

| 迁移与清理登记 | 旧职责、符号及调用方 | 新唯一入口与保留用途 | 删除提交与静态检查 | 行为与开销证据 | 状态 |
| --- | --- | --- | --- | --- | --- |
| R6 输入准入 | 客户端及语句包装重复调用 CanOptimizeStatement | CLIENT 路由或 DIRECT 独立准入，归一化后重验 | `f5a6e3bb8da` | [调用计数](#r6-输入准入) | 完成 |
| R7 物理计划生成 | SelectPlan 单独组装连接视图及 frozen 状态 | 提取器统一绑定边界与连接 | `1bfec8811fa` | [整树计数](#r7-物理计划生成) | 完成 |
| R8 扫描绑定 | NativeRuleFragment 复制后覆盖 bind_data | 快照按写时复制或独立绑定构造 | `1fa6920fa31` | [复制计数](#r8-算子与表达式共享) | 叶扫描完成 |
| R8 扫描过滤 | CopyCapturedScanFilters 和临时 retained 容器 | TakeCapturedScanFilters 接管独占表达式 | `29cd077dda5` | [过滤身份](#r8-算子与表达式共享) | 完成 |
| R9 搜索入口与策略 | 入口重复判断及全量规则位图 | InputRuleEligibility 配置阶段，MemoSearch 按选择构造位图 | 本节提交 | [阶段计数](#r9-搜索入口与策略) | 完成 |

[十阶段重构](plans/gporca_ten_stages.md)已取消，仅留历史记录，不参与排期和验收。

**2026-12-23 执行边界**　#1、#2 已复核范围及 #8 受控搜索对照（19/19）只随相关代码变化或新反例重开。
#6 已复核 65 个调用点。第 35 项投影融合、第 75 行与等价键估算保留原验收条件。
#7 沿用 E6–E8 既有证据边界。停止逐个试验复制与序列化辅助函数。
新分支只在有功能缺陷、稳定性风险或显著性能收益证据时启动，先记录复现、投入上限和关闭条件。

[Recipes R0–R6](../cbo_remove_recipes/r6_acceptance.md) 已验收。下表只列未完成工作。“旧序”指含 Recipes 的上一版第 2–10 项，便于追踪此前的第 2–6 项。详细步骤见 [Task 8–10](plans/a5_a6.md) 和 [A5.6 实施及验收方案](plans/a5_6_expression_sharing.md)。A0–A4、A5.1–A5.5 的既有结论及 P0–P4 产品门保留。

### 当前阶段与关闭条件

按[目标聚焦与专项收敛](../agents/AGENTS.md#目标聚焦与专项收敛)执行。独立提交树 Linux 回归已通过。当前按 #4、#6 核对未决产品门。下表是唯一执行顺序，编号沿用原表。
总目标是以 GPORCA 的职责、状态机和流程完成原生 CBO 迁移。以[实施计划 Task 8–10](plans/a5_a6.md)、
[S5 覆盖矩阵](acceptance/s5_coverage_matrix.md)和[S5/S6 产品门](plans/s5_s6.md)为准，保留 A5.6、A6、A7 全部承诺。
所有适用项有对应源码和验证证据、旧路径退出、独立提交树及平台审查通过后收口。默认切换不在范围内。

| 顺序 | 优先级 | 工作与退出条件 |
| --- | --- | --- |
| 1 | P0 #9、#10 | [6da107a 冻结版集成](alignment/records/integration_and_delivery.md#10-6da107a-冻结版集成)已通过。仅随相关代码变化复核，保留原失败及未测范围。 |
| 2 | P0 #4 | 原分组留出已关闭。其余交付路径保留执行器回退，按矩阵核对。保留阻塞、重扫、取消、峰值和 H=1 与 H>1 差异，单机结果不作分布式验收。 |
| 3 | P1 #6、#3、#5 | 按矩阵补齐共享表达式、公共子计划及物理入口差异，复核聚合定价与固定执行，删除被替代路径。入口检查不替代产品验收。 |
| 4 | A6 #9 | 原产品门复核规划开销、AVG 原断言、宽聚合、并发、偏斜和资源边界。双组 SUM 定价和受限去重并发已有结论，随相关变更或新反例重开。只凭整体重复工作的证据重开规划优化。 |
| 5 | #10、#11 | 核对最终提交树与已验版本差异、矩阵、旧代码退出、来源许可、依赖、目标平台及远端一致性。 |

**探索与投入产出**　高潜力性能优化、稳定性改进和功能缺陷允许有限探索。阻塞目标、本轮引入的问题或严重正确性、
可靠性、安全风险优先处理。其他方向在切换前记录主线结论和恢复点，比较预期价值与主线延期成本，一次只验证一个假设。

- 启动前说明线索、受影响查询或用户、可能收益和最小验证方法。性能看频率、绝对耗时与可削减工作量，
  稳定性和功能看触发概率、影响范围与后果。估入开发、回归、资源和长期维护成本，明确本轮工时或实验次数上限及退出条件。
- 可先用一次低成本对照、复现或画像估计收益。只有新证据表明继续投入值得，才明确下一轮预算和预期产出。
  到达上限即停下复核，收益有限、成本超预期或无新证据则记录结论和恢复条件，返回主线。禁止无上限试验或换变体反复重试。
- 连续多轮无实质进展必须暂停该方向并重评路线。范围内未决缺陷保持开放，其余候选不自动排期。
  每阶段结束或连续多轮优化后复核基线、端到端指标和剩余差距。总体达标即结束，不另加门槛。

### 各工作包的证据与未决项

[工作包表](alignment/records/work_packages.md#各工作包的证据与未决项)保留 #1–#11 的原编号、退出条件和未决项。
[A0–A7 阶段清单](alignment/records/milestones.md)保留逐项验收状态。
[阶段复盘](alignment/records/stage_reviews.md)与[历次集成记录](alignment/README.md#阶段复盘与集成记录)按版本查阅。

- #4 见[双分组交付恢复](alignment/records/integration_and_delivery.md#4-双分组直接交付中断恢复)和[递归工作表准入](alignment/records/integration_and_delivery.md#跨输入等值过滤的收尾)。无列统计的自定义源仍保留限制。
- #6 见[算子族审计](alignment/a5/family_audit.md)和[覆盖矩阵](acceptance/s5_coverage_matrix.md)。
- #9–#11 见[规划与执行对照](alignment/records/planning_and_integration.md#同版小语料预警)、[独立树验收](alignment/records/linux_and_costs.md)和[冻结版结果](alignment/records/integration_and_delivery.md#10-6da107a-冻结版集成)。

### 物理算子架构改造

**当前进度**　[按 GPORCA 重建 CBO 物理优化体系](plans/physical_rebuild.md)于 2026-12-24 完成 5/5 个阶段、15/15 步。验收范围为 Linux 单机物理优化体系。

[探索与实现规则统一重构](plans/implementation_rule_dispatch.md)已验收 P0–P5。内置规则按 GPORCA 的静态枚举、算子候选集合及阶段交集组织。SelfEvol 通过冻结快照补充动态规则和物理算子，共用绑定、Memo、成本竞争和计划封闭流程。P0–P5 已验证内置基线、动态扩展选胜及版本隔离，详见方案第 2、3 节。

上一轮在 `c99bd235b23` 完成了功能迁移与回归。复审发现集中式候选管理、COPY 翻译时决策和一元扩展限制，撤回整体架构验收结论。[原方案](plans/physical_operators.md)与[历史验证记录](plans/physical_operator_contract.md)保留供对照。

| 阶段 | 名称 | 步骤 | 状态 | 已验收步骤 | 证据 |
| --- | --- | --- | --- | --- | --- |
| 1 | [源码审计与设计冻结](plans/physical_rebuild.md#第一阶段-源码审计与设计冻结) | 1.1–1.3 | 已验收 | 3/3 | [调用链、矩阵和决议](plans/physical_rebuild_review.md) |
| 2 | [重建核心合同](plans/physical_rebuild.md#第二阶段-重建核心合同) | 2.1–2.3 | 已验收 | 3/3 | [2.1 物理表达式与结构身份](plans/physical_rebuild_review.md#21-物理表达式与结构身份) · [2.2 请求与上下文](plans/physical_rebuild_review.md#22-请求与上下文) · [2.3 局部报价与胜者](plans/physical_rebuild_review.md#23-局部报价与胜者) |
| 3 | [贯通架构并验证扩展](plans/physical_rebuild.md#第三阶段-贯通架构并验证扩展) | 3.1–3.3 | 已验收 | 3/3 | [3.1 HashJoin 样板](plans/physical_rebuild_review.md#31-hashjoin-样板) · [3.2 双输入扩展](plans/physical_rebuild_review.md#32-双输入扩展) · [3.3 版本与架构复核](plans/physical_rebuild_review.md#33-版本与架构复核) |
| 4 | [全量重建算子族](plans/physical_rebuild.md#第四阶段-全量重建算子族) | 4.1–4.4 | 已验收 | 4/4 | [4.1 访问路径](plans/physical_rebuild_review.md#41-访问路径) · [4.2 连接、聚合与集合运算](plans/physical_rebuild_review.md#42-连接聚合与集合运算) · [4.3 排序、窗口与采样](plans/physical_rebuild_review.md#43-排序窗口与采样) · [4.4 作用域、语句与发布](plans/physical_rebuild_review.md#44-作用域语句与发布) |
| 5 | [删除旧体系与最终验收](plans/physical_rebuild.md#第五阶段-删除旧体系与最终验收) | 5.1–5.2 | 已验收 | 2/2 | [5.1 删除旧体系](plans/physical_rebuild_review.md#51-删除旧体系) · [5.2 集成验收](plans/physical_rebuild_review.md#52-集成验收) |

**进展汇报与交接**　每次先按 1–5 的顺序列出五阶段状态和各阶段已验收步骤数，再说明当前阶段与步骤编号、本次完成内容、提交和验证结果、未决项或阻塞、下一步。步骤有验证证据才计数，阶段满足退出条件才标为已验收。阶段或步骤状态变化时同步更新本表和方案勾选项。拆分提交沿用原步骤编号，不增加阶段或改变验收范围。

第三阶段通过架构验收后才进入批量迁移。只在出现明确可归因的明显性能降级时调查回退。既有性能优化、全面接管原生规则与移除旧优化器另行推进。

## 4. 实施与证据纪律

先完成 A0，再把 A1–A4 拆成可评审的贯通切片，不先堆积一整套无可执行验证的类骨架。每个完成且验证通过的切片及时提交并 push；英文提交说明明确范围。开始实施前细化对应接口与失败测试，不在此评估清单中臆定全部方法签名或工期。

2026-12-08 用户补充的长期执行要求，适用于后续 A0–A4 及专项增量：

1. **沿用现有代码风格。** 遵循仓库 [AGENTS.md](../../AGENTS.md) 及相邻 DuckDB 代码的命名、缩进、类布局、所有权和异常处理惯例；对齐 GPORCA 框架语义和流程，不照搬其代码风格。提交前完成适用的格式检查。
2. **按可独立 review 的切片提交。** 每个切片完成并通过相应验证后及时 commit、push，不把已完成改动长期留在本地，也不等 A0–A4 全部完成后才推送。提交说明用英文，准确限定该切片范围。
3. **让远程 review 可持续进行。** push 后同步提交号、变更范围、验证结果及尚未验证的边界，便于用户及时 review 远程代码；不把局部通过描述为整个阶段完成。
4. **保持提交边界。** 仅纳入当前切片的改动和必要文档/证据，保留其他未提交工作，不混入无关修改；若 push 失败，明确记录并解决，不将本地 commit 当成已经推送。
5. **及时移除废弃和过时代码。** 替代实现通过对应验证后，在相应切片或明确的后续清理切片中删除已废弃实现、旧接口、失效开关和无用的构建引用，不保留大段注释旧代码，也不长期并存两套生产流程干扰阅读和 review。确需临时保留的兼容入口须写明用途、退出条件及所属工作包，条件满足后立即移除，不把所有清理一律拖到 A7。旧实现的追溯交给 Git 历史；仍有效的语义回归和历史验收证据按其用途保留，不能以清理为由删除尚未解决的失败或必要测试。

用户已在清单评估后授权推进 A0–A4，取代此前“仅更新文档”的限制。既有 P0–P4 产品待办不删除，沿新架构重新接入验收；P5 默认切换不在当前范围，`debug_enable_cbo=false` 保持。既有构建/温控要求见 [专项约束](hardware_safety.md)，执行时同时遵守会话中更新、更严格的限制。

### R6 输入准入

2026-12-26，起点 `46836c983dd`，本机 Linux i9-10850K，RelWithDebInfo。对照 YihuDB `af834b118` 的 CPlanningSession::SetQuery、Optimize，查询由会话持有，在 PqcGenerate 前验证输出引用，再进入 CEngine::Init。DuckDB 客户端还要决定是否接管，直接入口允许部分析取连接，归一化还会改变输入形态。原 SelectPlan 的前置重查已于 `dfad19b5ab4` 删除。

沿 ClientContext::CreatePreparedStatementInternal 核对，ShouldOptimize 成功后跳过原生优化，移动的仍是同一棵绑定树。CLIENT 对析取的限制覆盖 DIRECT，其余检查相同。复用既有准入模式，只有 ClientContext 能把已准入语句直接交给优化器。三个独立入口共用 BeginPlanning，保留重入保护、发布快照和直接准入。语句包装在根检查中递归覆盖，前序动作可执行回调，后续动作重新检查。归一化后重新判断能力并一次收集 InputRuleEligibility。

本机 `build/r6` 复用 planning-admission 计数及 R1 七条原 SQL。以 Query 实际调用栈 trace7.log 为准，Prepare 探针未覆盖七条，弃用。改前 CLIENT 与 DIRECT 各 7 次、59 节点、248 表达式，归一化后 7 次、55 节点、120 表达式。重复 DIRECT 计时合计约 40 微秒，仅为仪器下的局部成本。目标为删除这 7 次检查，维持其余访问、计划、结果及预算语义，不承诺墙钟收益。

改后 traceafter.times 的 DIRECT 重查为零，CLIENT 和归一化计数不变。独立探针 before.costs 与 traceafter.costs 共 17261 行逐字一致，包括候选、计价、胜者、阶段和强制工作。源码 +33/−20，净增用于隔离客户端私有入口和前序动作后重验，无新实例字段、缓存或兼容分支。公共头 12 个依赖中本次使用的 11 个核对了命令和对象时间，剩余 RocksDB 测试对象使用前须重建。确认 9 个 CBO 测试对象链接到重建的 duckdb_tests.duckdb_extension。32 项通过、零跳过，覆盖 PREPARE、COPY、导出、析取、CTE、拒绝、取消与配置变化。

base、admission 原序各 78 次，路径、终态和结果一致。Q808、363、748、05、740、484、542 的 B 热态 P 中位数由 2.091、29.415、25.128、20.011、40.431、71.504、292.441 变为 2.115、29.320、26.599、19.805、40.235、72.735、289.526 ms。采样 VmHWM 282984 → 388660 KiB，Q748 的 A 执行出现 241 ms 尖峰。仅追加 Q748、05、740 反序 18 次，逐值一致，VmHWM 280440 KiB，Q748 的 A 执行中位数 126.925 ms、B 规划 24.559 ms。首块尖峰未复现，不归因耗时或内存收益。进入 R7。

### R7 物理计划生成

起点 `f5a6e3bb8da`。YihuDB CMemo::PexprExtractPlan 按固定孩子构造 CExpression，算子 AddRef。collectBindingRequests 和 TranslateSelected 读取同一 session.Plan()，仍按用途收集绑定及 CTE 顺序。DuckDB 的 TopN、TopKey 和 Join Filter 需要布局恢复后的真实逻辑孩子。改由 ExtractPhysicalNode 按已选实现收集端点，STAGED_FILTER 子树不传端点集合，跳过已下推投影的扫描。RestoreLayout 后共用一次 WithLogicalView，依次绑定边界、下推连接过滤并按需验证。删除 SelectPlan 的第二次组装与恢复、端点分支及逐节点冻结标志。原遍历仍负责胜者统计、实现清单与告警。生产源码 +58/−57，净增用于传递原有过滤策略与验证条件，未引入第二份绑定对象。

Seal 接收完整语句，包含提取后才构造的写入、PREPARE、EXPLAIN 和独立输入。需在可检查的未封口计划上验证结构、作用域与列位，再恢复所有权并按覆盖边界自底向上冻结。提前合并会跳过这些消费者或让逻辑检查触发执行构造。Translate 仅消费封口结果。普通无绑定查询只在 Seal 组装一次。若语句包装与独立提取接口的生命周期统一再评估跨界合并。

`build/r7` 测试侧同源探针。原七条共 61 个提取节点、12 次视图、各 105 次节点组装和恢复，改前后相同，独立计价和选择与 R6 逐字一致。另加两个 range 等值连接排序限五，5 节点，视图 3 → 2，组装和恢复各 15 → 10，强制工作 1191 → 1181，冻结与执行构造各 5。单次插桩 CPU 有波动，不作收益判据。新增 SQL 同验 Top N、两类动态过滤及结果，首次期望误写 TOP_N，按真实渲染修正。首次枚举发现运行器也会加载 RocksDB 测试包，已重建该包并核实公共头全部 19 个对象的编译、链接与时间戳。R6 时该包未执行用例，不能据此排除枚举加载。RelWithDebInfo 定向 85 项通过，零跳过。原七条生产热测在 R9 后统一复核。

### R8 算子与表达式共享

基线 `1bfec8811fa`。GPORCA 的 CMemo::PexprExtractPlan 对算子 AddRef，子选择和成本仍按出现持有。沿用 A5.6 E6–E8 的同域共享证明。DuckDB 的 NativeBinding 持有独立可变算子，列重绑、位置、易变求值和运行态不能共享。CaptureOperator 的试复制还负责在发布前拒绝不可复制的 FunctionData，保留。统计回调可持可变数据，普通扫描副本继续隔离。

`build/r8` 按类型计 CopyOperatorWithoutChildren。R1 七条共 9127 次、9842 个普通表达式根、7175 个分组键，含 441 次捕获检查。按基类大小与表达式指针容量计算下界 1029256 B，不含派生字段和递归分配。342 个扫描副本中 127 次为允许重写的叶扫描，刚深复制就用同一 Memo 写时复制引用覆盖。原本已在写入时分离，故将选择提前到构造时，删除覆盖和续跑重赋值。新模式只由叶扫描改写启用，未添加快照字段。生产 +14/−13，测试 +26。

RuleBindData 计数 RED 为首次写入前 2 次而非 1 次。GREEN 读时共享，写入后分离且仅增加一次复制。31 个头依赖、命令、链接和时间核对通过。新增测试 1 项及相邻 73 项通过、零跳过，含拒绝不可复制数据、独立绑定、续跑、取消、CTE、相关、易变与布局。改后同一批 127 次直接共享，算子及表达式总量不变，独立计价与选中计划逐字一致。探针内复制分段 11.56 → 11.08 ms，仅作诊断。另发现捕获时 33 个已独占扫描过滤器仍先复制再移交，下一切片检查可否直接移交。

`1fa6920fa31` 后。捕获输入已经独占 LogicalGet，先验证再移交过滤表达式和列映射，AND 子项原地按序压紧，保留单列与多列注册校验。删除捕获拷贝与第二个子项向量。七条 33 次过滤根由深复制改为移动，额外范围过滤对照 12 次；副本构造仍各自拥有表达式。静态可选谓词身份断言在旧实现 RED，新实现 GREEN，另验提取副本不同址、谓词等价。既有 73 项通过，含 TopKey 边界、行过滤拒绝、空值、必要谓词和多列下推。独立计价、候选、选择、工作量保持一致。生产 +15/−15，测试 +4。

R8 收口。Q542 的 4932 次聚合节点复制含 6014 个分组键，探针算子段约 4.77 ms（不含事先复制分组键），分属统计、可变改写、提取等消费者。原始逻辑聚合和选定的排序聚合程序可有不同参数绑定，原表达式参与绑定校验，不能仅据同址或数量合并。保留正常构造与跨位置隔离，待有按消费者区分的不可变输入与独立开销证据再评估。未增加共享缓存或标量组。

### R9 搜索入口与策略

起点 `29cd077dda5`。对照 YihuDB 的 CEngine::Optimize 和 CSearchStage，阶段持有规则范围、停止阈值和胜者，驱动器按阶段调度与提取。DuckDB 还要遵守禁用配置、独立 COPY 输入的剩余预算及 Memo 变化后的重定价。沿用 InputRuleEligibility、NativeRulePolicy、SearchStage 和 MemoSearch，没有新策略框架。

- SelectPlan 保留配置快照、规范化、注册与 Memo 初始化、可执行初始解和搜索驱动。归一化后的能力检查提供输入事实，ApplyRulePolicy 处理投影位置和键域。重复表依赖 Memo 中的实际表身份，继续在插入后判断。ClassifyInput 只服务默认策略，在移动输入前识别排序扫描、分组 CTE 链及 DISTINCT。小预算下仍须排除不适用的分区规则。
- ConfigureStages 在得到初始解后消费上述事实。连接扩张、过滤、构建侧和生产者成本阈值读取已定价的 CostContext，递归判断复用统计提供者。它们决定定价次序和停止条件，不能替代 Memo 属性或规则合法性。合并相同配置判断和列生命期规则的二次扫描，纯聚合仍只读注册区间。定制阶段不走默认分类或成本分支。
- SearchEngine 先冻结完整阶段序列，MemoSearch 以注册表大小验证维度。显式列表校验唯一性后只对列出的规则调用 NativeRuleSearch::IsRuleEnabled，避免禁用项掩盖重复编号。保留 Prepare 的阶段限制、版本检查和失效处理。初始序列须在使用首阶段前校验，动态扩展后的序列及独立调用需在引擎入口校验。冻结副本隔离回调修改，只有能保证调用期不可变且保持预算和错误顺序时才重评。

`build/r9` 同源探针记录 7 个查询、每个注册 73 条、23 个配置阶段、21 次实际 Prepare。原来 7 次取长度、23 次冻结和 21 次 Prepare 均构建全量位图，另有 16 个显式选择临时位图。现在仅 7 次全量和 16 次直接构造选中位图，显式 ID 共 149 个。该段位图构造 67 → 23，启用判断 3723 → 660，不含执行中的规则匹配。删除按长度建表、第二张交集位图和额外规则扫描。生产 +203/−177，净增用于显式的阶段选择分支、输入生命周期及校验接口，三个阶段分类值取代原局部变量，无跨查询状态。测试 +10。全专项生产代码相对 `46836c983dd` 为 +323/−282。

RelWithDebInfo 增量重建，首次新增断言按 Catch 要求改用 ExceptionMatches。核实 memo_search.hpp 的 10 个依赖对象、编译与链接命令、时间戳和 7 个测试对象的归属。进程 maps 确认实际加载 test 和 duckdb_tests。SHA256 前缀见 `build/r9/identity`，CLI ee88bf88cc72、libduckdb 6d92df297d91、duckdb_tests 4dbfe5aad2da、test b96cb3e38809、Parquet 216ba6aa74c1、pair 2c36e6c2b61c。ldd 核对 pair 和独立计价探针的动态库。定向 112 项通过，零跳过，覆盖稀疏选择、坏编号、有序扫描、连接、CTE、DISTINCT、阶段隔离、预算耗尽、取消与续跑。

### R6–R9 整体复核

R1 七条原 SQL。独立计价输出 17261 行与 R6 前逐字一致。另用 `build/r9/compare.py` 从起点和当前源码分别编译全部变更的翻译单元与对应头，链接相同的其余实现。打开跟踪后 183504 行逐字一致，含 166243 个调度事件、7857 条计价及对应统计记录、61 个选定节点。两侧均创建 2324 个优化任务，2177 个上下文，剪枝 8 次，逻辑候选合计 69。Q542 仍用完 300000 可选工作，未调整预算。旧扫描过滤复制、两处仅取长度的全表构造及旧阶段分支均已核查删除。

生产 pair 原序各 78 次，路径、终态和逐值结果一致。下表为 B 侧各自去掉首次后的热态中位数，单位 ms，P、X、E 为独立观测。CPU 另用上述同源探针关闭跟踪、单线程、ABBA 各进程运行两轮，取各进程第二轮的进程 CPU 均值，从客户端准入前至物理计划生成后，不含前序绑定。探针使用 -O1，不能与生产 P 直接相减。

| 查询 | 规划 P 前 → 后 | 执行 X 前 → 后 | 端到端 E 前 → 后 | 规划 CPU 前 → 后 |
| --- | ---: | ---: | ---: | ---: |
| Q808 | 2.091 → 2.079 | 0.234 → 0.230 | 2.543 → 2.526 | 1.858 → 1.665 |
| Q363 | 29.415 → 28.848 | 0.192 → 0.160 | 29.727 → 29.113 | 18.731 → 18.836 |
| Q748 | 25.128 → 24.952 | 26.570 → 27.411 | 51.944 → 52.601 | 13.671 → 13.182 |
| Q05 | 20.011 → 20.026 | 10.710 → 10.824 | 30.879 → 30.993 | 9.416 → 8.643 |
| Q740 | 40.431 → 38.807 | 11.030 → 11.402 | 51.686 → 50.393 | 28.727 → 28.587 |
| Q484 | 71.504 → 68.687 | 18.753 → 18.005 | 90.441 → 86.872 | 57.108 → 57.736 |
| Q542 | 292.441 → 278.969 | 1009.271 → 1022.737 | 1302.015 → 1302.014 | 276.184 → 273.498 |

七条规划 CPU 合计 405.695 → 402.147 ms，差异小于组间波动。原序进程采样 VmHWM 282984 → 426568 KiB，增加 143584 KiB（50.7%），含 A、B 两侧与执行期，不能按单查询或并发线性外推。第二个采样点已达峰。用 R6 反序三条再验 18 次，280440 → 278340 KiB，另重放原序前 54 次，277836 KiB。两次复核 10 ms 加密采样最高分别为 287448、280000 KiB。原序前缀按同一 54 条逐行比较，反序按同序比较，均一致。高峰未稳定复现，成因未定，若同序对照可重现再按执行侧和分配栈定位。资源限制未变。只确认冗余工作减少，未证明稳定墙钟或内存收益。未启动全域回归、804 条正式验收、sanitizer 或暂停专项。
