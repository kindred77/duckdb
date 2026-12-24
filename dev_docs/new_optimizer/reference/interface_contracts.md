# S0 接口与生命周期合同

> 2026-12-08 A0 更新：[框架目标合同](../alignment/a0_a4/a0.md)规定核心职责、状态和适配例外，并优先于下文旧实现描述。Memo 统一保存逻辑/物理优化表达式；Group 注册请求，OptimizationContext 保存 plan/relational 要求、阶段及统计上下文；CostContext 固定表达式、请求号、具体子成本上下文、配方、派生属性/统计/成本及剪枝状态。Engine 按阶段创建根请求，typed Job 负责探索、实现、优化和等待/恢复，最终沿固定子选择抽取。下文现有 callback/provider/CostContext API 作为迁移资产保留，尚未完成新合同实现；具体签名须随 A1–A4 切片更新。

- 日期：2026-12-04；分支：`cbo_20261204`
- 状态：S0 合同及 S1 Memo 已验收；S2 预算/调度首个切片已实现，规则/搜索/物理计划合同仍须在 S2–S5 逐项验收。
- 依据：[设计](../design.md)、[实施方案](../history/implementation_plan.md)、[规则清单](rule_inventory.md)、[物理能力](physical_capabilities.md)

## 1. 边界与原生入口

主入口固定为 `CostBasedOptimizer(Binder &, ClientContext &)`，方法为 `unique_ptr<PhysicalPlan> Optimize(unique_ptr<LogicalOperator> plan)`。名称位于 `duckdb` namespace，建议头文件 `duckdb/optimizer/cbo/optimizer/cost_based_optimizer.hpp`。S4 已实现该原生编译 API；有限客户端受控接入与S4退出门已完成验收，见 [S4 验收记录](../acceptance/s4_native_physical.md)。

入参是所有权转移后的 DuckDB 原生逻辑树；返回值是完整拥有执行节点的原生 `PhysicalPlan`。新框架不是独立服务，不接收 SQL 文本、DXL 或外部 Catalog。当前 `StatementProperties`、结果 names/types、参数 map 仍由原生 Planner/PreparedStatementData 管理，不改成另一套 CBO 结果元数据。

输入前置条件：

1. 由 `PlanningMode::FULL` 的现有 `Planner::CreatePlan` 完成绑定、原生 pre/post bind hook、trigger/dependent join 规划及去相关化。
2. 参数全部绑定，或者该入口按现有语句合同处理已准备语句的包装节点；参数尚未绑定时不调用其子查询物理编译。
3. 表达式为原生已规划形态，comparison join 使用当前 canonical 条件表示；输入仍采用 ColumnBinding，未运行最终 positional reference 解析。
4. 对 `LogicalPlanStatement` 复用原生“已规划输入”语义，不重复去相关化；`RequireOptimizer()==false` 的固定命令仍通过原生固定实现产出物理计划。

绑定前 `Optimizer::OptimizeStatement` 的 remote pushdown 继续由原生 statement 阶段负责。`BIND_ONLY` 及签名查询停留在现有原生阶段，不创建 Memo/物理计划，也不执行额外统计采样。

## 2. 接入点清单

源码链接均相对本文件，行号为产品源码 `27798ef82f0` 的定位提示。

| 接入点 | 当前事实 | 新合同与验证 |
| --- | --- | --- |
| [client_context.cpp](../../../src/main/client_context.cpp) `CreatePreparedStatementInternal`，328–383 | 创建 result，绑定后调用逻辑优化，再生成物理计划；未绑定参数提前返回；可能复用已有物理根 | 将完整执行编译阶段接入新入口，保留 metadata/value_map/reused_statement 所有权；只调用一次策略入口。 |
| [planner.cpp](../../../src/planner/planner.cpp) `CreatePlan`，238–308、366 起 | native binding、post-bind、FULL 去相关化；statement 优化在 Bind 前 | 不把此阶段再次实现为 CBO 规则。输入树检查复用原生 verifier。 |
| 同文件 `Optimize`，52–80 | 关闭 optimizer 时仍运行 mandatory aggregate lowering；EXPLAIN SQL 在末端转为结果 | mandatory lowering 放在新入口的必经前缀；EXPLAIN SQL 使用胜者逻辑表示，保持结果包装。 |
| [client_context.cpp](../../../src/main/client_context.cpp) `ExtractPlan`，509–536；[connection.hpp](../../../src/include/duckdb/main/connection.hpp) 141 | 对外返回 LogicalOperator，解析类型及绑定 | 调用下文逻辑诊断入口，不改公开返回类型，不实例化物理执行节点。 |
| [plan_prepare.cpp](../../../src/execution/physical_plan/plan_prepare.cpp) 8–19 | SQL PREPARE 内有独立 inner planner/PlanInternal | 使用同一 CBO 策略编译子计划；其独立 PhysicalPlan 归属保留，不与外层 Arena 混合。 |
| [planner.cpp](../../../src/planner/planner.cpp) `CreateExecutePlan`，343–364 | 可复用已存在物理计划，也可重绑定 | 复用路径不重复优化；重绑定路径创建新 SearchSession；旧会话不得被新 Memo 引用。 |
| [plan_explain.cpp](../../../src/execution/physical_plan/plan_explain.cpp) 11 起；Planner `RenderSQLExplain` | 支持逻辑/物理、多种格式、SQL 和 ANALYZE | 共享胜者的原生逻辑视图和物理最终化；普通 EXPLAIN 不执行查询，ANALYZE 只执行最后选中方案。 |
| [optimizer_extension.hpp](../../../src/include/duckdb/optimizer/optimizer_extension.hpp) 26–44；[optimizer.cpp](../../../src/optimizer/optimizer.cpp) 619–637 | hook 引用 Optimizer，原地修改逻辑树，前后顺序明确 | 保留原生 context facade；按第 10 节调用，不将 hook 简化为物理构造回调。 |
| [logical_extension_operator.hpp](../../../src/include/duckdb/planner/operator/logical_extension_operator.hpp) 35；[catalog.hpp](../../../src/include/duckdb/catalog/catalog.hpp) 379–390 | 原生 CreatePlan/DML callbacks 引用 PhysicalPlanGenerator | 保留兼容类型作为构造 facade，所有算法决策来自候选/能力注册，不能隐式调用第二套优化器。 |
| [physical_plan_generator.cpp](../../../src/execution/physical_plan_generator.cpp) 24–80 | types、ColumnBindingResolver、Arena、基数、debug wrapper、root Verify、repeatability | 分拆为原生最终化服务，保证执行前完成相同必要校验。 |
| [physical_plan_generator.hpp](../../../src/include/duckdb/execution/physical_plan_generator.hpp) 81 起；CTE/recursive/delim 各 planner | 跨子树共享 working table、CTE、exchange、order、递归深度和不可重复信息 | 同一 statement 的构造使用同一 NativePlanBuildContext；只有真正独立的 PREPARE 子计划有独立 Arena。 |

