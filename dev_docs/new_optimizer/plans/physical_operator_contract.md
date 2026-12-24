# CBO 物理算子接口与迁移清点（上一轮）

> 历史记录。保留原勾选和测试结果供追溯。复审已撤回整体架构验收结论，后续按[重建方案](physical_rebuild.md)执行，旧编号与进度不结转。

[实施方案](physical_operators.md) · [五阶段进度](../gporca_alignment.md#物理算子架构改造)

源码基线为 DuckDB `04ed2de4c2f`，GPORCA 本地参考为 `af834b1187d219fbdaffe86ffe7f35c1d03c6a23`。下文保留初始清点，分阶段验收记录见各节末尾。

## 接口归属

| 责任 | GPORCA 对应 | 本仓库实现位置与约定 |
| --- | --- | --- |
| 算子定义 | `COperator`、`CPhysical` | 在 `optimizer/cbo/operators/physical_operator.hpp` 定义只读算子合同。原生族的类型化实现归 `optimizer/cbo/operators/`。算子定义提供结构身份、优化请求、子优化顺序及属性合同。 |
| 物理表达式身份 | `CGroupExpression::HashValue/Matches` | `Memo` 持有只读算子及有序物理子组。身份由实现族、语义参数、输出槽映射及规范子组组成。需要区分求值出现时保留出现标识。规则来源保存在表达式记录，供检查与诊断。 |
| 表达式访问 | `CExpressionHandle::Attach` | 扩展现有 `MemoExpressionHandle`，按当前物理表达式或固定 CostContext 访问属性和输入。对子组事实继续遵守搜索会话与版本限定。 |
| 生成候选 | `CXformImplementInnerJoin::Transform` | 扩展现有规则注册与实现 Job。提交目标等价组、算子、物理输入槽和输出映射，以及验证所需的逻辑来源和覆盖范围。允许 `Filter+Projection` 覆盖两个逻辑节点并以原过滤输入为唯一物理孩子。 |
| 定价 | `CJobGroupExpressionOptimization`、`CCostModelGPDB` | 复用现有请求与预算状态机、成本服务及资源聚合。提供方交付局部定价和冻结参数。每个请求在固定孩子后计算局部成本，再由公共服务计入孩子与共享资源。 |
| 胜者表达式 | `CMemo::PexprExtractSelectedPlan`、`CExpression` | `optimizer/cbo/operators/physical_plan.hpp` 保存按实例绑定的布局、只读算子及实际孩子。沿 `CostContext.children` 逐槽提取。只读语义可共享，实例绑定与可变状态各自拥有。 |
| 执行映射 | `CTranslatorExprToDXL` 的按算子分派 | Translator 归 `execution/physical_plan/`，通过实现族映射复用固定构造原语和 Arena。目标为 DuckDB 执行对象。 |

提供方身份区分注册族、计划版本和执行 ABI。规划启动时捕获注册与报价视图。执行映射与获胜版本一起固定，注册表或目录更新后的查询可使用新视图。SelfEvol 自动发布的描述由通用适配器绑定至已注册族。首批原生路径复用现有 Scan、Filter、Projection 的语义、布局与原生构造代码。此前允许的逻辑节点载体仅可作为临时迁移适配，消除相应调用方后删除。

## 迁移清点方法

从 `NativePhysicalImplementation` 清点标识，再沿 `AppendImplementationTemplates`、`PrepareCandidate`、`GetSeedCandidates`、`GetEnforcers`、`CopySelectedProgram`、胜者预检和 `CreateSelectedPlanInternal` 定位实现、变体与所有权。原有测试优先复用 `cbo_physical_candidates.cpp`、`cbo_plan_selection.cpp`、`cbo_physical_builder.cpp` 和 `cbo_client.cpp`。逐条对照既有[物理能力](../reference/physical_capabilities.md)和[覆盖矩阵](../acceptance/s5_coverage_matrix.md)登记运行证据。

| SelfEvol 当前接点 | 现行行为 | 拟迁入 |
| --- | --- | --- |
| `NativeRuleAdapter::NormalizeInput` | 读取 `PruneCBOInputs` 决定聚合规范化及列裁剪 | 宿主规划输入策略 |
| `physical_candidate.cpp` 的 `FilterExperiment::Prices` | 在 Filter 候选定稿时处理报价和冻结版本 | 提供方候选、估算和冻结参数 |
| `CopySelectedProgram` 与构造期 `BuildNativeFilter` | 传递并绑定 `FilterChoice` | 胜者携带已选实现，翻译绑定指定版本 |
| 构造期 `PriceOperator` | 对固定胜者的 Projection、Join、Aggregate 做实验判断 | 计划封闭前的宿主实验策略，保留现有实验作用范围 |

## 物理实现的迁移归属

- **2.3**　`TABLE_SCAN`, `FILTER`, `PROJECTION`
- **3.1**　`HASH_JOIN`, `NESTED_LOOP_JOIN`
- **3.2**　`HASH_AGGREGATE`, `PERFECT_HASH_AGGREGATE`, `ORDER`
- **4.1**　`DUMMY_SCAN`, `COLUMN_DATA_SCAN`, `EMPTY_RESULT`, `STREAMING_LIMIT`, `TOP_N`, `WINDOW`, `SAMPLE`, `SAMPLE_SCAN`, `TOP_KEY_FILTER`, `STAGED_TABLE_SCAN`, `STAGED_FILTER`, `TABLE_IN_OUT`, `EXPRESSION_SCAN`, `LOOKUP_TABLE_SCAN`, `UNNEST`
- **4.2**　`PARTITIONED_AGGREGATE`, `UNGROUPED_AGGREGATE`, `LIMITED_DISTINCT`, `CROSS_PRODUCT`, `UNION_ALL`, `UNION_DISTINCT`, `EXCEPT_ALL`, `EXCEPT_DISTINCT`, `INTERSECT_ALL`, `INTERSECT_DISTINCT`, `PIECEWISE_MERGE_JOIN`, `IE_JOIN`, `BLOCKWISE_NL_JOIN`, `POSITIONAL_SCAN`, `POSITIONAL_JOIN`, `ASOF_JOIN`, `ASOF_LOOP_JOIN`, `PIVOT`
- **4.3**　`EXPLAIN`, `PREPARE`, `MATERIALIZED_CTE`, `DELIM_HASH_JOIN`, `DELIM_SCAN`, `RECURSIVE_UNION_ALL`, `RECURSIVE_UNION`, `SECURE_VIEW`, `COPY_TO_FILE`, `INSERT`, `CREATE_TABLE_AS`, `UPDATE`, `DELETE_OPERATOR`, `MERGE_INTO`, `CREATE_TYPE`, `EXPORT_DATABASE`, `VACUUM`, `SET_VARIABLE`, `RECURSIVE_KEY_JOIN`

## 变体、定价和执行基线

按上方归属表逐族核对。以下位置均相对源码基线。候选在 `physical_candidate.cpp` 的 `AppendImplementationTemplates` 枚举，`PrepareCandidate` 按物理表达式准备，种子与强制路径另经 `GetSeedCandidates`、`GetEnforcers`。通过 `NativeSources` 和 `DescribeNativeSourceCapabilities` 检查来源，`SourceVariants` 分配各输入请求，`NativeCostModel` 计入局部成本及所选孩子。最终映射见 `native_physical_plan_builder.cpp` 的 `CreateSelectedPlanInternal`。

| 实现族 | 请求、属性及计价差异 | 构造与对照重点 |
| --- | --- | --- |
| 表扫描、Lookup、Staged | SCAN，来源顺序和批次能力由表函数提供。采样与分阶段过滤对子扫描有限定 | 固定 Get，核对扫描参数、依赖时序、裁列与零列 |
| Dummy、Empty、Delim、列数据和表达式扫描 | SCAN、FOLDED_VALUES 或 RUNTIME_VALUES。CTE 引用通过选中生产者取能力 | 固定叶子、表达式或引用，检查重复执行和副作用 |
| Filter、Staged Filter、Projection | 输入属性透传。Filter 允许固定内核报价，Staged 单机定稿为 FILTER_SCAN，投影依表达式走 VECTOR_PROJECTION 或 PROJECTION | BuildNativeFilter、EmitStagedFilter、BuildNativeProjection，核对投影映射与过滤条件 |
| Order、TopN、TopKey、Limit | SORT、TOP_N、TOP_KEY_FILTER、LIMIT。Order 同时有普通候选与同组 enforcer | 顺序键、排序规则、动态状态隔离及 LIMIT 的警告 |
| Sample、Sample Scan | 两族各有 ordered_streaming 两种模板。储水池自供来源，SYSTEM 行数采样考虑批次、有序及输入顺序，其他形式透传 | 冻结 Sample 程序，核对扫描下推、线程与批次门 |
| Window、Unnest、Table In/Out、Pivot、Secure View | WINDOW、UNNEST、TABLE_IN_OUT、PIVOT、PASS_THROUGH。表函数有独立输入布局 | 固定窗口程序、输入位置、输出类型及展开次数 |
| Hash、Delim Hash、Nested Loop、Cross、Blockwise | 前两种走 HASH_JOIN，后三种走 NESTED_LOOP_JOIN。检查构建侧传播、子优化次序及物理槽 | 固定算法、连接条件、残余谓词、Delim 作用域和投影恢复 |
| Piecewise Merge、IE、ASOF、ASOF Loop、Positional Scan/Join、Recursive Key | 各有同名成本操作，检查顺序、扫描资格、递归环境、ASOF Loop 绑定聚合和状态预算 | 分别验证两侧输入角色、NULL、位置语义和非法递归拒绝 |
| Hash、Perfect Hash、Partitioned、Ungrouped Aggregate、Limited Distinct | 聚合程序定稿按具体实现计状态和分组工作量，Limited Distinct 单独准备 | BuildSelectedAggregate，核对输入投影、统计边界、分区能力和去重限制 |
| UNION、EXCEPT、INTERSECT 的 ALL 与 DISTINCT | 六种集合成本，UNION ALL 向全部孩子传播来源需求 | BuildNativeSetOperation，检查重复行、NULL、实际列序 |
| 递归 UNION ALL 与 UNION | 分别定价工作表与去重，固定种子和步骤输入 | 核对递归作用域、重扫、终止和内存准入 |
| Materialized CTE | 低位编码区分 adaptive 和 materialize。查询侧传递需求，生产者按三种顺序与两种批次能力组合请求，受强制物化约束 | 绑定同一生产者，验证策略、直接消费者数量及独立实例 |
| EXPLAIN、PREPARE、写入、导出、管理语句 | `MakePhysicalStatementNode` 接收已选成本及阶段。动作列表也可使用 UNION ALL 包装 | 逐项复核第 4.3 步的语句构造、动作顺序、依赖、结果和缓存身份 |

三个具有二值模板的实现为 SAMPLE、SAMPLE_SCAN、MATERIALIZED_CTE。优化请求编号、实现模板和执行版本分别跟踪。原生枚举的 60 项包含语句包装，实际候选数量依赖绑定和能力。

## 对照与旧入口退出

首轮以 `[cbo_physical_memo]`、`[cbo_physical_builder]` 和固定胜者抽取用例核实基线，逐批加入对应族的 SQL、预算恢复与失败用例。记录实际构建、选择、跳过和失败。沿用客户端 CBO 设置、规则禁用项、阶段预算、统计对与 SelfEvol 默认关闭边界。按相同输入比较固定候选的输出布局、性质、成本、所选子计划及完整结果。

每族切换时移除该族候选分派、`CopySelectedProgram` 参数分派、预检和执行重选职责，复用固定执行原语。最后一个消费者迁出后清除 `NativeCandidateParameters` 在搜索核心的引用、通用 program 容器、选中节点及编码适配。第五阶段核对清单。原生优化器调用方仍使用的宿主服务由独立入口保留。

## 第一阶段行为基线

2026-12-23，`0e917be8640` 的 src 与 test 相对 `04ed2de4c2f` 无差异。Linux i9-10850K，RelWithDebInfo，GCC，关闭 sanitizer。构建 shell、test_loadable_extension、duckdb_tests_loadable_extension。三并发在 368/372 步连续两次达到警戒温度，停止后降温，以单并发完成剩余对象和链接。Ninja 的 CBO 对象有 1087 项有效依赖，含 memo.hpp。

默认测试目录中旧版 RocksDB 测试包与本次 CLI 版本冲突，扫描失败。单独指定只含本次 duckdb_tests.duckdb_extension 的目录，复用仓库 runner。以下选择验证物理 Memo、固定构造、绑定生命周期、错误拒绝及父节点选定的非最低成本子计划，25 通过、0 跳过、0 重试。RocksDB 专用测试另随相关路径验证。

~~~sh
python3 scripts/ci/run_tests.py build/reldebug/duckdb --test-bundle-root build/cbo-physical/bundles --workers 1 \
  '[cbo_physical_memo],[cbo_physical_builder],CBO full native selection constructs the actual searched join winner'
~~~

| 产物 | SHA-256 |
| --- | --- |
| duckdb | `45390056bc084e13704d18d2483b2d1ddb7d355d2e6a02e448f5aa55cad47abb` |
| test.duckdb_extension | `0d0e53b5f0eccc54684d3af9a2bbfa604edde022f9f462ed6abb83b2d9a54ffa` |
| duckdb_tests.duckdb_extension | `abd042b739ffeaf304cd2ca95b12dfb237a89946b9bdd03a8c4d2c8818b394a1` |

## 2.1 物理算子结构身份

起点 `a15bc9c7045`。新增只读算子及类型化参数比较。Memo 按实现族和参数哈希查找，命中后核对实例参数，并校验算子族与模板一致。保留原有来源、版本、排序和孩子保护。未迁移提供方的空算子字段暂沿用原模板身份，随各族迁移消除。

测试 `CBO Memo compares immutable physical parameters after a hash collision` 在接入比较前把不同槽位误合并，断言失败。接入后第一阶段选择加该例 26/26 通过，零跳过。Ninja 核实 CBO 与 Memo 测试对象均依赖新增头文件。下一步衔接实际算子实例、物理表达式与只读访问。

### 2.1 试点算子与只读访问

起点 `5ea76456520`。种子与常规候选通过同一提供方入口创建 Scan、Filter、Projection。算子共享只读语义快照，用当前 Memo 内的逻辑表达式身份保护重复求值。物理输入由组表达式持有。胜者检查用 `PhysicalExpressionHandle` 读取当前版本的物理输入，逻辑变更后拒绝旧句柄。

第一阶段选择加结构身份和三层胜者测试 27/27 通过，零跳过。用例检查真实绑定查询的实现族、重建等价性、哈希、孩子组与胜者槽位，以及旧句柄失效。尚未证明脱离 Memo 翻译，下一步统一定价上下文与抽取实例的表达式访问。

### 2.1 固定成本上下文

起点 `97a45d52fa3`。胜者抽取按物理输入槽读取父节点已选的 CostContext，校验版本、组、来源和孩子数量。独立 Memo 中逻辑编号可能相同，三个试点算子在快照不同的情况下继续核对列绑定、输出类型和算子参数。新增投影测试在两个 Memo 销毁后比较相同与换列的表达式，检查只读参数仍可访问。

定向 35/35 通过，零跳过。范围为上次 27 项、新增跨 Memo 测试、`[cbo_direct_physical_selection]`、错误或过期计划与取消、跨提供方拒绝、带别名的布局与排序、既有原生计划脱离 Memo 与 Binder 执行。最后一项仍走旧计划路径，独立 CBO 表达式与翻译尚待接入。

### 2.1 独立物理表达式与验收

起点 `11d1554943b`。检查 `NativePlanSelection`、`CostBasedOptimizer`、`NativePhysicalPlanBuilder` 与直接使用胜者树的测试后，保留已有递归深度、节点数、布局重绑和 CTE 作用域检查。旧节点将原生程序与孩子、成本、来源混在一起，无法容纳其他提供方。移除旧节点及其外层选择类型，实际抽取、语句组装及执行入口统一使用 [PhysicalPlan 和 PhysicalExpression](../../../src/include/duckdb/optimizer/cbo/operators/physical_plan.hpp)。表达式独占有序孩子和类型受检的绑定对象，保留已选实现版本与只读算子。原生局部逻辑节点和程序归 NativePlanBinding。只读句柄覆盖组表达式、固定成本上下文及抽取实例，脱离搜索后禁止读取 Memo 描述。

定向 40/40 通过，零跳过。此前 35 项加同一胜者两次抽取、集合操作布局、跨阶段根任务、伪造单源证明拒绝、窗口执行。新用例在释放 Memo、Binder 和搜索对象后检查 Scan、Filter、Projection 的定义和物理输入，验证两次使用共享定义、独占局部绑定，拒绝越界访问。Ninja 复查无待编译对象。2.1 验收。未迁移族和辅助布局仍可缺少算子定义，原生提供方仍持有具体属性、定价及执行分派，分别由 2.2、2.3 和后续族迁移处理。

### 2.2 物理输入与属性请求

起点 `6e71f7c0c7e`。沿用现有 Implementation Job、CandidateLayout 和 SearchCandidate 的可恢复准备流程。常规候选读取物理模板的算子与孩子；种子在插入后取回 Memo 规范算子。Memo 拒绝错误输入数。Scan 提供过滤和采样能力，Filter 与 Projection 声明顺序及分区传递，Projection 负责位置扫描和有限去重的子请求与去重上限推导。公共布局逻辑保留别名重映射。

首轮 50 项通过，跨阶段根任务测试失败。重复种子复用 Memo 表达式后，候选仍指向等价的新定义，常规准备校验拒绝该候选。修正规范算子回填后原选择 51/51 通过，零跳过。覆盖 2.1 选择、宽布局和准备恢复、过滤报价、投影字符串工作量、有限去重与采样输入。2.2 仍需贯通独立成本接口与实现规则。

### 2.2 独立局部成本模型

起点 `c2a0410357d`。复用 NativeCostModel 的拓扑、执行次数、孩子累加、资源与溢写检查，将 Scan、Filter、Projection 的公式提取为 RelationalCostModel。搜索从已选物理定义取得 LocalCostModel，种子和常规候选沿用同一定价路径。模型读取单次执行的关系、表达式工作量和扫描事实，返回局部 CPU、读写、启动及附加状态。未提供下界证明时局部下界仅取零。通用 PROVIDER 入口拒绝缺失估算器、无效数值及启动超过总量的报价。

定向 105/105 通过，零跳过。上一组加 `[cbo_local_cost]`、`[cbo_cost_search]`。测试提供方的种子报价 1 与 7 分别胜过和败给成本 4 的候选，开关剪枝结果一致。固定孩子成本 9、局部每次 11、三次执行得到总成本 42，内存需求 42 在预算 41 下被拒绝。此处仅验证定价与搜索，第三阶段仍须验证自定义执行及版本绑定。

### 2.2 实现规则与验收

起点 `eb0d190c697`。扩展 NativeRuleRegistry，共享冻结时点，分开记录逻辑探索与物理实现，避免改变既有 RuleId、阶段配置和工作统计。GetToScan、FilterToFilter、ProjectToProjection 复用 MemoPattern 根匹配，按同一生成器向种子及常规实现 Job 交付带类型的算子和物理输入。注册时检查重复名称、族和回调，产出时验证类型族、输入数及定价器。沿用现有 ImplementationTemplateCursor、Memo 发布和上下文恢复。

定向 121/121 通过，零跳过。上组加实现规则测试、`[cbo_implementation_jobs]`、`[cbo_first_path]`、取消与回调错误、种子复用与独立准备、单步预算下晚到投影选胜。Ninja 复查无待编译对象。2.2 验收。当前提供方仍用 Native 枚举表示未迁移实现，三项试点只使用一层模式；跨节点证明与非 Native 发布由 3.3 验证。下一步 2.3 进行计划封闭和翻译。

### 2.3 计划封闭与翻译验收

起点 `e0d27777026`。检查 NativePhysicalPlanBuilder、plan_get、plan_filter、plan_projection 和 SelfEvol 局部报价入口。复用宿主构造器与已有绑定解析，将全树预检、类型和列解析、扫描残留过滤与列恢复、Filter 可选谓词及投影列表、投影省略校验移至计划封闭。CBO 与普通生成器共享扫描及过滤布局准备。已选 Projection 的局部实验准入在封闭前完成，翻译仅登记原状态对应的实例；此局部实验不参与全局竞价。原生 Join、Aggregate 的实验入口后续随算子迁移。

生产入口在选择后调用 `NativePlanSelection::Seal`，再交给 [CBOPlanTranslator](../../../src/include/duckdb/execution/cbo_plan_translator.hpp)。同一上下文只能消费一次。必要的原生语义视图在封闭前释放；翻译不运行优化或恢复逻辑树。当前仍复用 NativePhysicalPlanBuilder 执行分派，非 Native 提供方的可扩展映射留待 3.3 验收。

- 定向 133/133 通过，零跳过。2.2 选择加新封闭用例、普通与分阶段及查找扫描、位置扫描、逻辑检查与依赖、投影省略和成本、宿主拒绝下推的行号与结构字段过滤。
- `CBO sealed scan filter projection translates once after search and executes repeatedly` 在零预算和常规搜索下分别封闭计划。离开 Memo、Binder、提供方和搜索作用域后翻译，拒绝二次消费，核对执行算子与重复执行结果，含重排、重复列、NULL 及列表。
- 既有哈希冲突、独立 Memo 换列、共享 CostContext 按出现展开与实际连接胜者用例覆盖不同参数、重复出现及父选非最低价孩子。补充取消、分阶段恢复、定价恢复及投影槽位 7/7 通过，零跳过。Ninja 复查无待编译对象。第二阶段按试点范围验收。

### 3.1 连接算子验收

从 `76a833db63a` 迁移比较连接的 HashJoin 和 NestedLoopJoin。算子定义持有连接语义、局部成本、输入角色和属性要求。HashJoin 先优化构建侧再优化探测侧，NestedLoopJoin 按输入顺序优化。现有 SelfEvol 哈希连接绑定在封闭前确定。

定向 143/143 通过，零跳过。在 2.3 范围上增加原生连接顺序、单源、混合哈希键、分段归并连接及基数改变选胜对照。首次回归发现替换算子在封闭时已提前失败，拆分为算子替换与伪造单源证明两项独立检查后重跑通过。

### 3.2 聚合与排序验收

从 `d74478feef6` 增加 HashAggregate、PerfectHashAggregate 和 Order Enforcer 定义。保留分组候选顺序、状态工作量、内存准入及排序计价口径。排序强制在同组请求无序输入，Memo 校验要求与定义一致。PerfectHashAggregate 封闭时固定分组键位宽，Translator 直接消费。

定向 162/162 通过，零跳过。除 3.1 范围外覆盖宽排序恢复、排序键规范化、聚合状态启动成本、内存拒绝、子统计改变完美哈希资格、剪枝开关及穷举成本对照。新增排序方向伪造拒绝与封闭后修改阈值仍执行原算法断言。首次回归宽排序手工模板遗漏算子定义，改用独立提供方生成的定义后原预算和恢复断言通过。实验接点的全量隔离仍归 4.4。

### 3.3 提供方与版本绑定验收

从 `9ec7a5f9278` 验证一个非 Native 测试提供方。宿主支持单输入、保持来源能力的物理算子，以及中间节点不改变列布局的一元链。提供方通过 [UnaryPublication](../../../src/include/duckdb/optimizer/cbo/operators/published.hpp) 描述算子族、模式和资格。每个版本提供 ABI、成本证据、局部估算器与绑定入口。注册表冻结一次快照，按现有 Implementation 规则枚举。无报价不生成候选。只读快照借鉴 SelfEvol 的发布和撤销语义，本步骤不接通真实发布业务。

- Memo 校验覆盖路径、环与外部输入。统计从选中物理孩子沿覆盖路径推导，局部成本和资源走公共准入。抽取按物理槽递归，封闭前解析被覆盖节点的表达式。Translator 只调用绑定好的工厂，版本租约由执行对象持有。
- [提供方测试](../../../test/optimizer/cbo_plan_selection.cpp) 使用同一接口交付独立投影与 `Projection(Filter(G)) → FusedFilterProject(G)`。执行端复用 DuckDB 表达式求值、选择向量和列引用。相同类型不同值、重复位置、NULL 和多次执行对照普通 SQL。
- 适配边界暂留一个 Native 宿主分派入口 `PUBLISHED`，新增族或版本无需增加枚举或全局 variant。当前只匹配内部组的代表表达式，跳过合并别名、非透明布局和求值屏障，不声明任意子图或新执行 ABI 的自动支持。现有实验接点迁移及过渡容器删除仍归 4.4、5.1。

验收使用第一阶段的构建与隔离测试包方式。最终定向 164/164 通过，覆盖 3.2 范围及 `[cbo_publication]`。补充取消、限时恢复、剪枝与列映射 7/7 通过，零跳过。Ninja 复查无待编译对象。未运行全套、sanitizer 或性能调优。

- 无报价、关闭、昂贵、易变表达式和内存超限均保留原生胜者。两个报价分别使第一版和第二版胜出，新快照增加第三版后自动竞争并胜出。融合路径的唯一输入为扫描，子成本等于该扫描总成本。
- 搜索暂停后更新目录，恢复仍使用初始快照。封闭前撤销已选版本会拒绝绑定。封闭后更新目录不改变执行版本，重复执行后销毁预备语句释放租约。重复版本、缺少证据或绑定、不兼容 ABI、错误外部输入和替换胜者物理表达式均被拒绝。
- 复查后将发布规则收回统一注册表，搜索按通用覆盖路径推导统计。第三阶段按上述试点范围验收。下一步按 4.1 迁移其余算子，原生优化器规则接管另行安排。

### 4.1 基础算子迁移

从 `42bd472e73a` 增加 Staged、Lookup、Dummy、Empty、StagedFilter、Order、TopN、TopKeyFilter 和 StreamingLimit 的物理定义。子请求包含过滤扫描资格、去重上限。Order 与同组强制共用排序局部成本，TopN、TopKey 和限行保持原公式。定向 210 项通过，零跳过，包含三路扫描竞争、分阶段过滤、宽排序恢复、TopKey 动态状态和前序扩展用例。本批仅为 4.1 中间检查点。

在 `2523ec443cd` 上补齐 Window、两种 Sample 及各自有序模式、TableInOut、Pivot、Unnest、SecureView、列数据、折叠和运行期 VALUES。窗口局部模型逐段复用排序、物化与投影成本。采样按算子定义要求推入资格、保序与串行输入，最终来源属性取决于选中模式。CTE 引用仅覆盖叶子定义，生产者及作用域留给 4.3。

4.1 定向 98 项及前序 210 项各自零跳过，含固定计划与入口、窗口恢复、采样多线程和紧内存模式竞争、动态 VALUES、表函数布局及错误路径。两组有交集，不按合计数报告独立用例。Ninja 复查无待编译对象。跨族参数容器仍按 5.1 清理。

### 4.2 连接聚合与集合运算

在 `e2c33eb081a` 上补齐比较、任意条件、位置、ASOF、递归键连接及交叉积，接入各类集合运算、分区与无分组聚合、受限去重。ASOF 两种实现分别从物理定义取构建槽和优化顺序。集合运算检查 ALL 与 DISTINCT 的候选、输出及成本。Delim 生产者作用域留在 4.3。

定向 144 项、前序回归 210 项分别通过，零跳过，覆盖固定候选、实际入口、内存限制、暂停恢复与发布扩展。两组有交集。Ninja 复查只剩依赖检查，未做性能调参。

### 4.3 作用域与语句

在 `bfbc6050dfe` 上注册自适应和强制物化 CTE、两种递归、Delim Join 和扫描。作用域算子定义子优化顺序和局部成本，保留共享生产者统计及消费者请求、迭代次数和峰值记账。删除旧来源分派。语句节点携带逻辑种类、实现身份及输入数量，根布局保存输出映射，封闭前验证。共享引用、动态过滤及 TopKey 复用按出现位置绑定的机制。

作用域、共享、动态状态及语句定向 252 项，补充 COPY、操作列表、写入、变量、计划封闭、发布扩展及成本等 98 项，分别零跳过。Ninja 复查无待编译对象。实验定价隔离留到 4.4，原生公共参数及测试夹具在 5.1 清理。

### 4.4 实验与执行绑定

在 `7915e87fa43` 上将现有实验接点集中到 SelfEvol integration。过滤在搜索期比较局部报价，封闭前验证版本并取得内核，翻译仅移交租约。普通规划入口保持独立。聚合输入投影与排序参数共享原生提取算法，在封闭前准备，局部投影、哈希连接和无分组聚合在封闭前绑定登记动作。Translator 不查询实验或定价。现有局部实验的准入不扩大为新的全局候选，第三阶段发布路径继续支持独立算子和成本。

定向 58 项和连接、集合、聚合 144 项分别通过，零跳过。封闭后撤销过滤实验仍可翻译并重复执行。SelfEvol 独立包实际匹配并通过内核合同、会话、物理过滤观测和投影观测 4 项。未启用 LLVM，选择中另 4 个名称未匹配，不计通过。未启用 sanitizer。Ninja 复查无待编译对象。

### 5.1 旧表示与过渡入口清理

在 `314a601fb99` 基础上拆出原生准入、实现规则和计划封口。原生族使用显式身份，注册表枚举可用实现，保留原生平局顺序。物理算子声明成本初值、资源要求、来源顺序和批次传递。窗口、采样和 CTE 依赖选中输入的属性按冻结参数或生产者解析。搜索仍负责元数据、预算和可恢复任务。

搜索参数经 `FamilyParameters::Extract` 仅交付执行所需的类型化绑定。Translator 消费封口计划，原生构造器只向 Translator 开放。测试经同一封口与翻译入口。检查 `src` 和 `test` 无 `NativeSelectedPhysicalNode`、`NativeCandidateProgram`、`NativeSelectedProgram` 引用。CBO 与原生构造器无 SelfEvol 直接依赖。

RelWithDebInfo 关闭 sanitizer，单 worker。访问路径、搜索、抽取、构造与发布对照 210 项通过，来源策略、采样、CTE、ASOF 与集合运算对照 32 项通过，均无跳过。来源测试逐节点核对物理族、静态能力及 DuckDB 实际执行树。

#### 5.2 验收范围

本次改动覆盖所有原生物理族、公共搜索头文件、绑定与执行入口。前四阶段的分族测试使用过不同版本的二进制，无法覆盖最终组合下跨族属性传递、预算与取消、预处理复用、发布快照和租约释放。最终构建先做定向验证，再对同一版 shell 串行执行一次完整的 `[cbo]`、`[selfevol]` 标签和 RocksDB 五项扫描回归。失败时只复测受影响范围。记录实际匹配、跳过与环境限制。未涉及的 DuckDB 全库测试不纳入本轮，按用户要求关闭 sanitizer。

性能只用现有基线用例检查明显回退。以第四阶段 4.3 留存的 shell 为 A，最终版本为 B，固定数据、配置与用例做 ABBA 对照。这个对照只覆盖 4.4 和第五阶段，不能据此推断更早阶段的性能变化。

### 5.2 集成验收

架构审查沿用 5.1 的删除清单。Memo 保留物理输入槽，搜索依算子属性和局部成本选胜，抽取与封口后由 Translator 按绑定构造。发布注册表回归覆盖不兼容与歧义拒绝、非原生版本竞争及单次绑定。SelfEvol 自动训练、全面迁移原生规则和切换默认入口未列入本次验收。

**行为与生命周期。** RelWithDebInfo，关闭 sanitizer，单 worker。以下批次有重叠，不累计用例数。

- `fafd2f2595c`（shell SHA-256 前缀 `bded011e48a7`）的 RocksDB 五项全部通过。完整 `[cbo]` 运行 1,377 项，1,374 通过，3 失败，0 跳过。
- 空排序在执行端透传，物理算子现直接声明透传成本、顺序与分区属性。补充输入来源与批次支持断言。另两项失败来自共享组反向请求，笛卡尔积对独立输入取消固定优化先后约束，保留 probe/build 槽位。依赖生产者的算子仍执行顺序校验。
- 修复后 shell `abac5f5ecd74`、CBO 测试包 `dd0b0627fa3e`。三项原失败及物理候选、排序、共享依赖、取消、生命周期、来源属性、发布等共 70 项全部通过。完整 `[selfevol]` 39 项通过。两批均无跳过。按预定范围未重跑整个 CBO 标签，未运行全库、sanitizer 或可选 LLVM 实验。

**明显回退检查。** 使用基线 fixture、11 个用例及结果校验，显式启用 CBO，按本机温控要求将两侧线程数统一为 1。A 为 4.3 留存 shell `c9a04bca3419`，B 为修复版。原生 optimizer 总计时在 CBO 路径缺失，首个不完整批次排除。按 ClientContext 的计时边界将 planner 与 physical_planner 相加，后者包括 CBO 搜索和翻译。静置 61 秒后 ABBA，每轮每例两组，每组预热 2 次、采样 7 次。共核对 792 份结果、616 份 profile。采样前后 38–64°C，无热中断。各例缓冲区峰值未增加，临时目录峰值均为零。

仅 q07 TopN 触发预警，规划 2.182 → 5.226 ms，查询 3.556 → 8.579 ms。单独静置后反序 BAAB 复测，规划 2.856 → 2.385 ms，查询 4.594 → 3.838 ms，缓冲区同为 1,999,392 字节。基线自身有波动，未复现可归因的明显退化，依约停止。未测 RSS、溢写负载和 4.3 以前的性能变化，不据此声称提速。
