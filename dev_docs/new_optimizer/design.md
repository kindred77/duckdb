# DuckDB 原生 CBO 设计方案

- 日期：2026-12-04
- 分支：`cbo_20261204`
- 状态：S0–S4 的有限范围验收为历史记录；2026-12-08 起按 [GPORCA 框架对齐清单](gporca_alignment.md)调整后续路线。迁移进度和验收边界见主清单，开发入口默认关闭。
- 关联：[专项入口](README.md)、[实施方案索引](plans/README.md) · [原始实施方案](history/implementation_plan.md)

## 1. 目标与最终边界

在 DuckDB 原生规划体系中引入 GPORCA 的 CBO 框架机制，将现有按顺序执行 pass、局部成本决策及物理算法选择组织为统一的候选搜索。新规划边界输入 DuckDB 已绑定的逻辑计划，直接输出 DuckDB 原生 `PhysicalPlan`，交给现有 Executor 执行。

接口对齐指整条规划链的输入、最终输出及外部行为对齐；允许调整内部 `Optimizer::Optimize` 的 logical→logical 接口及调用点。不采用“输出逻辑树并附带物理决策，再让旧 planner 重新选算法”的主路线。

主要目标：

1. 使用 Memo 表达等价方案，联合比较逻辑变换、物理实现、属性补齐和执行成本。
2. 复用 DuckDB 已落地规则的语义条件和变换算法，允许重构候选生成接口与触发方式。
3. 复用 DuckDB 算子、元数据和基础设施，以 C++17、DuckDB 风格实现。
4. 保留单机执行性能与规划时延，并从第一版区分本地并行和跨机器分布。
5. 分阶段取得可执行、可验证的成果，在证据充分后切换默认路径。

## 2. 不可变约束

| 编号 | 约束 |
| --- | --- |
| C1 | Catalog、类型、函数、约束、排序规则、基础统计来源及执行能力全部以 DuckDB 为准。 |
| C2 | 表达式、逻辑算子和最终物理执行算子全部使用 DuckDB 原生体系。 |
| C3 | 首批规则来自 DuckDB 已落地实现，不引入 GPORCA 原有具体 xform。 |
| C4 | 对齐 GPORCA 物理算子抽象、框架职责、状态机和控制流程。在本仓库实现这些抽象，不依赖 ORCA 类库、Catalog/MD 或 DXL。 |
| C5 | 新 CBO 负责逻辑候选、物理实现、属性与成本决策，产出自有物理计划。Translator 将已选计划机械映射为 DuckDB 原生执行计划。 |
| C6 | 迁入代码以 C++17 为基线，遵循 DuckDB 风格，优先复用 DuckDB 基础设施并逐步移除 GPOS。 |
| C7 | 预留分布式属性、拓扑和执行能力合同；没有运行时支持的候选不得进入可执行计划。 |
| C8 | 按用户授权阶段执行；S1–S4 已完成，用户已继续授权完整推进 S5/S6；S7 不在本次授权范围，默认切换仍须通过全部既定验收门。 |

CBO 物理算子描述实现语义、输入要求和可提供的属性。物理组表达式关联输入组，胜者表达式关联实际选中的孩子。DuckDB 执行算子承担运行时计算。两层复用相同的绑定语义、类型与 Catalog。

## 3. 当前源码依据

分析基线：DuckDB `27798ef82f0b356d1f0b8f352e1208db99b99483`。GPORCA 参考范围仅为用户提供的 `C:/mywork/projects/cpp/yihudb/optimizer` 核心源码，不参考周边 DuckDB 翻译层。本地 GPORCA 包含项目定制，不把整个目录视为纯上游通用库。