以上入口在 S5 矩阵逐项验证；S0 的“合同冻结”不表示这些入口已改造或已通过运行验证。

## 3. 执行与诊断 API

| API/内部服务 | 输入与输出合同 | 调用方 |
| --- | --- | --- |
| `Optimize(unique_ptr<LogicalOperator>) -> unique_ptr<PhysicalPlan>` | 完整选择、最终构造、验证；返回计划不借用 SearchSession | 主执行编译、SQL PREPARE 子计划 |
| `OptimizeLogicalForInspection(unique_ptr<LogicalOperator>) -> unique_ptr<LogicalOperator>` | 共享相同规范化/规则/选择服务，抽取胜者的原生逻辑表示；不构造执行节点 | `ExtractPlan` |
| `SelectPlan(...) -> SelectedPlan`，内部 | 返回 plan-owned Session 内的选择图与其 child contexts；不暴露为跨查询 API | 两个入口共用 |
| `BuildLogicalArtifact(const SelectedPlan &, LogicalArtifactKind)`，内部 | 按需生成原生逻辑树或格式化快照，保留列映射与 hook 后最终逻辑形态 | EXPLAIN、SQL export、诊断 |
| `BuildPhysicalPlan(const SelectedPlan &, NativePlanBuildContext &) -> unique_ptr<PhysicalPlan>`，内部 | 唯一的最终执行实例化入口；不能重选实现 | `Optimize` |

`LogicalArtifactKind` 区分原生 ColumnBinding 逻辑树、现有 ExtractPlan 所需的引用解析结果，以及 EXPLAIN/SQL export 的展示请求。实际 C++ 声明可在保持本合同下调整参数包装；不能让同一个入口在无标记时有时返回未解析列、有时返回位置引用。

逻辑诊断不另建只按行数选树的规划器；其选择使用相同候选、能力、统计和成本上下文。若请求预期只读取绑定签名，必须使用现有 BIND_ONLY，不调用逻辑优化诊断。

## 4. 会话、元数据与所有权

`CBOPlanningContext` 是本次规划使用的只读配置快照：optimizer/规则开关、资源预算、local topology、执行能力版本及查询可见的统计版本。数据从 DuckDB 配置和 Catalog/函数能力获得，不设 ORCA metadata provider 或私有 Catalog。

`SearchSession` 拥有 Memo、候选、任务、派生缓存及 SelectedPlan；持有有效的 Binder/ClientContext 非拥有引用，生命周期限制在调用之内。其配置快照不改变 DuckDB 事务可见性，不能把过期 CatalogEntry 指针缓存到下一次 EXECUTE。

最终 PhysicalPlan 自有 Arena 和执行节点，必须拥有或通过 DuckDB 原生机制延长函数/bind data/CTE 及表达式的生命周期。顺序为：绑定上下文有效→SearchSession 选择→原生最终化/转移所有权→SearchSession 销毁→计划可以多次执行。不得依赖 Memo 存活完成执行。

节点引用优先 `reference`/`optional_ptr`；独占数据使用 `unique_ptr`，只在已有原生共享合同需要时使用 `shared_ptr`/cow_ptr。Group 之间通过稳定 ID 连接，不通过共享所有权形成环。布局/表达式移动只发生在最终独占构造对象上，不消费可供其他候选读取的 payload。

