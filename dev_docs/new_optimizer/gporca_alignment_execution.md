# GPORCA 框架对齐实施记录

- 总清单：[A0–A7](gporca_alignment.md)；目标合同：[A0 对应表](gporca_alignment_a0.md)。
- 当前状态：A0–A4 与授权的五项交付物已完成，最终 CBO 510/510；见 [最终审计](gporca_alignment_a4_audit.md)。下文按发生顺序保留切片证据，历史“未完成/开放”描述只对应当时状态。A5–A7 及原有独立产品门仍保持各自边界。
- 后续框架复核的五项必要对齐工作已登记为[主清单 A5.1–A5.5](gporca_alignment.md#a5后续框架对齐与算子迁移进行中)，均为待办；本轮仅更新文档，未实施或新增测试证据。

## A0：参考和框架合同

2026-12-08 已提交 `5c8981e7f60` 并 push。固定 73 个参考文件的原始字节指纹、状态/方法索引及 41 个已有未提交文件的处置记录；完成类/方法/状态、所有权、适配例外、目标接口和测试位置对应。检查参考指纹、JSON、文档链接和空白；既有产品源码未改。本地参考可更新，后续按实际文件差异登记，不改写 v1。

## A1.1：Job 所有权与规则执行接入（切片已验证）

此切片替换 scheduler 对通用回调的直接拥有方式，建立后续 typed Job 的执行/等待/完成生命周期；不是完整 A1 或 A4 验收。

合同与文件：

- `src/include/duckdb/optimizer/cbo/search_scheduler.hpp`：`SearchJob` 为不可复制、不可移动的多态执行对象；`Execute() -> SearchJobResult` 区分 YIELD 与 COMPLETED。`ScheduleJob(SearchTaskKey, unique_ptr<SearchJob>) -> SearchTaskId` 将所有权交给 scheduler，去重后的新对象立即销毁。
- `src/optimizer/cbo/search_scheduler.cpp`：task 拥有 job。YIELD 时保留同一对象和状态，等待已有依赖完成后继续；完成后释放 action，保留完成记录供后续去重和依赖查询。执行异常时清理全部未完成 action，原异常继续抛出，失败 scheduler 不可恢复。可选预算耗尽不伪造完成。
- `rule_registry.*`：`NativeRuleSearch::TransformationJob` 接入已有原生规则匹配、生成和原子提交；对应原框架 transformation 职责，不冒充 Group/Expression exploration job 的完整实现。
- `test/optimizer/cbo_scheduler.cpp`：已完成 child 的 action 先释放，再运行等待它的 parent；执行失败后其他待执行 action 也释放；typed job 的状态在等待/恢复中保留，重复 key 不重新执行或重复释放。

验证记录位于 [本切片证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a1_job_lifecycle_v1/result.json)。原 scheduler 上两项资源释放测试实际失败，0 通过/2 失败，见 `red/tests.log`；RED 的测试编译和链接通过。新增 typed job 测试另验证直接对象入口及晚到依赖。随后 24 步 C++17 无 sanitizer 构建通过，生命周期/调度 13 项通过，完整 `[cbo]` 433 项通过、0 失败、0 跳过，59 秒。构建至回归结束的 56 个 CBO 源码/测试文件和 7 个明确引擎/运行输入身份相同；原先未提交的非接口文档路径内容未变，接口文档仅保留 A0 已提交的说明增量。文档/JSON/格式检查通过，未启动完整默认或所有产品门。

迁移边界：`ScheduleTask` 暂作 callback 适配入口，SearchEngine 的 context/evaluation 仍使用旧结构。A2 的物理 Memo、A3 的 OptimizationContext/CostContext 及 A4 的 Engine/各类 Job 状态机均仍开放。新 Job 基础接口和资源释放测试不能作为这些工作包的完成证据。

清理责任归 A4：SearchEngine 最后一个生产调用点迁到相应 typed Job 并通过回归后，删除生产 `ScheduleTask` 和 `CallbackJob`；测试如仍需闭包，使用测试内的 Job 适配器。旧 context/evaluation 和全局 Explore 编排被新流程替代后同步移除，不留注释旧实现或永久双路径，不统一拖到 A7。

## A1.2：Memo 与原生快照的稳定拥有关系（切片已验证）

`NativeStatisticsProvider`、`NativePhysicalCandidateProvider` 和 SearchEngine 保存 Memo 的借用引用；Memo 拥有的 snapshot 则向匹配、统计和物理配方服务发布只读引用。拥有者不能在发布引用后移动，也不能复制出混淆查询内身份的另一个拥有者。

- `memo.hpp` 明确删除 Memo 的复制/移动构造及赋值；`native_operator_view.hpp` 明确删除 snapshot 的复制/移动操作。`unique_ptr` 自身仍可以转移所有权，实际 snapshot 对象地址保持不变。
- `cbo_memo.cpp` 增加编译期合同，约束 Memo 身份与两类拥有者的地址稳定性。按真实 CMake 编译命令运行该测试单元的 `-fsyntax-only` 检查，原接口上三项合同均实际失败；记录于 [RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a1_stable_owners_v1/red_syntax.json)。未用缺失 include、未定义名称或链接失败代替合同失败。
- 现有原生 snapshot、ColumnBinding、Memo 只读访问和查询作用域 RAII 继续复用。后续 Engine/Context 仍需遵守这些拥有关系，不能将本项理解为已经建立完整 CEngine 或完成物理 Memo。

随后 23 步 C++17 构建通过，包含三项编译期合同的真实测试单元编译；完整 `[cbo]` 433 项通过、0 失败、0 跳过，57 秒。56 个源码/测试文件和 7 个明确运行输入的身份前后一致，原有未提交工作未被纳入。实际 CBO unity 对象的 928 项编译依赖未出现 GPORCA/GPOS/naucrates 路径；此子集不代替完整产品/平台闭包。见 [结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a1_stable_owners_v1/result.json)。

## A1 基础合同验收

| 合同 | 当前依据 | 范围 |
| --- | --- | --- |
| 原生只读算子/表达式和匹配边界 | NativeOperatorSnapshot、Memo 只读访问和 NativeRuleAdapter；枚举前后检查 Memo 版本；现有 mutation/cancel/error 回归随本轮 433 项通过 | 复用 DuckDB 表达式及现有能力；Binding 可恢复状态归 A2/A4 |
| 查询作用域所有权和稳定引用 | CBO 入口先创建 Memo，再创建统计/provider/engine；A1.2 删除复制/移动；Memo 独占 snapshot，Job 由 scheduler 独占 | 不通过复制拥有者生成另一个查询内身份空间 |
| 完成/异常后的 Job 资源回收 | A1.1 两项有效 RED→GREEN，加 typed job 等待、恢复及去重回归 | Stage、Group 和 Expression 各类状态机仍归 A4 |
| 最终执行不借用规划期拥有者 | `cbo_plan_selection.cpp` 的 Window、Aggregate 用例在 provider/Memo 作用域结束后执行固定计划并重放；本轮完整选择通过 | 原生构造与退出作用域证据，不代表全部算子族已迁移 |
| 原生基础设施和 C++17 | 使用现有 RAII/容器/ClientContext 中断/预算；真实构建通过，当前 CBO 编译依赖子集不含 ORCA 栈 | 无整库引入；完整产品/许可/平台门仍归 A7 |

A1 的基础边界和服务合同已具备，后续进入 A2 的统一物理 Memo；A2–A4 实现和相应验收仍开放。不得以本节替代整体框架等价或完整产品验收。

## A2 前置核对：物理表达式与构造配方身份

`NativePhysicalCandidateProvider::State::Register` 的当前 recipe key 包含逻辑表达式、Memo 版本、实现、顺序和估计基数；Window/Sample 的 finalize 还可能按选定子方案产生新 recipe ID。因此现有 `ImplementationId` 是固定构造配方身份，不能直接当作 GPORCA 物理 group expression 的语义身份，也不能将其 `estimated_cardinality` 放入物理 Memo 的等价键。

A2 必须区分“逻辑来源＋物理实现/策略＋子组＋必要属性参数”的物理表达式与 A3 按请求及选定子 cost contexts 冻结的构造配方。原生 provider 可继续提供实现服务，物理表达式及其生命周期归 Memo。物理插入和 enforcer 的 late insertion 不能把未改变的逻辑统计输入误判为查询变更；逻辑版本、实现闭包和待优化表达式游标须协同调整。这些是读取当前代码得到的接口约束，不是已经实现的新 API。

## A2.1：统一物理表达式存储与搜索接入（切片已验证）

首个运行回归在原实现上实际失败：native search 返回了胜者，但 root group 的表达式数仍为 1，没有物理表达式。见 [RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a2_physical_memo_v1/red/tests_result.json)。测试使用已有 API 观察实际搜索结果，不以缺失类型或编译错误代替这一缺口。

本切片合同：

- `PhysicalOperatorId` 标识 provider 登记的实现/策略模板，与冻结配方 `ImplementationId` 区分。原生 provider 为实现及普通/ordered-streaming 策略分配模板身份；所有 recipe 存储统一经 `StoreRecipe` 保存对应模板 ID，移除重复的容量检查。
- Memo 的同一个 GroupExpression 存储保存逻辑 snapshot 或独占的不可变 `PhysicalExpressionDescriptor`。物理键包含逻辑来源、模板/登记版本、子组、enforcer 与必要顺序参数；逻辑 epoch 作为有效性边界。估计行数、成本和最终 recipe ID 不进入物理表达式键。
- `InsertPhysicalExpression(...) -> optional<MemoInsertion>` 在共享 permit 下完成校验、去重与插入；预算拒绝/中断不留下半个表达式。物理插入不改变逻辑统计版本；逻辑插入/合并后旧物理模板失效，ID 不复用。逻辑和物理表达式的节点上限分别保持有界。
- `GetGroupExpressions` 返回组内有效的两类表达式，`GetLogicalGroupExpressions` 明确服务于逻辑匹配和 provider 的逻辑输入枚举。原有只读快照访问拒绝物理表达式，目录/逻辑图遍历显式跳过物理节点，避免 enforcer 的自边进入逻辑环检查。
- SearchEngine 使用可修改 Memo 的借用，在 mandatory incumbent 和可选候选进入评估前登记物理表达式。子请求从已登记表达式读取子组；BestPlan 记录实际物理表达式 ID。最终抽取核对该模板的来源、实现、版本、顺序、enforcer 和子组与选中配方一致。
- 直接 Memo 回归覆盖逻辑/物理分离访问、去重、逻辑变化失效、预算/中断原子性和容量；框架回归覆盖不同请求产生不同 finalized recipe/cost 时仍共享同一个物理模板；已有逻辑测试显式保留其逻辑遍历范围。

首轮 23 步构建通过，5 项定向和完整 CBO 438 项通过。随后补充回归证明：只检查逻辑版本会漏掉匹配回调内的物理插入，实际 RED 为 0 通过/1 失败，见 `matcher_red/`。修正为同时捕获逻辑版本及表达式数，既保持统计 epoch 稳定，又拒绝逻辑或物理图改写；仍然允许不改变表达式集合的内部只读缓存填充。

最终 7 步构建通过，43 项物理 Memo/匹配/调度定向通过，完整 `[cbo]` 439 项通过、0 失败、0 跳过，86 秒。56 个源码/测试文件及 7 个明确运行输入在最终构建/测试批次内身份相同，原先未提交的工作未混入本切片。见 [结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a2_physical_memo_v1/result.json)。没有运行完整默认或所有产品门，不把本批外推为完整 A2–A4 验收。

本切片还没有关闭 A2：Group 的表达式列表/状态、来源 xform 和可恢复 Binding，以及 A3 的优化/成本上下文归属，仍需后续迁移。provider 当前仍负责按请求生成定价描述；A4 接入完整 implementation/group jobs 后移除旧枚举编排，不以物理记录已经入 Memo 宣称原流程已经对齐。

## A2.2：Group 表达式列表与可恢复 Binding（切片已验证）

参考 v1 的 `CBinding.cpp` 指纹仍一致。本批采用固定根/子绑定游标及前缀进位方式，保留原生 pattern 的逻辑语义，不迁入 CExpression/CPattern 或 GPOS。

- Group 拥有按表达式 ID 排序的成员列表，逻辑和物理插入均登记所有者；合并有序归并列表，失败时恢复原父关系、输出映射和成员列表。组内视图和逻辑环检查不再扫描整个 Memo。物理追加的容量采用几何增长，避免逐次 `reserve(size+1)`。
- `NativeBindingCursor::Next(MemoBinding&)` 返回 MATCHED、EXHAUSTED 或 BUDGET_EXHAUSTED。持久帧保存组/表达式选择、候选头 ID 及子游标；最后一个子游标先进位，前缀变化后重建后缀。只发布当前一棵 ID 绑定树，不复制完整逻辑计划，不预生成整个绑定积，也不为每个 Next 重跑 DFS。
- 游标拥有 pattern，借用本次 Memo/预算；别名组坐标、原有 Join/Filter/Projection pattern 展开、深度限制和不复制扫描的合同保持。逻辑变更使游标失效，物理插入可发生在两次 Next 之间。回调消费接口仍用逻辑版本加表达式数检查回调自身不得改写图。
- 预算不足时不覆盖调用方上一次绑定；异常后不能继续使用失败游标。原 `NativeMemoMatcher` 和递归子绑定枚举实现已删除，`EnumerateBindings` 统一消费新游标，避免保留两套生产匹配流程。
- 三项新增游标测试在接口 stub 上已观察 0 通过/3 失败的运行 RED；另补充交错物理/逻辑记录的组合并/拒绝回归，以及 20×20 绑定积在有限预算下取得前五项的测试，用于区分真正的游标与整积预取/反复重放。

已有 439 项回归是组列表内部重构的行为基线；不以断言私有成员位置来测试结构调整。最终 23 步 C++17 构建通过，29 项 Binding/规则定向通过，完整 `[cbo]` 444 项通过、0 失败、0 跳过，86 秒。56 个源码/测试及 7 个明确运行输入身份在批内不变，原有未提交工作保持；格式及文档检查通过。见 [结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a2_binding_cursor_v1/result.json)。Group 状态、规则来源及 A3/A4 仍开放，未运行完整默认或其他产品门。


## A2.3：逻辑表达式首次 xform 来源

参考 `CEngine::PgroupInsert` / `InsertExpressionChildren` 与 `CMemo::PgroupInsert`：结果树的新节点继承规则与源表达式；根的 intermediate 为 false，新插入的子节点为 true。匹配绑定中的已有组叶子直接复用；去重不改写已有表达式的首次来源。本批四个相关参考文件与 A0 冻结指纹一致，见 [参考核对](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a2_expression_origin_v1/reference.json)。

- `RuleId` 移到 Memo 身份定义旁；`ExpressionOrigin` 保存规则、源表达式 ID 和 intermediate 标记。Memo 只在首次构造逻辑表达式时保存来源，查询接口按值返回；来源不参与语义去重键。
- `NativeCandidateSink` 在原子插入时传入来源；整棵候选树的新增中间节点传播同一源和规则。已有叶子、输入表达式和重复候选保留原记录；重复生成的规则/源/结果仍由 `NativeCandidateRecord` 完整追踪。
- 来源随新表达式一起提交或回滚；预算中断、无效列映射和异常不留下已回滚来源。Memo 校验给出的规则有效，源是目标组内的逻辑表达式。
- 本批覆盖逻辑 xform 来源。物理模板现有 `PhysicalExpressionDescriptor::origin` 继续表示逻辑源；实现变换的 Job 和规则来源接入随 A4 完成，不把 provider 枚举误报为已有完整 implementation xform 流程。

三项新接口桩回归运行后 0/3，通过合法插入再在缺失来源断言处失败，见 [功能 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a2_expression_origin_v1/red_runtime/tests_result.json)。首次扫描因合并后 shell 与测试扩展版本不一致而失败，原始日志另存；该加载错误不是功能 RED。构建驱动补入 `test_loadable_extension`，以后随 shell 和测试 bundle 一起更新。本批 [24 步构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a2_expression_origin_v1/green/build_result.json)成功；[专项测试](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a2_expression_origin_v1/green/focused/tests_result.json) 3/3、[完整 CBO](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a2_expression_origin_v1/green/cbo/tests_result.json) 447/447，0 失败、0 跳过，80 秒。合并后的 Parquet/LZ4 读写测试 1/1；56 个源码/测试指纹和 7 个显式运行文件指纹在测试前后不变，见 [本批结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a2_expression_origin_v1/result.json)。这些运行文件是声明的子集，不是完整产品闭包。本切片不关闭 A2–A4。


## A3.1：请求生命周期、阶段与固定成本上下文

对照 `COptimizationContext` 和 `CCostContext` 的源文件/头文件，四个文件仍与 A0 指纹一致，见 [参考核对](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_cost_context_v1/reference.json)。

- `OptimizationContext` 拥有请求键、UNOPTIMIZED / OPTIMIZING / OPTIMIZED 状态、最佳成本上下文及已完成定价/剪枝记录。原私有 Context 扩展它保存过渡调度信息，原 complete 布尔判断已删除；仅建立 mandatory incumbent 不会完成整个优化请求，预算耗尽保留 OPTIMIZING。
- `SearchStageId` 进入键的相等性和哈希，并沿实际子请求传递。不同阶段可分别定价、结束和缓存；同一阶段的相同请求复用完成记录，缺失阶段身份直接报错。本批多阶段测试是 SearchEngine 请求层的证据，尚不是 A4 Engine 阶段驱动验收。
- `CostContext` 取代原 `BestPlan`，原生 provider、抽取器和全部测试调用点直接迁移，不保留别名。记录关联实际物理表达式、优化请求号、最终配方、请求、派生属性、完整 `CostInput`、成本及固定的 `shared_ptr<const CostContext>` 子选择。对象在本地从 UNCOSTED 到 COSTING，完整定价后以 COSTED 发布；无效 finalize/属性或未完成预算不能伪造可执行成本记录。
- 相同物理模板/配方的不同优化请求分别枚举。通用请求号为 0；原生 source 能力变体使用从 1 开始的编号，避免与通用子请求混淆。剪枝仍以原生资源检查和可信下界为准，已剪枝记录可以保存下界，不能参与抽取；`IsExecutable` 同时要求 COSTED、未剪枝且资源可行。
- `GetOptimizationContext` 仅提供当前搜索内的只读检查视图；输入版本变化清空缓存时旧视图失效。成本记录的 ID 及已发布子选择在本次搜索中保持稳定，旧子选择不随同一请求后来的 best 更新而改写；成本对象创建数保持 100000 上限。

[四项目标 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_cost_context_v1/red_fixture_fix/tests_result.json) 在新接口桩上运行后 0/4：跨阶段错误复用、不同优化请求被拒为重复、缺少 COSTED 生命周期。首轮另有两项夹具误用了 SCAN 的 arity，已修正并重跑，原始日志保留。[原生请求编号 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_cost_context_v1/red_native_request/tests_result.json) 为实际 provider 行为，0/1；首次框架 GREEN 为 4/4。最终 [构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_cost_context_v1/green_final/build_result.json) 8 步成功；[专项](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_cost_context_v1/green_final/focused/tests_result.json) 5/5、[完整 CBO](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_cost_context_v1/green_final/cbo/tests_result.json) 452/452，0 失败、0 跳过，112 秒。实际 CBO 编译命令为 C++17、未启用 sanitizer；格式检查通过，56 个源码/测试及 7 个显式运行文件指纹在测试前后不变，原有未提交内容保持。原生抽取回归同时拒绝 UNCOSTED 和 pruned 记录。见 [结果摘要](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_cost_context_v1/result.json)；此运行不是性能基准或完整产品门。

本切片尚未关闭 A3：Group 的请求注册由下节 A3.2 接入；独立 relational requirements、selected/baseline 统计上下文、CTE/相关输入及其身份/失效仍需接入。物理模板生产、enforcer 和状态机仍需 A4 Job 驱动；旧 Evaluation、provider 枚举及 callback 调度的退出责任保持在 A4，不以类型迁移代替主流程验收。


## A3.2：Group 持有查询内请求注册

对照 `CGroup::PocLookup` / `PocInsert` 及 `COptimizationContext` 请求身份。四个相关源文件/头文件与 A0 冻结指纹一致，见 [参考核对](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_group_requests_v1/reference.json)。

- `Memo::Group` 持有按搜索会话隔离的请求哈希表；哈希冲突桶保存 context ID，SearchEngine 仍以完整请求键核对相等性。Context 对象由查询内搜索拥有，符合 A0 的 session 所有权合同；Group 负责登记和查找。
- `MemoRequestRegistry` 是不可复制/移动的 RAII 会话句柄，借用稳定 Memo。每个实际 SearchEngine 使用不同的 Memo 内会话号，即使两个 provider 的版本号和本地 context ID 相同，也不共享请求。
- 原 State 全局请求索引已删除。实际 `GetContext` 直接查 Group 注册表，命中相同请求则复用；登记失败回退尚未登记的 Context。表创建失败同时撤销跟踪条目，不产生无法清理的半个会话注册。
- 请求表使用逻辑 Memo epoch。物理插入不改变 epoch；逻辑插入或成功 merge 后旧请求不可查，重新登记使用 canonical group。失败 merge 不改变 epoch，原请求保留。合并不搬运旧请求表，避免把旧列坐标/统计身份带入新组。
- registry 跟踪实际登记过的原始组 ID，Clear/析构只移除本会话条目，包含合并前的组；回滚删掉的组 ID 不会被解引用。同步输入版本时先释放旧任务，再清理注册，最后释放旧 Context，之后才可复用本地 ID。
- `GetOptimizationContextCount` 检查当前 canonical group 的有效注册数，供合同测试/诊断使用；不构造计划或改变搜索。碰撞桶支持幂等登记，拒绝无效 context ID。

[五项新接口桩 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_group_requests_v1/red/tests_result.json) 为 0/5，均在合法搜索或插入后因缺少注册/查找结果失败。精确 [RED 补丁](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_group_requests_v1/red/source.patch) 和基线 commit 一并保存，仅作历史失败复现证据，不是生产兼容路径。[24 步构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_group_requests_v1/green/build_result.json)成功；[专项](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_group_requests_v1/green/focused/tests_result.json) 5/5、[完整 CBO](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_group_requests_v1/green/cbo/tests_result.json) 457/457，0 失败、0 跳过，103 秒。C++17、未启用 sanitizer，格式检查通过；56 个源码/测试及 7 个显式运行文件指纹前后不变，原有未提交内容保持。见 [本批结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_group_requests_v1/result.json)，不作为性能基准或完整产品门。

本节不关闭 A3：独立 relational requirements、selected/baseline 统计上下文、CTE/相关输入身份与原生统计适配仍待接入。Group/GroupExpression 状态由 Job 驱动、完整 Engine 阶段和旧 callback/全局枚举路径的移除仍归 A4。


## A3.3：输入统计快照、关系统计需求与前缀传递

参考 `COptimizationContext` / `CCostContext` 与 `CReqdPropRelational` 的六个源文件/头文件，仍与 A0 冻结指纹一致，见 [参考核对](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_input_statistics_v1/reference.json)。本节接入输入合同，尚未关闭完整计划统计派生。

- `RequiredRelationalProperties::statistics_columns` 独立于物理输出 columns，使用原生稳定槽和类型；请求入库时按组坐标映射、校验、排序去重，进入完整键及哈希。统计需求可以包含不出现在物理输出中的列；同组 enforcer 保留需求，其他子坐标不盲目继承，算子可明确给出子需求。
- `NativeStatisticsSnapshot` 保存只读输入点估计、原生 `CardinalityValue` 表示、独立 `max_cardinality`、已知/未知标记、列绑定和原生列元数据。`BaseStatistics::Copy` 冻结嵌套元数据；内容比较使用原生二进制序列化，避免按地址区分相等输入，也不新建统计估算语义。序列化仅服务查询内相等性，不声明新的持久格式。上界来自原生统计，不能由点估计或保留比例补造。
- `OptimizationInputs` 将外部 current/baseline 帧和 CTE producer 输入纳入实际请求身份。输入须属于同一统计 session/query/参数及逻辑 Memo epoch，输出绑定和类型匹配 producer；外部帧保留深度与顺序，CTE 输入按原生 TableIndex 规范化，冲突 producer 拒绝、相同重复登记去重。
- 对提供了外部统计、且组实际使用相关列的请求，同时核对 available correlations、帧深度、绑定和 baseline。没有显式输入的旧逻辑统计路径继续可用，不据此声称完整相关计划统计已实现。CTE 在本节有输入/身份合同，不宣称新增 SQL CTE 执行能力。
- `child_request` 改为接收完整 `OptimizationContextKey` 和 `shared_ptr<const CostContext>` 固定前缀；它可给出子输入上下文，默认继承外部/CTE 帧。`finalize` 同样接收完整键和已选子成本对象。mandatory incumbent 与可选枚举都使用这一入口，后续前缀选择不会改写已有 CostContext 的输入。
- 原生产/测试调用点已迁移，不保留旧 property-only callback 签名、适配重载或临时 `context_*` 入口。`derive` 仍是只读属性推导服务。provider 按请求枚举的控制权及旧 Evaluation/CallbackJob 仍须在 A4 迁移后移除。

[首轮新接口桩](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_input_statistics_v1/red/tests_result.json)运行后 0/5；加入实际前缀回归后 [RED 0/6](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_input_statistics_v1/red_prefix/tests_result.json)，涵盖元数据别名、输入未到达定价、遗漏关系统计键、未拒绝非法帧和看不到选定前缀。RED 补丁保留在同目录。可控框架估计不携带语义行数上界。首次 GREEN 构建发现 TopKey 转发器残留旧参数，修正后重新构建；该编译失败不计作功能 RED。最终 [18 步构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_input_statistics_v1/green_v2/build_result.json)成功；[专项](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_input_statistics_v1/green_v2/focused/tests_result.json) 6/6、[完整 CBO](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_input_statistics_v1/green_v2/cbo/tests_result.json) 463/463，0 失败、0 跳过，108 秒。C++17、未启用 sanitizer，格式检查通过；56 个源码/测试及 7 个显式运行文件指纹前后不变，原有未提交内容保持。见 [本批结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_input_statistics_v1/result.json)；不作为性能基准或完整产品门。

完整 A3 尚有后续：从具体选定计划派生并冻结 current/baseline 输出统计，接入原生 relational domain、相关/CTE 统计服务和子统计需求分解；不能用 `CostContext.input` 或本节输入快照代替完整计划统计。原生硬内存/语义证明仍独立于估计。A4 仍需真正的 Group/Expression Job 生命周期、Engine 阶段及统一抽取主流程。

A3.3 合并公共文件系统接口后的集成验证：`b93af526aee` 上完成 376 步重建，专项 6/6、完整 CBO 463/463，0 跳过，100 秒；62 个源码/测试及 7 个显式运行文件指纹前后一致，无温控中止。见[集成结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_input_statistics_v1/post_merge_fs_v1/result.json)。Rocks 存储未启用，此结果不外推为完整产品门或 A3/A4 完成。

### A3.4a：完整原生统计快照

`NativeStatisticsSnapshot` 私有持有完整 `NativeStatisticsView`，冻结和 `CopyStatistics` 导出均对列元数据以及关系列的 `list_stats`、`base_stats`、`value_bounds` 调用原生深拷贝。域及来源、原始基数表示、保留比例、独立语义上界、唯一键和标签随快照保留；导出对象的修改不能改变快照。关系相等性覆盖这些内容，SEMI/ANTI 证据由原生 `SemiAntiJoinDomainEvidence` 比较自身私有状态，避免按当前估计反推证据。未新增估算公式或统计语义层。

[新接口浅拷贝桩 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_complete_statistics_v1/red/tests_result.json) 为 0/2，15 个 section 分别暴露别名和遗漏的身份字段；原始补丁保留用于复现。修复后 [25 步构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_complete_statistics_v1/green/build_result.json)成功，[专项](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_complete_statistics_v1/green/focused/tests_result.json) 2/2、[完整 CBO](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_complete_statistics_v1/green/cbo/tests_result.json) 465/465，0 失败、0 跳过，85 秒。实际 CBO 编译命令为 C++17、未启用 sanitizer；格式检查通过，58 个源码/测试与 7 个显式运行文件前后指纹一致，原有未提交工作保持。见[本批结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_complete_statistics_v1/result.json)。

此切片补齐完整统计值的拥有和身份合同，尚未接入从固定子 CostContext 派生 current/baseline 输出统计；后者及原生定价接入仍为 A3 后续，Engine/Job 主流程仍为 A4。以上不是完整产品门或性能验收。

### A3.4b：固定子统计的原生派生服务

`NativeStatisticsProvider::GetPlanStatistics` 接收固定选定的完整子快照，校验查询/Memo 版本、producer、布局、类型和估计；缺失、空、foreign 或 stale 输入不能替换为代表子计划。按合并前后组坐标重排列及唯一键位置，再交给同一个 `DeriveExpression` 与原生 `RelationStatisticsHelper`。只复制算子及布局载体，不抽取第二棵逻辑子树、不新增估算公式。选定派生不读写该表达式的代表计划缓存；零子节点通过 arity 校验后复用原生叶统计。借用 Catalog origins 仍留在 provider 内，选定路径不伪造完整 population 来源。

首次构建的异常断言宏不符合仓库要求，修正后以原生异常匹配器重建；此编译失败不计功能 RED。[API 桩 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_plan_statistics_v1/red_fixture/tests_result.json) 为 0/2、8 个 section 失败，暴露回退代表统计及未拒绝非法输入。新增合并组列置换用例保留既有坐标语义。最终 [18 步构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_plan_statistics_v1/green/build_result.json)成功，[专项](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_plan_statistics_v1/green/focused/tests_result.json) 3/3、[完整 CBO](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_plan_statistics_v1/green/cbo/tests_result.json) 468/468，0 失败、0 跳过，112 秒。Projection/Filter/Join 的预期结果直接来自同输入下的原生统计服务；选定与 baseline 两次派生不污染代表统计缓存。58 个源码/测试与 7 个显式运行文件指纹前后一致，格式检查通过；实际 CBO 编译为 C++17、未启用 sanitizer，原有未提交工作保持。见[本批结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_plan_statistics_v1/result.json)。

仍需让实际 CostContext 成对持有 current/baseline 输出，并使原生定价消费它们；相关/CTE 专用统计能力未在本节新增。此服务接入不计为完整 A3/A4 或产品门完成。

### A3.4c：CostContext 输出统计与原生定价

参考冻结的 `CCostContext::DeriveStats` / `FOwnsStats` 与 `CExpressionHandle::DerivePlanStats`，由实际 `CostContext::DeriveStatistics` 取得固定子成本对象的 current/baseline，先派生 baseline、存在子统计差异时再派生 current；两份成功后才发布。无计划差异时可共享查询内 Group 统计，current 或 baseline 独立派生都会影响父节点；同组 enforcer 透传所选子统计对。统计发布前核对阶段、查询/Memo 身份和输出坐标，保留原生完整域、元数据及独立语义上界。组缓存随逻辑 epoch 清空，列置换复用同一个原生视图映射，并重映射唯一键位置。

定价回调改为接收所属 `const CostContext &`，迁移所有原生、框架和直接调用测试，移除旧 key/children 签名。Scan/Filter/Project/Join/Cross/Sort 的实际定价读取其完整输出/子快照，成本基数和计划提示分别调用原生 `GetCardinalityForCost` / `GetCardinalityForPlan`，不从整数显示行数或后来的 best child 补造统计。子成本的未知标记仍可使成本判断更保守；估计减少不修改独立硬内存证明。

`FinalizedCandidate::statistics` 是固定原生物理程序的可选完整统计细化，对应逻辑派生后的物理统计服务；`CostContext::RefineStatistics` 验证两份后一起替换，随后才发布成本记录。SYSTEM ROWS 采样暴露了必要性：程序 rate 为 0.02，选定输入估计 2000，物理估计 40，逻辑 SAMPLE 的 count 上限估计 200 不能向父 Projection 冒充物理输出。逻辑与物理采样共享因子化的原生 `ExtractSampleStats`，物理服务使用已冻结程序的真实 rate，从完整子视图一次派生域与保留比例；原 rate 和执行用例保留，不复制 CostInput 标量充当完整统计。行数上界仍由原生 SAMPLE 的结构规则确定。

原相关输入测试中的控制成本方案不能再绕过缺失的原生输出统计：缺 baseline 仍先拒绝，匹配的帧仍登记并继承到子请求；实际相关输出统计服务未实现时明确拒绝可执行方案。测试保留输入身份与继承断言，相关/CTE 专用执行服务仍归 A5，未伪造未知 baseline。

[最初原生路径 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_cost_statistics_v1/red/tests_result.json) 0/2；[扩展 API 桩 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_cost_statistics_v1/red_pair/tests_result.json) 0/4，覆盖固定 current10/baseline100 与另一选择5/100、缺失/foreign baseline 及取消。首次专项 4/4 后完整 CBO 为 470 通过、2 失败，上述采样问题及相关能力缺口据此处理，原始日志保留。另增加原生统计回调在 baseline 成功后、current 阶段实际抛错，以及物理细化的有效 current/foreign baseline 不得部分替换的回归。

最终 [24 步构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_cost_statistics_v1/green_physical/build_result.json)成功，[专项](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_cost_statistics_v1/green_physical/focused/tests_result.json) 6/6、[完整 CBO](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_cost_statistics_v1/green_physical/cbo/tests_result.json) 474/474，0 失败、0 跳过，104 秒。格式检查通过，实际 CBO 编译为 C++17、未启用 sanitizer；60 个源码/测试及 7 个显式运行文件指纹前后相同，原有未提交工作保持。见[本批结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_cost_statistics_v1/result.json)。

A3 后续仍需显式分解原生子统计需求并核对资源/执行准入合同；A4 的实际 Job 状态机、阶段/闭包失效、旧控制路径移除及整体验收仍开放。此门不作为性能或完整产品门。

### A3.4d：子统计需求与执行准入

对照冻结的 `CReqdPropRelational::Compute → CLogical::PcrsStat`，原生候选在构造阶段准备只读统计依赖：算子实际捕获的 scalar 输入列、父请求输出列的 child 映射、SetOp 位置对应列以及 enforcer 的同组排序键。投影输出需求与 Filter 谓词专用列分别进入子请求，不盲目复制父 slot 或请求无关全部列。外部/CTE 帧及原生 source request 的设置保持；需求按 slot 去重。子需求使用物理表达式记录的 raw child 坐标，由 `MakeKey` 唯一一次映射到 canonical 组；合并组 raw0→canonical1 的真实搜索用例验证了请求与输出元数据。构造阶段沿用预算和取消检查，回调仅组合预备好的只读需求。

`CostContext::IsExecutable` 现在要求 current/baseline 均存在，既有原生抽取门同步拒绝缺失任意一份的记录。[原代码 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_child_statistics_v1/red/tests_result.json) 0/2，4 个失败暴露缺失显式子输入及不完整统计通过执行/抽取。修复后专项 2/2；增加组置换、enforcer 与资源用例后为 4/5，资源夹具的同层未知谓词被原生保守合并，估计为 200，未达到测试前提。仅改用嵌套 Filter 构造低估计，没有修改估算公式。最终原生点估计小于 1，但 `IsEmpty` 仍为 false，严格 1 字节聚合内存准入继续拒绝，估计保留比例没有变成空输入或硬内存证明。

首次实现 [17 步构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_child_statistics_v1/green/build_result.json)成功，最后一次[仅测试单元的 2 步构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_child_statistics_v1/green_proof_fixture/build_result.json)成功；[专项](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_child_statistics_v1/green_proof_fixture/focused/tests_result.json) 5/5、[完整 CBO](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_child_statistics_v1/green_proof_fixture/cbo/tests_result.json) 479/479，0 失败、0 跳过，106 秒。格式检查通过；60 个源码/测试与 7 个显式运行文件前后身份相同，CBO 实际 C++17 编译、未启用 sanitizer，原有未提交工作保持。见[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a3_child_statistics_v1/result.json)。

A3 的首批原生统计/请求/成本合同已有上述贯通证据；完整 A2/A4 仍需实际 Group/Expression Job 状态、阶段/闭包与失效管理、移除旧控制循环和整体验收。未运行完整产品或性能门，原有 bounded partition metadata 七项 RED 未计为本门关闭。

### A4.1：表达式级变换入口

`NativeBindingCursor` 在同一持久游标中固定指定逻辑表达式根，子组仍按需枚举 Cartesian 组合；不遍历同组兄弟根后再过滤。表达式入口拒绝物理和 opaque 根；通用组入口保留其合法用途。两种入口共享回调局部图修改保护、逻辑版本及预算检查。实际 `TransformationJob` 持有 `GroupExpressionId`，`ApplyRule` 使用表达式入口；旧按组 ApplyRule 已删除，候选暂存、原子插入和来源语义保持。

[组入口代理桩 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_expression_jobs_v1/red/tests_result.json) 为 0/3、4 个断言失败，覆盖合并后选择非首表达式、固定根下子组合及非法根。修复后 [19 步构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_expression_jobs_v1/green/build_result.json)成功，[专项](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_expression_jobs_v1/green/focused/tests_result.json) 3/3、[完整 CBO](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_expression_jobs_v1/green/cbo/tests_result.json) 482/482，0 失败、0 跳过，115 秒。格式检查通过，60 个源码/测试及 7 个运行文件前后指纹一致；原有 dirty 工作保持，参考探索 Job 文件与 A0 冻结指纹相同。见[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_expression_jobs_v1/result.json)。

这只是实际表达式 Job 的必要前置。原全局探索饱和循环仍待 A4.2 的 Group/Expression 生命周期及依赖调度替换；Engine、实现 Job、优化层级、阶段失效、抽取与整体 review 尚未完成，不能据此关闭 A4。后续步骤见 [A4 实施计划](gporca_alignment_a4_plan.md)。

### A4.2a：探索 Job 与 Memo 生命周期

探索控制已由 GroupExplorationJob、ExpressionExplorationJob 与 TransformationJob 的实际依赖替换原 rule × group 饱和循环。Group 等待表达式任务，Expression 先等待共享子组，再等待自身变换；恢复后沿原状态继续。Memo 的 Group/GroupExpression 按搜索会话持有 Unexplored/Exploring/Explored，RAII 注册表负责退出清理。完成状态绑定全局逻辑版本；插入/合并使旧闭包失效，物理描述插入不失效。MEMO_VERSION 规则允许读取任意组，因此目前采用保守全局失效；版本改变后复查闭包，不能假定只有本组表达式列表变化才需要重访。

全 Memo 便利入口只协调同一组 Job 路径，不再持有第二套规则饱和算法；本切片时生产入口仍使用该范围，根组收束见 A4.2b，Engine 主 Job 接入仍需后续完成。Scheduler 为实际拥有的 Job 分配任务身份，用于注册依赖和合并等待，完成后仍释放 Job；Expression 的 ChildrenExplored/SelfExplored 只在对应等待完成后进入。

原生产代码的子组闭包测试 RED 0/1，父规则先注册时曾在子组替代方案生成前运行；首版替换后 1/1。原生规则回归 5/6，暴露全禁用规则/零预算时仍调度协调任务的问题；恢复空规则集直接完成，不消耗可选预算。修正后完整 CBO 为 483/484，仅原 20 单位预算夹具的“必须进入生成器”前提失败；实际预算耗尽、上限和无部分插入断言均通过。新夹具保留 20 单位提前耗尽，另加 128 单位覆盖进入生成器后耗尽，两档均要求预算受限且 Memo 不部分改变，没有修改产品预算记账。

最终仅测试单元的 [2 步构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_exploration_jobs_v1/green_budget_fixture/build_result.json)成功，[规则专项](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_exploration_jobs_v1/green_budget_fixture/rules/tests_result.json) 24/24、[完整 CBO](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_exploration_jobs_v1/green_budget_fixture/cbo/tests_result.json) 484/484，0 失败、0 跳过，102 秒。60 个源码/测试和 7 个运行文件前后指纹一致，C++17/无 sanitizer、格式检查及原 dirty 保留检查通过；相关四个参考 Job 文件与 A0 指纹相同。原失败日志全部保留，见[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_exploration_jobs_v1/result.json)。此处不关闭 A4.2 或 A4。物理 implementation Job、实际轨迹、优化层级、Engine 阶段、根胜者抽取及完整 review 仍需后续交付。

### A4.2b：根组范围与完成闭包复用

`NativeRuleSearch::Explore(optional<GroupId>)` 的根组入口直接调度同一个 GroupExplorationJob；不提供 root 时的全 Memo 协调只用于独立便利调用，复用同一组 Job。实际 `CostBasedOptimizer` 调用已传入 root，不能再触发不可达组的规则。固定根下的新表达式和子组继续由已验收的依赖 Job 完成；后续调用另一根组不会被前一根的完成缓存屏蔽。

根组代理桩的专项为 2 通过、1 失败，失败明确来自无关组触发规则；实际收束后 3/3。进一步增加已完成根组的预算断言，观察到同一闭包第二次调用仍消耗 1 单位（84 对 83）；完成状态按逻辑版本和启用规则集失效，因此可在取消/选项检查后直接复用有效完成状态。缺少 root 时的协调入口与原生缺省开关保持，未引入第二套遍历算法。

最终 [6 步构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_rooted_exploration_v1/green_completed_budget/build_result.json)成功，[专项](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_rooted_exploration_v1/green_completed_budget/focused/tests_result.json) 3/3、[完整 CBO](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_rooted_exploration_v1/green_completed_budget/cbo/tests_result.json) 485/485，0 失败、0 跳过，111 秒。60 个源码/测试及 7 个运行文件前后身份相同，格式与原 dirty 保留检查通过；见[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_rooted_exploration_v1/result.json)。Engine 的根请求创建、implementation/optimization Job、优化层级、阶段/失效与抽取、实际轨迹和全分支 review 仍开放，不据本切片关闭 A4。

### A4.2c：实现闭包、共享调度与根请求重绑

`MemoSearch` 统一创建探索、实现及物理实现变换 Job。原探索算法从 `NativeRuleSearch` 内部迁入同一工厂；后者保留原生规则应用、来源与候选服务，以及独立测试便利入口。实际 `CostBasedOptimizer` 不再顺序调用独立 Explore，而是将规则服务交给 Engine；MainJob、Group/Expression exploration、implementation 运行于同一 scheduler。Memo 的 `MemoSearchRegistry` 按会话拥有 Unexplored → Exploring → Explored → Implementing → Implemented，物理插入不改变逻辑统计版本。Group implementation 等探索，Expression implementation 等子组再生成自身模板，并处理模板实际固定的子组闭包。

`PhysicalCandidateProvider::GetImplementationTemplates(expression)` 只提供物理描述及固定子组，不依赖 required properties 或估计成本；物理来源保留已有逻辑 origin 和原生物理算子身份。`PrepareCandidate(physical, request)` 只准备指定 Memo 物理表达式的配方，保留原属性、统计和资源服务；enforcer 分开提供。生产按组 `GetCandidates` 已移除，直接服务检查迁入测试头文件，不作为另一套生产搜索算法。零预算的 bounded incumbent 服务保留，定价、完整统计对与执行准入仍走同一 CostContext 合同。

MainJob 在实现闭包完成后，以当前逻辑 Memo 版本重绑根请求；闭包中预算耗尽时也重建当前版本 mandatory seed，不能返回旧 epoch 记录。只允许逻辑 Memo 引起的规划输入版本变化；同一 Memo 下更改物理工厂语义会失败，模板生成前后同时校验 Memo/工厂版本。运行中的 scheduler 不被重置，已有 incumbent 保持不可变。跨次调用时，合法逻辑变换导致的 provider 版本提升不能把刚完成的闭包误清除；规则、阶段或同一 Memo 的语义变化仍失效。

[原代码 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_implementation_jobs_v1/red/tests_result.json) 0/1，证明父请求准备前缺少子组第二个模板。首版构建及专项通过后，完整 CBO 485/486，仅零预算已提交根请求仍标为 Unoptimized；修正提交/重绑时的 Optimizing 状态，没有放宽测试。增加原生规则实际插入后的 current/baseline、预算回退和旧 incumbent 不变检查；重复调用曾消耗 363 对 265 单位工作。另一个实际模板回调改变工厂版本却未报错，两项 [RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_implementation_jobs_v1/red_factory_scope/tests_result.json) 为 1 通过、2 失败。修复区分 Memo 版本更新与外部语义变动，保留[原未跟踪源码快照](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_implementation_jobs_v1/red_factory_scope/untracked_sources.json)，其字节指纹与修复前清单一致。

最终 [8 步构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_implementation_jobs_v1/green_factory_scope/build_result.json)成功，[专项](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_implementation_jobs_v1/green_factory_scope/focused/tests_result.json) 3/3、[完整 CBO](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_implementation_jobs_v1/green_factory_scope/cbo/tests_result.json) 488/488，0 失败、0 跳过，116 秒。64 个源码/测试/构建输入及 7 个运行文件前后身份相同，实际 C++17/无 sanitizer、格式、原 dirty 保留及 4 个参考 Job 文件指纹检查通过；见[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_implementation_jobs_v1/result.json)。

当前 Main → implementation → exploration → 旧优化回调是过渡顺序。A4.3 必须进一步实现 Main → GroupOptimization → GroupImplementation → GroupExploration，以及真实 ExpressionOptimization、优化级别/阶段、等待轨迹；删除旧私有 Context/Evaluation、StepContext/StepEvaluation、ScheduleTask/CallbackJob。不能以本切片关闭完整 Engine 流程、A4 或产品/性能门；固定计划执行与最终全分支 review 仍按原清单推进。

### A4.3a：实际优化 Job、级别与主调用顺序

Engine MainJob 先创建 GroupOptimizationJob；后者在 Initialized 等待 GroupImplementation → GroupExploration 闭包，随后绑定当前版本根请求，再推进 OptimizingChildren → DampingLevel → Completed。根任务身份不依赖可被逻辑版本重绑复用的 Context ID。Native 测试先创建子 incumbent，使旧 root ID 大于 0；逻辑变换后该 ID 实际成为选定子节点 ID，跨两个阶段仍无任务串线，根任务正常完成。

ExpressionOptimizationJob 持有请求、固定前缀、child context/choice 和后缀派生状态。子请求等待后恢复同一组合，前缀改变后重新计算后缀；完成子选择后准备完整统计、固定配方及属性，再独立定价/发布，最后推进下一组合。属性不满足直接尝试下一组合或结束，不发布 CostContext，也不标成 SelfOptimized。统计/属性准备和定价间可让出调度，但固定 child costs 与完整统计对由本任务持有，不重新读取后来的 best。原 `StepContext/StepEvaluation` 和私有控制 `Context/Evaluation` 已删除；完成的 frontier/seed 数据归实际 OptimizationContext，任务状态归 Job，不能将数据对象当作另一套执行循环。

物理表达式级别是模板元数据；同一原生优先级服务供 seed 与模板使用，避免同一算法重复出现于不同级别。参照冻结 `SetOptimizationLevel`，原生 hash join、hash aggregate（含 DuckDB perfect-hash 变体）优先 HIGH，其余为 LOW；未引入 GPDB 成本系数。Group 从可用最高级别开始，完成该级别任务后降至 LOW。优先级接口包含原生来源表达式，后续可按已有原生能力处理来源相关策略，不增加第二套 operator/元数据语义。

Context 在实现完成、GroupOptimization 实际开始优化后才成为 Optimizing；零预算尚未运行的根保持 Unoptimized，但可拥有已定价 incumbent。此项替代 A4.2c 的“提交即 Optimizing”中间适配，按参考 EevtStartOptimization 的起始点对齐，不将 incumbent 定价当成完成搜索。Group 的单调优化状态不代表所有 required/stage context 都已完成；新请求仍独立执行。

生产 `ScheduleTask/CallbackJob` 已移除；闭包便利函数仅在测试头文件内适配为真实 SearchJob。可选事件轨迹记录创建、执行、依赖等待/恢复、让出、完成及真实 FSM checkpoint，并带阶段身份；默认不收集轨迹。测试证明 Main 创建 GroupOptimization 早于 implementation，根 GroupOptimization 实际等待并恢复；成功叶表达式经过完整 checkpoint，属性拒绝不伪造定价完成。

[接口桩/旧控制 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_optimization_jobs_v1/red/tests_result.json) 0/2：实际成本记录 LOW1 先于 HIGH2，轨迹桩为空。首轮构建、专项 2/2、完整 CBO 490/490；新增边界夹具误用私有 CrossProduct 默认构造，按现有双子构造修正，该编译失败不算行为 RED。最终[仅测试的 2 步构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_optimization_jobs_v1/green_boundaries_ctor/build_result.json)成功，[专项](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_optimization_jobs_v1/green_boundaries_ctor/focused/tests_result.json) 4/4、[完整 CBO](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_optimization_jobs_v1/green_boundaries_ctor/cbo/tests_result.json) 492/492，0 失败、0 跳过，112 秒。64 个源码/测试/构建输入及 7 个运行文件前后身份相同，实际 C++17/无 sanitizer、格式、参考 4 文件及原 dirty 保留检查通过；见[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_optimization_jobs_v1/result.json)。

Engine 已实际调度每次 Optimize 的 Main/Job 和阶段身份，两个阶段的固定子图与轨迹已验证；当前仍由调用者逐次指定阶段。Engine 自主管理阶段序列、逐阶段最终结果及预算停止策略仍须补齐，不以标签隔离代替阶段管理。第一条原生路径的最终对照、取消/资源审计及独立全分支 review 尚未关闭；以上不代表 A4 或完整产品/性能门完成。

### A4.3a 合并后公共接口集成验证

正常合并 `90eea9e4aa9` 带入 `BaseTableFunction` 的 bind-data-copy 能力和公共复制语义；涉及公共头文件，合并前 492 项结果不能作为合并后的运行证据。保留原有未提交头文件改动，重新构建默认运行目标，单重负载、`-j1`、两 CPU affinity 和温控保护贯穿构建及回归。其间后续合并仅涉及未启用的 Rocks 扩展、对应测试及文档，未改变冻结的默认构建源码。

[构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_optimization_jobs_v1/post_merge_table_function_v1/build_result.json)成功退出，[完整 CBO 回归](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_optimization_jobs_v1/post_merge_table_function_v1/cbo/tests.log) 492/492，0 失败、0 跳过，121 秒，无温控中止。66 个源码/构建输入及 7 个运行文件前后指纹一致。公共头文件的原有未提交 diff 保持相同，其余 40 个原有路径指纹不变，见[保留证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_optimization_jobs_v1/post_merge_table_function_v1/preservation.json)及[集成结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_optimization_jobs_v1/post_merge_table_function_v1/integration_result.json)。此项关闭本次公共接口合并的默认运行验证，不关闭阶段管理、A4 最终验收或其他原有 RED。

### A4.3b：Engine 持有阶段序列与最终选择

`OptimizeStages` 在进入实际 Job 前冻结并验证阶段列表，拒绝空、无效和重复身份；记录各阶段的实际结果，由 Engine 循环调用私有单阶段运行器。原 `Optimize` 生产入口经过同一驱动，Main → GroupOptimization → implementation/exploration 的真实流程没有第二份实现。阶段共享同一 SearchBudget，预算结果立即停止后续阶段；先前阶段的可执行 winner 仅在统计和实现版本仍有效时参与最终选择，保留原阶段及固定子图，不改标签。阶段结果与最终选择分开保存，因此第二阶段无 seed 且预算耗尽时，仍可返回第一阶段有效 winner。

序列入口及 `CreateIncumbent` 在修改阶段状态前检查运行所有权；回调吞掉重入错误也会毒化外层搜索。原阶段生命周期仍在下一不同阶段的 `MemoSearch::Prepare` 中失效，阶段结果由驱动在每阶段结束时记录；这样保留相同有效阶段重复调用不消耗可选工作的既有合同。没有引入另一套规则策略或 GPORCA 依赖。原生跨阶段版本变化、重入时的生命周期保持和中途取消仍须专门补验，不能仅凭实现存在关闭这些门。

接口桩沿用旧单阶段控制时，[行为 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_stage_sequence_v1/red_exception_matcher/focused/tests.log) 为 0/3，分别缺阶段结果、无效列表拒绝及预算停止。首次夹具使用仓库禁止的 DuckDB `REQUIRE_THROWS_AS`，改为现有 `ExceptionMatches`；该编译失败不算行为 RED。初版 Engine 驱动构建成功、专项 3/3、完整 CBO 495/495。随后回调将调用者第二阶段从 7 改为 99，[新增 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_stage_sequence_v1/red_frozen_sequence/focused/tests.log) 为 3 通过、1 失败；Engine 改持私有阶段快照后，实际调度仍为接受时的阶段 7。

最终 [6 步构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_stage_sequence_v1/green_frozen_sequence/build_result.json)成功，[专项](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_stage_sequence_v1/green_frozen_sequence/focused/tests.log) 4/4、[完整 CBO](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_stage_sequence_v1/green_frozen_sequence/cbo/tests.log) 496/496，0 失败、0 跳过，125 秒。66 个源码/构建输入与 7 个运行文件前后身份一致，格式、C++17/无 sanitizer、冻结参考 Engine 及原有修改保留检查通过，见[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_stage_sequence_v1/result.json)。A4.2 生命周期剩余轨迹、A4.4 原生组合执行与抽取边界、A4.5 完成审计和最终独立 review 均保持开放。

### A4.3b/A4.4：原生阶段边界、取消与抽取完整性

原生 root-ID 复用夹具已改为一次 `OptimizeStages`，从 Engine 的实际阶段结果检查固定子图和事件；真实 commute 分别发生在第一或第二阶段。第二阶段改变逻辑 Memo epoch 时，第一阶段结果保持不可变供追溯，最终 winner 必须来自当前版本，旧 Context ID 不再被当作当前请求身份。另测回调在第二阶段吞掉 `OptimizeStages` 或 `CreateIncumbent` 重入异常：第一阶段记录仍在，外层必须失败，不能启动伪造阶段 99。

中途取消夹具使用实际两个 ExpressionOptimizationJob：第一个已准备统计/属性并在 EnforcedPropertiesChecked 让出，第二个触发原生中断。事件证明准备阶段确已到达，没有 SelfOptimized，OptimizationContext 中无已发布成本或 best，搜索失败后不可复用。以上是新增行为刻画，初次即通过，不宣称观察过失败。

抽取的新增三项异常图回归确实失败：同一 provider/版本下，混入另一阶段的 child 或外来 current/baseline 统计快照仍被接受。[RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_stage_boundaries_v1/red/focused/tests.log) 为 10 通过、1 失败，该失败测试内三个 section 均命中。抽取现在先固定有效根阶段，逐节点验证阶段一致，以及完整统计对的版本、组和原始列坐标，随后才校验配方并沿固定 children 构造；没有重新选择 child best 或引入估算逻辑。

最终 [6 步构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_stage_boundaries_v1/green/build_result.json)成功，[专项](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_stage_boundaries_v1/green/focused/tests.log) 11/11、[完整 CBO](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_stage_boundaries_v1/green/cbo/tests.log) 499/499，0 失败、0 跳过，121 秒。66 个源码/构建输入及 7 个运行文件前后身份一致，格式及原有 41 路径保留检查通过，见[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_stage_boundaries_v1/result.json)。阶段调度边界由这些证据关闭；同一 Scan/Filter/Project/Join/Sort 组合的零/正常预算执行、A4.2 剩余生命周期审计及最终独立 review 尚未关闭。

### A4.4：第一条原生组合路径的执行证据

新增测试用同一 Scan/Filter/Project/Join/Sort 查询覆盖 0 与 200000 可选预算。查询含隐藏排序列、重复连接键和 NULL 投影；两档均验证实际物理图有两个 TableScan、一个 Filter、Projection、一个所选 Hash/NestedLoopJoin 和一个 OrderBy。每个所选 CostContext 的阶段、current/baseline 版本、组及配方来源一致，再沿该固定图抽取。正常预算有实际完成的 Main、Group exploration、Group implementation、Group optimization 与 Expression optimization 事件；零预算只走已定价 incumbent，不消耗可选工作，也不伪造执行事件。

物理计划安装到原生 prepared statement 后，Memo、Binder、provider 和 Engine 均离开作用域。每档预算随后执行同一物理根三次；结果收集器核对根指针，逐格比较五行两列、NULL、重复值、名称和类型，不通过重新优化代替复用。该新增验证首次通过，没有新增生产代码，也不宣称 RED→GREEN。

[仅测试的 2 步构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_first_native_path_v1/initial/build_result.json)成功，[组合专项](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_first_native_path_v1/initial/focused/tests.log) 1/1、[完整 CBO](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_first_native_path_v1/initial/cbo/tests.log) 500/500，0 失败、0 跳过，103 秒。66 个源码/构建输入及 7 个运行文件前后身份一致，格式及原有 41 路径保留检查通过，见[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_first_native_path_v1/result.json)。生命周期失效/合并/回滚清单及最终独立 review 仍须继续核对，不能仅凭这条成功执行路径关闭 A4。

### A4.2/A4.4：生命周期、共享等待与回滚审计

新增原生共享子组测试：两个独立 Projection 共用同一 Dummy 子组，实际只有一个 Group exploration、Group implementation 和对应请求的 Group optimization Job；两个父任务的 WAITING 指向同一探索任务。所选两个父成本对象持有同一已完成子 CostContext，Memo 只登记一个该请求。拒绝同列数祖先/后代组的环合并后，版本和 Optimized 状态保持，重复搜索不增加可选工作或任务事件。

既有 Engine 合并测试增加实际生命周期及轨迹核对：插入与成功 merge 使旧 Optimized 闭包成为 Unexplored；下一次运行完成第二组 Main/探索事件，重新登记当前版本请求。规则生成异常测试增加状态检查，确认未提交候选不改 Memo，失败清空会话状态且不能复用。状态由 Memo 的 Group/GroupExpression 按会话和逻辑版本拥有，物理插入不失效；`MemoSearchRegistry` 析构清理已注册状态。既有规则选项切换测试、原生多阶段测试和预算/取消门覆盖其他失效原因，不另建第二套状态缓存。

首次专项 2 通过、1 失败，原因是夹具用两列根组与一列子组测试环，先命中列数拒绝；改用同列数的一元父组后到达预期环检查，没有生产代码修改，不计作生产 RED。最终[仅测试的 2 步构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_lifecycle_audit_v1/green_cycle_fixture/build_result.json)成功，[生命周期专项](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_lifecycle_audit_v1/green_cycle_fixture/focused/tests.log) 3/3、[完整 CBO](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_lifecycle_audit_v1/green_cycle_fixture/cbo/tests.log) 501/501，0 失败、0 跳过，117 秒。66 个源码/构建输入及 7 个运行文件前后身份一致，格式及原有 41 路径保留检查通过，见[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_lifecycle_audit_v1/result.json)。技术验收逐项汇总在 [A4 审计](gporca_alignment_a4_audit.md)；独立 review 完成前不关闭 A4。

### 最终 review 修复 R7：会话拥有缺桶结果

独立 review 发现请求注册表缺桶返回 function-static vector，违反仓库 static lifetime 编译门。用临时目录解包的 Clang 18 前端及现有 LLVM 共享库，对 `memo.cpp` 使用当前构建的 C++17 包含路径和 `-Werror=exit-time-destructors -Werror=global-constructors` 做定向语法检查；[RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r7/red/clang.log) 精确命中该静态 vector。改为 MemoRequestRegistry 自身拥有不可变空桶，没有新增进程级生命周期；相同 [Clang 命令](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r7/green/result.json)成功退出。

随后 [25 步默认目标构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r7/green/build_result.json)成功，[注册表专项](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r7/green/focused/tests.log) 5/5、[完整 CBO](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r7/green/cbo/tests.log) 501/501，0 失败、0 跳过，124 秒。66 个源码/构建输入及 7 个运行文件前后身份一致，格式和原有修改保留检查通过，见[修复结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r7/result.json)。仅关闭 R7；R1–R6 保持开放，不能据此关闭五项目标或 A4。

### 最终 review 修复 R3：任务 epoch 与算子候选规则

两条同根 MEMO_VERSION 规则的[原代码 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r3/red/focused/tests.log)命中两个断言：后排观察规则在同一新 epoch 被触发两次，其中一次早于新版本子闭包。TransformationJob 现在冻结入队 Memo 版本；版本已改变时不应用规则，结束旧任务，让父 Expression Job 按已有 FSM 重建子依赖及变换任务。

单独 epoch 修复的专项通过，但首次完整 CBO 为 501 通过、1 失败：完整 UNION ALL 入口达到 100000 任务上限，诊断时 99606 已完成、可选工作 535816，失败任务是 revision 66 的 Transformation。现有 Expression Job 无条件为每个表达式调度全部启用规则；严格 epoch 重排放大了不匹配根的无效任务。冻结参考的 `ScheduleApplicableTransformations` 从算子候选 xform 集合调度，相关指纹已重验。新增 96 条不匹配 Filter 规则与一条 Projection 规则的 500 工作预算用例，[RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r3/red_rule_roots/focused/tests.log)为 1 通过、1 失败，实际提前耗尽。

根类型/子数判定现提取为同一 `MemoPattern::CanMatchRoot` 原生谓词，匹配游标与 Expression Job 共用；只有根模式可能匹配的规则才分配 TransformationJob。逐规则预算/中断检查仍在，完整子树和 Cartesian binding 仍由原游标决定，没有增加任务上限或重置预算。临时诊断已从生产和测试代码移除，原补丁保留为证据；根规则第二项 RED 的源身份另存为[明确标注的事后重建记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r3/red_rule_roots/source_reconstructed.json)，核对早先冻结 epoch-guard 指纹及已捕获补丁的前后 git blob 身份，不冒充事前清单。

最终 [20 步构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r3/green_rule_roots/build_result.json)成功，[R3 专项](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r3/green_rule_roots/focused/tests.log) 2/2、[UNION ALL 专项](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r3/green_rule_roots/union/tests.log) 1/1、[完整 CBO](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r3/green_rule_roots/cbo/tests.log) 503/503，0 失败、0 跳过，113 秒。66 个源码/构建输入和 7 个运行文件前后身份相同，格式及原有 41 路径保留检查通过，见[修复结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r3/result.json)。R1、R2、R4、R5、R6 仍开放，不关闭五项目标或 A4。


### 最终 review 修复 R4、R1、R5、R6

以下切片分别验证后提交并 push，完整证据见各结果文件。R4 的 Engine 按值拥有 MemoSearch，提前校验 Memo/预算会话，移除永久 provider setter：[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r4/result.json)，完整 CBO 505/505，提交 `4d4efdaa317`。R1 的 dominance 和 lower-bound pruning 同时比较完整 current/baseline 快照；八组合与无淘汰成本穷举对照：[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r1/result.json)，506/506，提交 `425a1304dd7`。

R5 的原生 SAMPLE→LIMIT→SAMPLE 在五行、50% 两档预算下保留 2.5 输入和 1.25 输出；输入/输出/内存/CPU 同源精度：[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r5/result.json)，507/507，提交 `5856bbf0263`。R6 保留原生大乘积的缩放统计，仅在成本 double 边界有限饱和，下游 LIMIT 1 恢复 1：[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r6/result.json)，508/508，提交 `06d9e14e50e`。首次 range 夹具因已有 table-in/out 快照能力限制提前失败，另存独立证据；有效 RED 使用真实单行表扫描与测试源基数回调，乘积仍由原生算法派生，没有执行大乘积。

### 最终 review 修复 R2 与 A4 关闭

四组合 [RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r2/red_root_trace/focused/tests.log) 命中 12 个检查：LOW 级别在固定子计划前调用 enforcer 工厂，HIGH 级别在降级后才调度，自然满足顺序时仍生成 Sort。两个选定子统计组合使用相同物理属性，确保实际枚举。

ExpressionOptimizationJob 现在先准备固定子 CostContext、完整 current/baseline 统计和派生属性。仅在属性不满足时，以该 CostContext 请求 enforcer，注册去重后的 Memo 物理表达式，并在 OptimizationContext 中记录本请求的激活身份。GroupOptimizationJob 持有追加成员/激活游标及已收取/已调度集合，恢复后继续收取新成员，当前优先级无新任务后才降级。原生 PrepareCandidate 通过同一服务准备已激活的 Sort；旧按组提前 GetEnforcers 接口和调用删除。

mandatory seed 的 Sort 元数据不自动激活可选工作；Submit 仍只接纳满足属性的完整计划。新增原生 provider 集成实际检查 COSTING、完整统计对、固定可执行子图，以及已有 seed Sort 模板的激活、PrepareCandidate 和 ENFORCE Job 完成；0 预算只返回有效有序 incumbent，可选工作为 0。

[18 步生产/测试构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r2/green/build_result.json)与[原生夹具两步增量构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r2/green_native/build_result.json)均成功，最终 [R2 专项 2/2](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r2/green_native/focused/tests.log)、[完整 CBO 510/510](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r2/green_native/cbo/tests.log)，0 失败、0 跳过，107 秒。66 个源码输入与 7 个运行文件前后一致，原有 41 路径保留，73 个冻结参考指纹全部一致。没有新增第二次 reviewer。见 [R2 结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_review_fixes_v1/r2/result.json)、[五项最终审计](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_completion_v1/result.json)和[全部实施决定](gporca_alignment_decisions.md)。当前授权的五项任务与 A4 关闭；A5–A7、默认切换及独立产品任务不据此完成。


## A5.1a：一元算子消费完整计划统计（切片已验证）

用户授权完成 A5/A6 后，按 [实施计划](gporca_alignment_a5_a6_plan.md)启动首个切片。真实五行表、50% BERNOULLI、LIMIT/TopN/UNNEST 与 0/100000 预算六组合，在旧代码观察到 36 个成本精度失败：完整选定统计为 2.5，实际成本输入/输出被整数化为 2。三种实现现复用已有 FinalizePlanCost，保留原生配方计划基数和独立硬资源证明，没有新增统计代数或并行定价路径。

初版另把两元素列表的实际输出倍数当作原生估计承诺；原生 scan relation 当前未提供 list total，该部分夹具期望不成立。修正为跨原生统计服务/成本边界的一致性要求后重新观察有效 RED，再修改生产代码；原始失败均保存在本计划忽略目录。UNNEST 的列表来源/倍数审计继续保持待办，不以局部定价通过关闭其完整能力。

公共序列化头变更触发首次 117 目标构建；校正 RED 夹具两步、修复后六步构建成功。新测试 1 项/六组合、原生候选 18、固定计划选择/执行 10、SAMPLE 及缩放基数各 1，共 31 项通过、0 跳过；66 个源码与 7 个运行文件测试前后一致，原有 41 路径未变，格式检查通过。未机械重复完整 CBO，当前切片仅扩展三个调用点，公共定价服务体未变；A5/A6 的完整门仍按实施计划进行。小型证据见 [结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_unary_cost_v1/result.json)和[身份清单](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_unary_cost_v1/identity.json)。