| 事实 | 源码入口与设计影响 |
| --- | --- |
| DuckDB 已有 Join CBO | [join_order_optimizer.cpp](../../src/optimizer/join_order/join_order_optimizer.cpp)、[cost_model.cpp](../../src/optimizer/join_order/cost_model.cpp)：已有基数、成本、枚举，部分递归场景考虑内存。目标是统一搜索，不是从零增加成本判断。 |
| Join DP 按关系集合保存较优节点 | [plan_enumerator.cpp](../../src/optimizer/join_order/plan_enumerator.cpp) 的 `EmitPair`：需要适配为在属性上下文下保留候选，不能只包装其最终结果。 |
| 聚合已有成本回调接口 | [multi_stage_aggregate_rewriter.cpp](../../src/optimizer/multi_stage_aggregate_rewriter.cpp) 的 `ShouldRewrite` 支持 bool 成本门控；S0 注册审计发现当前内置 mode/entropy/histogram 使用 MANDATORY，尚无内置 COST_BASED/UNCONDITIONAL 注册。该接口可复用，但不能把框架入口当成已有产品成本改写案例。 |
| 规则不是统一接口 | [rule.hpp](../../src/include/duckdb/optimizer/rule.hpp)、[expression_rewriter.cpp](../../src/optimizer/expression_rewriter.cpp)、[optimizer.cpp](../../src/optimizer/optimizer.cpp)：表达式 matcher、可变树 pass 和整树流程并存。 |
| 物理选择仍在生成器内 | [plan_comparison_join.cpp](../../src/execution/physical_plan/plan_comparison_join.cpp)、[plan_aggregate.cpp](../../src/execution/physical_plan/plan_aggregate.cpp)：要提取原生 implementation 候选及构造服务。 |
| 物理对象带具体子节点和计划归属 | [physical_operator.hpp](../../src/include/duckdb/execution/physical_operator.hpp)、[physical_plan_generator.hpp](../../src/include/duckdb/execution/physical_plan_generator.hpp)：不可把运行时物理对象直接当可共享、反复改写的 Memo payload。 |
| 存在逻辑计划专用入口 | [client_context.cpp](../../src/main/client_context.cpp) 的 `ExtractPlan`、[planner.cpp](../../src/planner/planner.cpp) 的 `Optimize`：要保留逻辑诊断和 EXPLAIN 语义。 |
| 当前已默认 C++17 | [CMakeLists.txt](../../CMakeLists.txt) 第 60–75 行：无需另起语言标准升级工程。 |

ORCA 关键参考点：`search/CMemo`、`CGroup`、`CGroupExpression`；`engine/CEngine`；`search/CBinding`、`CJob`、`CScheduler`；`base/COptimizationContext`、`CCostContext`、`CReqdPropPlan`；`xforms/CXform`。其 `COperator`、`CExpressionHandle`、`IStatistics` 和成本外围均有语义耦合，迁移前须切断这些接口依赖。