## 5. Memo 与原生 payload

`GroupId`、`GroupExpressionId`、`ImplementationId` 为不同的强类型索引，底层计数使用 `idx_t`；无效值/可选值使用 DuckDB 约定，不互相隐式转换。ID 在当前 Session 内稳定，不跨查询持久化。

`NativeOperatorSnapshot` 是原生节点局部参数的稳定、只读快照，child Group ID 单独保存。它复用 DuckDB 字段类型、原生 Expression 和已绑定函数，不引入 ORCA operator，也不建立平行的逻辑类继承树。S1 的节点 traits 提供 CaptureOperator/CopyOperatorWithoutChildren；没有安全节点级复制能力时必须明确返回“不支持该适配”，不能偷偷改用整树序列化。

快照只通过已注册的节点局部访问器使用，不假设它可以调用任意要求完整 children 的原生 LogicalOperator 方法。原生整树 pass 需要独占、边界明确的物化片段；其新绑定和输出映射必须随结果提交。

Memo 的核心语义操作：

| 操作 | 必须满足的合同 |
| --- | --- |
| `InsertGroupExpression(snapshot, child_groups)` | 标准化 child ID；依据节点语义 hash/equals 去重；返回稳定表达式与所属组 ID。 |
| `InsertEquivalentExpression(target_group, candidate, output_mapping)` | 规则证明语义等价且输出可映射；有 volatile/side effect/相关性限制时保留其身份。 |
| `MergeGroups(left, right, mapping)` | 验证输出类型、scope 与映射；更新 canonical ID、索引、任务和缓存版本；不遗留旧哈希键。 |
| `ExtractLogicalPlan(selected_or_bounded_fragment)` | 重新取得独占原生树，显式应用 ColumnBinding 映射；不把共享 payload 交给 mutable pass。 |

哈希至少覆盖影响语义的节点参数、比较/NULL/排序规则、函数身份、输入顺序及引用作用域；不包含成本、估计基数或打印 alias 等纯诊断项。alias/输出名字由展示和最终结果合同单独保留，不能因语义去重丢失公开名字。

同 schema 的自连接扫描仍有不同关系身份；相关列 depth/scope 和外部引用是语义的一部分。volatile 表达式、不可重复数据源与副作用节点还需保留求值 occurrence/来源身份，不能仅因函数及参数相同就合并两个求值位置；来源 token 也不构成允许规则复制或折叠求值的授权。Group 的输出关系由稳定输出 slot 与原生 ColumnBinding 映射定义，最后才能降为执行位置。组合并后的缓存 key 以 canonical ID 和版本为准。

S1 的实际声明、Merge 原始 slot 坐标、canonical 物化及只读表达式访问，见 [S1 API 合同](../acceptance/s1_memo.md)。本节列举的任务/缓存联动是长期框架合同；S1 通过 GetVersion/布局缓存失效提供后续接入点，未实现搜索调度。

## 6. 规则与候选提交

规则注册至少包含 `RuleId`、适用原生节点类型、类别、matcher、合法性检查、候选生成、开关和依赖说明。类别为 Mandatory/Normalize/Explore/Implement/Finalize；实现内容来自规则清单，不引入 ORCA 具体 xform。

`RuleContext` 提供只读 Memo 视图、原生上下文服务、统计/属性访问及预算；需要分配新 TableIndex 时使用当前 Binder 的原生分配器并返回映射。首期可由原 `Optimizer` 提供原生辅助上下文，但不得调用其整套 RunBuiltInOptimizers 覆盖 Memo 胜者。

候选结果包含原生快照/子组、目标等价组、完整输出映射、来源规则以及派生缓存失效范围。Normalize 只在确定允许的独占输入上运行；Explore 保留原方案。经验收益阈值与语义合法性拆开，合法性失败不被低成本覆盖。

`StatisticsPropagator` 会改变树/表达式的行为不能在只读派生接口中发生。规则修改/新绑定可使已有缓存失效，不能仅将旧 estimated_cardinality 原样复制后视作最新事实。

### S2 当前适配接口

多节点候选以 `NativeCandidatePlan` 的拓扑序表达：`CandidateExpressionId` 与稳定 GroupId 区分，子节点引用已有组或较早候选表达式，最后节点为根，不复制已有扫描为新 occurrence。`InsertPlanCandidate` 对每个新表达式计 INSERT 工作，通过 `Memo::InsertEquivalentPlan` 原子插入及合并。无效映射、预算失败、取消和原生异常均撤销此前新节点；不会只撤销根而留下前缀。规则来源、输出映射和版本只在整体成功后进入候选记录。


`NativeRuleRegistry` 在搜索开始冻结，稳定 RuleId 按注册顺序分配；活动搜索借用注册表，禁止复制/移动。规则带原生 pattern、类别、合法性/生成回调及可选 OptimizerType，探索遵循全局和逐项开关。`NativeRuleContext::memo` 只读，候选在完整绑定枚举之后才提交；回调不能直接修改 Memo。

