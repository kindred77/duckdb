# 设计合同与源码映射

[返回主入口](README.md) · 本文的新增类型和方法名是建议名，职责与不变量是实施约束。路径相对 DuckDB 根目录，参考路径相对本地 GPORCA 的 `libgpopt`。

## 1. 对齐到什么程度

| GPORCA 参考点 | DuckDB 现有落点 | 处理 |
|---|---|---|
| `src/search/CJobGroupExpressionImplementation.cpp` 的 `ScheduleApplicableTransformations`，`src/xforms/CXformImplementation.cpp` | `src/optimizer/cbo/search/memo_search.cpp`、`Memo::InsertPhysicalExpression` | 保留已有 Implementation Job 和原生候选注册。物理表达式引用子 Group，尚无确定的子执行计划 |
| `src/search/CJobGroupExpressionOptimization.cpp`、`src/base/CCostContext.cpp` | `search_engine.cpp` 的 `BeginCosting / PrepareCost / PriceCost` | 保留请求、选中孩子、统计、属性和成本的绑定。参数按具体选择冻结，不能写回共享模板 |
| `src/engine/CEngine.cpp` 的 `PexprExtractPlan`，`src/search/CMemo.cpp` 的 `PexprExtractPlan / PexprExtractSelectedPlan` | `CostBasedOptimizer::SelectPlan` 的 `result.best`，`native_plan_selection.cpp` | 递归使用选中记录的物理表达式和选定 child，校验属性，产出含实现、孩子和成本信息的物理树 |
| `CMemo::PexprExtractSelectedPlan` 的 scalar 分支、投影处理 | `native_rule_fragment.cpp` 的布局恢复、DuckDB 的 bound expression 与 ColumnBindingResolver | 保留 DuckDB 列语义。无需复制 GPORCA 的 scalar group、算子继承树或投影规则 |
| 抽取结束后的本地执行接口 | `src/execution/physical_plan/native_physical_plan_builder.cpp` | 由物理节点驱动，调用 DuckDB 原生构造原语。此处是 DuckDB 适配设计，不从参考库外层导入翻译器 |

GPORCA 此版本在根选择后对非 scalar 子项调用 `selected->PccChild(i)`，并将 operator、children、统计、成本组成 CExpression。对应到这里，**锁定根后只能沿同一条已定价的选择链走**。例如父节点为内存约束选中了 child B，即使子 context.best 是更便宜但占用更高的 A，抽取也必须得到 B。禁止按 Group 查当前 best，按最后一个 stage 取根，或按孩子的优化次序重排左右输入。

### 对齐检查点

- **根的选择只做一次。** 参考库的两个 PexprExtractPlan 重载按要求或请求查跨阶段 winner。DuckDB 的 SearchEngine::OptimizeStages 已校验版本并比较阶段结果，直接消费其 result.best。不得在抽取时另做一次跨阶段选择。
- **先核对请求，再固定孩子。** 参考库 `CCostContext::SetChildContexts` 要求选定 child 属于该槽的请求，且已定价、未剪枝。DuckDB 在 Seed 取得 child_plan 和 ExpressionOptimizationJob 从 frontier 取值时，分别对照当次 child ID 或 choice.context 与所选记录的 context。用物理槽写入，按已有请求顺序推进。复用现有约束，缺口在取值处校验。不要在抽取时重调 child_request 或按新阶段的 context 表查旧 ID。仅 Group 与 stage 相同不足以证明请求相同。
- **属性与所选组合一致。** 参考库 `CCostContext::IsValid` 调 DerivePlanProps 并检查要求。DuckDB 使用 PrepareCost 为具体孩子组合冻结的 properties，按原搜索语义处理可被强制的要求。抽取时逐节点校验 Satisfies，包括 enforcer 的输入按孩子自己的要求检查，输出按父请求检查。完成布局后核实证明仍指向正确列和来源。不得重跑 finalize 或成本比较。提前以 lower bound 剪枝的记录允许尚无孩子，但永远不能抽取。

