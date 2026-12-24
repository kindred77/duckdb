# CBO 物理算子与 Translator 改造方案（上一轮）

> 历史记录。保留原勾选和测试结果供追溯。复审已撤回整体架构验收结论，后续按[重建方案](physical_rebuild.md)执行，旧编号与进度不结转。

2026-12-23 · 架构评审与实施方案 · [五阶段进度与汇报口径](../gporca_alignment.md#物理算子架构改造)

[专项主清单](../gporca_alignment.md#当前剩余事项的统一执行顺序) · [总体设计](../design.md) · [实施方案索引](README.md)

## 1. 目标与范围

CBO 按 GPORCA 的职责划分建立自己的物理算子体系。Implementation 规则生成物理表达式并提交 Memo，搜索在属性约束下选优，抽取器产出完整的 CBO 物理计划。Translator 只按已冻结的决策构造 DuckDB 执行算子。Native 和 SelfEvol 通过同一套合同提供候选、属性、成本和执行映射。

**本专项只做架构与代码重构。** 保持已有 SQL 语义、候选能力、定价口径、设置和默认入口。改造成本只影响迁移顺序，不降低目标架构或旧路径退出条件。

- 本期覆盖已有 CBO 物理实现、强制算子、语句包装和现有 SelfEvol 实验接点。用可执行的扩展用例证明以后能自动接入自定义算子与成本。
- 不开展成本校准、搜索调优、规则扩量、算法研发、SelfEvol 自动训练和发布扩量，也不建设分布式运行时。性能只检查明确回退，详见第 8 节。
- 后续由 CBO 逐步接管 DuckDB 原生优化器的全部转换规则，最终移除旧优化器。本期保证架构能够承接这条路线，不切默认、不删除仍被调用的旧入口。
- 既有 A5/A6/A7、P0–P4 的未决项继续由主清单跟踪。它们不自动成为本次重构的性能目标，重构完成也不代表这些验收已经通过。

## 2. 评审结论与源码依据

评审基线为 DuckDB `87f6a3fd4aa`。此前[移除 Recipes](../../cbo_remove_recipes/architecture.md)已实现按选中子计划抽取、冻结参数和直接构造。继续保留这些保证。该阶段允许无孩子的逻辑算子作为局部载体，本次将它从最终物理计划的权威表示中移除。

| 当前代码 | 审查发现与改造要求 |
| --- | --- |
| [Memo 物理描述](../../../src/include/duckdb/optimizer/cbo/search/memo.hpp)与[插入去重](../../../src/optimizer/cbo/search/memo.cpp) | 实现 ID、逻辑来源、版本、顺序和孩子参与去重。引入物理算子自身的结构哈希与等价判断，保留必要的出现身份、槽位和版本保护。 |
| 基线 `physical_candidate.cpp`与[抽取器](../../../src/optimizer/cbo/engine/native_plan_selection.cpp) | `AppendImplementationTemplates` 复制逻辑子组，`CheckPlan` 要求非 enforcer 的物理孩子与原逻辑孩子相同。这会拒绝跨节点融合。必须从规则提交到抽取一并改造，不能只删断言。 |
| [搜索上下文](../../../src/include/duckdb/optimizer/cbo/engine/search_engine.hpp)与[胜者节点](../../../src/include/duckdb/optimizer/cbo/engine/native_plan_selection.hpp) | 通用搜索传递 `NativeCandidateParameters`。胜者的实现枚举、局部逻辑节点和另一份 program 由多处代码配对。用相同的算子定义贯穿 Memo 和胜者表达式，按阶段分离实例状态。 |
| [原生构造器](../../../src/execution/physical_plan/native_physical_plan_builder.cpp)与[能力入口](../../../src/include/duckdb/execution/native_physical_plan_builder.hpp) | 资格判断、构造、局部报价混在一起。能力和限制在搜索前报告，Translator 只校验与绑定。 |
| [规则入口](../../../src/optimizer/cbo/xforms/native_rule_adapter.cpp)、[胜者处理](../../../src/optimizer/cbo/optimizer/cost_based_optimizer.cpp)与[实验接线](../../../src/selfevol/integration/filter_binding.cpp) | 输入改写读取实验状态，Filter 在候选期定价，部分投影、连接和聚合在构造时调用 `PriceOperator`。抽取后还借逻辑视图运行 JoinFilterPushdown。逐项划清决策、固定收尾和执行绑定的归属。 |

### GPORCA 对照

核对本地 `../yihudb/optimizer/libgpopt`，父仓库 `af834b1187d219fbdaffe86ffe7f35c1d03c6a23`，与 [A0 记录](../alignment/a0_a4/a0.md)的参考提交一致。以下对应本地版本，不推断上游版本。实施前按 A0 复核相关文件及变更，实际迁入按来源和许可要求登记。

| 参考入口 | 本次必须对齐的职责 |
| --- | --- |
| `COperator`、`CPhysical`、`CPhysicalHashJoin` | 算子类型、语义身份、优化请求、子优化顺序、属性需求与推导、强制方式及上下文合法性。 |
| `CGroupExpression::Matches/HashValue`、`CExpression`、`CExpressionHandle::Attach` | 算子与拓扑分开。组表达式引用孩子组，抽取表达式引用孩子实例，通过统一只读视图访问表达式、组表达式和定价上下文。 |
| `CXformImplementInnerJoin::Transform`、`CJobGroupExpressionOptimization` | 实现规则发出物理备选，Job 负责按请求优化子组、验证属性和定价。规则不私选胜者。 |
| `CCostModelGPDB`、`CCostContext`、`CMemo::PexprExtractSelectedPlan` | 成本服务独立于物理算子。每个上下文固定具体子选择，抽取沿物理表达式和选中孩子重建计划。 |
| `CTranslatorExprToDXL` 的物理算子分派 | 参考优化器输出与宿主映射的分层。这里直接生成 DuckDB 执行对象，不引入 DXL、GPOS 或第二套 SQL 语义。 |

按职责和实际调用路径验收。保留 DuckDB 的绑定表达式、类型、Catalog、统计来源、向量化执行和 C++17 所有权机制。开放注册是支持 SelfEvol 自动扩展的产品要求，不把参考实现里的静态分派表当作扩展上限。

## 3. 目标结构与所有权

~~~text
DuckDB 已绑定逻辑计划
    → CBO 输入适配、规范化、逻辑探索
    → Implementation 规则 ── Native / SelfEvol 规划快照
    → Memo 内的物理组表达式
    → 请求、属性、Enforcer、成本竞争
    → 按最终 CostContext 抽取并完成绑定
    → cbo::PhysicalPlan
    → DuckDB Translator
    → duckdb::PhysicalPlan / duckdb::PhysicalOperator
~~~

以下类名说明职责，最终命名遵循仓库约定。区分 CBO 内部的计划产物与客户端接收的 DuckDB 计划。保留现有外层调用接口作为编排入口，CBO 核心可以单独返回、检查和测试自己的计划。

| 对象 | 拥有的内容 | 生命周期 |
| --- | --- | --- |
| `cbo::PhysicalOperator` | 不可变的物理实现语义与类型化参数。Scan、Filter、HashJoin、HashAggregate、Sort 等具体算子按族复用基础行为 | 由 Memo 和抽取结果按需持有，不能依赖已销毁的 Memo 存储 |
| 物理 `GroupExpression` | 算子、物理输入组及顺序、稳定输出槽映射、必要语义证明。逻辑来源和规则用于追溯 | Memo 内有效 |
| `ExpressionHandle` | 从当前表达式、组表达式或固定的 CostContext 读取合法的布局、属性和统计 | 有界借用，沿用版本及失效检查 |
| `OptimizationContext` / `CostContext` | 需求、具体请求、按物理槽保存的子选择、统计对、派生属性、成本和依赖孩子的冻结参数 | 搜索会话内有效，禁止从胜者回查临时表 |
| `cbo::PhysicalPlan` 及其物理表达式 | 算子、孩子实例、最终槽位与表达式、绑定和策略、必要的属性证明、估计与来源 | 搜索对象释放后仍可独立检查和翻译 |
| DuckDB 执行算子 | Arena 内执行对象、依赖、动态状态、资源租约和 Pipeline 接线 | 由 DuckDB 执行计划及运行时管理 |

### 物理算子合同

- 每个物理算子明确语义参数、输入角色和输出映射。HashJoin 自持连接类型、键、剩余条件、构建与探测角色等。算子的定义不含树的孩子、某次搜索的成本或可变执行状态。
- `Hash` 与 `Matches` 使用一致的结构身份，哈希碰撞后做等值比较。保留影响语义的列绑定、重复列位置、排序规则、易变或副作用出现身份。不能仅用规则来源、逻辑节点地址或临时整数作为物理身份。
- 算子声明可枚举的优化请求、子优化顺序、前序孩子对后序需求的影响、输出属性、上下文合法性和属性强制方式。覆盖列、顺序、分布、重扫、共享与 CTE 等现有合同。优化顺序和物理输入槽顺序分开保存。
- 用现有 [MemoExpressionHandle](../../../src/include/duckdb/optimizer/cbo/search/memo_expression_handle.hpp)、[属性服务](../../../src/include/duckdb/optimizer/cbo/base/properties.hpp)和[搜索 Job](../../../src/optimizer/cbo/engine/search_engine.cpp)扩展这些能力。通用调度器不识别某个 Native 或 SelfEvol 算子。
- 共享只读语义。表达式重绑、动态过滤状态和表索引按出现实例独立拥有。共享 CostContext 多次展开与显式 CTE 生产者共享分别处理，保留递归作用域和版本失效保护。

## 4. 规则、搜索与计划抽取

1. **固定规划输入。** 捕获设置、能力、统计、已发布实现和成本证据的版本。Native 执行能力由宿主适配层统一报告。规划规则不通过执行构造器或实验全局状态判断候选资格。
2. **生成物理表达式。** 扩展[现有规则注册与绑定](../../../src/include/duckdb/optimizer/cbo/xforms/rule_registry.hpp)，区分 Exploration 和 Implementation。实现规则使用匹配、资格与生成机制，提交等价输出组、物理算子、实际输入组、输出映射和覆盖范围。保留普通路径、种子、预算、暂停恢复及取消合同。
3. **按物理输入搜索。** 请求、统计、成本、资源、子计划和抽取共享同一物理槽拓扑。逻辑来源用于验证语义与统计出处。对融合候选验证覆盖区域的外部输入、求值次数、NULL、异常顺序、布局和输出等价性，防止漏算或重复消费。拒绝错误映射、非法环和过期证明，保留同组 enforcer 的合法递归边界。
4. **统一定价。** 在[现有成本模型](../../../src/include/duckdb/optimizer/cbo/cost/cost_model.hpp)上扩展算子成本接口。原生与自定义估算器按相同单位提供局部工作量、启动和资源分项，公共服务结合具体孩子、执行次数、并发与共享策略计算总成本及准入。局部代价不重复包含孩子。无安全下界时禁止用猜测值剪枝。保持现有原生公式、统计口径、稳定平局规则及资源上限。
5. **冻结胜者。** 沿选中物理表达式和父记录所选子 CostContext 逐槽抽取，不能重新查询每个子组的最低成本方案。冻结布局、键、表达式、实现版本、CTE 策略、动态过滤端点及允许的执行策略。所有改变实现、属性或成本的决定在选优时已有对应候选和定价依据。验证完成后封闭计划。

**贯穿用例**　逻辑 `Projection(Filter(G))` 可产生普通的两层方案，也可由实现规则直接向根等价组提交 `FusedFilterProject(G)`。后者的孩子为 G，过滤和投影均由融合算子负责。比较两条路径时各算一次 G 的成本，融合路径不再额外请求或计价被覆盖的 Filter 组。用相同类型、不同值的重排列验证位置绑定，用不允许改变求值次数的表达式验证拒绝路径。这个例子用于验证框架，不启动融合算法研发。

## 5. Translator 的机械映射边界

Translator 的输入为已封闭的 `cbo::PhysicalPlan` 与宿主构造上下文，输出为 DuckDB Arena 持有的 `duckdb::PhysicalPlan`。禁止依赖 Memo、候选提供器、成本模型、原生优化器或可重新决策的规划入口。保留已有固定构造原语，并将其中可能重选或改形的部分拆开。

| 可以做 | 必须由 CBO 预先确定 |
| --- | --- |
| 将冻结槽位转换成执行引用，实例化表达式和宿主构造参数 | 列需求、投影位置与裁剪、表达式共享、排序及必要布局变换 |
| 按已选算法、输入角色和确定的构造模板创建执行对象 | Join 算法与方向、聚合变体、扫描实现、融合范围、物化及交换策略 |
| 绑定 CTE 生产者、递归表、动态过滤端点、依赖和特定版本租约 | 生产者身份、消费者配置、过滤关系、内核版本与允许的自适应边界 |
| 执行静态预检、运行时能力复核、构造后验证和失败清理 | 资格、成本比较、后端选择、替代方案和失败策略 |

机械映射要求确定性，允许一个计划算子按冻结模板展开为多个执行对象。例如聚合需要宿主投影时，该投影是否存在、表达式和布局在 CBO 计划内已知，相关工作量已计入。Translator 不再次推断投影是否划算。检查 `ExtractAggregateExpressions`、Join 投影恢复、staged scan、TopN/TopKey 配对、CTE 和语句包装等现有特殊构造。

先完成全计划可静态验证的检查，再执行有副作用的依赖回调。绑定失败、实现过期或能力不符时不发布半成品，也不静默换算法。既有重新规划协议由规划入口管理。逻辑检查、EXPLAIN、PREPARE 与缓存复用保留原有可见行为，逻辑视图仅供诊断与必要的语义适配，正常翻译不还原逻辑树再规划。

## 6. SelfEvol 自动扩展

参照 [SelfEvol 长期架构](../../self_evolution/architecture.md)、[规划快照](../../self_evolution/m50.md)与[当前实验边界](../../self_evolution/architecture_refactoring.md)。复用 [KernelCandidate 与 KernelSnapshot](../../../src/include/duckdb/selfevol/catalog/kernel_candidate.hpp)的只读发布和版本绑定机制。扩展合同归 CBO 与宿主，SelfEvol 负责生成、验证、发布、撤销和提供实现。本期不启动新的维护或发布业务。

### 两种扩展时间

- **算子族接入时**，提供方注册物理算子定义、实现规则或模式、属性合同、成本估算和确定性翻译入口。校验身份唯一、依赖齐全及版本兼容。Native 走相同入口。一个新族可以有专属执行适配，通用搜索、抽取和 Translator 主流程无需新增特判。
- **实现自动发布时**，在已支持的表达能力和执行 ABI 内，SelfEvol 发布带有语义图、输入输出、属性、布局、资源、版本和定价证据的只读描述。通用适配器把可验证的描述转换为候选，后续查询捕获新快照后即可参与竞争，无需逐版本手写规则、枚举或修改构造分派。新状态协议或新 ABI 必须先有相应宿主支持，不能仅凭报价获得执行资格。

### 选择与绑定

1. 同一算子内的内核变体可以按相同属性合同竞争。独立物理算子和跨节点融合通过 Implementation 规则进入 Memo。需要不同上游布局、并行度或物化的实现单独申请子属性，由 CBO 比较完整路径。
2. 规划时只读一次快照。稳定身份覆盖提供方、算子族、语义参数、实现版本与 ABI，成本证据纳入规划环境身份。实例内句柄、代码地址、引用计数和物理对象地址不得充当归档或重放标识。
3. 选中后绑定指定版本。隔离或撤销按目录合同拒绝，不能搜索最新版本顶替。租约覆盖执行期。自适应只在计划批准的版本集合、预算和切换规则内发生。
4. 当前 Filter 报价迁入公共候选合同。Projection、Join、Aggregate 等构造期实验判断移到 CBO 计划封闭前，保留原实验的局部范围、开关与默认行为。确实参与全局竞争的成本在定价时提交。仅针对固定胜者做的实验选择须单独标识，不伪称参与全局搜索。输入裁剪与规范化由宿主显式传入策略，通用核心不直接调用 `FilterExperiment`。

**扩展验收**　复用现有测试与可执行原语，注册一个非 Native 算子族，并从同一提供方快照发布两个版本。验证无报价、落选、选中、等价原生对照、融合输入、过期拒绝、搜索暂停后目录变化和查询结束释放。改变测试报价能改变胜者，改变翻译时的目录不能更改已选版本。新增版本不修改 CBO 核心、公共枚举、全局 variant 或 Translator 主分派。默认关闭时保持原生结果和原有依赖边界。

## 7. 实施顺序与退出条件

本专项固定为 **5 个阶段、15 个步骤**。实施、交接和进展汇报沿用以下编号与名称。阶段状态统一维护在[主清单](../gporca_alignment.md#物理算子架构改造)。每个步骤可分批提交，验证通过后勾选并附证据。满足本阶段退出条件后再进入下一阶段。

按完整调用路径分批切换，每批有可运行的对照。过渡适配只服务尚未迁移的调用方，记录其最后一个消费者，切换时同步删除。不得长期维护两套搜索、抽取或翻译路径。

### 第一阶段 现状审计与设计冻结
接口归属、变体与构造分派核对见[接口与迁移清点](physical_operator_contract.md)。

- [x] **1.1** 对照第 2 节的 GPORCA 源码，确定物理算子体系、类职责、接口与目录结构，记录适配差异及理由。
- [x] **1.2** 对照[物理能力](../reference/physical_capabilities.md)、[覆盖矩阵](../acceptance/s5_coverage_matrix.md)和实际分派，逐项清点现有实现、变体、属性、定价、构造与 SelfEvol 接点。
- [x] **1.3** 冻结迁移矩阵、行为基线、原有开关、已知失败、验收标准与旧代码删除清单。

**退出条件**　每个现有实现都有新归属、对照用例与旧入口退出位置。核心接口能表达第 4、6 节的自定义算子、融合与成本需求。

### 第二阶段 建立物理算子体系，贯通完整链路

- [x] **2.1** 建立 PhysicalOperator、PhysicalExpression、ExpressionHandle 等核心抽象，明确结构身份、物理输入和所有权。
- [x] **2.2** 改造 Memo、Implementation Rule、搜索上下文、属性和成本接口，贯通种子、常规搜索、暂停与恢复。
- [x] **2.3** 建立独立的 CBO PhysicalPlan、胜者抽取与 Translator，用 Scan、Filter、Projection 贯通真实 SQL 执行。

**退出条件**　释放 Memo 后计划仍能独立翻译并正确执行。覆盖同一算子的不同参数、重复出现、列重排、父节点选用非最低价子计划和取消恢复。

### 第三阶段 验证架构完整性

- [x] **3.1** 迁移 HashJoin、NestedLoopJoin，验证多输入、输入角色、子优化顺序与属性请求。
- [x] **3.2** 迁移 HashAggregate、PerfectHashAggregate 和 Order Enforcer，验证复杂属性、强制方式、成本竞争与资源拒绝。
- [x] **3.3** 使用非 Native 测试提供方，执行第 4、6 节的自定义算子、跨算子融合、自动版本接入和独立成本模型用例。

**退出条件**　新增自定义物理算子及其成本无需修改 Memo、搜索引擎、计划抽取或 Translator 主流程。报价可改变选胜，翻译只能绑定已选版本。此阶段是批量迁移前的架构验收点。发现抽象缺口就在本阶段修正并复验，禁止靠提供方特判进入第四阶段。

### 第四阶段 全量迁移现有物理实现

- [x] **4.1** 迁移剩余扫描、过滤、投影、排序、TopN、TopKey、窗口和采样路径。
- [x] **4.2** 补齐全部 Join、Aggregate、集合运算及相关变体。
- [x] **4.3** 迁移 CTE、递归、Delim、共享输入、动态过滤、写入与语句包装，按第一阶段矩阵核清其余入口。
- [x] **4.4** 迁移 SelfEvol 现有接点，隔离实验策略与执行绑定，移除 CBO 核心及 Translator 对实验实现的直接依赖。

**退出条件**　现有 CBO 支持的全部物理实现通过新架构交付。每族均有固定候选和真实入口对照。EXPLAIN、PREPARE、依赖、警告、动态状态、作用域与租约不回退。

### 第五阶段 清理与验收

- [x] **5.1** 统一产品入口，对照第一阶段删除清单及下方旧职责，删除旧表示、过渡接口、重复分派与残留决策路径。
- [x] **5.2** 按第 8 节完成架构审查、行为回归、资源和生命周期验证、明显性能回退检查，登记证据及未测边界。

**退出条件**　全部原有 CBO 路径通过新计划与 Translator 交付，旧表示、重复决策和临时接线均已退出。第三阶段的扩展能力在最终集成版本中仍成立，满足第 8 节停止条件即收口。

### 必须清理的旧职责

- 取消 `NativeSelectedPhysicalNode` 及 `NativeCandidateProgram`、`NativeSelectedProgram` 作为跨算子公共参数容器的职责。类型化参数归各算子族，不能以改名或增加通用可空字段代替迁移。
- 移除依赖 `NativePhysicalImplementation` 加二值 alternate 编码穷举全部扩展的机制。原生内部可保留局部实现标识，公共身份和版本不能依赖其封闭集合。
- 移出 `physical_candidate.cpp`、`NativePhysicalPlanBuilder` 和胜者处理中按具体族散落的规则、属性、成本及构造决策。通用搜索不再持有 Native 专用参数，Translator 不做定价或择优。
- 禁止正常执行依赖重建逻辑树重选、按对象地址查找胜者、丢失物理输入映射或回退到旧规划器。保留非 CBO 入口仍需的独立原生能力。

## 8. 验证与停止条件

- 优先复用 [Memo](../../../test/optimizer/cbo_memo.cpp)、[物理候选](../../../test/optimizer/cbo_physical_candidates.cpp)、[成本搜索](../../../test/optimizer/cbo_cost_search.cpp)、[抽取](../../../test/optimizer/cbo_plan_selection.cpp)、[构造](../../../test/optimizer/cbo_physical_builder.cpp)、[客户端](../../../test/optimizer/cbo_client.cpp)、[SelfEvol 测试](../../../test/selfevol/)和原有 SQL 用例。先定向与相邻对照，扩大范围遵循[工程规范](../../agents/AGENTS.md#验证与执行)。
- 真实 SQL 对照结果、错误与副作用，固定候选对照实现、输入槽、输出布局、属性、资源、成本分项和绑定。计划表示变化允许显示差异，候选丢失、非预期选胜改变、错误结果和资源越界必须查明并处理。
- **性能只守回归。** 复用[基线协议](../baseline/protocol.md)及受影响的代表性对照。仅当出现可复现、超过噪声且能归因于本次改造的明显性能降级时，定位并消除该回退。无此证据立即停止性能调查。既有性能差距、估价偏差和潜在收益留给后续优化专项。
- 第 7 节覆盖及清理完成，扩展用例通过，正确性、资源、生命周期与回退检查满足上述要求即收口。不以获得加速、调优旧计划或完成后续规则迁移作为结束条件。

## 9. 后续接管原生优化器规则

沿用[规则清单](../reference/rule_inventory.md)与[覆盖矩阵](../acceptance/s5_coverage_matrix.md)，按真实调用点、表达式规则和回调逐项迁移，继续保持开关、依赖及合法性。规范化、逻辑探索、物理实现、确定性最终化和必需语义处理分别归位。影响成本与候选空间的改写必须在选优前表达，不能塞进 Translator。

本次先让物理算子、规则注册与翻译不依赖旧 `Optimizer` 的决策入口。仍需复用的规则通过适配边界调用，逐步将其依赖的 Binder、上下文、设置与统计能力从旧驱动中分离。后续在全部规则、入口、扩展、配置和产品回归有覆盖证据后，再单独安排默认切换和删除旧驱动。DuckDB 绑定语义、表达式原语和执行算子继续复用。