`NativeRuleSearch` 以共享 SearchBudget 和 FIFO SearchScheduler 驱动，Memo 版本和规则启用集合变化后重新触发任务；完成标志不跨版本屏蔽新候选。触发记录中的 completed 只表示绑定的合法性/生成回调已完成，不等同候选已提交。生成抛错或枚举耗尽时丢弃本任务暂存内容；真正提交及失效以 candidate records 为准。

`NativeRuleAdapter::NormalizeInput` 接收 mandatory lowering 和 pre hook 之后的独占新输入，先做 secure view 统计权限分析，再调用原生 ExpressionRewriter/ConstantOrNullSimplification。它不调用整套旧 optimizer，不占可选预算；其固定输入遍历计 mandatory 工作。不得将此新输入分析当作 post hook 后放宽既有统计边界权限的工具。

2026-12-05 布局修正：`NativeRuleFragment::CopyBinding` 显式借用当前 `Binder &`，用于从同一分配器取得必要布局投影的 TableIndex；fragment 生命周期不得超过 Binder。UNION/EXCEPT/INTERSECT 各 child 按独立位置 schema 消费，不将相同 raw binding 名跨分支合为一张替换表。抽取按 child 的输出映射恢复列次序和列数，新增投影计入工作量/节点预算，并通过只读布局回调登记固定 PROJECTION recipe；其他关系节点的绑定歧义拒绝保持。新增节点是确定性布局适配，不重新决定逻辑或物理算法；成本侧对布局适配工作仍需在完整 S5/S6 退出审计中核实。

S2 已提供搜索结束后的整查询固定逻辑抽取：`NativeRuleFragment::ExtractLogicalPlan(memo, root_or_binding, ..., budget, binder)`。选择回调返回显式表达式 ID，默认代表为 O(1) 读取；最终抽取计 mandatory 工作，不重置可选配额。非恒等根输出布局由当前 Binder 分配 TableIndex 的显式投影恢复。该接口不负责成本选优；后续 CostContext 必须提供固定 child binding。

S2 已扩充 aggregate/order/limit 的节点级快照。分组集合、分组函数、输入顺序/validity、排序方向/NULL 和 projection map、limit/offset/percentage/expression 及 unpruned offset 分别保留；估计和复制的统计不作为语义等价证据。复制全部使用原生字段和表达式服务。

`PartialAggregatePushdown::TryGenerateSingleSideCandidate` 提供一次原生单侧候选生成，调用方持有和最终丢弃失败片段；不遍历并替换整个查询。它跳过既有两个收益阈值，其余语义约束保留；新服务还拒绝原始定义可抛错、仅上层 bound metadata 被标为不报错、或已经统计特化的实现；下推后输入范围更宽，不能沿用原上层证明。已有完整绑定片段和多节点 emitter/sink 连接，普通安全 SUM 的原位置与下推形态可共存并实际执行；仍需整查询级组合验收。

## 7. 物理候选、属性与最终构造

`PhysicalCandidate` 字段合同：原生 `ImplementationId`、不可变的原生构造参数、源 GroupExpression、child request 生成器、派生属性函数、成本估价入口及原生构造 recipe。它可以描述必要的原生包装节点/子图，但不创建有具体 children 的执行节点。

原生实现注册是唯一能力入口。顺序、NULL、支持类型、相关性、重扫、内存/spill、并行与输出映射限制从 DuckDB 现有实现审计取得；未知能力保守处理。不能把 constructor 可调用等同于算法在某种语义下可用。

属性接口返回 required、derived 和满足/不可满足结果；每个 child position 根据父要求与其他子结果生成请求。Enforcer 也须是已注册原生实现并计价。local order、global order、partition identity、replication scope 和 replay/物化能力分别表达，不拿“已 hash partition”代替任意排序保证。

`OptimizationContextKey` 包含 canonical Group、required properties、相关/统计上下文、规划配置/能力/拓扑版本。缓存相同 key 的最优可行候选，不能只按关系集合缓存一个物理胜者。

最终抽取建立每条 child context 的选择，再按依赖顺序构造。`NativePlanBuildContext` 统一持有 PhysicalPlan、列布局与引用解析服务、CTE/recursive/delim 注册和构造选择 lookup。原有 factory/facade 根据选中 ImplementationId 实例化，不再次检查经验阈值来换算法。

原生 Catalog/扩展 callback 内的 `CreatePlan(child)` 通过构造期独占原生片段的节点注册表查找已选 child context。该表只在 BuildContext 内有效，不向执行阶段保留借用引用；缺少映射时明确拒绝，不能落回旧 CreatePlan 的通用算法选择。MERGE 构造的临时 UPDATE/DELETE/INSERT 动作及辅助投影必须是预先登记的组合 recipe/固定原生动作，连同其子计划、输出映射和能力门一起审计，不对这些临时节点重新启动独立优化器。

ImplementationId 可以标识已登记的原生 adaptive 策略，例如 TABLE_SCAN 内的 ART/seq 选择、CTE exchange 的 pipeline 适用性退化。其允许分支和触发条件是候选合同的一部分；derived properties 必须对全部允许分支成立，成本需覆盖分支与资源代价。未显式锁定索引时不得宣称已选静态 index scan；保留这些原生策略不等于允许工厂任意替换搜索胜者。