这三点对应参考库的职责。DuckDB 中物理模板与请求参数分开、原生表达式由节点拥有、最终按本地 arena 构造，均为有意适配。R5 移除的是外部参数查找依赖，GPORCA 并未规定 DuckDB 的参数存储形式。

## 2. 现有转换与替换点

1. `src/include/duckdb/optimizer/cbo/search/memo.hpp` 的 PhysicalExpressionDescriptor 保存 origin、物理 ID、实现版本、级别、enforcer 和 order。它可由多个请求共用。`native_candidate_plan.hpp` 是逻辑变换提交设施，不适合作为已选物理计划。
2. `physical_candidate.cpp` 的 Register、StoreRecipe 和若干直接注册分支维护 NativePhysicalCandidateRecipe。PrepareCost 中 finalize 可以更换 ImplementationId、调整属性和统计。GetSourceCapabilities、seed、组合候选也读取该表。此表不能随下游路径清单一并删除。
3. `native_plan_selection.cpp` 的 Bind 校验后跳过 enforcer 生成 MemoBinding，Index 建对应关系，Attach 再挂回 ORDER、重绑聚合和程序。FreezeBoundaryPrograms 处理 TopN/TopKey。Collect 复制根路径生成 NativePhysicalPlanRecipe。深链的路径元素总量为各节点深度之和，最坏为平方级。
4. `cost_based_optimizer.cpp` 的 SelectStatement 为 EXPLAIN/PREPARE 改写路径或替换结果。SelectPlan 从 recipes 采集实现序列。OptimizeLogicalForInspection 返回逻辑树。Optimize 把两份结构交给 builder。
5. `native_physical_plan_builder.cpp` 的 Validate 逐条从根沿路径走，校验并生成 implementation、single_source 和各类 program 的地址索引。CreatePlanInternal 按索引构造。`physical_plan_generator.cpp` 的 selected_builder、`plan_cte.cpp` 和 `plan_prepare.cpp` 存在递归回调依赖。

保留原来每一项校验的效果。删除的核心是重复表达拓扑和跨结构重新定位实现。已有固定算法构造、能力判定、原生程序和依赖处理应下沉复用。

## 3. 数据模型与唯一所有者

| 生命周期 | 权威内容 | 禁止内容 |
|---|---|---|
| Memo 的物理 GroupExpression | 结构身份、实现变体、origin、子组槽、enforcer 规格 | 具体请求的选定孩子、可变执行状态 |
| SearchCandidate → FinalizedCandidate → CostContext | 具体选择的不可变实现参数、统计、输入、属性、成本。沿用已有 children | 共享模板上的覆盖写、执行算子、整棵复制的逻辑计划 |
| NativeSelectedPhysicalNode | 一棵按使用位置展开的物理树，查询内独占，允许 move。每节点携带所需的 DuckDB 局部语义、参数和输出布局 | 外借 Memo、provider、CostContext、Binder、回调捕获或要求重新查表的 ID |
| DuckDB PhysicalPlan | 原生 arena、PhysicalOperator、依赖和执行期所有者 | 指回已销毁的抽取树或临时列映射 |

`NativePhysicalSelection` 持有 `unique_ptr<NativeSelectedPhysicalNode>` 和一次性告警信息。每个节点包含以下信息。