官方背景：[ORCA 架构论文](https://www.vmware.com/docs/white-paper-orca-a-modular-query-optimizer-architecture-for-big-data)、[DuckDB Join 优化说明](https://duckdb.org/docs/stable/guides/performance/join_operations.html)。具体工程判断以本地源码为准。

## 4. 方案选择

| 路线 | 判断 |
| --- | --- |
| 直接链接完整 GPORCA，翻译两边计划及元数据 | 不符合 C1–C4，不采用。 |
| 保持旧 logical→logical 输出，用 metadata 把物理选择传给独立 planner | 可作为其他项目的兼容路线，但用户已选择直接输出物理计划，本专项不采用为主架构。 |
| 保留 GPORCA 核心框架职责与流程，替换原生语义及基础设施依赖 | 2026-12-08 用户明确的对齐方向；以原 Memo、Job、OptimizationContext/CostContext 协作为基准，复用 DuckDB 规则与固定物理构造。 |

不要求逐文件照搬，但核心类/方法职责、状态转换、上下文关联及主要调用流程必须有明确对应；差异逐项记录理由与验证依据。不能以“机制借鉴”默认允许另建一套搜索流程，也不能仅靠改名宣布对齐。ORCA/GPDB 特定剪枝、算子判断、统计格式和执行假设必须审查，不能借“框架代码”名义带入。具体工作包和验收见 [框架对齐清单](gporca_alignment.md)。

下文总体结构图表示职责与数据流，不表示精确的 Job 调度顺序。历史实施与验收材料保留；与新方向冲突的内部流程和接口须在对应工作包中更新，未更新前不能作为框架已对齐的证明。

## 5. 总体结构与职责

```mermaid
flowchart TD
    B[DuckDB Binder 原生逻辑计划] --> N[必需 lowering 与规范化]
    N --> M[原生 Memo 与 exploration]
    M --> I[Implementation 规则生成 CBO 物理表达式]
    I --> S[属性约束下的成本搜索]
    S --> E[抽取并冻结 CBO PhysicalPlan]
    E --> T[Translator 机械映射]
    T --> P[DuckDB PhysicalPlan]
    P --> X[现有 Executor]
    D[DuckDB Catalog 统计与执行能力] --> N
    D --> M
    D --> I
    D --> S
```

入口为 `CostBasedOptimizer(Binder &, ClientContext &)`，主方法为 `unique_ptr<PhysicalPlan> Optimize(unique_ptr<LogicalOperator> plan)`。S0 已在 [接口合同](reference/interface_contracts.md) 中明确该内部边界，不代表当前已有 API。输入初期承接现有 FULL planner 完成 trigger/dependent join 处理和去相关化后的原生逻辑树；绑定前的 statement 优化及 BIND_ONLY 行为保留在各自原生阶段。

框架还提供共享同一规则和搜索服务的逻辑诊断入口，支持 `ExtractPlan`、EXPLAIN 和优化器扩展。其具体签名在 S0 根据全部调用点冻结；不能为诊断另建一套独立决策逻辑，也不能为导出逻辑计划提前构造或执行有副作用的物理计划。

`PhysicalPlanGenerator` 的旧职责按下表拆分。是否保留类名不作为验收标准。

| 职责 | 新归属 |
| --- | --- |
| 算法选择、输入方向、属性补齐 | CBO 候选生成和搜索 |
| 类型、函数和执行能力 | 宿主与实现提供方报告，CBO 校验候选资格 |
| 列布局、输入角色、CTE 和递归策略 | CBO 在计划封闭前确定 |
| 执行引用解析、CTE 和递归作用域绑定、执行节点实例化 | Translator 调用固定的原生构造原语 |

主路径不得在 CBO 胜出后再次调用旧算法选择分支重选。固定只有一种实现的原生算子可注册固定 implementation；它仍通过新边界构造，不依赖隐藏的整套旧 optimizer 回退。

## 6. Memo、身份与所有权

- Memo 的逻辑组表达式保存稳定的原生语义快照，物理组表达式持有 CBO 物理算子及其实际输入组。两者均不共享可被旧 pass 原地改写的树。
- 定义节点级参数复制和只读访问合同。旧 `LogicalOperator::Copy` 的序列化深拷贝只用于经确认可支持的适配场景，不能作为所有节点的高频复制方案。
- 哈希和等价比较必须覆盖算子语义、输入顺序、输出映射、类型/排序规则及相关作用域；估计成本等非语义字段不参与语义身份。
- Group 的等价意味着输出列存在明确、类型一致的对应关系，不以“表结构相同”合并自连接的不同扫描。
- 规则生成新 TableIndex/ColumnBinding 时，提交完整映射；重建最终逻辑/物理布局时验证引用可解析。
- Group 合并后统一规范化 ID、维护引用及缓存版本，防止旧哈希键和旧属性残留；候选循环需检测，不能形成无界递归。
- Arena/Allocator、容器、异常和断言使用 DuckDB 服务；Memo 以规划生命周期管理，跨查询不保存指向 Binder 或 Catalog 临时对象的引用。

## 7. DuckDB 规则迁移合同

| 类别 | 处理方式 |
| --- | --- |
| 必需 lowering、语义屏障分析 | 在探索前完成，保留关闭 optimizer 时仍必需的行为。 |
| 标量规范化 | 首期复用现有 matcher 与化简规则，在独占的表达式上执行；审计终止性和 volatile/throwing 语义。 |
| 成本相关关系变换 | 拆成合法性、候选生成、收益判断；保留原方案与变换方案参与比较。 |
| Join 枚举 | 复用查询图、合法重排边界和估算基础，改造候选提交与属性上下文。 |
| 树形及绑定收敛 | 在确定选中结构后执行；影响行宽/成本的处理须在定价时已被反映，必要时重新计价。 |
| 原生物理选择 | 从现有 planner 提取合法性与构造参数，作为 implementation 候选注册。 |

旧 pass 可作为早期过渡适配，但只能处理独占的受控树片段，记录作用范围与列映射。不能在 Memo 插入后继续修改其 payload，也不能每条规则都物化整棵计划。

成本相关规则中的阈值要区分：语义/能力限制必须保留；经验收益阈值逐步交给成本模型，保留的搜索剪枝需说明影响和预算依据。首批不增加来自 ORCA 的 Join 交换、结合等规则；已有重排能力从 DuckDB 当前实现适配。

维护完整规则清单，逐项标为规范化、exploration、implementation、最终化或固定原生路径，记录原入口、禁用设置、正确性条件和测试。默认切换前清单必须闭合，不能用“PoC 不覆盖”解释产品能力缺失。

## 8. Implementation 与最终节点构造

目标合同见[物理算子与 Translator 改造方案](plans/physical_operators.md)。Implementation 规则产生持有 CBO 物理算子的组表达式，属性和成本搜索确定子计划及 enforcer。抽取沿已选 CostContext 生成独立的 CBO 物理计划。仅 Translator 创建 DuckDB 执行算子，禁止重新定价、选择替代实现或回到逻辑树重做物理规划。Native 和 SelfEvol 通过统一合同提交候选、属性及成本。

每个候选须能回答：适用哪些 Join/聚合/比较类型、如何处理 NULL/排序规则、是否支持相关引用、输出列是什么、提供哪些属性、如何要求子计划、成本如何计算、如何构造原生节点。

最终构造使用同一个 DuckDB `PhysicalPlan` 及其 Arena，复用列布局、projection map、CTE/递归状态和依赖收集机制。绑定/布局变换必须与选中方案对应；计划、Binder、Memo 和 Catalog 引用的生命周期应有明确先后关系。

前期最小闭环限定为原生 scan/filter/projection、合法的 inner comparison join、一类已有聚合变换及必要 order/limit。最终产品覆盖通过 S5 扩大，不把最小闭环当完整优化器交付。

## 9. 属性、统计与成本

### 9.1 属性合同

区分 logical、scalar、physical properties。父节点提出 required，候选派生 derived，统一判断 satisfies；不满足时只允许使用执行层真实支持的 enforcer。

属性至少包含输出列/类型、引用与相关性、语义约束、顺序及其 local/global 范围、分布及其范围、重复执行/物化能力。每种原生实现按子位置计算要求，不能笼统将父属性原样传给全部子节点。

最优计划按 `(Group, required properties, correlation/statistics context, planning context)` 管理。规划上下文包含影响决策的拓扑、能力、资源和统计版本；同组在不同要求下可以有不同胜者。

### 9.2 统计合同

基础事实通过 DuckDB Catalog、表函数统计接口及原生估算服务取得。查询级派生缓存保留来源、可信程度及版本；元数据读取服从当前事务可见性。不同候选可以暴露估计差异，不能无条件复用最先计算的估计。

拆分 `StatisticsPropagator` 中“读取/估算”与“改变计划/表达式”的职责，使搜索中的派生不会修改共享 payload。缺失/不可信统计必须有明确估算与保守搜索路径；不得为规划隐式扫描全表取精确统计。

### 9.3 成本合同

复用 ORCA 成本上下文、子成本组织、最佳缓存和剪枝机制；DuckDB 原生实现注册估价器。GPDB 公式、系数、隐式按 segments 缩放和算子分发表不直接迁入。

默认优化目标是查询预期总完成时延，在语义合法、执行能力和硬资源约束满足的候选中择优。初期使用非负标量排序，并记录 CPU、扫描字节、build/probe、组数/状态、排序、物化、内存及 spill 等解释项。区分 startup 与 total 的使用场景，逐步覆盖 LIMIT/TopN 和本地并行；不以某个内部工作量下降直接代替整查询收益。

全局行数、每 worker/host 行数、复制范围与倾斜显式区分。本地线程数不等于 hosts。引入 pipeline 重叠/关键路径成本时，同时审查成本合成和剪枝下界的正确性，不能只替换最终分数。

成本比较须涵盖输出行宽、投影、并发存活的 build/聚合状态及 spill 路径；成本模型不能宣称运行时不支持的内存或重扫能力。

## 10. 搜索与 DuckDB 基础设施

- 采用任务依赖和阶段状态组织 Explore、Implement、Optimize、Enforce、Extract。首期单线程调度，保证可复现的优先级和 tie-break。
- 对匹配绑定枚举、规则触发、候选插入和搜索工作量计预算，支持 DuckDB 中断/取消。不得假设执行阶段的 `max_execution_time` 自动覆盖全部规划循环。
- 预算耗尽时返回已验证的可行 incumbent；不存在合法计划时显式报错。初始可行计划使用 DuckDB 原生保守实现路径取得，不能吞掉内部错误再静默调用整个旧 optimizer。
- 保留规则禁用和优化器关闭语义；关闭优化时执行必需 lowering 与合法固定 implementation，不强制运行全部探索。
- GPOS 的内存、引用计数、异常、容器、TLS/trace、任务和同步设施逐项映射到 DuckDB/标准 C++17。新模块不增加 GPOS 依赖，最终 CBO 构建依赖闭包中不保留 GPOS/naucrates/ORCA operator。
- 优先使用 DuckDB 的 `unique_ptr`、`reference`、`optional_ptr`、Allocator/Arena 及现有容器；Group 间使用稳定 ID，避免引用计数环。采用 RAII、移动语义、`enum class` 和适当的 C++17 类型表达，遵守 `idx_t`/固定宽度整数、命名、缩进及格式化规范。非拥有视图必须能证明存活期，不能仅为使用新语法改变所有权合同。
- 迁入代码保留适用的来源、版权与许可标注；未跟踪参考树不整体复制为产品依赖。

## 11. 规划入口与可观测性

统一审计普通查询、未绑定/已绑定参数、PREPARE/EXECUTE/rebind、BIND_ONLY、逻辑计划提取、EXPLAIN 各模式、优化器扩展、嵌套规划、CTE/递归、DML/DDL/事务及固定执行命令。SQL PREPARE 的子计划在 `plan_prepare.cpp` 中还有独立物理规划入口，必须与顶层 API prepare 使用同一策略；签名/元数据查询不得因入口合并而提前物理规划。

EXPLAIN 保留原生逻辑/优化逻辑/物理计划视图；诊断快照不可二次执行 volatile 表函数或 DML。EXPLAIN SQL、ANALYZE、输出模式及 prepared variants 分别验证，最终原生物理计划保留 root Verify 和 debug vector wrapper 等校验。

保留现有扩展与 Catalog 的 C++ 合同。`OptimizerExtensionInput` 引用 `Optimizer &`，扩展算子 `CreatePlan` 和 Catalog 的 DML 构造接口引用 `PhysicalPlanGenerator &`；可保留这些类型作为原生上下文/构造 facade，复用底层服务，不保留第二个独立优化决策器。原有优化前后 hook 各调用一次。后置 hook 接收初次完整搜索胜者的原生逻辑表示，调用发生在物理节点最终构造前。现有 void hook 可能修改 opaque 状态或非语义但影响构造的字段，因此调用后保守验证并重新导入，只执行必需 lowering、implementation、属性补齐和成本搜索，不重新开放一般关系 exploration，也不再触发同一后置 hook。无 post hook 时复用已有搜索结果。EXPLAIN/ExtractPlan 使用同一胜者及 hook 后逻辑表示。不能在已构造物理方案上直接替换逻辑节点。自定义原生构造与 adaptive 策略的 child context、能力、属性及成本合同见 [S0 接口合同](reference/interface_contracts.md)。

复用 profiler，展示规划阶段耗时、Memo/上下文/候选数量、预算耗尽原因、估计与实测差异。运行时成本校准与诊断默认不产生警告，不在普通 SQL 结果中泄漏内部调试信息。

## 12. 分布式前置设计

第一版明确 placement、partition identity、hash/equality/NULL 合同、local/global order、global/local statistics、host/worker scope 和执行能力注册。单机部署为同一拓扑模型的一个实例。

H=1 仅启用本地合法候选；H>1 的广播、重分布、gather 和多阶段聚合，在没有真实原生运行时之前只做明确标注的 planner-only 验证，不可输出到执行器。网络与本地搬运分别定价，倾斜不能仅以平均分片估算代替。

真实分布式另需 DuckDB 原生 Exchange send/receive、fragment/stage 调度、split 归属、数据/状态序列化、背压、取消、失败处理及跨节点一致快照/元数据。运行时实现及端到端分布式验收不包含在本专项单机切换门中。

## 13. 验证与主要风险

验证分为框架不变量、规则/算法合法性、原生计划可执行性、外部规划兼容、成本排序与产品收益五层。优先 SQLLogicTest；Memo 合并、枚举对照、属性上下文和预算等内部不变量采用必要的 C++ 白盒测试。

正确性比较保留重复行、NULL、类型及有明确排序要求的顺序；浮点采用现有容差。没有 ORDER BY 的非确定输出不强求序列相同；volatile、异常和 DML 使用各自可证明的语义断言，不能仅按结果集合对拍。

风险最高的事项依次是：列身份/等价合并错误；物理方案与实际构造不一致；旧规则修改共享状态；统计误差扩大坏计划；搜索爆炸；prepared/extension/EXPLAIN 接入遗漏；把本地并行错误解释为分布式。

通过有限可执行闭环先验证上述边界，再扩大覆盖。完整阶段、交付物和退出条件见实施方案。本设计尚未给出实测性能收益或可靠工期，待 S0 基线和 S4 闭环后评估。