构造后的可观察形态允许有原生 projection/verification 包装；测试以选中实现、输入方向、属性满足和绑定正确为准，不仅比较根 operator 名字。构造结束执行原生 root Verify，保留 DebugVerifyVector 和 repeatability 机制。

## 8. 统计与成本

2026-12-07 原生 hash 内存合同：`RadixPartitionedHashTable::CreateLayout`、`RadixHTMemoryConfig` 和 `AggregateStateSpilling::DescribeStateMemory` 提供纯元数据服务，成本构造不创建 sink/source/TemporaryMemoryState。布局包括 fake group、hash、对齐及绑定后的有序聚合 wrapper；FIXED、EXPORTABLE、UNKNOWN 分开，空 export plan 不等于不能 spill。`aggregate_memory_bytes` 表示含 resident floor 的总内存估计，模型取其与 fixed floor 的最大值，不能再次相加；容量 reservation 与实际占用分开。

`memory_check_deferred` 表示估计可能超预算但条件分配尚未发生，不证明输入非空，也不豁免运行时预算。它使内存保持 estimated，沿 child 传播，严格 known-memory 拒绝；搜索先选非 deferred，再比较成本。deferred 不能支配已获准入候选，相应 scalar 资源提前剪枝也不能越过此边界。Native hash 仅对 FIXED 且 AllConstant 的状态声明源阶段逐出能力，未知/有析构状态不得据空 spill plan 取得此能力。

`GetSeedCandidates` 默认兼容原单种子接口。原生首种子 deferred 时，可补充同一原始表达式已注册的有界物理选择（聚合最多四项）；逐项验证完整 child 请求和总成本，保存最优可行种子，其他候选 child 不可行不能丢掉 fallback。此为 mandatory seed 工作，不展开 optional 逻辑规则；零预算仍遵守取消、深度、循环与配置检查。证据见 原生内存与种子验收（本地归档）。

`NativeStatisticsView` 提供来自 DuckDB 的 rows、width、NDV、NULL、范围及可用的相关/倾斜信息，连同来源、可信程度、作用域和版本。使用查询级拥有的统计副本或有明确有效期的原生引用；不引入 `IStatistics`、直方图/DXL 元数据闭包。

S3.1 已实现 `NativeStatisticsProvider(context, memo, budget, parameter_version)`。GetGroupStatistics/GetExpressionStatistics 返回 query-owned 只读 metadata view 的值副本；GetVersion 包含唯一 session、原生 transaction/query、参数及 Memo 版本。Catalog 变化明确报 stale，未知 Catalog version 不产生跨查询缓存。Memo 变化清缓存；源 callback 内部改变 Memo 在结果入缓存前拒绝。稳定 group slots 用 GetOriginalOutputBindings/GetGroupSlotMapping 重绑，不展开完整逻辑树。

rows/NDV 的未知状态与原生 fallback 分开；NULL/range/nested metadata 保存为 shared const BaseStatistics。width_bytes 是递归类型 inline storage 估计，has_variable_width 明确尚无 heap payload 平均字节数。源和派生数值均为原生估计，不当作精确 MVCC 行数或语义证明。只在 owned 局部副本上调用已审计的 node-local 原生估算服务，结构统计细化尚未接入时保守省略；不运行共享树 StatisticsPropagator。

2026-12-06 完整来源通道：原生 GET 的完整表列来源仅存于 `NativeStatisticsProvider` 私有缓存，与统计值同时按 Memo 版本失效；返回的统计视图仍为 query-owned 值，不携带借用的 Catalog 引用。直接、同类型的投影按列传递来源，child group 别名按 `GetGroupSlotMapping` 恢复位置。过滤、ORDER/其他关系节点以及分区估计不延续完整来源；GET 自身的采样、过滤和 partition flags 沿用原生 `ColumnOriginHelper` 的拒绝条件。

集合节点调用原生 `ExtractSetOperationStats` 的显式来源重载，传入同一位置布局的 child facts 与来源矩阵。原生逻辑树入口仍自行收集来源并调用同一算法；已观测 NDV 的完整来源采用原生未知重叠策略，缺失来源保持原生 fallback。不由布局占位节点推导完整来源，也不把来源或 NDV 点估计提升为值域互斥、唯一性或成员覆盖证明。

`CostInput` 显式区分 global/local rows、host/worker scope、输入/输出 width、组数/状态、重复执行、子成本、资源/并行能力。`CostEstimate` 提供用于排序的非负标量及 startup、total、内存和工作量解释项；相同请求下的选择以预期完成时延为目标，真实不可执行的资源形态必须排除。

S3.2 成本基础已实现 `NativeCostModel::Estimate/GetLowerBound`：profile 显式提供每 host 处理行数、全局行数、宽度、算法、build side、聚合状态、threads 与 spill 能力，模型不隐式按 hosts/workers 缩放行数。当前相加 relative-work 单位为 CPU operation/threads 加数据移动 bytes/4096，再加固定 child cost；不是毫秒标定，也没有 pipeline overlap。startup 记录阻塞子计划完成关系。peak memory 是 profile 的增量状态估计和保守子状态组合，不是执行器全部缓冲区/heap 的精确上界；源行数/宽度仍具估计和未知状态，runtime MemoryManager 合同保持原生。固定 resident floor 不能 spill；未知状态的严格资源拒绝可显式开启。