- **来源**分为已选实现、已选 enforcer、布局适配、语句包装或结果节点。已定价节点可用查询内的来源 ID 做诊断，原始指针与路径不可作为身份。布局节点记录触发原因，不伪造 CostContext 或再次累加成本。
- **实现与参数**用一个受约束的标签和匹配的参数对象。复用 NativePhysicalImplementation 及原生 program。可用有判别的值类型或私有构造加工厂，禁止无约束的多个可空参数任意拼装。实现 ID 的 alternate 变体不得丢失。无附加参数的叶子也有明确实现。
- **局部语义**可先使用从 snapshot 独立复制的 DuckDB 无孩子 LogicalOperator 保存表达式、bind data、类型等。仅作该节点参数载体。默认 children 为空，不能以它的类型重新挑算法。优先复用原生表达式、类型和执行参数，不另建平行的 HashJoin、Filter 等算子类族。
- **孩子**由物理节点按物理槽顺序独占。普通共享 CostContext 按出现位置实例化，表索引和可变数据相互隔离。CTE 引用用显式生产者身份与作用域，不能复制执行生产者，也不要通过共享任意 PhysicalOperator 实现 DAG。
- **布局与证明**保存所需输出类型、列顺序、位置映射及构造需要的属性证明，如 single_source、order、partition、CTE 策略。保留选中成本、构造基数和必要诊断。完整统计对在抽取时验证，若无下游需求不保留整套搜索统计或 key，特别是 key.inputs 中的生产者引用。
- **所有权**只共享经审计不可变且生命周期足够的对象。需要 move 的表达式、可变 bind data 和动态过滤状态每次实例化独立持有。选定结构在校验后封闭，构造器一次性消费。禁止在共享参数上就地绑定或对已消费计划重试。

### 候选参数的迁移

将搜索期的原生参数拆为公共来源信息和按实现族约束的冻结数据。共用一个类型定义，沿用现有头文件分层，避免 execution 依赖整个 search_engine。通用搜索仅透传轻量的只读句柄，不理解具体算子。原生 provider 负责创建和验证，测试用抽象 provider 不必伪造原生参数。

- PrepareCandidate、seed、enforcer 都走同一参数合同。finalize 无变更时复用，有变更时返回与新 ID、cost、properties、statistics 同一批的参数。成功后一起发布，失败、取消和剪枝不会使未完成记录可抽取。禁止沿用旧参数配新 ID。
- 保留 ImplementationId 的搜索身份职责。当前 `search_engine.cpp` 用其做排序、去重和同成本比较。先保留分配次序、复用条件和上限，包括不复用的特殊程序。可保留受限的参数驻留索引供创建时去重，不能从 CostContext 仅凭整数回查构造参数。哈希碰撞做等值比较。禁止用对象地址改变比较次序。
- 将现有 GetRecipe 的合法性、provider 隔离、Memo version/revision 检查迁到参数消费边界。区分 PrepareCost 前的基础参数与最终参数。原有 `PhysicalOperatorId` 的变体编码集中处理，禁止在多处猜测奇偶语义。验证搜索期身份与最终物理模板相容。
- NativeAggregateRecipe、NativeWindowRecipe、NativeSampleRecipe、NativeTopNRecipe、NativeTopKeyRecipe 等已有局部程序保留有用语义。按原时点冻结。TopN/TopKey 依赖整棵已选输入的部分在布局后绑定。若发现绑定改变了参与竞争的算法、属性或计价条件，停止该族切换，先补齐候选合同。单纯全局更名没有验收价值。

## 4. 抽取与构造顺序

1. 在 SelectPlan 局部对象销毁前固定 result.best 和版本。复用 CheckPlan 的全套断言，包括可执行性、stage、provider、统计对及原始输出、组代表、物理 origin/变体/子组、属性满足和 enforcer。保留失效检查、预算计数、中断和深度、节点上限。检测当前递归栈中的 CostContext 环，不按 GroupId 去重。
2. 按物理孩子递归。普通节点核验逻辑来源和物理子槽一致。ORDER enforcer 是同组单孩子显式物理节点，保留完整层次，按输入布局重绑 key。CTE 在进入 query 子树前登记 producer 选择和 policy，离开作用域撤销。每次实例化分配独立的原生表索引。
3. 从 `NativeRuleFragment::CopyNode` 抽出共享的局部布局处理。跟踪代表组槽 → 使用方原组槽 → 当前实例输出位置 → 实际 ColumnBinding。用 GetGroupSlotMapping、原始 child bindings、重复列出现次数和 EqualsIncludingCollation 校验。处理 projection map、project_none、实例重绑、聚合表达式副本和根输出顺序。位置敏感输入缺少必要排列时在相应边插显式布局 projection，继承正确基数和来源证明。不能把所有 projection 都当透明。
4. 在抽取阶段完成 TopKey 配对和 TopN/TopKey 程序冻结与绑定，保留 LogicalPlanVerifier 检查。逻辑检查及只展示逻辑结果的分支在此分流，保留 ColumnBinding，不执行 builder 专用的 scan 绑定或依赖回调。需要继续构造的 EXPLAIN 在消费表达式前渲染所需内容。
5. 仅执行构造路径做 builder 预检。在原生列引用改写前完成 TopN/TopKey 校验、staged scan 绑定、CTE 作用域与 LimitedDistinct 许可检查等。随后按原生边界解析类型和列引用，保留 Table In/Out 的独立输入处理。构造后方可核实的条件如真实来源数量、producer 能力继续做后置校验。构造失败不发布结果，不吞掉中断或重选。
6. NativePhysicalPlanBuilder 以已选节点为入口，按实现调用固定构造函数。普通节点递归构造孩子，特殊节点自行控制顺序、作用域或融合。保留 arena、依赖、profiler、repeatability、副作用、debug wrapper、基数及 Verify。只有完整成功才交付原生 PhysicalPlan。

### 复用原生逻辑树接口的边界

首选抽出可共享的局部输入布局、表达式解析与接收已构造孩子的原生 helper。现有 ResolveOperatorTypes、LogicalPlanVerifier、ColumnBindingResolver、NativeFrozenPlanScope 和动态过滤设施中有接口依赖真实逻辑 children。不能简单清空 children 后直接调用，也不能自行复制一份不完整的解析器。

局部类型解析可先验证 `native_rule_fragment.cpp` 内的 NativeFragmentInput。它已有 types、bindings 和表索引语义。仅对确认只读取直接输入布局的算子，抽出共享输入载体，按物理槽临时装入每个孩子的实际列布局，调用原生类型解析和 GetColumnBindings，保存输出后立即移除载体。载体禁止估算、执行、进入最终产物或冒充真实来源。对需要具体孩子类型、下探来源或穿越 CTE 的接口，必须使用真实信息。先用同输入的原生结果验证，再扩大复用范围。

例如选中的 Join 按右侧先优化，物理槽仍为左、右。若左孩子原输出为 `[a,b]`，实际为 `[b,a]`，则原槽到实际位置为 `[1,0]`。父条件 `a = r.x` 的左侧指向左输入位置 1，右侧按右输入独立解析。若上方还有针对 a 的排序，则从该层实际输出重新求位置，不能沿用左孩子的位置 1。用同类型、不同取值的列构造测试，避免错误仅靠类型校验漏过。

允许在这些原生接口内部使用**受限的临时逻辑视图**。建议将节点自有局部对象按物理边临时移入原生 children，原地完成校验或解析，按相同槽移回。每次只存在一个可变所有者，禁止深拷贝整树和长期并存双拓扑。限定允许的操作，核对节点未被替换、重排、裁剪或增删。异常时整份未发布产物安全销毁，不能从析构函数抛错。需要改形的布局投影在视图建立前显式完成。检查多个阶段是否可合并，避免对每个子树重复组装。

视图不得作为实现分派、递归构造或传递算法的媒介。正常构造入口不接收整棵逻辑树，不调用 `generator.Plan(logical)`。若仍需整树原生访问，在验收记录列出具体调用、次数、原因及开销。逻辑 inspection 可单向移交逻辑树。若必须长期保留独立逻辑树和物理树、平行遍历找对应节点或依靠逆向查表，停止并重新评审。

## 5. 分布式边界

当前只验收 H=1，保留现有本地拓扑和能力拒绝条件。将来 H>1 的数据移动应像 enforcer 一样拥有明确的物理输入、分布要求、输出分布、阶段边界与网络、序列化、缓冲成本，在搜索中竞争。抽取不自动补 Motion。节点内本地 holder 只用于查询内构造，将来由单独的片段化步骤定义跨节点逻辑身份与元数据版本。本次不增加空实现、协议或虚构多机能力，本地 CTE exchange 也不能作为跨机证明。