所有成本数值要求非负有限，算术使用有限最大值饱和；DuckDB NumericLimits<double>::Maximum 具有 infinity 语义，因此不作此处的有限上限。下界省略非负 child work，只对当前相加模型成立；SearchEngine的context/incumbent搜索及小空间穷举、剪枝对照已在S3完成，并由S4原生执行闭环联验。

未知统计采用原生估算与保守路径；不得把未知 NDV 当零。spill 只在原生实现支持且可计价时使用，不能将“超预算”一律视作算法非法或一律视作免费 spill。基数传播与可行性必须区分。

S3 先用非负、单调的成本组合验证搜索；剪枝下界必须在该模型下成立。改变为 pipeline overlap、关键路径或复杂资源合成时，同时改上下文状态和下界验证，不能沿用不再可靠的剪枝。

2026-12-07 源阶段内存回收合同：`can_spill_while_scanning` 默认关闭，且只能与 `can_spill` 同时声明。它表示原生实现产生输出时，除已计入 resident floor 的工作集/当前输出 pin 外，状态仍可被逐出；仅有 Sink spill 能力不足以声明此项。`CostEstimate.reclaimable_memory_bytes` 是保守共存峰值中可回收的一部分，必须有限、非负且不超过 peak。父节点可使用此额度，但必须计入额外读写/spill 工作，不能降低 child total 或免除自己的常驻状态。未声明额度的 child 仍按完整峰值共存计算；这不是完整 pipeline 生命周期或 RSS 模型。保留内存从预算直接分配，不能通过“大估计值减去大溢写量”计算小余量而越过资源限制。

此额度影响搜索前沿：不同 child peak 会触发父节点不同的溢写量，使父节点后续固定保留量发生变化。因此涉及回收额度时，不能只按 total/peak，甚至不能只补一个 resident floor，就宣布一个不同峰值候选支配另一个。当前对这类候选保守保留不同 peak；相同 peak 才比较不可回收量。现有不含回收额度的支配规则保留。候选、child 或 incumbent 含额度时，不使用缺少完整内存分配状态的 scalar lower bound 提前作资源支配；lower bound 的真实不可行性检查仍保留。最终资源判断与成本继续使用完整 child 成本，预算与配置身份不变。原生提供器须先共享真实布局、最低保留、溢写及输出所有权事实才能启用此能力，不能据框架支持推断所有 hash/sort 状态都可回收。

2026-12-06 投影计价修订：仅包含本地列引用及定长直接常量的投影使用 `VECTOR_PROJECTION`，按估计向量批数和表达式数计元数据工作，不再增加整份输入的逐行读取字节。批数暂按 `ceil(local_rows / STANDARD_VECTOR_SIZE)` 估计；稀疏过滤后的实际批数可能更高，这不是执行次数上界或毫秒标定。完全相同的 identity 投影能否删除仍由原生构造器按实际 child 布局判定。

包含函数、转换、其他计算或变长直接常量的投影暂保留一般计价；例如绑定后的 `42::INTEGER` 是转换函数，不能仅凭 SQL 文本把它归类为直接常量。混合表达式、常量函数折叠、布局适配投影以及表达式缓冲区/变长值内存仍在完整成本审计范围内。此修订不改变搜索的非负相加和下界合同，验证状态见 S5 增量记录。

## 9. 调度、预算与失败

S2 的首个调度切片已实现 `SearchBudget` 与 `SearchScheduler`。预算在查询内共享，匹配、生成、插入、上下文、依赖遍历和任务执行分别计数；mandatory 工作独立计数，不重置可选额度。依赖验证预算不足时 `AddDependency` 返回 false，不添加未经验证的边；预算耗尽的回调不能使任务被错误标为完成。

调度器自身只报告 `COMPLETED` / `BUDGET_EXHAUSTED`，不持有可行计划。它的预算结果不能当作查询已获得 `BudgetExhaustedWithPlan`；后续搜索引擎仍须按照下述 incumbent 合同判断是否能返回计划。任务以查询内稳定 ID 和 `(type, object, request, revision)` 合并；新 revision 不被旧完成标志屏蔽。

任务类型 Explore/Implement/Optimize/Enforce/Extract；首期单线程确定性调度。状态推进只依赖已完成前置任务，组变化可使相关任务重新就绪，作用过的规则不能被一个永久 bool 错误屏蔽后续新增候选。

可选搜索工作预算覆盖 matcher binding 枚举、生成尝试、候选插入和上下文扩展；同一 Session 记账，不为子任务或 hook 后的搜索重新重置。必需 lowering、一次合法 seed 构造、最终节点构造，以及 hook 改树后的必要 reseed 计入单独的 mandatory 工作量，不消耗可选搜索额度；它们仍受 DuckDB 取消、树深度及实际内存约束。工作量额度不是对全部编译阶段的硬墙钟保证。周期性调用 DuckDB 的中断服务；取消和 deadline 不伪装成“找不到计划”。

停止结果至少区分：Completed、BudgetExhaustedWithPlan、NoFeasiblePlan、Interrupted、InternalError。后两者使用原生异常传播；仅 BudgetExhaustedWithPlan 可以返回已验证 incumbent。算法保底必须在同一原生能力体系中，不捕获全部异常后静默执行旧 optimizer。

seed 构造保留必需 lowering 和固定/保守原生实现，不进行完整枚举，且仍检查中断。每个可支持节点必须有登记的保守 recipe，seed 遍历受输入树与固定 recipe 规模约束，不允许用“mandatory”名义执行无界候选枚举。若 seed 本身不可行，显式失败；预算不能令框架返回部分组拼接的未验证树。

post hook 改写后，旧 incumbent 立即失效。即使可选预算已耗尽，也先为新树构造一次 mandatory seed；成功时可返回 BudgetExhaustedWithPlan，失败时按真实原因报 NoFeasiblePlan/Interrupted/原生资源错误，不能返回属于旧逻辑树的方案。

## 10. 扩展 hook 与逻辑诊断

启用优化时明确顺序：原生 pre-bind/post-bind→必需语义规划→mandatory lowering→pre-optimizer hook→前置统计权限分析→原生规范化/完整 CBO 搜索→抽取胜者原生逻辑表示→按注册顺序各调用一次 post-optimizer hook→最终原生物理构造。统计权限分析必须看到 pre hook 的最终输出，并在内建关系改写/外部过滤下推之前完成；对应现有 `Optimizer::Optimize` 调用 hook 后进入 `RunBuiltInOptimizers`，再执行 `LogicalSecureView::AnalyzeStatistics` 的顺序。全局关闭和逐项禁用仍按原生开关合同控制。

没有 post hook 时不强制物化诊断逻辑树，直接复用完整搜索结果。现有 void callback 可原地修改语义字段、估计、filter_pushdown 或 opaque 扩展状态，无法普遍证明“未修改”；因此只要执行了 post hook 链，就保守重新导入和重新选择。Memo 的语义 hash 不用作 hook 全字段变化检测。以后如增加可靠的显式 unchanged 合同，可另行优化该成本，不在 S0 预设它存在。

对执行过的最终 hook 链输出验证并重新导入，执行必需 lowering、Implementation、Enforce 和成本搜索，不重新开放一般关系 Exploration，不再次触发 hook。保留扩展对最后逻辑形态的控制，也保证其修改进入最终物理结果。

secure view 的统计可见性和冻结估计必须连同原生边界身份跨候选保存，不能按已下推过滤的胜者树重新调用 `AnalyzeStatistics` 并放宽权限。post hook 改变边界来源或其视图内容时使关联统计/估计缓存失效；能证明仍为同一原生边界的权限只可沿既有判定收紧，来源不明或新引入的边界默认不向外传播内部统计，直到以未改写的原生视图定义重新验证。不能仅复制 hook 输出上的旧 `propagate_statistics` 或 `estimated_cardinality` 当作新证据。

EXPLAIN、ExtractPlan 与执行入口使用同一胜者和 hook 后形态。普通 EXPLAIN 不能执行表函数数据扫描、DML 或 volatile 表达式；EXPLAIN ANALYZE 只执行一次最终物理方案。构造/绑定阶段固有行为仍遵循 DuckDB 原合同，不虚构“任何绑定都无副作用”的保证。

## 11. 配置、能力与分布式合同

沿用 `enable_optimizer`、`disabled_optimizers`、原生算法设置及验证配置。关闭探索仍执行必需 lowering 和合法原生物理构造；设置不直接修改 Memo 中的共享节点。新增预算/策略设置通过原生注册和生成流程接入。

LocalTopology 显式区分 host 数与每 host worker 数；S0 可执行基线仅 H=1。未来 DistributionSpec 保存 placement、partition key/identity/hash/NULL 合同和作用域，Catalog 入口仍为 DuckDB。远端实现能力关闭时不得创建可执行 Exchange。

S7 planner-only 模拟不能成为新的物理执行类型，也不能作为 S6 产品性能证据。真实分布式的网络、数据状态序列化和一致快照另有运行时合同。

## 12. 冻结与变更规则

S1–S4 可细化私有数据结构和参数包装，但不得改变原生元数据真源、逻辑/物理边界、共享候选不变性、hook 时序、错误传播或最终所有权。涉及这些语义的调整先更新本文件和相应验收断言，再实施；不是默认获得修改产品能力边界的授权。

本合同的验证责任：S1 身份/映射/所有权；S2 规则/调度/中断；S3 属性/统计/成本与预算结果；S4 原生构造/seed/诊断基本通路；S5 全入口、扩展及生命周期；S6 产品/性能与依赖闭包。阶段未执行前不把合同写成已具备能力。

### ORDER 范围的实际键与前缀证明

范围选择必须保留选中键在原 ORDER 中的位置。非首键切分必须由绑定同一 Memo 的 NativeStatisticsProvider 证明此前每个本地列为非 NULL 单值；数值要求原生上下界按 ORDER 比较相等（包括 -0.0/+0.0 排序等价），字符串只接受精确上下界相等。缺失、其他 Memo 或可空/非单值证明均不能签发覆盖。切分方向、NULL 分支位置和边界类型来自实际键，分支仍执行完整原 ORDER，最终输出恢复隐藏列布局。

### 聚合范围覆盖与统计边界

ORDER 和聚合使用同一范围覆盖证书，Memo 保留原始 source 表达式及其所属查询。聚合的切分键必须是本地分组列，并出现在每个 grouping set 中；含该列的所有行（包括 NULL）只能归属一个完整范围，故每个输出组只在一个分支产生。保留原聚合函数、DISTINCT、filters、grouping sets/functions 及输出布局，不把输入加权行数当作输出组数。

范围权重仅附着到各分支输入 FILTER。认证 UNION 根复用原始聚合表达式的输出统计，分支聚合继续从过滤后的输入独立推导。通用覆盖读取接口用于统计与 occurrence/片段守卫；仅当 source 确为 ORDER 时才向物理属性提供全局排序。可选片段不能丢弃这项证书后重复探索覆盖子树。

## 2026-12-05 完整抽取的实例绑定

`NativeRuleFragment::ExtractLogicalPlan` 的完整、mandatory 抽取对每次物化的算子实例重新分配拥有的表索引，索引由调用方借出的原生 Binder 生成。子输入按各自原始坐标映射到本次实际绑定；本实例自身的 projection、scan、UNNEST、aggregate、setop、MARK 输出与 empty-result 绑定也随实例重新分配。它不修改 Memo 的 group、slot、快照或已选算法。

因此，同一纯多行 group 在两个输入中复用时，两个输入产生独立列域；不能只在父节点边界增加投影，再让内部 UNNEST/scan 等保持重复绑定。完整抽取后的 callback 和固定 recipe 构造使用本次实际输出坐标，查询仍执行已选择的物理实现。

此合同只覆盖当前快照已支持的算子。可选片段仍须保留 opaque boundary 与原 group 的关联；CTE/delim/递归的共享绑定和作用域尚未实现，不能把独立实例重命名直接当作这些族的完整合同。无 Binder 的原始 Memo 导出和重复采样分支再优化路径仍有未闭合错误，不由此项通过替代。

具有投影映射的原生 pass 根也构成输出布局边界。ProjectionPullup 在移动投影前用原生 identity projection 显式锚定该布局，保留排列、重复列和输出数量；不能假设根算子上方总有 SELECT projection 来消费绑定。

## 2026-12-06 Memo 执行导出边界

执行接口为 `Memo::ExtractLogicalPlan(group_or_expression, Binder &, SearchBudget &)`。group 参数的结果按该原始 group 的语义 slot 顺序返回；expression 参数固定根表达式，按其原始 owning group 的语义 slot 顺序返回，子节点仍选择代表表达式。调用方按语义 slot 映射消费新树，不能继续按旧 raw ColumnBinding 名访问重新分配的实例，也不能再次套用 canonical 物化排列。

执行导出复用完整 mandatory `NativeRuleFragment` 抽取，使用同一查询的原生 TableIndex 分配器及预算。零可选额度仍完成导出，计入 mandatory work、检查取消并维持 Memo 深度/展开上限；完整抽取同时保留原有 1000 深度/100000 节点安全上限。根布局适配也计入节点上限与工作量。

原来无 Binder 的方法更名为 `CopyRepresentativePlan(group_or_expression)`，只用于独占检查副本，保留 canonical 坐标与布局缓存；多次出现的关系仍可能暴露重复绑定，不能把检查副本直接交给执行或会改变统计/布局的原生优化。`GetOutputBindings` / `GetOutputSlotMapping` 的检查语义保持稳定。Memo 不保存 Binder/ClientContext 引用，导出结果也不借用 Memo 的可变 payload。

本轮迁移了所有执行使用点，包括查询往返 hook、分区与采样覆盖、聚合和 Join 规则候选；检查字段、身份和缓存的单元用例明确使用检查复制。Join 候选由 `GetGroupSlotMapping` 恢复请求的 slot 次序，不把新树与旧绑定名拼接。采样回归仍比较导出再进入原生优化的完整结果，两处 cut 和逐值断言均保留。

## 删除对象的版本与本地写入

调用方已绑定目录项时，依赖处理前先比对对象身份，持有目录写锁后再次确认。若同名对象已替换，抛出事务冲突。级联删除允许多条路径抵达已移除的依赖，直接删除则将绑定后的缺失视为冲突。

成功删除后释放目录锁，再按实际删除的表版本清理本事务的本地存储。即使删除时尚未分配存储，旧绑定的后续追加也必须继承删除状态。同名新表独立，重命名不清理表数据，其他事务的待提交写入仍受冲突检查。

## 原生执行状态

窗口计划保留绑定表达式和分区布局，选定的源能力须与实际物理子树相符。采样随机状态和 TopKey 动态边界按执行实例独立创建，分别见 [SAMPLE](sample_execution_plan.md) 和 [TopKeyFilter](top_key_filter_execution_plan.md)。
