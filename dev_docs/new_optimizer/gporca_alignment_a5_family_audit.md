# A5 全族、规则和入口审计

> [Memo 输入性质与局部过滤检查点](gporca_alignment_a6_filter_memo_locality.md)已实现局部绑定、有限等价别名与较早驻留组复用，修复重复投影拆分及阶段种子成本回退。27项原生过滤、53项相邻控制、公共SQL默认/五配置及额外原生SQL通过；完整CBO **721通过/1个已知Q16失败、0跳过**。原CBO DISTINCT现为 **21通过/2失败**，新增过滤计划误排名已定位到被原生构造省略的恒等投影仍计价，优先继续修复；AVG、全族迁移及A5/A6仍开放。


> [原生过滤输入性质接口](gporca_alignment_a6_filter_input_properties.md)已验证：同步保证谓词/volatile 回调、子工作器继承和异常作用域恢复，复用同一原生有界推导服务。26项原生过滤、34项相邻控制及五份SQL默认/五配置通过；完整CBO **711通过/1失败、0跳过**，Q16和原DISTINCT/AVG门仍红。该接口切片纪元的生产规则仍使用完整FilterRegion；后续接入见上方局部过滤检查点。


> [不透明输入语义边界](gporca_alignment_a6_opaque_input.md)已移除片段中的假空表载体，布局输入不能伪造零基数或成为物理计划。八种SQL形态16次导出执行、33项控制及五份SQL的默认/五配置通过；切片纪元完整CBO **710通过/1失败、0跳过**，Q16搜索完成门及原DISTINCT/AVG计划门继续保留。关系过滤的局部依赖和原生性质输入仍待完成，不据此关闭Task8–10或A5/A6。


> [列生命周期局部变换](gporca_alignment_a6_column_locality.md)已通过23项定向/相邻控制，五份SQL的默认及五配置检查；切片纪元完整CBO **708通过/1失败、0跳过**，Q16搜索完成门仍失败；后续远程集成重建及23项控制见同页记录。原生列分析器不变，父层保留Filter/Join投影，独立子树由子Job探索；固定物理图证明volatile输入求值屏障保持。下一步继续原生过滤下推边界及候选准备工作，原计划/成本门、全族迁移与A6整体仍开放。


> [冻结扫描、规则完成记录与绑定别名切片](gporca_alignment_a6_scan_search_progress.md)已补四处真实缺口；18项底层及相邻控制、三份公共SQL的默认/三配置检查通过。完整CBO **705通过/1失败、0跳过**：原有702项及三个新底层测试通过，新增Q16完整搜索门仍红，原Q16第431行和AVG第38行计划门也保留。优先评估完整FilterRegion绑定乘积与原生全片段遍历的控制流程，保持原合法候选域，再继续原定成本校准、全族/规则/入口及A6验收；完整A5/A6未关闭。


状态：**Task 8 未完成**。库存基线以 `8820d787095` 纪元源码核对，替代对 389 旧纪元注册数的依赖；不改写旧结果，不改动工作区已有 S5 文档。见[源码绑定库存](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_family_scope_v1/inventory.json)。这是静态证据，合并后[406 目标重建与完整 CBO 验证](gporca_alignment_a5_4_quantified_mark_scan_integration.md)已通过；此库存自身仍只提供静态证据。

## 当前分派归属与阻断项

2026-12-22，以 f9e638e116b 为基准。下表按 physical_plan_generator.cpp 的 case 编号，
用 physical_candidate.cpp 的 NativeImplementations、cost_based_optimizer.cpp 的 StatementSink
及 CanOptimizeStatement 交叉核对。68 个不同编号各归一行，同一分派的不同输入仍可能被拒绝。

| 物理序号 | 数量 | 当前入口及验收边界 |
| --- | ---: | --- |
| 1–12、14–23、26–28、55–57、61、63 | 30 | 关系候选。还须通过 IsSupported、搜索、固定构造和实际执行 |
| 13、24、25、29、30、32、42、45、59 | 9 | 语句 sink。核对关系孩子、返回列和动作次数，无查询孩子的同名语句另看原生入口 |
| 35、37、58 | 3 | EXPLAIN、PREPARE、EXPORT 递归检查孩子。重绑定限制和动作顺序仍适用 |
| 36 | 1 | DISTINCT 由 Planner 展开，按实际聚合图验收 |
| 31、66–68 | 4 | TRIGGER 必须提前改写，JOIN、DEPENDENT_JOIN、INVALID 到达原生物理分派会报错。检查前置改写及拒绝路径 |
| 33、65 | 2 | CREATE INDEX 有专用 GET 和索引回调，扩展算子自建计划。保留所有权和副作用检查 |
| 34、38–41、43–44、46–54、60、62、64 | 19 | 其余目录、会话和管理动作未进入上述候选或包装。逐项检查执行孩子和原生路由，不能据此宣告已迁移 |

同版本有 55 个 plan_*.cpp。RunBuiltInOptimizers 中 65 个 RunOptimizer 位置的 55 种枚举在
src/optimizer/cbo/*.cpp 均有完整枚举名引用。第 1 项两侧共用 rewriter.VisitOperator，
CreateDefaultRules 注册 40 条。原生紧接着运行 ConstantOrNullSimplification，CBO 两步之间有条件地
运行 ConstantPropagation。检查重复位置及开关时须保留顺序差异，枚举出现不能证明规则已执行。

### 存量处理顺序

1. 按上表复核原生专用入口及管理动作，先找遗漏的关系孩子或重复执行。已有本地动作、
   LATERAL 投影及普通 MARK 证据沿用。外部回调、远端目录及真实扩展未验证部分单列保留。
2. 按既有 65 个位置对照触发、禁用、绑定变化和后处理，优先重复调用与改写顺序。
   复用 40 条表达式规则的原有测试，记录不能覆盖的条件。保留 55 个物理文件的内部路径核对。
3. 关系候选按已登记的失败和拒绝原因复核。结果错误、崩溃、丢失已有能力和旧路径残留先修。
   共享求值及成本交 #3/#5，资源及全流程复验交 #8/#9，旧接口构建引用交 #10，原行保留回核。
   未解决的计划断言仍记失败，不主动枚举新 SQL 变体。

每轮更新同一清单，记录消除的阻断、证据位置或仍缺的验证。历史切片中的“下一步”仅反映当时状态。
完成归类后即可并行推进依赖项，所有未决行回核前 #6 保持开放。

### 原生管理入口与重复调用复核

2026-12-22，be46eabeba7。上述 19 项中，38–41、43 在 plan_create.cpp 直接建物理动作，
同文件只有 42 CREATE_TYPE 递归规划可选输入。其余 14 项各自的 plan_*.cpp 直接构造动作，
没有遗漏待搜索的关系孩子。33 在 plan_create_index.cpp 先处理重名、依赖和 index_template，
再递归规划 GET 并允许索引类型接管。保留原生入口。65 委托扩展 CreatePlan，仍缺真实扩展证据。

[cbo_action_root] 覆盖 19 项及 33 的规划拒绝，另有四项携带查询输入的阳性控制。
test/optimizer/cbo 下 action_ownership、session_ownership、local_action_effects 三份 SQL 核对
本地副作用和失败路径。原开发 CBO 配置下 test/sql/index/art/create_drop/test_art_create_if_exists.test
通过并发冲突、重复创建和唯一目录项检查。本轮结束上述 19 项的输入归属核对，远程连接成功、
实际扩展更新和外部资源服务端行为仍未验证。

从 RunBuiltInOptimizers 提取的 65 个位置中，7 个类型占 17 个位置。以下对照原生触发点与
native_rule_adapter.cpp、native_rules.cpp、native_filter_rules.cpp 的入口。各编号均为规则序号。

| 类型及位置 | CBO 处理和证据边界 |
| --- | --- |
| CTE_INLINING 2、23 | inline_empty_cte、inline_single_cte 受同一开关控制。验证空输入、单消费者及禁用，未据此推断任意多消费者可内联 |
| MARK_JOIN_SIMPLIFIER 10、12、27 | 单例常量在表达式折叠前处理，过滤 MARK 走独立规则。验证禁用、NULL 与正反过滤，未证明 IN 改写和 Delim 消除后每次均重新命中 |
| FILTER_PUSHDOWN 11、14、20 | 局部过滤、绑定域准备和 CTE 限制分别触发。第 20 项见下 |
| CTE_FILTER_PUSHER 15、21 | restrict_cte 同时检查过滤下推开关。已验证消费者限制，第 21 项见下 |
| JOIN_ELIMINATION 32、40 | 外连接或 SINGLE 且无写入 CTE 才尝试，嵌套投影裁列后按预算重试。验证重复敏感性、禁用和裁列后消除 |
| UNUSED_COLUMNS 39、41、57 | 移除连接后再次裁列，窗口延迟物化后清投影映射再裁列。验证连接及聚合策略，窗口后处理仍须回核 |
| COLUMN_LIFETIME 44、58 | 窗口消除前按预算分析，另有局部列生命周期规则。验证子树及预算，不能从局部结果推断全部后处理布局 |

本轮复跑 cbo_mark_filter、cbo_mark_constant、cbo_const_prop、cbo_restricted_cte、cbo_single_cte、
cbo_empty_cte、cbo_elimination、cbo_prune_join、cbo_a58_unused_aggregate_policy、cbo_column_lifetime。
连同上面五项共 18 项通过，零跳过，使用现有 reldebug 产物，单 worker、至多两线程。

#### 第 20、21 项的分支过滤

2026-12-22，5a56ef83a98 加本轮测试。原生在 HasNewFilters() 后重新限制 CTE 并清除依赖。
CBO 的 DistinctAggregateGeneration::Rewrite 通过 RewriteFragment 为分支创建 LogicalFilter。
Memo 中 restrict_cte 从物化 CTE 出发，重绑消费者，合并 OR 谓词，在原生产者组上方生成过滤，
为新生产者分配独立索引。原始聚合仍可胜出，单看最终结果无法验证受限候选。

增强 test/optimizer/cbo_plan_selection.cpp 的 cbo_staged_restriction。按来源核对每个分阶段
CTE 恰有一次限制，从 Memo 直接提取受限表达式，零可选预算构造含一个物化 CTE 的物理图并执行。
含重复值和 NULL 的两支计数为 (2,1)。一侧不带过滤时没有限制，结果 (2,3)。
分别禁用 cte_filter_pusher、filter_pushdown 时均无受限候选，固定执行仍为 (2,1)。
连同 cbo_distinct_resume、cbo_restricted_cte 共 4 项通过，零跳过。

本例的标量分支过滤已由 Memo 后续规则覆盖。没有额外引入全树遍历。相关域连接推送及
非共享分支不由这项测试证明。

#### 第 57、58 项的统计裁列与窗口布局

2026-12-22，3895a9a679a 加本轮修改。原生第 57 项同时接受统计传播删除表达式和窗口延迟物化
两个信号。CBO 只检查后者，恒真过滤移除后仍扫描其引用列。NormalizeInput 现在合并两个信号，
在 UNUSED_COLUMNS 开启时统一清除旧投影映射并重新裁列，保留共享聚合绑定，重新解析类型。
未扩大统计传播的触发范围。第 58 项仍由 Memo 局部列生命周期规则处理。

cbo_window_prune 在默认和单独禁用 column_lifetime 时均先失败，扫描列数为 2，修复后为 1。
单独禁用 unused_columns 或 statistics_propagation 时仍为 2。四组固定执行均按序返回 1、2。
这里只证明消除最后一个过滤引用后的扫描宽度和输出映射，不推断所有布局的最优性。

reldebug 单任务增量构建，构建与首批测试采样最高 75°C。窗口、列生命周期、规范化、CTE、
连接裁列及分阶段聚合 14 项通过，安全视图、分组读取、聚合策略、扫描下推及计数统计 8 项通过，
均零跳过。后续回核共享列的求值域、临时列峰值和定价归 #3，保留 #6 未决行。

## 内置调用点与扩展入口复核

本文采用源码顺序，从 1 起计，保留重复调用。此前对应 7f4111bb018 的复核使用了工作区的
65 项补表。2026-12-22 以 git show 读取 364a7c47b8b 的[已提交 S5 矩阵](acceptance/s5_coverage_matrix.md)
及同版本源码，确认远端表仍是 67 个物理分派、59 个内置调用。以下映射可独立复核本审计的编号。

物理分派按 physical_plan_generator.cpp 的 LogicalOperatorType case 顺序。旧 1–11 不变，
新增 12 LOGICAL_TOP_KEY_FILTER，旧 12–67 对应 13–68。逐项重建后 68 个名称及顺序完全一致。
同版本 src/execution/physical_plan/ 有 55 个 plan_*.cpp，ExpressionRewriter::CreateDefaultRules
注册 40 条默认规则。物理分派和内置调用分别编号。

内置调用按 src/optimizer/optimizer.cpp 的 RunBuiltInOptimizers 函数内 RunOptimizer 的
OptimizerType 参数重建。下表映射后 65 个位置逐项一致，共 55 种类型。

| 旧调用 | 当前调用 | 核对要点 |
|---|---|---|
| 1–7 | 1–7 | 含首次 CTE 内联 |
| — | 8 | CONSTANT_PROPAGATION |
| 8 | 9 | FILTER_PULLUP |
| — | 10 | MARK_JOIN_SIMPLIFIER 的常量输入处理 |
| 9–11 | 11–13 | 过滤下推、过滤标记简化、重复消除域 |
| — | 14 | 绑定变化或物化 CTE 触发 FILTER_PUSHDOWN |
| 12–16 | 15–19 | 从 CTE_FILTER_PUSHER 到 GROUPING_SETS |
| — | 20、21 | MultiStageAggregateRewriter 暴露新过滤后再次执行 FILTER_PUSHDOWN 和 CTE_FILTER_PUSHER |
| 17–48 | 22–53 | 含旧 38 → 43 COMMON_SUBEXPRESSIONS 和旧 41 → 46 COMMON_SUBPLAN |
| 50、49 | 54、55 | TOP_N_WINDOW_ELIMINATION 先于 WINDOW_FUSION |
| 51–59 | 56–64 | 从 COMMON_AGGREGATE 到 SCALAR_FN_PUSHDOWN |
| — | 65 | GROUP_BY_TOP_KEY |

编号只用于定位。重复调用的触发条件、候选合法性、成本和执行证据仍按 #6、#3、#5 分项验收。

函数外另有三个位置。Planner 在语句阶段调用 OptimizeStatement，有远程目录且优化开启时才尝试
REMOTE_PUSHDOWN，仍受单项开关控制，未做远端运行验证。Optimizer::Optimize 在内置流程前后各执行一次扩展循环。
CostBasedOptimizer::ShouldOptimize 经 CanOptimizeStatement 检查 HasOptimizerCallbacks，
任一回调存在时由原生入口处理，防止在搜索中重复执行外部逻辑。

复用 cbo_client.cpp 的入口测试，分别仅注册前置或后置回调。两个分支都要求启用 CBO 的连接上
回调恰好一次且最终有一个 HASH_JOIN。Linux reldebug 单任务增量构建，[cbo_client] 30 项通过，
0 跳过，单 worker、最多两线程，最高 61°C。未覆盖多个扩展间的顺序和远程目录行为。

## 库存纪元及解释

以下数量绑定上文库存纪元，后续切片不回写历史库存，也不能据此推断当前完整覆盖。原生分派在该纪元有 68 个 case、55 个 `plan_*.cpp`。该纪元 `NativeImplementations` 有 20 类直接工厂、28 种直接实现，`NativePhysicalImplementation` 共 30 项，另两项为 EXPLAIN/PREPARE 语句包装。产品搜索调用九个规则注册入口；九不是规则数，更不是原生所有顶层优化器和表达式规则都已迁入的证据。

CTE/consumer 已进入直接工厂，因此旧库存的 17 类、25 实现不可用作当前完整清单。反过来，当前注册数也不能证明某类所有模式、函数、类型、配置或入口已接纳；例如普通比较 Join 的 Hash/NL 不等于 IEJoin/ASOF/位置连接都完成。

## 常量 VALUES

旧物理规划器会提前计算可折叠的 `LogicalExpressionGet`，生成列数据扫描。CBO 原先在准入时拒绝所有
`LogicalExpressionGet`，因此即使只有一行整数、字符串和 NULL，整条查询也会交回旧优化器。

一行常量且输入为单行 Dummy Scan 的 `VALUES` 现在复用入组前的原生准备遍历，沿用原表绑定、列序、
类型与 collation，生成既有的 Projection 和 Dummy Scan。准入逐列接受绑定常量及绑定器生成的同类型
原生空操作 cast，检查转换的绑定数据，并保留原有表达式大小、深度和中断检查。Memo、估价、搜索和固定
物理构造消费现有投影与扫描合同。

多行常量经 `LogicalExpressionGet` 进入 Memo 和既有关系统计提取，按照行序保存表达式矩阵和自有输出
绑定。选定的物理图复用 DuckDB 的可折叠表达式扫描工厂，将结果写入受 Buffer Manager 管理的
`ColumnDataCollection`。固定图验证单行输入、行宽及表达式类型，原生源属性沿用列数据扫描的插入顺序
和 batch index。成本模型用实际行数和估计行宽记录准备及扫描工作，缓冲区驻留与溢出由原生 Buffer Manager
控制，变长值的实际峰值留给运行时。准入还允许执行器直接传播 NULL 的绑定转换，保留 NULL 所在列的类型。

回归直接查验准入，并在零可选搜索预算下复用缓存 `PREPARE`，检查单行的别名、列序和 NULL，以及
多行的未排序输入、重复值、长字符串和混合类型列中的 NULL。动态表达式的接入见下节。

Linux RelWithDebInfo 验证先复现多行常量准入失败，接入后跨向量批次的 `VALUES` 行序和成本的准备、
扫描及驻留估算均通过。客户端、优化器、Memo、成本模型和六份相邻 SQL 合计 83 项通过、0 跳过。
构建并发为 2，测试单 worker，期间持续监测 CPU 温度。

## 动态 VALUES

输入已满足 CBO 原生准入且行宽和含 collation 的输出类型一致时，CBO 可接纳带动态表达式的
`LogicalExpressionGet`。可折叠性由 DuckDB 逻辑节点统一判定，CBO 选择并复核 `COLUMN_DATA_SCAN` 或
`EXPRESSION_SCAN`，物理构造沿用原生工厂。后者逐批调用原生表达式执行器，沿用所选输入的源顺序与
batch index 能力，批内保持原生扫描的输出顺序，并通过 volatile 检查保留执行发生身份。成本分别记录全部求值工作、首批启动工作
和工作缓冲估算，动态扫描无预物化写量，实际表达式状态继续由运行时管理。

验收使用零可选搜索预算及缓存 `PREPARE` 的真实 `nextval` 调用，检查表达式求值次数、跨批次顺序、
NULL 行、执行期转换错误及错误后重用原计划。

Linux RelWithDebInfo 实测先复现动态 VALUES 准入失败，接入后客户端、优化器、Memo、固定物理构造、
成本模型及相邻 SQL 合计 102 项通过、0 跳过。构建并发为 2，测试单 worker。

### 关系输入

表达式扫描对每个输入行执行整组 `VALUES` 表达式。Memo 派生使用所选输入的行数乘以表达式行数，
独立传播可证明的基数上界，物理构造保留所选基数，空输入得到零行。CBO 只对 Dummy Scan 输入提前
折叠整组常量。标量改写消除子查询引用后，复用 Binder 的单行证明，把对应输入替换成 Dummy Scan，
避免执行未选分支的子查询。其他关系输入继续按实际孩子运行。固定物理构造按所选模式调用同一个原生工厂。
需要有序执行的函数关闭表达式扫描的算子并行，成本按优化环境的 worker 上限估算运行期工作批缓冲。

已覆盖原生图可接纳的标量子查询、关系输入跨多个向量批次、固定孩子与 Memo 默认统计分离，以及子查询
缓存计划的重放。依赖未迁移 Delim 算子的相关输入仍归 Task 8.5。转发输入列的 table-in-out finalize
当前仍缺少输出与转发输入行的归属合同。

Linux RelWithDebInfo 下复现了关系输入准入失败、物理估计覆盖和未选分支额外执行。最终 126 项定向及
相邻检查通过、0 跳过。固定输入统计验证 Memo 原估计 24 行与所选输入产生的 0 或 10 行独立，
结构上界分别为 0 或 14 行。实际多批次执行验证 4102 行及各输入行的重复次数。

## 主键查找与固定扫描入口

`1868b560b85` 合入原生查找候选，`ad294c31190` 再接入默认规划入口。
对照 [存储专项的主键查找验证](../storage_tuning/PK默认规划接线.md) 和以下两条调用链。

- `ClientContext` 的普通路径进入 `PhysicalPlanGenerator::Plan`。仅当叶子 GET 有绑定、
  过滤和两个来源回调时，`SelectLookupScans` 才比较普通扫描与查找工作量。
  两个成本均可行且查找总成本严格更小时才绑定查找。普通路径没有增加分阶段扫描选择。
- CBO 路径进入 `CostBasedOptimizer::Optimize`。原生候选提供器保留普通扫描，
  在单机上按来源能力增加分阶段扫描和查找。查找方案通过 `TableScanPlan` 交付，
  `CopySelectedProgram` 拒绝缺失的冻结方案。构造器预检后调用已选方案的 Bind，
  再直接调用 `CreatePlan(LogicalGet &)`，不经过上述普通 Plan 入口。多主机未开放查找。

### 公共头与入口集成验证

Linux RelWithDebInfo，目标为 shell、duckdb、test_loadable_extension 和 duckdb_tests_loadable_extension。
`1868b560b85` 的三个核心公共头在 Ninja 依赖库中涉及 426 个对象。当前目标实际重编 392 个，
与构建前清单逐项一致，核对 C++17、优化参数及对象时间戳。另 34 个对象不在目标命令中，
包括 RocksDB 及其测试 24 个、扩展示例 8 个、JSON 和工具各 1 个。构建保留
physical_candidate.cpp 的匿名命名空间捕获及 shell.cpp 的函数属性告警。
`ad294c31190` 增量重编执行层并重新链接，两次构建后均无待构建步骤。

两个版本各通过同一组 21 项，零跳过。范围为 CSE 候选、分析、身份、排序规则、客户端，
固定 CTE 策略、投影省略和过滤搜索进度。各自重新编译规划探针，
[48 条基线](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/nested_occurrences.tsv)
均逐字节匹配。两批用例重复，不能累计。这里验证了通用入口集成，未运行 RocksDB。
扩展回调的实际命中、重绑与事务覆盖见存储专项。CBO 三种扫描的受控对照如下。

### 三种扫描候选的成本排序与重放

`test/optimizer/cbo_plan_selection.cpp` 的 `[cbo_scan_competition]` 复用真实表的
LogicalGet、表达式过滤、原生候选提供器和预备语句执行入口。在测试中给同一 GET 配置
`get_scan_work`、`get_staged_scan` 和 `get_lookup_scan`，按后端回调合同注入可控工作量。
分阶段和查找的测试程序在 Bind 时记录选择，执行均由 DuckDB 表扫描读取真实数据。

- 普通、分阶段、查找分别通过 base_gets、delta_gets、index_gets 输入 1、50、100
  的六种排列。额外两组固定普通 100、分阶段 50、查找 1。第一组增加 1 MiB 索引读取，
  第二组让回调拒绝提供查找方案，两者都应改选分阶段。
- 每组分别新建关闭和开启剪枝的搜索。要求搜索完成、三个物理模板均在 Memo 中。
  无剪枝时逐项检查可执行集合、CPU 工作量、读取字节、单线程总成本及最低成本。
  有剪枝时核对预期胜者及与无剪枝相同的成本。没有要求每组实际触发剪枝。
- 搜索结束后撤回查找能力并把普通来源工作量改成零。提取、构造、执行均不得重新请求
  来源工作量。普通扫描不绑定附加程序，另外两种只绑定一次胜出程序。
  测试同时替换预备语句的图、列名、类型和语句属性。只换图的初版在执行时检测到根被替换。
  销毁 Memo、Binder 和搜索器后，结果收集器两次核实物理根身份，
  从 NULL、7、8、−7 中仅返回一行 INTEGER 7。

八组共 16 次搜索、32 次固定根执行通过。单项及包含它的 76 项计划选择、成本、
采样与过滤搜索回归均通过，无跳过。该用例覆盖规划、冻结与重放，不度量 RocksDB 的实际
索引读取或分阶段解码，也不证明多主机可用。

### RocksDB 同一主键过滤的三种扫描

`[rocks_scan_cbo_competition]` 使用原生 RocksDB 绑定、估算回调和冻结程序。
单线程下关闭 RocksDB 的 SQL 存储剪枝，保留物理搜索剪枝开关作为独立变量。
在绑定的 GET 上直接设置 BIGINT 主键等值过滤，固定输出为主键和值两列。
该输入用于隔离物理候选竞争，客户端谓词下推另由 `[rocks_scan_pk_lookup]` 覆盖。

- 表中含 (1,10)、(2,20)、(4,NULL)。分别查询 2、3、4，验证普通命中、缺失和命中空值。
- 每个键用两个独立 Memo 搜索。无剪枝时三种实现都必须可执行、有来源工作量且能构造，
  只有主键查找包含索引请求成本。开启剪枝后要求胜出实现和总成本与无剪枝一致。
- 销毁规划器、Memo 和搜索器后，在同一事务内分别重新初始化固定图的物理扫描源两次。
  复用原分阶段测试的执行检查，按物理列映射核对两列值、行数、EOF 及来源指标
  `full`、`early_selection_late`、`pk_lookup`。查找还要求一次原生主键请求且过滤至多一行。
  这里直接执行扫描源，未宣称执行了整份客户端计划，也未据此校准成本权重。

三种输入共 6 次搜索、12 张图、24 次扫描源执行通过。普通和分阶段输出先后使用同一个
读取检查函数，原分阶段折价用例仍单独验证。此前公共头依赖清单中的 RocksDB 24 个对象
本次均已重编，核对 C++20 编译命令与对象时间戳。C 编译的 -frtti 提示和 test_base_file.cpp
既有 SetValue 弃用告警仍在。本次未重跑全量存储回归。

### 主键查找的保留输出

相邻 `[rocks_scan_pk_lookup_frozen]` 在原测试批次及独立运行时均复现 8 KiB 字符串在后续
低内存失败后不相等。增加显式 output.Reset() 后，无须等待分配器复用，已保留的主键向量
长度立即从 1 变成 0。原 ScanLookup 把数据写进调用者的向量缓存。DataChunk::Reference
共享该缓冲区，ResetFromCache 会清空辅助数据并重置向量长度。

核对 LookupColumnsData、ScatterStorageColumn 和 VectorScatterWriter<string_t>。
批取结果已经用 Buffer Manager 的分配器建立独立向量，外置字符串已拷入目标堆。
ColumnLookupResult 的额外预留用于元数据。主键查找在确认单行命中并通过残余过滤后，
与普通扫描共用 PublishScanOutput，按投影引用结果向量，移除再次写入调用方缓存的两条路径。
普通扫描仍保留原批次 Pin 和选择向量，批取元数据按原作用域释放。

回归同时检查固定列和变长列跨显式重置、EOF、局部和全局状态析构后的长度及内容，
还检查新一轮低内存失败不可恢复及旧字符串仍完整。新增对照、冻结主键和原分阶段计划
3 项通过，主键客户端和分阶段相关 5 项通过，无跳过。
另有批取、字符串字节、私有快照、取消、bitmap 与 SQL 来源指标等 11 项通过，无跳过。

## 已核对的具体缺口

| 范围 | 当前源码事实 | 必须完成的后续工作 |
| --- | --- | --- |
| DISTINCT / DISTINCT ON | [入口切片已验证](gporca_alignment_a5_distinct_entry.md)：公共 SQL 原已由 Binder lowering 为聚合；缺少 LOGICAL_DISTINCT 工厂不证明公共 SQL 不支持。有效旧逻辑输入现复用同一原生准备。 | [基础聚合函数/多阶段 DISTINCT 候选已接入](gporca_alignment_a5_aggregate_alternatives.md)，并以 Memo 前原生暂存保留 volatile 输入求值身份；聚合切片纪元额外 DISTINCT CBO SQL 门为 21 通过/2 个计划断言失败；[表函数切片](gporca_alignment_a5_table_in_out.md)因 range 实际准入暴露 LIMITED_DISTINCT 候选缺口，当前为 20 通过/3 个计划门失败。[选定排序/非空上下文已验证](gporca_alignment_a5_aggregate_contexts.md)，原冗余排序文件完整通过；[LIMITED_DISTINCT 后续切片](gporca_alignment_a5_limited_distinct.md)已接通上下文许可、选定统计/成本与固定执行，原文件 CBO/默认原生均完整通过；该 LIMITED_DISTINCT 纪元为 21 通过/2 个计划失败；[分组统计后续切片](gporca_alignment_a5_group_metadata.md)已使过滤文件完整通过，最新为 22 通过/1 个共享输入计划失败。继续完整函数/类型/策略、聚合状态共享与统计准备及兼容分派，保留剩余计划门。 |
| 表函数完整路径 | [table-in-out 切片](gporca_alignment_a5_table_in_out.md)已接通真实一元输入及合法常量参数源；定向及相邻 11/11、完整 CBO 684/684，0 跳过。 | [raw Delim/LATERAL](#delim-连接) 已验证 range 透传，继续核对其余 projected-input、其他函数/类型/策略、扩展及生命周期/资源边界；opaque/live 保护保留，不能用 fallback 关闭全族。 |
| Join 的其余实现 | 普通 comparison Join 已接 HASH、NESTED_LOOP、[分段归并](#范围连接的分段归并)、[双范围 IEJoin](#双范围-iejoin)和[分块嵌套循环](#分块嵌套循环)，[位置连接](#位置连接)已接两种物理实现。[OR 自动准入](#or-拆分候选与自动准入)仍待复核。[ASOF 物理路径](#asof-连接)已接排序与反转循环，[非默认 Delim](#delim-连接)已接哈希、去重扫描和[完整消除候选](#deliminator-规则)。 | [哈希表达式键](#哈希表达式键)已验证排序规则归一化，继续核对其余算法的表达式键，对照原生合法算法和共享状态，逐族提供配方、真实子请求/统计、成本资源及固定执行；不能把新增枚举当完成。 |
| 递归/特殊共享状态 | [递归 CTE](#递归-cte) 已接普通、带键及去相关后的 LATERAL 递归，验证同图重放、转换错误恢复和分区隔离。 | 本批收口。表达式连接键归 Join，资源全域证据随 #8。 |
| 其他关系节点与动作输入 | [常量 VALUES](#常量-values)和[含原生关系输入的动态 VALUES](#动态-values)复用原生投影、列数据扫描或表达式扫描。[CHUNK_GET](#列数据扫描) 支持独占和共享输入。[PIVOT](#透视表) 两种布局已核对。[安全视图](#安全视图)已核对。[单文件导出](#单文件导出)和[分区与多文件导出](#分区与多文件导出)已验证 CSV。[插入与建表写入](#插入与建表写入)已验证基础路径。[更新、删除与合并写入](#更新删除与合并写入)已验证非返回路径。[RETURNING](#返回写入结果) 已验证顶层投影。[写入 CTE、DDL 与扩展](#动作与共享规则边界)已分类，其余动作输入仍开放。 | 随 Delim 迁移验证相关 EXPRESSION_GET。分别核对语义必需 lowering、固定语句包装、动作 sink 与需要搜索的关系孩子。 |
| mandatory aggregate 准备入口 | [已验证的原生准备流程](gporca_alignment_a5_mandatory_entry.md)在完整、参数已绑定的 Planner 中先 lowering，再由只读 Can/Should 检查实际展开图；删除 CBO 中滞后重复调用。 | 当前 histogram/mode/entropy 六组合、真实直接 CBO 与正常公共执行已验证，并保留原生 SQL PREPARE 重绑定；其余族和未知扩展展开图继续逐项准入，不能用 fallback 关闭迁移。 |
| 规则与后处理 | [十个注册入口及共享规则边界](#动作与共享规则边界)已复核，[聚合基础候选及原生输入准备](gporca_alignment_a5_aggregate_alternatives.md)已有运行证据，仍未逐项对应原有全部顶层和表达式规则。 | 逐项核对规则合法性、禁用策略、发生身份、volatile/副作用、列映射以及成本相关准备/后处理，保留原有 S5 清单完整范围。 |
| 旧接口退出 | [A5.4 审计](gporca_alignment_a5_4_audit.md)确认抽象 EnforceProperties/MATERIALIZE 只有测试调用。 | [已完成旧接口退出](gporca_alignment_a5_4_enforcer_exit.md)，纯属性检查保留，真实 native enforcer 替代模拟器；继续核对其余旧接口与构建引用。 |

以上是具体待办，不是新的排除清单。源码明确拒绝的形态依然属于原定 Task 8 范围；静态审阅不充当运行 RED。对现有已接纳族仍须核对完整覆盖矩阵，不能只补表中缺失节点就关闭 A5。

## 执行顺序

[无分组 DISTINCT 工作量/状态切片](gporca_alignment_a6_ungrouped_distinct_work.md)已通过实际 RED→GREEN、八组合固定重放、12 项定向、三种配置及完整 CBO 698/698（0 跳过）。限定聚合搜索中的两组低基数共享成本已低于原始，但完整产品仍报告完成并返回原始；优先核对候选准入、阶段及父组恢复差异。原 DISTINCT 22 通过/1 个计划失败及 AVG 门继续保留，不关闭 A5/A6。

前一轮[八组聚合实测](gporca_alignment_a5_aggregate_ranking_v2.md)保留 1040 次固定执行、896 次计时及两组低基数 DISTINCT 误排名证据；本轮工作量修复与联合流程诊断见上段，原测量纪元不改写。

前一轮[六组聚合实测](gporca_alignment_a5_aggregate_ranking.md)的 780 次固定执行及 672 次计时均未分辨排名；更大输入的后续证据见上段。该历史结果不关闭原小夹具计划门。

最新[分组输出统计与压缩子组边界切片](gporca_alignment_a5_group_metadata.md)已通过 25 项定向、完整 CBO 696/696（0 跳过）、两份公共 SQL 的默认及三配置检查；过滤 DISTINCT 原文件整份通过。原 DISTINCT 当前 22 通过/1 个共享输入计划失败，AVG 盈利性仍失败；两个失败文件的后续语句仍需验证。下一优先项是这两个实际成本/计划门，随后继续完整聚合/表函数、其余 Join、共享状态和动作/扩展入口，规则与旧接口退出同步推进。下表及后续旧切片数字保留各自历史纪元，完整 A5/A6 不据局部通过关闭。

Task 6 已按[逐项审计](gporca_alignment_a5_4_audit.md)关闭；旧 enforcer 已退出，mandatory 与 DISTINCT 准备入口已完成。[生成边界](gporca_alignment_a5_aggregate_generation_bounds.md)和[选定排序/非空上下文](gporca_alignment_a5_aggregate_contexts.md)按各自范围保留验收；[原生公共聚合候选](gporca_alignment_a5_common_aggregate.md)追加第五条规则，公共聚合切片纪元完整 CBO 648/648；注册数不是全族验收证明。

[COUNT 统计规范化/状态共享](gporca_alignment_a5_count_statistics.md)已验证真实单状态固定执行；COUNT 功能切片纪元完整 CBO 654/654；[递归表达式 checkpoint 后续切片](gporca_alignment_a5_count_statistics_bounds.md)已验证局部停止/重试和中断恢复，递归统计切片纪元完整 CBO 655/655。[未使用聚合状态后续切片](gporca_alignment_a5_unused_aggregate.md)已验证单 LIST/零 COUNT 与真实固定重放，该切片纪元完整 CBO 663/663。[HAVING 消费者引用后续切片](gporca_alignment_a5_aggregate_output_context.md)已补具体上层无引用 AVG 跨 Filter 的候选覆盖，该切片纪元完整 CBO 668/668；原生阳性、实际定价及固定物理图两次完整执行已验证。完整搜索语义对照保留测试专用预算和有限工作记录，生产预算未改。[状态数不变的投影槽后续切片](gporca_alignment_a5_aggregate_projection_slots.md)已补同一有界区域内的无用投影，实际定价/固定物理槽及两次完整元组执行通过，该切片纪元完整 CBO 669/669；之前四个搜索范例的工作量与候选规模保持一致。[VOLATILE 聚合发生身份后续切片](gporca_alignment_a5_intrinsic_volatile_aggregate.md)已修复共享 Binder 源发生/别名语义，验证实际函数、14 类准入/重放与固定物理图；该 VOLATILE 切片纪元完整 CBO 674/674，默认 SQL 386 通过、7 条件跳过及 1 部分跳过明确保留。Task 8 继续其他消费者上下文、其余列/操作数清理、完整聚合函数/类型/策略、其他统计准备、内在 VOLATILE 的其他上下文，并按 AVG 盈利性门推进真实成本校准；再从关系输入向其他 Join、共享状态和动作/扩展入口推进。[table-in-out 后续切片](gporca_alignment_a5_table_in_out.md)已接通基础准入、冻结输入 CAST、空输入 finalize 和常量源复制；完整表函数族及 owner/资源/校准范围继续保留。规则及旧接口退出随迁移同步审计，每个切片验证后提交 push。

A6 仍须框架穷举/剪枝对照、完整默认与配置/产品语义、资源/并行/取消/重绑定/恢复，以及实际固定候选成本与留出校准。当前库存不缩减任何验收门。

[AVG+SUM 后续成本审计](gporca_alignment_a5_avg_sum_cost_audit.md)确认共享方案已进入实际定价并固定执行正确，当前模型仍选原始方案；该诊断纪元完整 CBO 649/649，生产模型未改，原盈利性/其他计划断言门继续开放。

## 入口与候选注册统一

在 bb1313330f7 上核查 Join 入口时，CanOptimize 单独维护整份物理实现清单，新增实现有漏登记风险。
现由 NativePhysicalCandidateProvider::HasImplementation 复用 NativeImplementations 和构造器合法性检查。
单行外连接的规范化、CTE 作用域检查仍属入口。只有 Memo 能判断的常量 VALUES 折叠和分段过滤在搜索时决定。
不为准入创建物理算子。physical_candidate.hpp 的 17 个 Ninja 依赖对象均有编译命令且已更新，包括 RocksDB
目录扫描测试对象，未执行 RocksDB 全套测试。

相邻回归暴露独立的 CTE 估价缺口。原测试在两种剪枝下均得到 75.125019 对 73.125019，
两边子成本同为 67.101581。消费者排序的 enforcer 截断交付分析，多收两列工作表写入工作。
现把阻塞排序视为耗尽输入的边界，清除上层前缀与推送要求。排序涉及多读者时保留原来的未知估价，
跨管线依赖仍需调度事实。曾尝试直接推导多读者，改变了七项混合模式选择，已撤回该推断。

保留原成本相等断言。两个固定图在两种剪枝下各执行三次，均核对有序结果和空工作表。
消费者排序实际为缓冲，生产者排序后批次有序结果接收器实际为直接交付。搜索时最终接收器未锁定，
两边按缓冲估价，实际直接交付的收益仍未计入。Linux reldebug 单任务构建，客户端、优化器、
计划选择、嵌套与门控 CTE 共 141 项通过，0 跳过，最高 76°C。#4 的资源边界继续保留。

## 范围连接的分段归并

56427c51419 上，256 行自连接的单列小于条件在 CBO 中只能走嵌套循环。
按原生 PlanComparisonJoin、PhysicalRangeJoin 和 PhysicalPiecewiseMergeJoin 核对条件、投影与来源。
注册表增加 PIECEWISE_MERGE_JOIN，复用已有比较连接快照和固定子统计，原生与 CBO 共用
PhysicalPlanGenerator::BuildPiecewiseMergeJoin 恢复裁剪布局。固定构造不重新套原生行数阈值。

- 两侧同类型列、至少一个范围比较、无等值键。拒绝 SINGLE、RIGHT_ANTI，半连接、反连接和 MARK 等
  依原生内核限制保留单条件，相关 MARK 不进入。哈希等值、纯不等和范围三组候选分别检查。
- 先优化右侧全局排序输入，再优化左侧探测输入。按所选子行数估右侧排序、逐批左侧排序、
  每批扫描右侧及输出工作。内存估右侧和活跃探测批次，按估算值处理，不假设可溢写。
  尚未校准键打包、变长分配、实际批长、多谓词剩余比较及并行峰值，成本变化不代表耗时收益。
- 2 行与 256 行输入在开关剪枝时分别选嵌套循环与分段归并。无剪枝核对两个候选均实际定价。
  原生对照提高 nested_loop_join_threshold，四种范围方向和双条件配 INNER、LEFT、FULL OUTER，
  含 NULL 和重复键，15 组各执行两次，核对选中算法和逐行有序结果。另测跨向量成本与错误构建方向。
- Linux reldebug 单任务、单 worker，最高 80°C。三项新增测试通过。相邻 221 项中 220 通过，
  旧候选清单只允许一个小于候选。改为核对算法、数量和子顺序，加入纯不等反例，定向复验 5/5。
  三份头的 Ninja 依赖分别为成本 20、固定构造 17、计划生成 43，均有编译命令且对象已更新。
  含 8 线程的 right_semi_range_join.test 未运行。未关闭比较连接全族或 A6。

## 双范围 IEJoin

以 a45daea3d49 为基线。两个 4096 行区间表按起点小于对侧终点、终点大于对侧起点连接，
原 CBO 选分段归并，仅首键参与归并。对照 PlanComparisonJoin、PhysicalIEJoin::BuildPipelines、
IEJoinUnion::InitializeTables 和 PhysicalJoin::GetSources 后，复用现有比较连接快照、列绑定、
原生 PhysicalIEJoin 和选定子统计。入口与搜索共享注册，固定构造不再按行数选择算法。

- 至少两个范围比较，键对类型一致。允许其他比较作尾谓词，等值键仍可参与哈希竞争。
  拒绝 SINGLE、RIGHT_SEMI、RIGHT_ANTI 以及带相关标记元数据的 MARK。递归图尚未接入，
  构造时也拒绝递归表作用域。按原生 GetSources 保留多来源属性，无顺序和批次索引保证。
- 右侧先优化，两边都阻塞。计入两侧排序、合并后两次排序、行号与置换列、位图及输出。
  使用估计内存并保留资源拒绝，不授予溢写额度。缺联合分布时，按独立对称范围键估算剩余比较工作，
  单键为输入对数的 1/2，双键为 1/4。该项不参与剪枝下界，不改变输出统计。
  相关键、重复值和稀疏区间可能偏离假设。实际键布局、并行峰值与排名收益留给 A6，未测耗时。
- 两种剪枝下，双方各 2 行时选嵌套循环，256 行时单范围选分段归并、双范围选 IEJoin。
  无剪枝核对各合法候选确实参与定价。7 种条件配 INNER、LEFT、FULL OUTER，各固定执行两次，
  42 次核对实际算子与有序结果。单独验证内存拒绝、下界、构建方向、等值混合与纯不等反例。
- 补充对照用单线程、原生 nested_loop_join_threshold=100000，两侧同表
  `SELECT i k,i+2 e,NULLIF(i%7,0) g FROM range(4096) t(i)`。INNER、LEFT、RIGHT、FULL OUTER、
  SEMI、ANTI 分别测试 `a.k<b.e AND a.e>b.k`，再分别附加 g 不等或相等。投影两侧 k
  （半连接与反连接只取左侧）并 ORDER BY ALL，开关 CBO 的 18 对 CSV 逐行相同，基础内连接 12286 行。
  单独读取文本 EXPLAIN，12 份 IE_JOIN、6 份带等值键的 HASH_JOIN。
- Linux reldebug 单任务构建，最高 81°C。成本与固定构造头各 20、17 个依赖对象均已更新。
  5 项定向通过，包含定向在内的相邻回归 228 项通过、0 跳过。MARK、递归和完整产品门未据此关闭。
- cd7a4090702 集成远端哈希连接剩余谓词改动后重新构建，32 项定向回归通过、0 跳过。
  18 对跨批次结果再次一致，文本计划仍为 12 个 IEJoin 和 6 个哈希连接。该证据限于此提交。

### 分块嵌套循环

- 核对原生 plan_any_join、plan_comparison_join 和 PhysicalBlockwiseNLJoin。两条入口与固定构造共用投影恢复。
  比较键的右列按完整左输入宽度偏移，ANY 谓词已在两侧列上绑定，不能二次偏移。
  Memo 保存条件、连接类型和投影映射。比较连接仅在已支持的键域内且哈希和普通 NL 均不合法时补此实现。
  MARK、SINGLE、RIGHT_SEMI、RIGHT_ANTI 不进入该内核。
- 复用 RelationStatisticsHelper 的外连接补 NULL 和半连接、反连接无键估算。先请求右侧，用已有列集合布局计物化，
  按两侧行数乘积和表达式节点数估算求值工作。未校准提前结束的节省。
- 发现顶层 OR 会绕过 DisjunctiveJoinRewriter。单线程两侧各 4096 行，键为 i 和 i+1，
  LEFT JOIN 两个等值条件取 OR，单次 EXPLAIN ANALYZE 原生四个哈希连接 4.6 ms，直接分块 45.2 ms。
  该样例仅定位风险。首版将所有顶层 OR 留给原生路径，后续已收窄。
- #6 下一步复用原生拆分资格和分支构造，核对重叠匹配、NULL、重复行、外连接未匹配行和共享输入代价。
  仅当拆分与原谓词能同场定价、固定重放且上述样例无退化时撤销准入限制。依赖共享定价的缺口归 #4 跟踪。
- Linux reldebug 单任务增量构建，最高 78°C，两个变更头的 17 和 43 个依赖对象均已更新。
  相邻回归 227 项通过、0 跳过。cbo_blockwise 对六条含 NULL、重复行的 SQL 分别核对两次固定构造、
  两次预编译执行与原生有序结果，另验可拆分的 OR 不进入 CBO。4096 行样例复查开关两侧均为四个哈希连接，
  计数均为 4096。未单独验证 ANY 手工裁剪映射，未关闭 S5 全域门。

### OR 拆分资格与剩余谓词

- 原生重写与 CBO 共享 DisjunctiveJoinRewriter 的分支检查。分支在源条件存活期间借用表达式，
  仅在生成独立连接条件时复制。含范围比较、可能抛错等不能直接拆分的 OR 可参与分块执行。
  关闭 disjunctive_join_rewriter 时同样允许分块。规则启用且原始绑定树可拆分时仍交由原生优化器。
- Linux reldebug 单任务增量构建最高 77°C。cbo_blockwise 新增范围和算术 OR，核对禁用开关。
  定向 5 项通过，1 项因无 TPCH 跳过。按 dbgen.cpp 的列型与原可空性显式建空表，保留数据及断言，
  该用例与规划、客户端相邻回归共 145 项通过、0 跳过。
- NativeRuleFragment 已能捕获生成的 CTE 及引用。CreateBranchJoin 从第二个分支起会加入排除重复匹配的
  非比较谓词，原固定哈希构造只准入列比较。
  不丢弃 UNKNOWN 排除分支，不绕过共享资源准入。当前证据未覆盖原生前置简化后才可拆分的表达式。

### 等值键与哈希剩余谓词

- 复用 ColumnBindingResolver 的双侧布局、PhysicalHashJoin 的剩余列映射和 Memo 的标量节点计数。
  必须有等值键（[后续已扩展到安全表达式](#哈希表达式键)），MARK 不接受剩余谓词，其他实现保留各自约束。原生统计提供输入和输出估计，
  初始和选定子计划均按各侧键节点数计工作量。缺少过滤前命中对数时，剩余谓词以探测行数和输出行数
  较大者估算求值次数，封顶为笛卡尔积。高重复且过滤强时仍可能低估，未宣称已校准。
- Linux reldebug 单任务构建最高 77°C。cbo_blockwise 增加 LEFT、FULL、ANTI 三条哈希路径，
  验证固定构造、重新定价和预编译执行。相邻回归 228 项通过，hash_join_residual_predicates.test
  因缺 TPCH 跳过，临时副本用 dbgen 同列型非空表代替空库生成后原断言通过，不计作原文件通过。
  单线程 4097 × 3073 行、重复键与 NULL，INNER、LEFT、RIGHT、FULL、SEMI、ANTI 各配普通与空值安全等值，
  12 对完整有序输出逐字节一致，开关两侧各 12 个哈希连接。
- 本节测试只验证哈希连接，拆分方案另验。

### OR 拆分候选与自动准入

- 在 RegisterNativeJoinRules 注册独立规则，复用冻结片段、DisjunctiveJoinRewriter、共享 CTE 搜索和固定构造。
  仅列键进入拆分竞争。两个不透明输入各保留一个生产者，原 ANY 仍可选。规则开关独立于 join_order。
  关闭所有连接探索时零预算应完成，仅关重排时仍有拆分规则，按普通预算验证无错误候选。
- 4096 行双键完全重叠的 LEFT 样例，直接入口选出两个生产者、七个引用、四个哈希连接，
  成本低于分块初始计划。禁用拆分只选分块，两种固定计划各执行两次均返回 4096。
  开发中放开客户端的对照版，4097 × 3073 行六种连接各测普通和空值安全首键，第二键为普通等值，
  12 对完整有序输出逐字节一致，两侧均为 40 个哈希连接。该对照版不用于证明最终客户端准入。
- 同一开发版单线程 reldebug，4096 行样例 EXPLAIN ANALYZE 各预热一次后交错五对，
  原生与 CBO 中位数分别 2.2 和 25.1 ms。相同哈希连接数未消除端到端差距，未分离规划与执行。
  因此 CanOptimize 允许直接验证列键，ShouldOptimize 对可拆分 OR 继续走原生优化器。
  最终版重复同一窗口，12 次均为原生计划，开关中位数 3.5 和 4.1 ms，未据此宣称收益。
  最终单任务构建最高 77°C，定向 20 项、含重叠用例的相邻回归 145 项均通过、零跳过。
- #6 自动准入仍开放。#9 复用产品窗口分离规划和执行，按同一计划比较共享输入开销。
  仅在消除可归因退化、验证资源和重放后恢复自动路由。表达式键仍需固定构造支持。
  不继续局部调参或重复采样。

### 位置连接

Binder 通过 LogicalPositionalJoin::Create 消除空占位输入。保留的二元节点按较长侧行数输出，短侧补 NULL。
复用 PhysicalPositionalScan::IsSupportedInput 的扫描、并行安全投影和嵌套扫描约束，以及
PhysicalPositionalJoin 的右侧 ColumnDataCollection。先核对两侧顺序、布局、补 NULL 统计和真实子计划能力，
再固定扫描与物化两条路径。以空侧、不等长、跨批次、嵌套和投影在补空前求值为边界，逐行比较并检查重放和资源。

- Memo 已支持无子节点副本和双输入布局。对照 StatisticsPropagator::PropagateStatistics(LogicalPositionalJoin)，
  复用 ProjectChildStats，估计取两侧较大值，两侧均有硬上界时才取较大的上界。副本保留范围并标记可能有 NULL，
  不改输入快照，不扩大列表元素总数。此步只验统计。
- Linux reldebug 单任务增量构建最高 79°C，公共头 13 个依赖对象均已更新。
  3 项定向及含定向的统计、Memo 回归 66 项通过，0 跳过。cbo_positional_stats 覆盖原始布局、
  选定子统计中右侧清空、未知上界、范围与列表总量。物理路径另验。

- 两种物理模板同场定价。POSITIONAL_SCAN 要求两侧是直接扫描或一层可并行投影，投影下必须是直接扫描。
  请求、派生属性、上下文相等与哈希共同区分这些形态。复用原生 Get 是否需要补投影的判断，
  固定构造用 PhysicalPositionalScan::IsSupportedInput 最终校验，禁止临时换算子。
  可能在扫描上重建过滤器且缺乏直接输入证明时保守使用普通路径。
- POSITIONAL_JOIN 先请求右侧，复用列集合布局计物化容量、写入和启动成本，左侧结束后源仍可输出右侧尾行。
  POSITIONAL_SCAN 按每侧活动批次估内存；两者按输出行数计线性工作。内存为估算，未校准嵌套投影的实测峰值。
- 首轮仅过滤用例计划断言失败，检查到过滤已下推到扫描。补入禁用下推对照，分别要求直接扫描和物化。
  公共头依赖对象均已更新，单任务增量构建最高 82°C。修订后定向 3 项、相邻回归 260 项通过，均无跳过。
  cbo_positional 对九个场景逐一检查准入、初始可行方案、物理实现和两次预编译执行的完整有序结果。
  另在临时副本单线程开启 CBO 跑 test/sql/join/positional 下三份原生测试，3/3 通过，覆盖序列求值顺序、
  真实全 NULL 行与补空行、嵌套投影及 LIMIT 不多读。单独打开开关不证明每条 SQL 都经过 CBO。
- #6 下一族核对 ASOF 的不等式方向、等值分区、重复键与 NULL 语义、原生排序和小输入替代方案。
  先验证 Memo 身份和输出统计，再接入固定构造与成本竞争。不在本轮追加位置连接调参。

### ASOF 连接

- ASOF 与普通比较连接共用条件、类型、投影和标记的快照复制与比较，保留 LOGICAL_ASOF_JOIN 身份，
  不参与普通内连接区域重排。绑定器保证一个有向范围条件，可另带等值或空值安全分区键。
- 将 RelationManager 内的 ASOF 行数分支归入 RelationStatisticsHelper，移除旧估计。每个左行至多命中一次，
  INNER、LEFT 上界取左侧，RIGHT、FULL 允许未命中右行，使用两侧上界的安全加法。
  右侧硬上界为零时 INNER、RIGHT 确为空。可能重复输出的右列重置累计统计，按输出量估列表放大，
  不能修改输入快照。RIGHT、FULL 取较大侧行数作估计，不将该值当上界。
- Linux reldebug 单任务增量构建最高 78°C。定向 3 项及含定向的相邻回归 89 项通过，零跳过。
  cbo_asof_stats 验证四种输出、空右侧、选定子统计、空值安全等值和范围条件，另跑原生 ASOF SQL。
- 排序候选限 INNER、LEFT、RIGHT、FULL 的同类型列比较，恰好一个范围键。强制 IEJoin 和
  不支持的形态仍走原生路径。排序候选与符合条件的反转循环同场竞争。
  原生和选定计划共用 BuildSortedAsOfJoin，恢复左投影。选定计划固定使用普通排序，
  不在重放时探测物理分区。按右后左的顺序计双侧排序和驻留输入，每行额外估一个行号，
  不计 IEJoin 的两次联合排序。未证明可溢写时保守限制内存。
- Linux reldebug 单任务构建最高 80°C。定向 3 项、含定向的相邻回归 249 项通过，零跳过。
  cbo_asof 检查成本下界、算子、四个范围方向、重复右键（相同载荷）、NULL、裁列、两次执行和设置回退。
- 原生与 CBO 共用 SupportsAsOfLoopJoin，在复制条件与绑定聚合之前检查反转方向和 NLJ 键类型。
  RIGHT、FULL 在默认阈值下走排序。强制 IEJoin 用阈值零独立验证。增量构建及定向最高 76°C，
  含定向的客户端与原生 ASOF 回归 63 项通过，零跳过。
- 在现有候选注册、子计划定价和选定参数传递流程中加入 INNER、LEFT 反转循环。
  无额外谓词时仅当选定左输入估计已知且严格小于 asof_loop_join_threshold 时参与竞争。
  原生 PlanAsOfLoopJoin 的函数绑定和执行构造拆为两段，两条入口共用。现有单算子聚合参数不能同时描述
  流式行号、反向 NLJ 和 first、arg_min_null 或 arg_max_null，因此增加查询内绑定对象。
  重放前校验范围方向、键类型和输出布局，按重绑定后的左右投影恢复引用，不再查目录或重选算法。
- H=1 按左侧加行号后物化、右侧探测、流式产出匹配对、按行号哈希聚合计费。复用列数据块模型及
  聚合函数状态大小。中间匹配量以半数输入对和输出估计的较大值近似，未按分区 NDV 校准。
  H>1 的数据分布和交换未验收。源分区加速待有双侧能力证据再评估。
- Linux reldebug 单任务构建最高 79°C。定向 5 项、含定向的回归 251 项和另 11 个原生 ASOF SQL
  通过，零跳过。4 行左表在阈值 4 选排序、64 选循环，核对行号、NLJ、哈希聚合、重复行、
  最近值为 NULL、两个方向、两次执行和内存拒绝。五个改动头文件的已登记依赖无过期对象。
- INNER、LEFT 的布尔剩余谓词必须在选最近行前执行，只注册支持该条件的反转循环，
  不受循环阈值约束。重放复用左右换位和谓词列重映射，绑定失败与原生共用报错，
  不允许改选排序。强制 IEJoin 设置仍由原生解释。单任务构建最高 78°C，
  定向 5 项、含定向的相邻回归 130 项通过，零跳过。阈值为零时检查循环算子及过滤改变最近行的结果。
- plan_joinref 在检查有向范围条件后将 SEMI、ANTI 绑定为普通比较连接，沿用现有候选。
  cbo_asof 核对绑定类型、准入及真实执行，重复右键不放大左行，NULL 探测行仅由 ANTI 保留。
  原生 AsOfProbeBuffer::ResolveSimpleJoin 只构造 SEMI、ANTI 结果，合成 ASOF MARK 在两个候选入口都拒绝。
  单任务构建最高 70°C，含统计定向 6 项通过，零跳过。
- 本轮从无 ASOF 候选推进到两种物理实现竞争。尚未覆盖强制 IEJoin、一般表达式键及源分区加速，
  交全域覆盖复核，未据此关闭 A5。下一族 Delim 同时阻塞相关子查询和 LATERAL 表函数，
  优先核对生产者作用域、重复键及 NULL、扫描身份和左右翻转，避免将相关扫描当作独立表。

### Delim 连接

- FlattenDependentJoins::DecorrelateIndependent 在 delim_join_as_cte 打开时先走 DelimJoinCTERewriter。
  本项针对关闭改写时的原始计划，不能通过重新开启改写来验收。
- Memo 共用比较连接快照和原生表达式遍历，保留 LOGICAL_DELIM_JOIN、去重键、翻转方向和标记。
  LOGICAL_DELIM_GET 独立持有表索引及类型，片段提取按新实例重绑定。禁止把 Delim 根当普通内连接区域。
- Linux reldebug 单任务构建最高 76°C。定向 2 项和含定向的相邻回归 170 项通过，零跳过。
  cbo_delim 以关闭改写的相关标量聚合验证键深拷贝、消费者输出及不同扫描身份。
- 将 RelationManager 内的临时去重聚合提取为 RelationStatisticsHelper::ExtractDelimKeyStats，
  沿用原生聚合的单分组集估算。先按 delim_flipped 选生产侧，推导键域，再独立重绑定到每个扫描。
  保留输入行数上界，拒绝缺失去重键和未初始化统计。多列键按声明顺序，不能把各列单独视作唯一键。
- 单任务构建最高 79°C。定向 3 项和含定向的 85 项相邻回归通过，零跳过，含原生相关连接和
  LATERAL SQL。11 个登记依赖无过期对象。覆盖含 NULL 的重复键输入、反序键、双扫描绑定、
  错误列数及空输入，未单独验证翻转后的完整物理图。
- 将 CTE 的生产者登记、版本校验与统计依赖扩展到 Delim。按原始声明定位扫描，
  在嵌套连接处仅遍历其生产侧，消费侧由内层声明负责。拒绝孤立、归属冲突、键数或类型不匹配的扫描。
  代表统计和选定统计均在生产侧坐标中先推导去重键，再重绑到独立的扫描表索引，
  复制范围和 NULL 元数据并清除累计量。选定输入沿用查询内具名统计对，不能跨生产组借用。
- 单任务构建最高 79°C，19 个已登记头文件依赖无过期对象。定向 4 项、含定向回归 135 项通过，
  零跳过。含真实相关聚合、嵌套翻转、缺失及错误生产者、孤立扫描、选定空输入和代表统计隔离。
- 原始 Delim 允许具备等值列键、去重列和可见扫描的哈希连接。准入和物理预检共用作用域检查，
  缺失扫描、孤立扫描、重复表索引和键布局不匹配均拒绝。先请求生产侧，将选定和基线统计对
  依扫描表索引传给消费侧。由原生列依赖映射生成子请求，避免 MARK 输出槽污染消费侧列类型。
- H=1 复用 HASH_JOIN、分组 MARK 的元组布局、哈希容量和块估算。左右均计去重与哈希构建，
  左 Delim 另计生产侧列存缓存、写入和重读，右 Delim 复用哈希构建。可变宽度仍为估算，
  未按 H>1 交换验收。重放固定哈希实现，与原生共享 BuildDelimJoin 及扫描绑定。
- 单任务构建最高 82°C。定向 10 项，含定向相邻回归 322 项通过，零跳过。改动头文件无过期对象。
  关闭 CTE 改写，验证标量相关聚合、EXISTS、IN、LEFT JOIN LATERAL、嵌套 EXISTS 的物理算子，
  重复执行与原生结果相同。右 Delim 通过翻转计划构造检查，未据此宣称已验证右侧完整执行。
- 后续固定计划重放覆盖左右 Delim。用估算翻转 LEFT LATERAL，UNION ALL 的两个扫描共用生产端，
  相关 range 保留重复键和 NULL 补行。每个计划执行两次，核对根对象未替换且排序结果与原生一致。
- range 首先因相关列追加后子类型未刷新而被拒绝，刷新后又暴露透传绑定丢失。PushDownGet
  在改写后更新输入类型。规则片段和固定提取对 GET 自有列按实例映射，对透传列按子布局映射。
  非法布局、finalize 和复制保护保留。单任务定向 5 项、相邻回归 140 项通过，零跳过。
- 尚未覆盖全部表函数、并行执行及相关子查询族。

### Deliminator 规则

- 在连接探索中注册 DELIMINATOR，保留原始 Delim 作为成本基线。生产侧匹配普通过滤区域，
  消费侧额外允许 DELIM_GET，不能穿过嵌套 Delim。只匹配未翻转且有扫描的完整绑定，
  合法性按节点计费并可恢复，上限 64 个节点。消费侧排除副作用、易变、可能抛错或带参数的表达式。
- 对原始 FILTER + CROSS_PRODUCT 复用原生条件提取与连接构造，遵守 FILTER_PUSHDOWN 开关。
  在冻结副本上运行原生 Deliminator，只有转为可实现的普通比较连接且输出绑定、类型保持时才提交。
  此时释放已消除的内部扫描边界，其他边界仍须各出现一次。部分消除和嵌套改写不在本次证据内。
- 关闭 CTE 改写后，普通等值、NULL 安全等值和 UNION ALL 双扫描都从一个左 Delim 转为一个普通
  哈希连接，选定估价低于原始估价，结果与原生一致。可能溢出的投影及禁用过滤下推保留原路径。
  禁用 Deliminator 的固定计划重放继续覆盖左右、嵌套及相关表函数。没有据此推断墙钟收益。
- 单任务构建最高采样 79°C。两个头文件各 17、10 个依赖对象均无过期。定向 6 项通过。
  首轮回归 268 项通过，关闭全部连接规则的零预算用例漏禁新规则。补齐禁用列表后保留原断言，
  同组含定向 269 项通过，零跳过。

### 递归 CTE

- Memo 保存 UNION 模式、内部列类型、累积表引用标志、键与聚合表达式。准备输入时合并类型解析
  与作用域校验，递归表只对迭代分支可见。种子和迭代输入均按内部类型核对。累积表读取输出类型，
  工作表在 USING KEY UNION 下读取输出类型，其余模式读取内部类型。保留排序规则检查。
- 逻辑提取恢复两侧位置布局，重新分配递归表及各扫描实例的标识，键和聚合表达式绑定到新递归表。
  原生执行提取后的 UNION、UNION ALL 及两种 USING KEY SUM 计划，列名、类型、结果与原查询一致，
  包含 BIGINT 到 HUGEINT 的状态提升。覆盖种子自引用、工作表列类型错误、未声明累积引用和缺失生产者，
  拒绝时 Memo 版本不变。修正测试对外层物化包装及 LogicalPlanStatement 输出名的假设。
- 单任务构建最高采样 77°C，Memo 头文件 22 个依赖对象无过期。定向 2 项及含定向的相邻回归
  163 项通过，零跳过。该阶段只验逻辑提取。
- 迭代统计只依赖种子组，避免经迭代分支形成统计环。工作表和累积表按各自类型重新估算宽度，
  共用原生 RecursiveReferenceStats，仅保留基数估计，丢弃值域、空值性、唯一性及最大行数。
  递归结果与原生连接排序共用种子行数加单轮行数乘 1000 的估算。该系数不作为执行上限。
- 定向 3 项及含定向相邻回归 167 项通过，零跳过，单任务构建最高采样 75°C。
  USING KEY 两种 UNION 模式下选定种子 7 行、代表种子 1 行互不污染，缺失选定输入时拒绝推导。
  相关递归验证见下。
- 普通 UNION ALL 与 UNION 独立计价。迭代子计划的 CPU、读写和溢写工作按原生轮数估计，
  种子完成后可开始输出。两张轮换表按最大单轮与下一轮容量计，引用累积表时另计历史副本，
  UNION 另要求去重哈希表内存。峰值不乘轮数，不承诺可溢写。剪枝下界只收一次各子计划成本，
  精确内存模式拒绝估算值。单任务构建最高采样 79°C，20 个头文件依赖对象无过期，
  定向 51 项、含定向回归 224 项通过，零跳过。USING KEY 状态另计。
- 普通递归按种子、迭代顺序搜索。选定种子提供统计输入，工作表不继承种子的排序和非空证明。
  提取时为递归表分配新标识，同时重绑父级输出与迭代扫描。固定构造和原生生成器共用工作表、
  累积表及去重初始化逻辑，固定路径只构造已选子计划。含递归的语句保守排除 IEJoin。
- UNION ALL 递增、UNION 去重终止、工作表与累积表自连接均检查选中算子及扫描类型。
  同一预备物理图连续执行两次，与两次原生查询结果一致。该阶段拒绝非法作用域和 USING KEY。
  单任务构建最高采样 79°C，三个头文件分别 17、43、19 个依赖对象无过期。定向 8 项、
  含定向相邻回归 258 项通过，零跳过。
- 复用上述工作表与累积表自连接，在第二轮读取可更新的步长列并触发转换异常。
  修正数据后原图重放，连续两轮失败与恢复均核对物理根身份，恢复结果与原生一致。
  原生 RecursiveCTEUnionState 的累积表重置已满足该用例，无需追加执行器清理逻辑。
  仅修改测试，单任务构建最高采样 73°C，定向 8 项通过，零跳过。
- USING KEY 两种模式共用原生 PhysicalPlanGenerator 的键、聚合载荷、状态扫描和流水线构造。
  选定计划按新递归表标识重绑键和聚合表达式。ReferenceTypes 统一 Memo、统计、入口及构造的类型选择。
  UNION 按聚合结果布局存变化行，UNION ALL 存原始输入。分块估算跟随工作表类型，
  后续轮次不套用首轮字符串长度。两者在收敛后才输出，recurring 直接读哈希状态，无额外历史表。
- 单机估算复用 GroupedJoinMemory、TupleDataLayout 和原生键归一化准备，计入代表值的聚合状态。
  CPU 按逐行入表、写工作表及 UNION 变化比较估算，沿用原生迭代行数估算键数，可能高估重复键。
  不承诺精确峰值、溢写或多机执行。验证内存门、启动成本、下界与重复计费边界。
- 新增 SUM 的 BIGINT 到 HUGEINT 提升、无载荷键、nocase 复合键、带键迭代异常后两次恢复。
  原始 nocase 表达式键曾缺少 COMPARISON_JOIN 候选，[已在原 SQL 上验证递归重放](#哈希表达式键)。
  使用整数列连接单独验证大小写不同的递归键更新及原图重放。相关递归 SQL 仅作原生回归。
  单任务最高采样 79°C，三个头文件依赖对象 3、16、20 个均无过期。最终定向 10 项、
  含定向相邻回归 309 项通过，零跳过。
- 复用 FlattenDependentJoins 追加的外层列和键。Memo 快照保留相关绑定，与物化 CTE 共用
  列身份比较。检查尾列类型、键覆盖及消费者相关列数，数量错误在 Memo 插入前拒绝且版本不变。
  只接已经去相关的输入，未解析的外部列引用仍拒绝。
- LATERAL 以重复、NULL 及共享业务键的不同外层行验证普通递增、带键 SUM 与 recurring 反连接。
  均要求 CBO 选出递归物理节点，连续两次执行同一计划并与原生核对。单任务最高采样 77°C，
  定向 10 项、含定向相邻回归 287 项通过，零跳过。本批结束，不再追加递归变体。

### 列数据扫描

- 原始 LOGICAL_CHUNK_GET 对应 LogicalColumnDataGet。核对 BindDescribeQuery、TryBindShowSetting、
  ColumnDataRef、IN 改写和 COPY 输入。复用原生 COLUMN_DATA_SCAN、SCAN 成本及 ExtractColumnDataGetStats。
  数据已在规划前存在，按投影宽度与行数计扫描，不按每个候选重复收取构造成本。
- ColumnDataRef 的独占复制会追加全部行。Memo 改用别名共享指针保留原独占 owner，已有共享输入沿用
  原 owner，提取只复制布局。发生身份按 Memo 独立登记，同表号的两个集合不因布局相同合并。
  共享后行数只用于估计，不用当前空表推导永久空集。借用输入缺少跨计划的寿命保证，继续走原生入口，
  COPY 动作与多机传输未验收。没有为本地地址定义持久身份。
- DESCRIBE SELECT 与 SHOW threads 均选到真实列扫描，公共结果与原生一致。核对长字符串、NULL、
  重排重复列、两批数据、规划后追加、释放最后一个外部持有者及同图重放。逻辑提取、物理构造均检查
  集合未复制。拒绝借用、类型错误及越界列，Memo 版本不变。单任务最高采样 76°C，初次定向 2 项、
  加入公共入口后的相邻回归 263 项通过，零跳过，覆盖原有 EXPLAIN 和所有权证明用例。

### 透视表

- 核对 bind_pivot.cpp。保留 Binder 按 pivot_filter_threshold 在过滤聚合和两阶段列表聚合间的选择。
  列表路径以原生 BoundPivotInfo 保存分组数、值标签、类型和空值聚合定义，按独立发生登记。
  逻辑与固定提取恢复输入位置和输出表标识。固定构造只消费已选子计划，复用 PhysicalPivot 的
  标签映射、空聚合终结和向量执行。Binder 原有相关子查询限制不变。
- 统计继承输入行数、上界和分组列域。展开列不继承输入列表的值域。单机按输出格数估算处理工作，
  计标签和每工作线程一批展开列向量，沿用子计划源属性。哈希分配、变长值和实际列表长度未精确计量，
  精确内存模式拒绝估算。未验证多机。
- 阈值 0 与 100 均检查实际 PIVOT 节点数，准备后切换阈值，同图执行两次逐列对照原生过滤聚合。
  覆盖重复键、缺失标签、NULL 分组、SUM 与 COUNT 交替、聚合 FILTER。错位标签、错误分组与
  解析后类型不符的标签列表均在 Memo 写入前拒绝。定向 2 项，补入负例及原生 SQL 后回归 315 项通过，
  零跳过。单任务最高采样 79°C，头文件依赖对象 17、15、20 个均无过期。

### 安全视图

- #6 复用 DuckDB 的安全视图分析，在改写前冻结隐藏行的估算。沿用原生受保护的谓词下推、列裁剪和统计传播。
  投影中的易变统计回调也触发统计准备，覆盖嵌套转换。仅允许公开统计时传递输出列的统计证明。
  快照保留过滤条件和输出映射，按选定子计划重绑，固定构造 PhysicalSecureView。未引入外部依赖。
- 两项直接测试覆盖选定计划、嵌套边界、隐藏行转换和统计。相邻 CBO 与默认 SQL 回归 296 项通过，零跳过。
  单任务构建及本轮验证最高采样 79°C。开启 CBO 的五个 SQL 文件中四个通过，
  secure_view_statistics.test 第 151 行普通视图要求 EMPTY_RESULT，实际为估算零行的扫描。
  单独排除第 151 和 199 行两处普通视图计划检查后其余断言通过，原文件未改，未计为全过。
  [后续统计剪枝](#扫描空集证明)已按原文件复验两处计划和隐藏边界，完整通过。

### 单文件导出

- #6 的语句入口只搜索 COPY TO 的关系输入，写入动作留在唯一的外层节点。检查选定孩子的列数、
  名称数量与含排序规则的类型。原生和 CBO 共用已接收物理孩子的 CreatePlan 重载，路径展开一次，
  临时文件、顺序要求与批写模式由原生写入器处理。选定成本仅代表关系孩子，未对写入方式定价。
- 直接验证单个 CSV sink、过滤排序、返回行数、读回列序和值及当时的分区负例。开启 CBO 的参数路径、
  表头、覆盖与旧选项 4 个 SQL 文件通过。相邻及默认回归 155 项通过，均零跳过。
  头文件依赖 17 个对象无过期，最高采样 79°C。未引入外部依赖。未验收其他格式及多机执行。
- 分区、轮转和每线程输出见[分区与多文件导出](#分区与多文件导出)。

### 插入与建表写入

- #6 统一 INSERT、CTAS 和 COPY TO 的语句准入与选定实现映射。复用 bind_insert 的列映射与默认值投影，
  按目标物理列序检查输入宽度和类型。沿用 native_plan_helpers，抽取 plan_insert 与 plan_create_table 的
  公共构造逻辑，保留表依赖、绑定 schema 查找和目录分派。CTAS 通过回调延迟构造物理孩子，
  在 IF NOT EXISTS 已命中时跳过写入。选定成本仍只覆盖关系输入，未引入外部依赖。
- 直接检查单输入 INSERT、反序列名、默认值、建表、已有表跳过和替换，验证约束失败无部分写入。
  ON CONFLICT 经 bind_insert 改写为 MERGE，仅作兼容验证。开启 CBO 的九个原有 SQL 文件通过，
  含嵌套 schema、回滚与 COPY FROM 旧选项。默认及相邻回归 161 项通过，均零跳过。
  两个头文件分别检查 17、3 个对象，无过期。串行验证最高采样 76°C。
- 当前只对 DuckDB 目录开放上述单输入路径。[RETURNING](#返回写入结果) 已补。旧式插入映射、其他目录、COPY FROM
  全部输入函数和无查询的 DDL 尚未验收。扩展的 CreatePlan 仍由扩展定义，未证明兼容时不得绕开。

### 更新删除与合并写入

- #6 在选择前保留输入绑定，复用 RestoreLayout 的位置约定与 RebindLocalOperator，将写入表达式、
  MERGE 条件和动作重绑至选定孩子。拒绝歧义映射，检查行标识位置和来源标记。DuckCatalog 的
  UPDATE、DELETE 使用已接收物理孩子的重载，保留表依赖。MERGE 共用原生构造和动作分派。
  写入动作只执行一次，不进入关系候选竞争。成本仍只覆盖关系孩子，未新增外部依赖。
- 直接测试在带主键和 CHECK 的表上验证 UPDATE、失败回滚和 DELETE，随后由单条 MERGE 执行
  匹配删除、匹配更新、未匹配插入和来源缺失更新。BIGINT 同型键直接核对物理节点。
  INTEGER 与 BIGINT 混合键曾因隐式转换未获准，[已在原例上验证选定 MERGE](#哈希表达式键)。
- 开启 CBO 的原有 SQL 14 个文件通过，默认及相邻回归 167 项通过。两轮均有 test_update_from.test
  第 106 行原有 mode skip instable 局部跳过，涉及多行同时更新同一目标行的未定义次序。
  头文件 17、3 个依赖对象无过期，串行最高采样 79°C。[返回投影与旧行列位](#返回写入结果)已补。
  自定义目录重载和复合行标识未验收，不能按公共入口结果关闭。

### 哈希表达式键

- #6 复用绑定器已应用的排序规则函数、ColumnBindingResolver 和 PhysicalHashJoin。普通非 MARK
  哈希等值和空值安全等值允许无易变、无异常、无屏障的表达式，按 JoinHashTable 检查绑定后的结果类型。
  未把相同的结果类型当成表达式等价证明，未改变 JoinOrderUtil 的等价绑定或统计推导。
- 复用可恢复标量遍历，记录每侧比较键节点数，初始与选定输入均按各侧行数定价。剩余谓词只按匹配对
  计费，保留 Delim 去重列的独立处理。未对每个函数的字节成本做校准，未新增依赖。
- 左右不对称的函数与转换、空值、剩余谓词、单侧 COLLATE nocase 的 FULL JOIN 原值输出、
  混合类型 MERGE 与递归 USING KEY 均已执行验证。窄化转换、随机函数和屏障维持拒绝。
  定向 9 项通过。相邻回归 297 项、开启 CBO 的写入 SQL 14 个文件通过，均有同一段
  test_update_from.test 的 mode skip instable 局部跳过。串行最高采样 77°C，头文件依赖 22、1 个对象均无过期。
- 尚未扩展范围键、非哈希实现、MARK、Delim 和 OR 拆分的表达式键。只有符合各自合法性、
  计价与执行验证条件才开放，不能从哈希等值结果推断其他算法。

### 返回写入结果

- #6 对 Binder::BindReturning 直接包裹 INSERT、UPDATE、DELETE、MERGE 的投影复用标量准入和
  BuildNativeProjection，保留原写入节点身份。写入动作只构造一次，按选定输入估算返回行数。
  用空列统计准备返回表达式回调，避免旧值统计污染新值。成本仍只覆盖关系孩子，未新增依赖。
- 直接对照原生结果并核对单个动作节点，覆盖默认值、NULL、stats、零行更新、原始行标识、
  MERGE 动作名与最终表内容。由绑定器展开的触发器中提取 UPDATE 片段核对 NEW、OLD 布局；
  越界旧行列位在构造前拒绝。完整触发器的 OLD 审计结果属于公共入口兼容验证，
  含写入的物化 CTE 仍未接入整图搜索，不能据此关闭触发器和共享输入的副作用验收。
- 最终相邻及默认回归 169 项、开启 CBO 的 11 个 SQL 文件均通过，零跳过，单任务最高采样 76°C。
  [扫描空集证明](#扫描空集证明)已复验安全视图文件中的两处普通视图断言。

### 扫描空集证明

- #6 在扫描规则中增加依赖统计的 GET 转换，受 STATISTICS_PROPAGATION 控制。只核对原生表扫描
  已下推的单列过滤，排除动态过滤和时间旅行。零估算仅筛选检查对象。必须有同一表达式、同一列
  的原始统计，且 ExpressionFilter::CheckRowStatistics 证明过滤恒假或只能是假与 NULL，才生成
  LogicalEmptyResult。参数与可选提示不作证明，缺少证据保留扫描。
- 通过 AddEmptyScanExpression 保留原扫描身份，用 Memo 槽位映射保留输出。没有专用工作量数据时，
  零输出表扫描仍计一次打开和检查数据的 CPU 工作，初次计价与选定后重算一致。未改行数或全局平局策略，
  没有引入外部依赖。该下限不代表实测的启动耗时。
- 关闭搜索剪枝核对同一上下文中两项可执行候选的成本，开启剪枝核对最终物理节点。覆盖可空列、
  边界值、关闭统计传播、插入新行后重规划。定向 4 项通过，CBO 安全视图原始 SQL 五文件完整通过，
  含 secure_view_statistics.test 第 151、199 行。相邻和默认回归 383 项通过，均零跳过，
  最高采样 75°C。多列联合矛盾和非原生表函数尚未验证。

### 分区与多文件导出

- #6 将原先拒绝的 PARTITION_BY、PER_THREAD_OUTPUT 和 FILE_SIZE_BYTES 接入同一个 COPY TO 包装。
  先核对分区槽位范围与输入布局，原生 CreatePlan 根据选定孩子处理顺序和批写限制。
  排序键、路径表达式和 copy_to_propagate_statistics 回调见下文有序导出、分区路径及写入统计。
- 直接安装选定计划，按非首列分区并从目录回读键，三种写法均核对返回行数和所有行值。
  定向 2 项、开启 CBO 的 6 个 SQL 文件、默认与相邻回归 163 项通过，均零跳过。最高采样 72°C。
  未断言实际并发写入数或轮转文件数。未增加外部依赖。
- 未从估算值推断整数键上下界。缺少 partition_stats 时沿用原生通用分区路径，可能失去有界整数键加速。
  仅在有实际热点或误选证据时追加性能验证。写入回调仍需核对绑定数据所有权与调用次数。

### 动作与共享规则边界

- 以 be8ba5cc27f 核对 PhysicalPlanGenerator 和 Binder。无查询的建表、视图定义、宏、序列、
  schema 和触发器创建没有待搜索的执行孩子。CREATE INDEX 必须先检查冲突、注册依赖并向 GET 安装
  index_template，索引类型还可替换计划。LOGICAL_EXTENSION_OPERATOR 由扩展 CreatePlan 负责。
  保留原生入口，不能直接套用 CTAS。未验证外部扩展执行。
- bind_create.cpp 的查询枚举有单列 VARCHAR 输入，值顺序影响枚举顺序。bind_export.cpp 的 EXPORT
  可组合多个 COPY 动作。前者需核对列转换、顺序与目录写入，后者需证明每个动作恰好一次。
  两项保留在 #6，不将普通 UNION 规则直接用于动作树。
- CostBasedOptimizer 当前调用十个规则注册函数。第 43 项 COMMON_SUBEXPRESSIONS 在投影和聚合上
  用 BINDING_LAYOUTS，排除分区和 TopKey 来源。第 46 项 COMMON_SUBPLAN 用 BINDING_REGION，
  仅生成聚合分支输出与聚合输出两种共享布局。禁用选项分别绑定，不能从这些用例推断任意子树已覆盖。
- 原生 RunBuiltInOptimizers 对 CTEContainsDML 跳过 COMMON_SUBPLAN。CBO 的语句写入包装不适用于
  关系内部的写入，本轮验证 ShouldOptimize 拒绝该计划。cbo_action_cte 在原表仅有 1 时插入 100，
  两个相同过滤分支分别看到一行，最终共两行。今后开放前需证明跨写入的统计失效与共享隔离。
  不在每次规划额外遍历整棵树。
- 定向 1 项，开启 CBO 的 dml_cte_statistics、test_art_create_if_exists、pivot_enum 三文件，
  默认与相邻 12 项均通过，零跳过，最高采样 66°C。原生兼容性通过不算作 CBO 候选迁移完成。

### 任意谓词连接的聚合共享

- 第 46 项。MemoPattern 的形状筛选与实际根检查同步接受 LOGICAL_ANY_JOIN。与比较连接共用
  普通连接类型白名单，MARK 仍限已核对的比较连接。复用原有分支匹配、列重映射、可重复性和
  谓词安全检查。仅共享聚合输入，保留连接谓词及两侧输出，不更改自动 OR 改写准入。
- cbo_shared_any_root 直接核对原始 Memo、标量性质及候选生成。LEFT 和 FULL 两种连接，
  10003 行、含空键、左右聚合列序不同，coalesce(l.k,r.k) IS NULL 在 300000 预算内由
  两个 TABLE_SCAN 变为一个 TABLE_SCAN 与两个 CTE_SCAN。零预算、禁用 common_subplan、
  可抛错的整数加法各保留两次扫描。每组一次普通执行和两次预编译重放，与默认结果逐值相同。
- 定向 1 项、含该用例的相邻回归 26 项通过，零跳过，最高采样 71°C。未引入依赖。
  扫描数证明工作减少，未据此推断耗时。未实测其余连接方向，未放宽按位或函数的可抛错声明。

### 条件分支与直接输出共享

- 第 43 项。修复前，同一投影的 CASE 分支先于直接输出时没有候选，交换列序才生成共享槽。
  CBO 分析在仍有后续标量输出时暂存条件位置。匹配到无条件的直接输出才把它放到候选位置首位，
  旧条件位置仍标作条件使用。只有条件位置时不产生候选。先匹配到嵌套的无条件位置时仍从该处重新计数。
  最终仍检查输入绑定、屏障、异常与易变性。聚合槽、原生替换入口和成本阈值未变。
- cbo_cse_guard_order 用两行输入逐值比较独立与共享计划，两种列序的探针处理量均从 3 行降至 2 行。
  只有条件分支时保持 1 行。cbo_cse_single_step 增加多个条件位置在前的用例，1、2、3、7 单位
  分段与大预算的生成工作、候选计划及执行结果一致。预算内多保留部分位置，未推断端到端时间收益。
- 定向 7 项及后续包含这些用例的相邻和默认回归 39 项通过。开启 CBO 的四个 SQL 文件中
  3 个通过，cse_volatile_aggregate_filter.test 第 9 行仍有两次 sha256(s)，保留原计划断言。
  全部零跳过，最高采样 76°C，无新增依赖。下一步单独核对易变父表达式下的确定性子树。

### 易变投影内的确定性子树

- 第 43 项。聚合准备先把每个易变 FILTER 按原顺序放进投影。原规则拒绝整个易变投影，
  cse_volatile_aggregate_filter.test 第 9 行暴露两次 sha256(s)。改由 CSE 分析标量子树，
  仅移动原有规则证明可共享的部分。易变聚合本身仍不进入该改写。
- 新候选只在生成器内部封存。生成时检查下层无需独立求值，上层仍需独立求值。Memo 入组前核对
  所属 Memo、逻辑表达式身份、来源与目标组、原输入和输出绑定。仅上层继承原求值身份，
  仍通过原有合并检查，未开放任意投影之间的身份复用。
- 第 9 行转绿后，第 14 行仍报告多次 sha256。原因是 RewriteRoot 把旧文本写成了新别名。
  现在保留显式别名，未命名的上层表达式直接显示重写后的列引用。原始测试文件未改动。
- cbo_cse_volatile_projection 对同一输入的两个易变调用逐值对照，确定性子树处理 4 行降至 2 行，
  易变处理保持 4 行且顺序一致。开启 CBO 的四个 SQL 文件全部通过，含前一节失败原文件的
  易变 FILTER、确定性 FILTER 下推和查询结果。该结果不代表所有易变表达式都可共享。
- 定向 1 项及含该项的默认与相邻回归 51 项均通过，零跳过。两份头文件各 18、22 个依赖对象复核
  无过期，编译时匿名类型链接警告已修正，最高采样 78°C。未新增外部依赖。

### 连接空集上拉

- 第 24 项 EMPTY_RESULT_PULLUP。10 行 small_d 与 100000 行 large_d 按 i 连接，small_d.k = i+2。
  非连接列 k>500000 经统计证明为空。改动前 CBO 仍有 NESTED_LOOP_JOIN、EMPTY_RESULT 和
  large_d 的 SEQ_SCAN，改动后只剩 EMPTY_RESULT。k>10 仍返回一行。记录的是选定图，
  扫描节点消失不能换算为实读行数或耗时收益。
- 原生 EmptyResultPullup 和 CBO 共用连接方向判断，覆盖左右保留方向和半连接。原生 ANTI
  右侧为空时经 PromoteJoinSide 保留左侧投影。CBO 以左右两个方向匹配比较、任意谓词和交叉连接，
  一侧必须为逻辑 EMPTY_RESULT，另一侧限无过滤、无采样、无时间旅行的普通 DuckDB 表扫描。
  检查可重复性与标量安全，不能用零行估算代替证明。
- 候选封存来源和两个孩子的逻辑身份，登记时核对归并后的组和输出绑定。物理空集没有输入，
  Memo 仍从来源连接追溯扫描发生身份。没有放宽其他替代方案的合并条件。
- cbo_empty_join 覆盖两种内连接方向、交叉连接、保留侧、禁用和插入新行后重规划。
  Memo 直接核对 INNER、SEMI、ANTI、LEFT、RIGHT、FULL 两侧空集在单单位与连续探索下的候选数量。
  固定语法左右侧时关闭 build_side_probe_side，防止 Binder 先把 RIGHT 换成 LEFT。
  默认与相邻回归 35 项通过，含原 Q16 预算和重放，零跳过。三个头文件各 18、22、2 个依赖对象
  无过期，最高采样 78°C。无新增依赖。
- CBO 原始 SQL 中 empty_joins 和 anti_join_empty_rhs_projection_map 通过。cte_inlining_empty_result
  第 57 行计划断言失败，之前的查询结果断言通过，后续断言待复核。单独开关 empty_result_pullup 均为
  STREAMING_LIMIT 输入 EMPTY_RESULT，两个 CTE_SCAN 仍连接。交给第 2、23 项验证空定义内联。
  另一个对照 k=3 AND k=2 仍保留连接两侧扫描，属于关系过滤改写丢弃输入时的求值证明缺口，
  不从过滤命中率推断为空。其余子树、双空输入与 ANTI 右侧提升的 CBO 候选继续开放。

### 空定义内联

- 第 2、23 项。核对 CTEInlining、NativeRuleFragment、Memo 的扫描求值身份及公共子计划规则。
  原生多引用内联复制定义，直接复制会重复扫描身份。新增递归匹配沿投影、过滤、排序、TopN 和
  常量 LIMIT 取实际 EMPTY_RESULT 证据。复用 CTE_INLINING 开关、绑定游标、预算续跑与候选定价。
  首个消费者用 CreateIdentity 接原定义组，其余按原绑定和类型生成空结果，只重建变化的祖先。
  H=1 保留原物化竞争，H>1 未验证交换或远端物化。
- cbo_empty_cte 核对固定执行，显式物化、禁用、非空及空输入 COUNT 均保留两次消费。
  不穿透聚合、嵌套 CTE、Delim 或易变定义，不从估算行数推断空集。普通非空内联仍开放。
  cte_inlining_empty_result 第 57、63 行从有 CTE 和两次 CTE_SCAN 变为两个 EMPTY_RESULT 且无 CTE。
  CBO 配置 5 个 SQL 文件和默认及相邻 26 项通过，含原 Q16 预算，零跳过。
  单任务构建最高采样 77°C，18 个头文件依赖对象无过期，无新增依赖。

### 查询生成枚举

- #6 核对 bind_create、StatementSink、plan_create、PhysicalCreateType。单孩子 DuckDB 查询枚举
  复用 Binder 的单列检查与 VARCHAR 投影，关系输入走现有选择与固定构造，外层只执行一次目录写入。
  两个入口共用 BuildNativeCreateType。原生串行 sink 按首次出现顺序去重并忽略 NULL，
  无查询的字面量和类型别名仍走原生入口。未改变执行器、排序成本和远端能力。
- cbo_enum_input 核对固定 CREATE_TYPE 和一次扫描，数值降序 12、7、3 转字符串后保持次序。
  验证重复、NULL、空输入、多列拒绝、失败后同名重试和字面量。
  create_enum_collection_alias、least_greatest_enum、pivot_enum 在 CBO 配置下通过，
  默认及相邻 18 项通过，含原 Q16 预算，零跳过。单任务构建最高采样 79°C，
  两个头文件各 17、3 个依赖对象无过期，无新增依赖。

### 数据库导出

- #6 核对 bind_export、StatementSink、BuildNativeSetOperation 和 PhysicalExport。
  Binder 生成单个 COPY 或保持顺序的 UNION ALL。准入和固定构造共同核对数量、顺序和文件目标，
  逐个选择 COPY 的关系孩子，动作列表不参加集合改写。复用原生 COPY、集合构造和导出元数据写入。
  无表导出没有搜索孩子，仍走原生入口。复用 COPY 对路径表达式、排序及统计回调的准入检查。
- 每个关系孩子使用独立 Memo，按绑定顺序消耗整条语句剩余的可选预算，累计成本、工作量和诊断，
  阶段记录按输入顺序追加。固定包装不参与定价。H=1 验证，未覆盖远端导出或多节点提交。
- cbo_export_input 核对一表、两表分别一次、两次 COPY 和扫描，回导到独立数据库核对各表内容。
  两表的可选预算合计上限为 1。CBO 配置下空字符串、类型化 NULL、索引、带引号枚举四个
  SQL 文件通过；默认及相邻 20 项通过，含原 Q16 预算，零跳过。单任务构建最高采样 77°C，
  两个头文件各 17、3 个依赖对象无过期，无新增依赖。

### 单引用内联

- 第 2、23 项。复用空定义的候选生成和原生 ClassifyLogicalOperatorLocalRepeatability。
  普通内联只允许一次引用，不复制生产者，遇第二次引用即退出。生产者按可选工作预算检查，
  排除嵌套引用、不可重复输入和副作用。已有空定义证明仍可处理常量 LIMIT 和多个消费者。
  未扩大到非空多次引用的复制，也未改变显式物化和禁用开关。
- 同一张两行表，客户端普通扫描、过滤、SUM 三例各从 CTE 和一次 CTE_SCAN 变为直接读取，
  过滤 i=2 从消费侧移到 SEQ_SCAN。cbo_single_cte 验证列别名、聚合、显式物化、两次引用、
  random 和禁用，cbo_empty_cte 补单次引用。默认及相邻 23 项、CBO 配置 9 个 SQL 文件均通过，
  含共享安全、阶段成本和原 Q16 预算，零跳过。单任务构建最高采样 74°C。无新增依赖。

### 物化 CTE 过滤

- 第 11、14、20 项的 FilterPushdown::RewriteAndRestrictCTEs 负责普通消费者限制，
  同时要求 FILTER_PUSHDOWN 和 CTE_FILTER_PUSHER。第 15、21 项的 CTEJoinFilterPusher
  仅处理 filter_dependency 指定的关联域，需复制额外来源并定价，仍开放。
- 提取并共用 CTEFilterInfo::CopyConsumerFilter。所有直接消费者都提供安全条件才用 OR
  限制生产者，保留消费端原条件和完整物化方案。复用原有内联遍历、可重复性检查与预算，
  从原始 CTE 或聚合直接生成的 CTE 生成，重新分配定义标识并同步引用，避免两个不同生产者组共用统计所有者。
  单机验证，未评估跨节点传输。无新增依赖。
- cbo_restricted_cte 在一万行输入上验证生产端出现限制、单条件和双分支结果为 1、2 行；
  存在无限制消费者、屏障或禁用任一开关时不加限制，nextval 调用一万次。
  默认及相邻 27 项通过，含 Q16 原预算，单任务构建最高采样 77°C，头文件 3 个依赖对象无过期。
- CBO 配置 cte_filter_pusher_settings 通过。cte_filter_pushdown_chain 第 12 行缺跨定义传播，
  cte_filter_pushdown_predicates 第 23 行缺可能抛错 CAST 的双位置计划，后续断言未验证。
  两项均为计划失败。待具备跨层生产者请求与统计身份、条件消费求值证明后再打开相应边界，
  不放宽易变和错误保护。当前不继续叠加单例匹配。

### 连接转半连接

- 第 4 项。复用 LogicalAggregate::IgnoresDuplicates、JoinToSemiJoin::AddReadTables 与
  JoinSimplification 的 BEFORE_FILTER_PUSHDOWN 阶段。绑定聚合下两个实际 GET 和比较连接、
  ANY 或过滤交叉连接，使用完整片段检查求值风险。仅生成支持的 SEMI，保留原 INNER 定价。
  不要求筛选侧唯一，要求上层不依赖重复行且至多读取一侧。更大区域和单行来源仍开放。
- 新注册规则后原 Q16 预算失败。提前排除上层同时读两侧后有剪枝仍超限。
  MemoSearch 原来只按类型与孩子数量缓存，每次复核重新跑根条件。现在只对完整访问且有拒绝的
  逻辑表达式按不可复用的逻辑身份保存缩小后的规则列表，阶段清理同步清空。中断后只完成后缀
  不发布缓存。继续按序检查应用依赖、预算、属性和统计，不缓存规则结果。
- 客户端 100 行与 50 行两表的 MIN 和 MAX 从 INNER 变为 SEMI，均为分段归并，禁用后恢复 INNER。
  cbo_semi_rewrite 直接检查 Memo 与固定执行，COUNT 保持 3725 行匹配，两侧取列和等值键不转换。
  补齐全禁用测试的新开关，零预算不变。默认及相邻 73 项、CBO 配置 4 个 SQL 文件通过，
  含 Q16 原 300000 双模式、重放、成本图、调度恢复、归并与回滚。零跳过，最高采样 77°C，
  无新增依赖。未核验更大区域的收益。

### 聚合扫描合并

- 第 3、5 项。核对原生 SelfJoinAggregate、ScalarAggregateMerger、NativeRuleFragment 和
  SharedAggregateCertificate。后者要求保留 CTE 消费者，不能证明聚合合并。两个原生改写共用
  冻结片段和封闭的双扫描证明，限同一 DuckDB 表、可重复的两个叶子、保留扫描调用与布局不变。
  复核源表达式和两次扫描的逻辑身份，第二个求值身份跟随保留叶子进入哈希、相等、后续扫描改写
  和 Memo 等价检查。排除再次合并及套用单扫描共享证明。原始双扫描继续参与竞争。
- cbo_aggregate_scan_pair 检查 Memo 与固定执行。自连接的显式连接和过滤交叉连接由两次扫描变为
  一次，覆盖 NULL 键、不同值、同内容不同表及禁用。标量兄弟的相同谓词合并为一次扫描，
  不同谓词时存在合并候选，成本选择两次扫描。未强制胜者，未验证远端执行。
- Q16 两项均启用时诊断工作 303881，两项禁用 296024，均为 185 组、738 表达式、206 上下文。
  通过 Memo 已有统计源清单检查同表重复读取，按来源记必需工作。没有重复表就排除两项，
  不调高原 300000 预算。复核标量合并阈值配置。默认及相邻 17 项通过，含 Q16 双模式、
  成本图与回滚。单任务构建最高采样 78°C，三个头文件各 22、10、18 个依赖对象无过期。
- CBO 配置 scalar_aggregate_merge.test 通过。scalar_aggregate_merge_plan 第 54 行六个子查询
  与 self_join_aggregate 第 112 行多消费者 CTE 的计划断言失败，后续未验。前者需跨分支
  读列并集与过滤成本，后者需汇总所有消费者的列需求和重复敏感性，交共享请求核对。
  本批不扩至文件函数或任意分支组合，无新增依赖。

### 跨算子常量传播

- 第 8 项在原生表达式重写后、过滤搜索前复用 ConstantPropagation。既有输入检查识别非根投影或
  VALUES，缺少两类来源时跳过。传播只替换精确绑定，不改变行数或算子，过滤移动交原规则。
  外连接、动态 LIMIT、可能抛错或有副作用的谓词沿用原生保护。无新增依赖。
- Linux RelWithDebInfo 固定物理投影检查单行与多行、NULL、外连接和序列次数，独立关闭后保留计算。
  定向及默认相邻 21/21，含 Q16 原预算。相同六个 SQL 文件启用 CBO 后 5/6 通过，
  constant_mark_join.test 第 202 行 NOT IN (SELECT NULL) 仍保留 MARK，预期空结果。
  此前结果断言通过，其后未验。原生传播止于 MARK，转第 10 项核对单行证明与过滤联动。

### 单行常量 MARK

- 第 10 项复用 MarkJoinSimplifier::OptimizeConstantInput 的单行证明、比较类型和绑定替换。
  标量化后先折叠、传播再运行 ConstantOrNullSimplification。原例先从 MARK 变为扫描后过滤 NULL，
  现在无需扫描。共用简化只对唯一 NULL 谓词补充空集证明，排除写入及易变输入，投影中的 NULL 保留。
- Linux RelWithDebInfo 零可选预算检查固定构造、多行反例和独立禁用。默认及相邻 25/25，含 Q16。
  CBO 原文件 constant_mark_join.test 全过，覆盖易变、排序规则和元组。另八个相邻 SQL 文件四过，
  mark_join_simplifier:19、mark_join_binding_locality:46 的 SEMI 计划转第 12 项，
  test_constant_or_null_pushdown:40 的非空下推、constant_or_null_conjunction:35 的统计化简待对应规则核对。
  四处失败均为 EXPLAIN，之后断言未验。无新增依赖。

### 过滤 MARK

- 第 12 项复用过滤区域的可重写性与输入属性依赖、原生 MarkJoinSimplifier 的三值逻辑判定和
  标记投影恢复。Memo 保留原 MARK 与可行 SEMI、ANTI，输入组不提供未经证明的非空事实。
  禁用开关、重复键、可空 NOT、空值安全比较及固定执行通过。无新增依赖。
- Linux RelWithDebInfo 定向及相邻 21/21，含原预算和成本图。启用 CBO 后 constant_mark_join、
  mark_join_order_throwing 通过，mark_join_simplifier 第 19 行普通 IN 已选 SEMI，第 24 行
  EXISTS 仍保留 MARK。mark_join_binding_locality 结果通过，第 46 行仅内层转 SEMI。之后断言未验。
- 展开双侧一元输入没有改变两处计划且使 Q16 两种剪枝配置耗尽 300000，已撤回，原门恢复。
  后续根据组级非空证明、候选拒绝原因和投影成本证据复核，含第 2 次通用 MARK 处理及析取。
  不继续扩大匹配组合。

### 固定键域

- 第 13 项在全图复用 DuplicateEliminatedDomainOptimizer::CanOptimizeDomains，保留隐式 bitstring
  边界、递归与写入隔离。限定投影 VALUES 与投影分组、扫描及其一元链，INNER 两侧和 LEFT 右侧聚合。
  原生规则证明固定键并按局部工作量筛选。Memo 保留无额外限制的方案，统一比较分组、SEMI 与原扫描成本。
  片段仅为新可折叠 VALUES 接纳无孩子的 Dummy Scan，不放开外部扫描或原有边界丢失。
- 原 fixed_key_domain_plan 第 20 行已从无 SEMI 变为选择 SEMI，聚合输入估计从 10000 到 30 行，
  未作耗时结论。固定计划验证重复需求、NULL、无匹配、可抛错 BIGINT 转换保护和独立禁用。
  CBO 在第 41 行 DISTINCT 上易变载荷计划失败，其后未验。移除、替换计划分别在第 12、24 行失败，
  相关结果文件和可抛错聚合文件 3/3 通过。运行时及共享域仍需处理生产者、引用和裁剪的成本。
- Linux RelWithDebInfo 默认与相邻初验 38 过、1 个旧计划断言失败。d2b8cc46c0c 引入的整数 AVG
  收尾已独立处理空组，关闭 IEEE 后仍不抛错。保留该查询并补显式除法的拒绝断言，原文件与
  avg_rewrite_profitability 复验 2/2。公共头三个依赖对象及编译命令已核对，无新增依赖。

### 移除冗余固定键域

- 第 13 项复用原生键集覆盖、输入扩大安全性、成本及 NULL 过滤恢复。旧 SEMI 右侧只接受
  常量和直接引用构成的投影、无聚合载荷的分组及 VALUES 链。移除时只解除这个链末端的
  Dummy Scan，保留需求和事实表边界。部分覆盖、禁用及混用两种等值的固定计划与结果已核对。
- CBO 移除计划第 12 行已消除 SEMI，第 21 行 IN 仍保留限制，其后未验。移除、替换、可抛错聚合
  三个结果文件通过。运行时与共享域两个结果文件通过，计划文件分别在第 17、36 行未生成预期 SEMI。
- Linux RelWithDebInfo 规则回归暴露三项独立列生命周期测试失败。过滤连接改随连接规则注册，
  恢复独立过滤集。相邻 138 项中 137 过，禁用全部连接的测试漏列 MARK 与域开关，补齐后保持
  零预算断言，连接、键域及 Q16 复验 22/22。公共头依赖 18、13 个对象均已更新，无新增依赖。

### 运行时键域

- 第 13 项沿用固定键域的匹配、资格和原生成本初筛。扫描或其投影、过滤链可作为需求输入，
  新建物化 CTE 时用同一个原生片段登记生产者和两个读取，Memo 比较未改写与物化方案。
  H=1 复用现有物化、读取、去重和 SEMI 成本。H>1 还需计分区、复制与交换，未作分布式验证。
- Linux RelWithDebInfo 固定执行两遍，两个表各扫描一次、CTE 读两次，保留重复键、载荷及 NULL。
  直接分组键已有运行时过滤或关闭域规则时不额外物化。默认及相邻 31/31，含独立过滤集、原预算和成本图。
  CBO 两个结果文件通过，runtime_key_domain_plan 第 17 行已选 SEMI 和 domain_source，
  第 24 行过滤后的 INNER 计划仍失败。shared_key_domain_plan 第 36 行已有外层物化源未增加读取。
  两文件失败后未验。已有定义的作用域、过滤覆盖、消费者增量成本等交 #3、#5 统一验证，无新增依赖。
- 阶段复核：固定、冗余和运行时键域各恢复一个原始计划断言，保留原始结果与预算门。
  继续按单个查询扩展匹配组合的收益有限，剩余项按共享请求、列布局和候选成本证据恢复。
  第 14、15、20、21 项共有的过滤与 CTE 问题沿用物化 CTE 过滤记录。未取得全域耗时结论。

### 正则范围

- 第 16 项原生路径实测四行输入调用 nextval 八次并漏掉第一行。RegexRangeFilter 现按原生绑定回调、
  全匹配函数及已成功推导的范围识别，含可观察求值或屏障的谓词集合不增加范围。CBO 复用同一实现，
  在输入准备阶段补充必要的 BLOB 边界，保留精确匹配，是否跨算子下推交原过滤规则。
- Linux RelWithDebInfo 两条路径都返回第一行且只调用四次，核对易变兄弟谓词、范围内不匹配值、
  NULL 与独立关闭。默认及相邻 31/31。启用 CBO 后四文件三过，regex_range_filter.test 仅最后的
  EXPLAIN ANALYZE 裁剪断言失败。结果 50 行正确，FULL JOIN 上仍保留范围过滤，扫描 3/3 行组，
  原生 2/3。第 30 项对照外连接简化和跨连接下推。公共头两个依赖对象已更新，无新增依赖。

### 候选间接环

第 17 项跨表 IN 与 OR 原例触发 Memo 合并间接环。仅在规则发布处识别已回滚的间接环，
丢弃该候选并继续独立候选。显式合并仍报错，其他异常继续上抛。无新增依赖。

单节点与整计划测试核对回滚前后版本、组和表达式数量及后续发布，原查询关闭 IN 重写后两次执行均返回 1、11。
定向 10 项含原预算 Q16，默认与相邻回归 97 项通过。CBO 原文件中 IN 简化通过，
in_clause_rewriter_join.test 第 21 行和 test_try_in_clause.test 第 76 行仍缺 MARK 计划，保留第 17 项。

### 常量 IN 列表

第 17 项复用 InClauseRewriter 的可折叠检查、TRY 和条件分支保护与 MARK 构造。
原生仍用列集合，CBO 用现有可折叠 VALUES、片段捕获和 COLUMN_DATA_SCAN 实现。
直接新建 CHUNK_GET 会被识别为额外扫描，已撤销该方案，未放宽 Memo 求值次数或边界校验。无新增依赖。

投影和未下推过滤的直接扫描上的单谓词可参与竞争。全域放置与仅限制谓词数量均使
Q16 两种剪枝耗尽 300000，原因是下推后仍能生成单谓词。限制输入后定向 9 项通过，
含原预算、IN 和 NOT IN 候选、CASE 排除、单独禁用及带 NULL 的固定胜者重放。
默认原文件和相邻回归 55 项通过。CBO 简化通过，上节两处 EXPLAIN 仍未选出 MARK。
候选可用不等于选胜或已获性能收益。跨表放置须有受限搜索证据再开，表达式探针的安全性和成本交 #3/#5，
短列表、复杂过滤与上述两个原文件保留开放，不以强制选胜或提高预算过门。

### 分组集候选

第 19 项复用 GroupingSetsOptimizer、聚合求值保护、冻结片段与生成 CTE 的作用域校验。
原分组集保留竞争，兼容时组合状态，其他情况可从共享输入分支计算。强制聚合降低路径不变。
可选规则暂限 2 至 8 个分组集，限制单次生成的分支和嵌套深度，排除无聚合、保序与独立求值要求。无新依赖。

含 Q16 定向 9 项、默认原文件及相邻回归 27 项通过。已在 Memo 验证 ROLLUP 与 DISTINCT 生产者、
独立禁用及固定胜者两次执行的 GROUPING 和 SUM 输出。CBO 重复空分组及其 DISTINCT 原文件通过。
grouping_sets_optimizer.test 第 19 行 CTE 与 grouping_sets_sum_having.test 第 20 行
sum_no_overflow EXPORT_STATE 计划断言改前改后均未通过。#5 须结合实际工作量核对选胜及状态成本，
不把固定胜者结果当作每个备选的执行证据。更宽分支及两处原文件保留开放。

### 聚合后过滤

第 20 项复用物化 CTE 过滤规则和表达式来源。允许聚合直接生成的完整 CTE 参与，
继续拒绝中间节点和已限制的 CTE。所有消费者都有限制才生成一次，保留独立开关和原方案。
定向 9 项、默认与相邻 29 项通过，覆盖双 DISTINCT、单侧无条件、开关和原 Q16 预算。
CBO 配置 distinct_ungrouped_filter_plan 通过，cte_semi_join_filter_transfer 第 459 行
仍缺 fact 侧条件。第 21 项 cte_domain_join_filter 第 71 行 nested_walk 触发外部输入管线
事件未调度即完成的内部错误，优先验证。关联域来源复制与成本仍开放。无新依赖。

### 递归调度域

原生 plan_cte 在递归域内或子树含递归时物化。CBO 允许直接分发，使 PhysicalCTE::Finalize
尝试完成尚未注册事件的递归消费者。复用统计提供者已有的查询级递归标志，在候选、请求变体和固定策略选择前统一限制，
保留执行器检查。边界比原生保守，含递归的查询中无关 CTE 也可能失去流式机会。恢复需证明生产和消费在同一调度域。

零预算和 300000 下均验证无交换、两次重放和为 10。定向 9 项、默认及相邻回归 40 项通过，
含非递归固定策略与原预算 Q16。CBO 原例第 71 行返回 5，第 79 行递归中间行数 3000，原生 3，
第 21 项仍需关联域限制。无新增依赖。

### 关联域限制

对照 GPORCA CExpressionPreprocessor::CollectCTEPredicates 和 AddPredsToCTEProducers，
在绑定信息仍有效时传播消费者约束。DuckDB 的行扫描和去重域依赖由绑定器证明，
原先 CBO 在准备前清除，现移至进入 Memo 前。仅有证明、非写入、双开关启用且两次遍历
预算充足时复用 RewriteAndRestrictCTEs 和 CTEJoinFilterPusher，按每轮输入节点数预付可选工作。
保留来源可见性、可复制性及规模比例检查。保留计算表达式模式下，可能抛错或含屏障的跨表条件
仍在匹配后求值，防止将 x+1 提升为未匹配行的哈希键。无新依赖。

第 15、21 项 cte_domain_join_filter 全文件通过。单键递归中间行 3000 → 3，稀疏三键 9，
无选择性 3000，不增加 SEMI。定向 9 项验证双开关、零及正常预算下结果 77 与原 Q16。
默认和相邻回归 140 项通过，头文件 7 个依赖对象无过期。CBO 专项 5/6，cte_semi_join_filter_transfer
第 459 行已过，第 489 行普通物化 CTE 的 IN 仍缺事实表侧过滤，后续断言未核对。
当前关联限制沿用原生预处理的比例判定，未实现原方案与额外复制来源的 Memo 同场定价，#5 保留。
阶段复核已修复两处中断规划或执行的问题，原例工作量恢复，无全域性能结论。
第 22 至 24 项已有 OR、内联与空结果证据，保持既有未决边界，继续核对集合运算。

### 集合运算与窗口自连接

第 25 项已有 RegisterNativeSetOperationRules 和 CreateAggregateAlternative，定向 13 项通过，
覆盖零预算、ALL 与 DISTINCT、恢复、禁用及关联排序规则。CBO 配置关联排序原文件通过。
setop_all_aggregate 与 setop_all_aggregate_estimates 两个原文件显式要求 4 线程，本机未执行。

第 26 项复用 WindowSelfJoinOptimizer 的整分区、相同分区、排序与去重条件以及聚合、连接构造。
CBO 冻结片段只接受保持列位置的窗口组输入。共用一个生产者，两次读取，
无分区用交叉连接，有分区用空值安全等值键，去掉额外分组列。原窗口保留竞争。
排除易变、不完整窗口帧与分区行数限制。第 27 项继续由过滤 MARK 规则处理新表达式。

定向 9 项、默认与相邻回归 58 项通过，含 NULL 分区、移动窗口拒绝、独立禁用和 Q16。
头文件 2 个依赖对象无过期。CBO 配置 3/5 通过，含 CSV、裁剪文件列表。
test_window_self_join 第 16 行 INNER 与结果已过，第 62 行无分区 CROSS_PRODUCT 和
window_self_join_shared_input 第 14 行共享形态仍未选中。#5 核对代价，保留原文件后续验证。无新增依赖。

### 投影上拉与窗口连接下推

参考 CExpressionPreprocessor::PexprCollapseProjects 的预处理职责。第 28 项在 Memo 固定绑定前复用
ProjectionPullup，按节点预付一次可选工作。ANY 与比较连接读取共同 LogicalJoin 接口。
首次回归发现聚合与 VALUES 输出提前被移除，三项键域规则失配，已在 CBO 模式保留这两类边界。

第 29 项用窗口组输入与对侧直接扫描匹配，复用 WindowJoinPushdown 的分区依赖和唯一性检查。
窗口移位前以投影固定输出，排除易变、可能抛错、分区行数限制及已有连接投影映射。
双向候选、非唯一及非分区键拒绝、列次序与单独禁用通过。未验证一般子树的唯一性推导。

定向 9 项、默认与相邻 74 项通过，含三项键域、Q16 原预算，头文件 3 个依赖对象无过期。
CBO 原文件 5/7 通过，嵌套计划及双侧、单侧和连续投影断言恢复。
projection_pullup.test 第 81 行内联后投影仍在，test_window_join_pushdown 第 43 行未选中下推，
后续按 #5 的成本和布局证据核对。第 30 项基线另测 1/3，ANTI 的 ON 过滤通过，FULL 与正则裁剪仍缺。无新依赖。

### 外连接简化

参考 GPORCA CExpressionPreprocessor::PexprOuterJoinToInnerJoin，复用原生 JoinSimplification
的 AFTER_FILTER_PUSHDOWN 阶段并按节点预付工作。仅在简化实际解除补 NULL 约束且开关与预算允许时，
再次下推过滤。ANTI 转换沿用原有右列恢复和 ON 条件检查。无新增依赖。

原正则 FULL JOIN 已转 LEFT，单做简化仍扫描 3/3，重新下推后扫描 2/3，原文件通过。
默认及相邻 70 项通过，含 FULL 双侧拒绝 NULL、ANTI 输出 NULL、空值安全等值拒绝、禁用、
零预算和 Q16 原预算。头文件 3 个依赖对象无过期。CBO 配置 2 过 1 跳，
outer_join_simplification 第 317 行之前的断言未报错，本机构建缺 tpcds，后续 Q93 等未验收。

### 冗余去重与连接消除

第 31、32 项参照 GPORCA `CXformSimplifyGbAgg` 从子树键证明分组冗余。DuckDB 在进入 Memo 前复用
`RemoveRedundantDistinct` 和 `JoinElimination`，后者依据未引用侧的最大匹配数或上游对重复行的敏感性，
保留 SINGLE 多匹配错误和易变输入保护。各自检查开关、DML CTE 并预付遍历预算。没有引入另一套键推导。

默认与相邻回归 76/76，覆盖主键、重复及 NULL、MIN 与 SUM、独立禁用、零预算与原预算。
强制 CBO 原例 2/5 整份通过（join_elimination 和 join_elimination_condition_reference）。
duplicate_insensitive:42、unique_inner:407 仍读取未裁掉的聚合或相关标量列，交第 39 至 41 项。
redundant_distinct:168 复合键前缀保留 Aggregate，框线为“Aggregate ┴”导致计划正则失配，保留原断言待核。

### 条件聚合与排序键

第 33、35 项沿用 native_join_rules 的 JOIN_ORDER 与 native_rules 的 single_side_aggregate_pushdown。
partial_aggregate_pushdown:75 仅按维表连接键分组仍选中 combine_aggr，留 #5 对照。
第 34 项 AggregateReuseOptimizer 依赖已成形的 INNER 与 SEMI 输入、列来源和状态传递。
aggregate_reuse:52 和 materialized_aggregate_reuse_filters:21 仍有双扫描，回核 #6 共享候选与 #3/#5，未通过。

第 36、37 项参照 GPORCA 的条件聚合改写及键推导，复用 AggregateFunctionRewriter 和
ApplyFunctionalDependencies。预付输入遍历，保留 DML 屏障和开关。启用 DISTINCT 改写且有 DISTINCT CASE
时保守保留整棵输入的 CASE，混合聚合仍可能错过改写。排序或窗口实际删键才额外触发既有列裁剪，
避免残余投影执行已删除的转换和序列函数。无新增依赖。

默认及相邻回归 80/80。强制 CBO 通过 case_to_filter_aggregate_statistics、remove_redundant_order_keys_deferred
与 side_effects（含禁用反例）。case_to_filter_aggregate:365、distinct_filter:265、exactness:228、
guards:176 和 remove_redundant_order_keys:179 尚有 sum_no_overflow、FILTER 或排序键计划差异。后续断言未验。

### 双扫描与二次聚合对照

在 9784f3f9512 的 RelWithDebInfo 构建上用单线程和原预算各做一次 EXPLAIN ANALYZE。后续合入的 RocksDB 变更未参与本次测量。
只用实际行数和计划归因，不用单次顺序回放的总耗时校准。

- aggregate_reuse:52 的 CBO 胜者在 INNER 上方保留 MARK，事实表读两次，原生读取一次并组合状态。
  两者输出均为 2 行。现有共享规则面向重复聚合分支。原生 AggregateReuseOptimizer 从 INNER 一侧追溯
  SEMI 的分组负载，CBO 没有登记 AGGREGATE_REUSE。MergeScans 仅接收两个扫描并要求改写后单叶，
  Memo 也把被合并的发生身份记在首个表达式。此例还有其他表，直接套用会错误归属扫描。
  第 34 项保持开放。恢复时先证明多输入中保留扫描的身份和其余输入不变，再按 GPORCA
  CXformSemiJoinInnerJoinSwap 的列依赖核对交换资格。禁止调低共享价格掩盖缺候选。
- partial_aggregate_pushdown:75 启用下推时下层将 100000 行减为 1000 行，连接输出 1000 行后再组合。
  禁用下推时连接输出 100000 行，最终均为 1000 组。原生启发式排除了此形态，CBO 保留两种方案竞争。
  额外聚合与减少连接工作同时存在，原断言差异仍开放。只有 #5/#9 固定计划平衡重放证明误排名才调整成本。

### 关联展开与裁列后消除

第 38 至 42 项沿用原生 UnnestRewriter、RemoveUnusedColumns、JoinElimination 和 RemoveDuplicateGroups。
关联输入考虑 Delim 和物化 CTE。绑定阶段 PlanLateralUnnest 已处理简单形态，测试关闭过滤下推绕过快捷路径，
用 delim_join_as_cte=false 对照开关和实际行。CTE 形态仍需独立计划证据。
嵌套投影与可消除连接同时存在时先裁列再重查，只有删掉连接才重新裁列。多键分组沿用原生函数依赖证明，
跳过裸聚合根，保留上层输出绑定。未引入依赖。

相邻规则、原预算和默认 96/96。强制 CBO 5/10 整份通过，含 unique_inner 原第 407 行、
普通连接消除、重复分组、UNNEST 和 JSON 宏。duplicate_insensitive 第 42 行通过，第 92 行 IN 内仍有多余连接。
unused_columns 下 cte_unused_columns:19、deliver_child_columns:32、distinct_on_projection_pushdown:36、
unnest_unused_columns:12 仍有计划差异。下次按列需求传播集中处理，保留原断言及未运行部分。

### 限制投影与行组裁剪

第 43、44、46、49、50 项复用已有公共表达式、列生命周期、共享聚合、采样与 TopN 规则。
共享复用与第 34 项仍需多输入扫描身份。第 45 项 INNER 连接图已有枚举，其他方向和开关仍需核对。

第 47 项按 GPORCA 的候选竞争流程，在 RegisterNativeTopNRules 末尾登记 LIMIT → Projection → 输入组。
用原生 LimitPushdown 校验常量、阈值和偏移，拒绝独立求值及可能抛错的投影，保留原方案。
8192 行 lower(s) 取 3 行跳过 2 行，启用时投影在 LIMIT 之上，禁用时在其下，均返回 2、3、4。
nextval 偏移 1 返回 2。limit_pushdown.test:18 在 4 行取 4 行时仍选原方案，后续断言未验。

第 48 项复用 RowGroupPruner，在入 Memo 前同次冻结扫描排序、已跳过的行组、剩余和原始偏移，
沿用 NativeOperatorSnapshot、TableScanBindData 的复制及身份比较。受原开关、遍历配额与 DML 屏障约束。
默认和相邻测试 122 项通过。强制 CBO 7 份中 6 份通过，涵盖非常量偏移、UNNEST、DISTINCT、窗口、
NULLS FIRST 和 NULLS LAST。新增检查覆盖零预算、原预算与关闭开关。未引入依赖。

### 比较连接的构建侧

第 45 项沿用 INNER 图枚举。外连接和过滤连接参考 GPORCA 交换输入后保留原表达式参与竞争的方式，
复用 BuildProbeSideOptimizer::FlipChildren、冻结片段和物理能力检查。交换输出块时同步换位布局，
SEMI/ANTI 保留原输出侧。排除递归、专用来源、MARK/SINGLE、易变、可能抛错及任意条件。
单独禁用 build_side_probe_side 时不登记交换候选。尚未覆盖 ANY、Delim 或所有派生布局。

对全部派生表达式再交换使 runtime_domain 原例丢失物化，聚合输入从 20 增至 10000。
限定原始表达式后同一预算下两次 CTE 读取恢复，实测聚合输入回到 20。原断言不变。
LEFT、FULL、SEMI、ANTI 各保留两个方向，两表仍各扫描一次，提取两个计划逐列逐行比较，通过 118 项相邻回归。
4 行与 9000 行的非对称对照返回 9001、9001、3、1 行，仍选原方向。#5 核对哈希构建与探测的工作量差异，
不把候选覆盖当作收益证明。无新增依赖。

### 按行号延迟取列

第 51 项复用 DuckDB LateMaterialization、冻结片段、原有 SEMI 实现与 TopKey 的辅助扫描证明。
LIMIT 下推和延迟物化单独注册，生产入口同时保留 TopN、TopKey 和原计划。
仅对可重复的原生单表、受限投影和过滤链探索 TOP_N 或常量 LIMIT/OFFSET。
排除递归、采样、分区、已合并扫描和多层计算投影。选行侧保留原求值身份，回取侧增加一次同表扫描。
Memo 同时校验来源、目标、扫描身份、输出映射和实际求值次数。规则只能整体引用带证明的组，
防止再次拆开根后丢失证明。回取侧不继承选行侧的行组跳过。无新增依赖。

首轮 70/75，隐藏排序列和裁列原例暴露求值身份问题，另三例受独立规则注册范围影响。
修复后原断言不变，75/75 通过。每片 7 个工作单位的测试提取并执行候选，核对窄扫描、NULL、偏移和禁用。
原预算强制 CBO SQL 整份 7/9 通过，含结构体裁列及 6 份行组裁剪。
limit_pushdown.test:18 全取 4 行仍保留上层 LIMIT，late_materialization_table_filters.test:62 宽表仍选直接 TOP_N。
两份停在 EXPLAIN，后续语句未获该轮证明。#5 区分候选可达性和实际代价，未证明宽表收益或全域选胜。

### 末段入口与读取器下推

以下是首次对照 RunBuiltInOptimizers 时的历史缺口。当前入口见[第 52 至 65 项复核](#第-52-至-65-项复核2026-12-23)。

| 项 | 生产入口或缺口 | 回核依据 |
| --- | --- | --- |
| 52、56、57 | native_aggregate_statistics、native_common_aggregate、native_unused_aggregate，另有输入裁列和统计传播 | cbo_a58_count_statistics、cbo_a58_common_aggregate、native_unused_aggregate.test，仍需核对窗口变换后新增的聚合 |
| 58、60 | native_filter_output_columns，排序、窗口及聚合范围拆分 | cbo_column_lifetime_subtree、cbo_partition_cover，不外推全部子树 |
| 62、65 | native_row_number_scan、group_by_top_key、grouped_limit_to_top_key | cbo_row_number_proof、cbo_top_key_state，取消原例仍归 #9 |
| 53、54、55 | 尚未找到投影放置、TopN 窗口消除和窗口融合的同等入口 | 先核对窗口改写依赖的统计、顺序、输出绑定及复用条件 |
| 59、61 | 缺少完整过滤表达式重排和选定构建侧后的连接过滤注入 | 不以普通谓词下推或固定键域替代，连接方向及扫描绑定必须一致 |
| 63、64 | 已接 TypePushdown、ScalarFnPushdown | 见下方同预算对照 |

直接复用读取器能力回调、全树冲突分析、绑定数据复制与类型替换，按类型、函数顺序在 Memo 冻结前执行。
只处理具有回调且无 DML CTE 的输入，分别检查开关并预留遍历预算。
原生路径先推过滤，CBO 后续还会生成扫描过滤。因此仅在过滤尚未完成时把过滤引用列记为冲突，
其余列仍可下推。未增加读取器特判或外部依赖。

强制 CBO、预算 300000，test/optimizer/pushdown 下 csv_type_pushdown、csv_type_pushdown_schema、
scalar_function_pushdown、scalar_function_pushdown_limit、type_pushdown_projection_index、
type_pushdown_virtual_column 整份由 4/6 到 5/6，原生对照 6/6。
新增 cbo_reader_pushdown.test 通过，覆盖多字节、NULL、同列冲突、异列过滤及独立禁用。
scalar_function_pushdown.test 从第 29 行推进到 324 行，原生消除非空串比较后可下推长度，
CBO 保留扫描过滤与上层投影。仅在诊断副本去掉该条 EXPLAIN，其他断言全部通过，原文件保持开放。

### 窗口消除与融合

第 54、55 项在 NormalizeInput 识别过滤经零个或多个投影到窗口的输入，排除 DML CTE。
复用现有裁列、ColumnLifetimeAnalyzer、统计传播、TopNWindowElimination 和 WindowFusion。
按开关和预算执行，先完成跨子树绑定替换，再冻结剩余窗口的 partition_limit。
Memo 已将该上限纳入哈希和相等判断，固定构造向执行器传递，RowNumberRewriter 拒绝覆盖。
原生与 CBO 共用 ClearProjectionMaps，行号回取后二次裁列前清理过期位置。
WindowFusion 也识别同一列的两条常量上下界，保留完整过滤。未新增依赖。

首轮只做窗口改写使仅过滤用的排名被视为输出，唯一行号也要 INNER 回取。
补齐前置列生命周期后，唯一行号可用 SEMI，重复行和需要输出排名的路径保留 INNER。
原预算强制 CBO 原有 11 份 SQL 由 8/11 到 11/11，另有 native_window_rewrites.test 通过。
覆盖负零、NULL 顺序、重复行、跨连接列、行号回取窄扫描、分裂区间和独立禁用。
原生 SQL 和相邻 C++ 共 15 项通过。混合分区类型 CTE、集合操作和最大 N 三份强制 CBO 通过。

扩展验证保留两项。topn_window_elimination_late_materialization.test:143 的带转换 CTE 走聚合，
未见原生行号回取，交 #3 核对内联时机。仅诊断副本移除此条 EXPLAIN，余下断言通过。
window_fusion.test 将 RESET threads 替为 SET threads=2 的副本原生通过，强制 CBO 通过分裂区间，
在第 238 行 50 万行数字键小上限仍选融合窗口，后续计划断言未验证。交 #5 核对估计基数与选型，
不据此调整阈值。两份原始测试未改。以上仅为窗口路径证据，未证明整体性能或全部列布局。

### 连接两侧的计算投影

第 53 项复用 ProjectionPlacementOptimizer 的依赖路径、表达式安全检查、宽度与成本比较及列绑定重建。
原生优化器现在返回是否移动了表达式。CBO 仅在实际移动后向同组提交候选，保留原方案。
沿用冻结片段、BINDING_STATISTICS 和组原始槽位，逐列读取基数和统计。字符串输出宽度在副本上
通过 StatisticsPropagator 求出。仅在连接下方保留该处已证明不会报错的改写，连接上方的证明
不能授权提前计算。覆盖原始 INNER 比较连接直接上方的计算投影和左右输入投影，允许输入侧一元链。
超过 32 个匹配节点、未知行数、重排后槽位不一致、递归和派生根均跳过。无新增依赖。

初版对每个连接重新检查导致 Q16 两种搜索均耗尽 300000。改用绑定统计依赖，
在已有准入遍历中筛除不存在上述相邻结构的输入后，两种搜索均按原预算完成。
原始绑定的 repeat 仍可抛错，100 字节输入和常量次数经原生统计得到 1000 字节上界。
以每片 7 个工作单位探索，分别提取并执行上移和下移两组计划，核对 10 行的回取长度与 10000 行的长度值，
禁用时各只保留原方案。定向及相邻 C++ 共 21 项通过。

强制 CBO 的投影放置 SQL 前后均为 5/7，projection_placement.test:90 和
projection_placement_traversal.test:96 仍在 EXPLAIN 处停止。前者诊断副本仅去掉 34 个计划断言，
结果和 3 条预期报错通过。原生对照 6/7，projection_placement.test:217 的 lower 在连接下方，
没有改动前的原生对照，未判定归因。原文件未变。#5 用原例核对实际绑定能否生成候选、
选胜及跨多层路径的累计工作量。尚未证明端到端收益，不据计划文本调权。

### 过滤条件的初始顺序

第 59 项复用 ExpressionHeuristics 的求值成本、ExpressionBarrier 和已有输入遍历。
在 Memo 冻结前按算子预留工作，扫描和关系下推重建的剩余过滤在候选捕获前重新排序，
保留等成本条件的相对顺序。固定过滤程序和分阶段扫描均依赖已定价表达式，不在选胜后改变其顺序。
REORDER_FILTER 可独立禁用。带有易变函数、可抛错表达式、子查询或显式屏障的条件组保持顺序，
运行时 AdaptiveFilter 同样禁止对这类条件组重新排列。未改变表过滤器初始成本和动态过滤优先级。

强制 CBO、原预算下，struct_cast_can_throw_reordering.test 第 13 行由失败转为通过，
安全的结构体拓宽先于 prefix，可能溢出的转换仍在后。functions_that_error_are_not_reordered.test、
expression_sharing.test 和新增 native_filter_order.test 同批通过，共 4/4。
新增回归覆盖 AND、OR、NULL、两种转换顺序、显式屏障、关闭开关，10 万行仅一行通过时
首个易变谓词仍调用 10 万次。原生对照和相邻 C++ 共 41/41，含过滤恢复、共享保护和 Q16 原预算。
不引入谓词排列枚举，未测量整体耗时收益。

### 运行时连接过滤

第 61 项。选胜前尚未确定连接方向和扫描程序。固定物理构造已消费 join.filter_pushdown 和
get.dynamic_filters，但未在选定树上配对。现从提取后的实现收集可发布的比较连接与普通扫描，
在绑定列位置之前复用 JoinFilterPushdownOptimizer、CTE 全消费者检查及原生递归、易变和采样边界。
仅修改胜者，保留独立禁用开关，不改写已经定价的静态过滤器，不以动态裁剪收益调整候选成本。
分阶段过滤的底层扫描、分阶段扫描和 lookup 不参与，避免违反 Rocks 冻结程序的 Bind 前置条件。
已下推投影的扫描也不作为目标。与原生先生成过滤再改写读取器的顺序有差异，这些布局仍缺覆盖。

强制 CBO 原预算下，runtime_filter_target_safety.test 第 129 行 UNNEST 输入列动态过滤从失败转为通过，
包含预备语句更换构建数据的复验。与 runtime_filter_route_effects、volatile_join_filters 共 3/3。
新增 selected_join_filters 核对动态键值、LEFT 保留侧及禁用开关，与原生目标安全、动态过滤组、
连接规则及过滤搜索恢复共 32/32，零跳过。未据此推断整体加速或全部 CTE 路径通过。

本轮内置入口核查到此结束。保留上表未验证族和既有计划失败。依赖共享请求、临时资源及候选
定价的缺口随 #3、#5 回核，自动准入及整体收益由 #9 验证，#6 在矩阵补证前仍开放。

### 第 34 项分组状态复用与跨阶段选胜

已注册 AGGREGATE_REUSE。以布局依赖保留 owner 为一个不透明 Memo 组，只有外层事实扫描与
HAVING 下分组扫描进入扫描对证明。复用 MarkJoinSimplifier 消除单独的过滤 MARK，
核对 SEMI 左键直接来自 INNER 左侧后才向下交换。AggregateReuseOptimizer 进一步检查等值键、
分组、聚合来源和状态组合，生成导出、合并和最终化。其余输入按原组和原列布局捕获一次，
唯一保留的 GET 才生成新叶子，仍由 Memo 校验首个新表达式的扫描来源。未开放任意多扫描合并。

[cbo_aggregate_reuse] 和 [cbo_aggregate_scan_pair] 通过。前者在总预算 300000 下先做无变换搜索，
再仅开放复用规则，仍由物理候选竞争。100004 行事实表含 NULL，owner 有重复键。
固定胜者执行共 3 次扫描，结果 (200060,1,x)。换聚合列为 w 或禁用复用均有 4 次扫描，
结果分别为 (6,1,x)、(200060,1,x)。这只验证候选与固定构造。

**默认路径仍未通过。** 原 aggregate_reuse:52 的两行结果在原生、禁用复用的 CBO、启用复用的
CBO 上一致。物理计划中事实表分别出现 1、2、2 次。追加 100000 行后默认 CBO 仍出现两次。
原默认预算的候选断言失败，诊断放大预算后才出现合并叶，未修改产品预算。

独立诊断在 100004 行、增量键 i%4+1、1 线程和 256MB 下，对照开启和关闭剪枝。
无变换、复用、完整探索三阶段共用 300000 额度，前两阶段上限 4096、18750。
复用阶段各用 3639、3603 单位，选出成本约 300630 的三扫描计划。全探索耗尽剩余额度，
最终返回约 1383000 的四扫描保底。先全探索再复用也无法在剩余额度完成定价。
后续优先核对 Memo 变更时旧胜者失效和当前版本重新定价，不能直接交付过期根，
不能用专用规则白名单替代默认验收。以上为模型成本，不据此声称运行收益。

#### 默认预算复验

前述默认路径失败保留为修复前证据。新默认回归在 100004 行、重复 owner 与独立维表上先复现
4 次扫描而期望 3 次。通过[阶段额度](gporca_alignment_a5_5_product_stages.md#分组-mark-的定价额度)
先探索聚合规则，再开放全部启用规则，最后在不增加逻辑表达式的条件下对当前版本定价。
诊断同为 300000，开关剪枝时聚合阶段分别用 4408、4372，完整探索各用 150000，
最终定价分别用 57911、56856，查询总量 214272、213158。两次末阶段均保留 Memo 版本 193，
在此版本重新得到成本约 300630 的三扫描方案。旧版本 21 的根不参与交付。

原例第 52 行原生、禁用复用的 CBO、默认 CBO 分别出现事实表 1、2、1 次，结果均为
(1,x,30)、(3,x,90)。追加 100000 行后默认仍为 1 次。16 项定向回归通过，含默认和显式阶段、
扫描对、阈值、超时与 Q16。三表阶段测试揭示规范化等阶段前工作共 14 单位，现按独立计数
加上阶段用量严格核对总额，未放宽额度。

整份 test/optimizer/aggregate_reuse.test 原生通过，强制 CBO 从第 52 行推进至第 209 行，
重复 owner 小表的 EXPLAIN 仍出现两次事实扫描。后续组合状态和结果断言未由本次整份运行覆盖，
不把定向通过外推为第 34 项完成。

#### 聚合复用的结果与计划分项复核

6df0b0a981d 工作区，原 test/optimizer/aggregate_reuse.test 的 SHA256 为
`b526519deef6686dc73cbbaf4cc4be1bace747d6e592ef0a2d74153d7b66d963`。
沿用[强制 CBO 配置](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_aggregate_contexts_v1/cbo_sql_config.json)和原 300000 预算。
[32 项记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_aggregate_reuse_checks.csv)按源行关联。原文件未改，整份仍失败。
保留 31 条设置与建数语句，单独运行全部 8 条结果查询，原期望均通过，包括第 225 行的 (1,60)、(3,180)。
计划检查取原文件至首次失败的结果，第 217 行起每条 EXPLAIN 单独带上此前全部设置和建数语句，
9 条中 4 条通过、5 条失败。合计 24 条计划检查中 18 条通过。

- 第 209、217 行是同一查询。单线程 256MB 按原表数据和重复 owner 的建表方式检查根组可执行成本记录。
  剪枝开、关分别消耗 211157、210182，总体均为阶段限额停止。两种情况下两叶方案最低 139.161，
  三叶方案最低 137.519。已生成合并叶，双扫胜出。模型差异约 1.2%，未测得执行退化，
  保留原断言交 #9 固定根重放，不为该小表修改系数。
- 第 291、309、357、393 行均在所选逻辑树中重复读取 payload_fact。当前 ReuseGroupedPayload
  只提供过滤 MARK 下的 SEMI 交换，不调用 CollectCTEs。原生 TryReuseMaterializedAggregate
  依赖完整生产者关系图、域键、过滤等价及聚合对重复的敏感性。下一步统一核对生产者与消费端的
  Memo 来源和列布局，复用原生证明，保留独立路径、禁用及过滤不等价对照。

### 物化 CTE 片段的生产者列序

第 34 项的可恢复规则复制原先拒绝物化 CTE，嵌套生产者在复制时触发
`Resumable fragment copy cannot restore this input layout`。现在允许复制该二元节点。
消费者按位置读取生产者，生产者等价组换序时由布局投影恢复原列序，查询侧仍按绑定映射输出。

`[cbo_cte_fragment]` 覆盖两层物化、三个引用、原序及交换 VARCHAR 与 BIGINT 两列。
单工作单位恢复与连续复制的消耗一致，核对投影来源、消费者标识和根输出。
这里只验证复制接口。聚合复用仍需证明过滤等价、重复敏感性和被合并扫描的来源。

### 第 34 项物化 CTE 聚合复用

单对扫描已接入。原 aggregate_reuse 只看局部连接，无法取得外层定义。新增
materialized_aggregate_reuse 以物化根的原始代表绑定区域，沿用原开关、预算、片段恢复和扫描合并证明。
只处理至多 64 节点、一个带函数的聚合、三个可重复表扫描的 MARK 区域。复用 MarkJoinSimplifier、
FilterPushdown 和 AggregateReuseOptimizer 的域键、过滤、重复敏感性检查。若下推先消掉叶子则退出。
候选内物化标识重新分配，所有引用按新生产者捕获。维表下推可能先生成新扫描，Memo 按来源匹配
唯一保留扫描、排除被删扫描，再转交出现标识。原方案保留竞争。

- 原预算、强制 CBO 单独重放 aggregate_reuse:357、393，两个计划断言均通过。第 357 行单线程
  256MB 的根组中，合并、独立的最低可执行成本分别为 119.170、144.841。预算 300000 用尽，
  只证明本次选胜。八条结果查询全部通过，原生两份测试文件也通过。
- cbo_materialized_reuse 固定物理根检查重复键和 NULL。MIN 从三扫降为两扫，SUM 和禁用复用
  保持三扫，均保留四行及预期值。另通过 cbo_aggregate_reuse、cbo_aggregate_scan_pair、cbo_cte_fragment。
  三轮单任务构建及定向验证共约 545 秒，最高采样 76°C。
- 整项未关闭。第 291、309 行的多表核心需要多对扫描证明，当前只认证一对。
  materialized_aggregate_reuse_filters:21 强制 CBO 计划仍双扫，原预算内未观察到合并的可执行根，
  需区分分组域的规则准入和定价。第 209、217 行仍按前述成本结论处理。

### 第 34 项分组域过滤与列裁剪

第 21 行原计划在入 Memo 前把 payload(v,tag,k) 裁到仅剩 k。原生域证明通过后，
RewriteToCTE 找不到 min(v) 的来源。现沿用 ColumnOriginHelper、IgnoresDuplicates 与
RemoveUnusedColumns 的读取列集合，在有物化生产者及 MARK 读取时按基表列来源预留聚合实参。
只预留匹配列，仍由原生证明决定是否复用。非键过滤等被拒绝的候选可能多保留该列。
CTERefPruner 按相同位置裁剪名称和类型，避免中间列删除后捕获到旧的列名布局。

- 强制 CBO、预算 300000 下 materialized_aggregate_reuse_filters.test 整份通过，含第三列域键、
  可逆转换、非键过滤、溢出异常、TRY_CAST 和 HAVING。单线程 256MB 下第 21 行根组可执行
  合并和独立最低成本 82.084、116.275，预算用尽时选中合并。这是估计成本，未据此推断墙钟。
- native_unused_aggregate.test 新增 MAX 和中间 VARCHAR 列用例。原生两份聚合复用文件、
  自动物化和递归列裁剪通过。四个 CBO 定向测试、第 357、393 行和八条独立结果查询均通过。
  三轮单任务构建及定向验证约 700 秒，采样最高 78°C。分组域过滤缺口关闭。
  第 291、309 行多表核心仍开放，继续核对多对扫描来源。

### 第 34 项多表核心

原 291、309 行有七次表读取。仅扩展匹配范围时，原预算只探索到内层 CTE，
找不到外层生产者。复用既有聚合优先阶段后可在连接展开前看到完整区域。
默认策略仅对有重复表、分组、MARK 且 CTE 作用域内有叉积的这类输入扩展阶段适用范围，
沿用总预算、开关及显式阶段优先级。区域仍限 64 节点。

ScanPairCertificate 现在保存多对来源。原生规则核对内连接图、域键、重复敏感性和下推过滤，
再按表身份一一配对。此路径允许原生已证明的表过滤变化，仍检查冻结调用和列布局。
普通扫描相等性仍包括表过滤。Memo 核对版本、来源不重用、删除方缺席和保留方唯一，
把每个被删出现标识挂到对应叶子。新增 materialized_aggregate_reuse.test 覆盖双表核心、
重复键、NULL、相同过滤和不同过滤的结果。

强制 CBO 300000 预算下，单独重放原 291、309、357、393 行和整份物化过滤测试均通过，
原八条结果也通过。单线程 256MB 下第 291 行三对合并的可执行根最低成本 176.078，
独立根 896.05，预算耗尽时选中前者。这里只说明选胜，不推断墙钟收益。
四项定向测试及搜索阶段、连接定价和 SQL 对照 37 项通过，零跳过。
单任务增量构建及首批验证约 835 秒，采样最高 81°C。
第 34 项物化核心缺口关闭。此前 209、217 行的误排名待 #9 固定根核验，原文件未整体通过。

### 第 36 项混合条件聚合

原先检测到任意 DISTINCT CASE 就跳过整棵查询的 CASE 转 FILTER。现在复用
AggregateFunctionRewriter 的逐表达式分析，仅为后续分组候选保留 DISTINCT 参数。
纯 DISTINCT 输入仍跳过无用遍历，原生入口仍按原配置处理。新增混合计数、重复值、
NULL 和独立禁用对照。原 100 行三组例在分组支路保留 CASE，普通支路从
count(CASE ...) 变为 count() FILTER (WHERE ok)，三组两列计数均为 5。

单任务构建与十项定向回归约 350 秒、最高采样 76°C，全部通过。
强制 CBO 重跑原五份条件聚合文件，statistics 通过，另四份首次失败位置未变。
365、265、228 行均已生成 FILTER，差异是 sum 与 sum_no_overflow。
guards:176 为算术表达式的 FILTER 断言。后续先核对统计回调依赖，保留原断言。

### 第 36 项聚合与窗口的输入上界

NativeStatisticsSnapshot 已保存独立的 max_cardinality，但 NativeStatisticsColumns 和
PrepareFunctionMetadata 只转交点估计，原生 SumAccumulatorBounds::TryGet 因而拒绝窄累加器。
现将来源或结构证明的上界随代表、已选和映射后的列视图一起传给 StatisticsPropagator，
不把估计当上界。回调仍在定价和固定构造之前执行，未按函数名特判。

单任务构建与首轮定向回归约 820 秒，采样最高 80°C。81 项通过，新增正例因无分组时
过滤已下推到扫描而未匹配，改用分组正例后该文件通过。覆盖安全特化、关闭统计传播、
超出 64 位的精确结果 10000000000000000000、别名映射和窗口恢复。
强制 CBO 七份文件中五份整份通过（两份 sum_no_overflow、条件聚合 distinct_filter、
exactness、statistics）。原 365、265、228 行均通过。主文件推进至 377，两个恒真过滤
消除后仍执行两份相同 SUM。guards:176 仍为原计划差异，须区分下推与丢失过滤。

### 第 36、37 项原例分类

逻辑聚合统计在直接扫描的原始绑定与输入一致时复用 GetGroupColumns 的冻结列视图，
类型及排序规则一致才复制统计。沿用 StatisticsPropagator 消除恒真过滤，再由公共聚合匹配共享状态。
不满足条件时沿用未知值域与非空证明。新增选择性条件、NULL 和两个恒真条件的对照。
物理共享检查接受 sum 和 sum_no_overflow 合计恰好一个，继续核对一个 count、两个状态和执行结果。

单任务三次构建及定向验证采样约 365 秒，最高 73°C，最终 17 项通过。原单值 64 个过滤
COUNT 现在会折叠条件，在 512 工作量下由完成变为耗尽，验证无部分发布且重试完整。
保留同预算 64 个选择性条件一次完成和 128 个耗尽的对照。此处有额外规划工作，纳入 #9 观察。

强制 CBO 预算 300000，case_to_filter_aggregate.test 通过 377 及后续列裁剪，停在 412。
四个聚合共用扫描过滤 c。guards:176 的 k < 2 也已下推。remove_redundant_order_keys.test:179
实际仅保留 #1 ASC、k1 ASC，投影为 k1、k2，显示换行导致同一行匹配失败。
用原建表与查询在原生和 CBO 下单线程对照，CSV 逐字节一致，分别得到
12488/2000/4.9952/0、7.00/2 和有序 1/2/1。三处保留原断言，均未整份通过，
后续语句不能据此判定。本轮结束这三处差异调查，转入矩阵复核。

### 820ed4a7832 的矩阵差异复核

对 S5 矩阵首表和末表分别复核 physical_plan_generator.cpp 的 case 集合（68/68）
和 RunBuiltInOptimizers 的 RunOptimizer 参数序列（65/65）。在 src/optimizer/cbo 的 cpp
与对应 include 目录 hpp 中按完整枚举名检索，全部 55 种 OptimizerType 有引用。
重复位置、开关和语义仍需分别验收。例如第 49 项在 physical_candidate.cpp，
第 61 项在 cost_based_optimizer.cpp，均不能用逻辑变换注册数判断覆盖。

26 个物理分派在上述目录无直接枚举引用。按 S5 首表从 1 起的行号追踪：

- 31 TRIGGER 要求提前改写，66 JOIN 与 67 DEPENDENT_JOIN 在原生分派也拒绝。
  36 DISTINCT 见[绑定降层与直接入口差异](gporca_alignment_a5_distinct_entry.md)，不能从 SQL 通过推断直接支持。
- 33 CREATE_INDEX 保留索引专有扫描合同，见[动作边界](#动作与共享规则边界)。
  45 VACUUM 需补带表输入的合同。bind_vacuum.cpp 的 BindVacuumTable 生成 GET、投影和
  column_id_map，plan_vacuum.cpp 会递归规划孩子。StatementSink 尚未注册此包装。
  后续必须核对指定列、生成列排除、物理列映射与统计更新次数，无表路径独立核对。
- 34、38–41、43–44、46–54、59–60、62、64 共 20 项是目录、管理或会话动作。
  保留原生分派，逐项动作边界和副作用验证仍开放。枚举检索仅用于筛查，不能作为排除条件。
  反例为 INVALID 和 EXTENSION_OPERATOR，后者在规则中还用于识别局部不透明输入。

本轮完成库存与差异分类。带表 VACUUM 归 #6 既有动作输入项，未发现必须中断 #9 的错误结果。

### 动作输入复核（2026-12-22）

更新上述枚举筛查结论。第 45 项已接入[表级分析](gporca_alignment.md#6-表级-vacuum-和-analyze-输入2026-12-22)。
第 59 项有[变量查询输入](gporca_alignment.md#6-set-variable-查询输入2026-12-22)，仅配置 SET 无子树。
第 62 项 LogicalCopyDatabase 处理模式复制，数据复制另由 BindCopyDatabaseData 绑定为
空库常量、单表 INSERT 或多表有序 UNION ALL。多表写入的[准入与外键顺序](gporca_alignment.md#6-数据库复制的有序写入2026-12-22)已独立核对。

### 第 1 项表达式重写与单列可空条件（2026-12-22）

CBO 的 NativeRuleAdapter::NormalizeInput 和原生 RunBuiltInOptimizers 共用
ExpressionRewriter::VisitOperator、默认 40 条规则与 ConstantOrNullSimplification。
CBO 在两步之间可执行常量传播，扫描前也不一定有完整统计传播。原预算开发 CBO
在 test/sql/optimizer/expression 下 24 份通过，4 份计划失败。两份 ENUM 失败均已产生
constant_or_null，缺少过滤上下文里的后续简化。

共用简化器只在无副作用计划的单个过滤条件上处理直接、非相关的单列参数。
true 或 NULL 等价于该列 IS NOT NULL，false 或 NULL 在孩子无易变表达式时可直接判空。
不需要统计证明。投影保留三值语义，多参数不套用单列规则。保留原始断言，增测禁用统计、
投影 NULL 和多参数。enum_full_domain_behavior 第 42 行和 test_enum_in_simplification
第 349 行及两份文件的后续语句均通过。

Linux reldebug 上该目录 28 份加 dml_cte_statistics、constant_or_null、null_constant_return_type，
默认含 [cbo_normalize] 共 35 项通过。开发 CBO 预算 300000 的 SQL 29 份通过，2 份失败，均无跳过。
test_between_tostring 第 116 行保留按别名过滤，原断言要求展开 CAST。
test_row_comparison_simplification 第 78 行缺 RECURSIVE_KEY_JOIN，归递归固定构造复核。
失败之后的语句未计通过。目录通过数不能证明全部规则逐条命中。

### 递归键连接的比较条件提取（2026-12-22）

test_row_comparison_simplification 第 78 行的行比较已标量化。原计划是 Filter 和两层
CROSS_PRODUCT，新增 [cbo_recursive_join_input] 在 Memo 中未找到 INNER 比较连接。
局部过滤模式在深度至少 2 时允许把 CTE 读者绑定成不展开的组。安全检查只接收无关联列、
无辅助来源、无分区来源且通过局部安全验证的读者。规则不复制读者或进入生产者。

Linux reldebug 下 8 项定向通过，含固定计划两次执行的值对照及禁用 FILTER_PUSHDOWN 时无候选。
过滤属性恢复、局部性、区域、连接和 CTE 相邻 63 项通过，无跳过。
开发 CBO 预算 300000 下原 SQL 从两层笛卡尔积变为两个 Hash Join。上层同时有
here IS NOT DISTINCT FROM node 和 comp < comp，原生 TryGetRecursiveKeyProbe 要求全为键等值。
尚需在合法时保留非键残余谓词并显式定价递归键探测。不能在固定构造时把选中的哈希连接偷偷换成探测。
第 78 行的专用物理计划断言仍开放。

### 完整递归键探测候选（2026-12-22）

第 78 行原 SQL 及后续结果已通过。单机、右侧直接 recurring 读者、单一定义、无关联列、
无投影映射的 INNER 比较连接可枚举独立 RECURSIVE_KEY_JOIN。要求直接整数列等值或空值安全
等值覆盖完整键且不重复。固定构造复用原生键匹配，非等值列比较在匹配后以合并输入槽过滤。
不能重建已选键时拒绝构造。常规连接继续竞争。探测沿左输入交付，右侧提供递归状态引用，
成本和下界均不重复计入右表扫描或新建哈希表，按探测行数计查找与读宽。状态表仍由递归父节点定价。
算子临时向量未单独测量，成本单测的零新增建表内存不代表零运行内存。

Linux reldebug 定向 9 项通过，固定根两次执行、隐藏状态引用、过滤禁用及成本下界均核对。
最终版本默认成本、递归及三份 SQL 合计 59 项通过，原预算开发 CBO 的
test_row_comparison_simplification.test 整份通过。以上无跳过。
开发 CBO 首轮同时跑另两份 SQL，recursive_cte_key_probe 第 385 行和
recursive_cte_key_union_plan 第 28 行仍缺 RECURSIVE_PARTIAL_KEY_JOIN。
部分键涉及额外索引与一对多输出，不能沿用完整键成本。状态在左、归一化键和部分键的专用
候选仍开放。两份文件中断后的语句未计入开发 CBO 通过数。

### 递归复合键的部分探测（2026-12-22）

右侧直接 recurring 读者的整型等值键允许匹配复合键的非空子集。重复键、非键等值列、
未知列序和双状态输入仍不准入。固定构造复用原生部分索引的登记与探测。完整键继续复用状态；
部分键按状态行估计维护工作、桶和条目容量，按输出超过探测行数的部分增加读取量。
容量按倍增估计，桶从 1024 起。该值不含扩容瞬时副本和执行临时向量，严格已知内存请求拒绝估计。

Linux reldebug，25258aab97f 加本批改动和原并行工作区。新增固定根测试修复前专用连接计数
0，修复后 1，重复执行两次均返回 1、1、0。成本测试覆盖一对多读取、内存不足、严格模式和下界。
[cbo_partial_key]、[cbo_recursive_join_input]、[cbo_recursive_cte]、[cbo_cost_search] 和下列两份
默认 SQL 共 60 项通过，零跳过。同步后续并行提交前测得。

开发 CBO 预算 300000，recursive_cte_key_probe.test 通过原第 385 行及 NULL 安全、一对多、
跨向量等后续用例，第 775 行期望 HASH_JOIN，实际 NESTED_LOOP_JOIN，仍为通用回退。
recursive_cte_key_union_plan.test 通过第 28 行，第 41 行 nocase 完整键期望专用连接，实际 HASH_JOIN。
两份均未整份通过。后续先核对归一化键的表达式匹配与固定构造，保留原计划断言。

### 归一化递归键（2026-12-22）

沿用原生递归键的 PushCollation 语义。候选沿一元函数链定位两侧列，核对绑定器按原类型
生成的完整表达式、列类型及排序规则。嵌套类型、关联列和不匹配的计算键退出专用候选。
固定构造仍由原生实现核对物理槽和归一化布局。

Linux reldebug，ac292805744 加本批改动和原并行工作区。新增 nocase 部分键与额外 upper 函数
对照，只有前者使用递归专用连接，两组固定根各执行两次，结果均为 0。连同部分键、递归、
物理构造和两份默认 SQL 共 30 项通过，零跳过。开发 CBO 预算 300000 下
recursive_cte_key_union_plan.test 整份通过，含第 41 行完整键、部分键和预聚合。
recursive_cte_key_probe.test 仍停在第 775 行通用回退算法断言，未修改原测试。

### 递归状态的通用连接回退（2026-12-22）

使用本批同一 shell，独立提取 recursive_cte_key_probe.test 从第 775 行起的五个 EXPLAIN，
沿用 8 线程、物理输出、大写算子和开发预算 300000。默认均命中原正则，开发 CBO 均使用
NESTED_LOOP_JOIN。移除 EXPLAIN 单独执行，默认与开发模式逐条结果均为 (1,1)、(1,1)、
{0,1,2,3}、{0}、(1,1)。ANTI、SEMI 仍在 INNER 之上，另一输入为 REC_REC_CTE_SCAN。

新增 test/optimizer/cbo/recursive_key_fallback.test 在开发模式通过，零跳过。
覆盖同一批部分命中载荷等值条件、右侧过滤的 LEFT 空扩展、环形边上的 ANTI 和 SEMI 结构与结果。
原文件的五个 HASH_JOIN 断言保持未通过。缺少实际回退损失证据，不据此改变小输入成本。

### 左侧递归状态换向（2026-12-22）

沿用 comparison_join_build_side、原生 FlipChildren 和输出映射。仅对原始 INNER 的左侧直接
recurring 输入开放，排除双状态、投影映射和派生布局。按表达式身份缓存的前置检查仅读取
原始输入，普通内连接在绑定前退出。实际生成前再核对当前代表和递归环境。交换后的候选
与原方向同组竞争，复用已有右侧递归索引准入、成本和固定构造。

Linux reldebug，b041d327492 加本批修改及原并行工作区，同步后续并行提交前验证。
取 recursive_cte_key_probe.test 第 40、586 行开始的 SQL，单线程开发 CBO 预算 300000。
两条 SQL 在 join_order 与 build_side_probe_side 的四种开关组合下，修改前均选 HASH_JOIN。
修改后仅由 build_side_probe_side 控制换向，开启时分别选 RECURSIVE_KEY_JOIN 和
RECURSIVE_PARTIAL_KEY_JOIN，关闭时均选 HASH_JOIN。八组结果均保持 (8192,3,3,24576)
或 {(1,1,1),(1,2,1),(2,1,1)}。未改原文件的禁用设置。

规则、连接枚举、递归固定根、回退及两份默认 SQL 共 115 项通过，零跳过。
新固定根在换向开关两态各执行两次，逐列核对一对多输出，普通内连接验证前置排除。
本项不覆盖间接或双状态读者，不改变第 775 行起的通用回退差异。

### 原生动作准入与副作用（2026-12-22）

按 S5 物理分派首表编号。Linux reldebug，d244f1f5462 与原并行工作区。
test/optimizer/cbo_plan_selection.cpp 的 [cbo_action_root] 在开启开发 CBO 下逐条解析、
绑定并断言根类型与 ShouldOptimize，24 个原生入口及 4 个带查询的对照全部符合预期。
连同 [cbo_enum_input]、[cbo_vacuum_input] 共 3 项通过。另两份 SQL 各通过 1 项，均无跳过。

| 分派 | 准入与执行证据 |
|---|---|
| 32、42、45、59 | 无查询建表、字面枚举、无表 VACUUM 和配置 SET 走原生。CTAS、查询枚举、表分析和查询变量赋值交给 CBO 选择输入。 |
| 33、38–41、43、46–48 | 索引、视图、序列、schema、宏、触发器、事务、ALTER 和 DROP 保持原生。action_ownership.test 用三行插入核对一次触发、唯一索引拒绝重复键、回滚及提交后的双表行数、视图计算、CTAS 后加列默认值和删除结果。 |
| 34、50–51、60、62 | session_ownership.test 验证临时 HTTP 密钥创建与删除、内存库挂载和卸载、仅复制模式时目标表为空、变量在源库卸载后保持值并可 RESET。仅本地临时对象。 |
| 44、49、52–54、64 | PRAGMA、LOAD、CONNECT、DISCONNECT、外部资源及更新扩展只验证绑定和原生准入。未执行外部资源、远程连接或扩展变更，不据此关闭集成验证。 |

两份 SQL 位于 test/optimizer/cbo/。这些证据限列出的动作和分支。CREATE INDEX 仍保留原生
index_template、冲突检查和依赖注册，扩展索引与外部回调另验。无表 VACUUM 和普通配置 SET
本批只断言准入，RESET 的执行对照使用会话变量。

### 第 63、64 项读取器过滤与投影下推（2026-12-22）

第 324 行对照中，原生禁用统计传播会保留 strlen 投影与扫描过滤，单独禁用过滤下推仍可消去
恒真比较。修复前开发 CBO 两者都保留。对直接 Projection → Filter → 无孩子 GET，
读取器提供列统计和表达式下推、投影包含启用对应下推的单列一元函数或转换时，
复用已有 StatisticsPropagator。已有传播路径不重复执行，新增路径按节点预留可选工作量。
原始列是否仍有冲突继续由读取器的收集器判断。无字符串函数、具体格式或谓词值特判。

Linux reldebug，dfdc4ece56e 与原并行工作区。test/optimizer/pushdown/cbo_reader_pushdown.test
新增已知非空串断言修复前失败，修复后通过，含多字节、NULL、空串和关闭统计传播。
[cbo_normalize] 与上述文件、scalar_function_pushdown.test、csv_type_pushdown.test 共 7 项通过。
后两份以开发 CBO 预算 300000 再跑，2 项整份通过，含原第 324 行。补充零预算保留外层
strlen 与结果的对照后，cbo_reader_pushdown.test 再通过。均零跳过。只证明直接输入及上述
SQL 路径，未计量加速或扩大跨连接动态过滤准入。

### 物化 CTE 的必需匹配与消费者限制（2026-12-22）

第 11、14、15 项。restrict_cte 依赖 Memo 输入过滤性质。单条件比较连接左侧直接读取 CTE，
SEMI 或上层过滤要求裸 MARK 为 TRUE 时，读取右侧列保证，沿用 FilterCombiner 的相等键传递
及 CTEFilterInfo 的安全检查和列重绑。MARK 同层独立的安全条件取交集，各消费者需求取并集。
存在不受限消费者就保留完整生产者。保证收集可能中断，成功构造读者后才计数。
保留原始候选、来源及可重复执行检查，未增加内联或强制选胜。

Linux reldebug，d8759d5bf7d 加本批修改及原并行工作区。开发 CBO 预算 300000，
test/optimizer/cte_semi_join_filter_transfer.test 首次失败从第 489 行推进到第 573 行，
合并同层条件后推进到第 579 行。第 579 行双消费者 OR 未选中，原文件未整份通过。
[cbo_match_restriction] 按原表数据、禁用 deliminator 和相同预算验证 Memo 有 OR 生产者候选；
未过滤的第二读者、NOT IN 或关闭 cte_filter_pusher 时无此候选。候选存在不证明应当选胜。
原文件此行后未计入开发模式通过数。cte_domain_join_filter.test 开发模式通过。

默认原文件和相邻 CTE 回归 12 项通过。cte_match_restriction.test、过滤性质、恢复、
压力和统计 37 项通过，含 NULL、列换序、可见标记、反连接、第二读取者和零预算。
最终同数据候选、已有生产者限制、聚合复用和 Q16 等 8 项通过。批次有重叠，均无跳过。

#### 双消费者 OR 选胜复核（2026-12-22）

沿用 364a7c47b8b 的 reldebug 库、[cbo_match_restriction] 的第一条查询、原始建数与会话设置。
用 OptimizePhysicalSelectionForTesting 遍历 GetOptimizationContext 的 cost_contexts。
同一根请求、阶段 1 中，原始和受限 CTE 分别有 28、26 条可执行记录，均可行且未剪枝。
两侧各一半带条件内存标记。按各自最低总成本比较，两个最低点均有带标记和不带标记的版本。

| 路径 | 生产者成本 | 消费端成本 | 总成本 | CPU 工作量 | 估计读 / 写字节 | 估计峰值字节 |
|---|---:|---:|---:|---:|---:|---:|
| 原始，胜者 | 11.021 | 116.440 | 140.504 | 140.343 | 573.714 / 88 | 262166.857 |
| 增加 OR | 99.043 | 44.772 | 148.023 | 147.943 | 309.714 / 17.6 | 262166.857 |

增加过滤后生产者估计从 11 行降至 2.2 行，实际按样本应保留 7 行。消耗差距来自额外求值与
下游节省的权衡。OR 的估计偏低，已经偏向受限路径。两种计划的估计和代价都不能当作实测，
第 579 行保留计划差异，不据此调整系数。单独运行原文件第 583 行至结尾，保留全部建数与设置，
开发配置下 6 个 EXPLAIN 及 7 个结果块通过。该副本不替代原文件整份通过。

## 窗口消除前的过滤基数

原生 JoinOrder 在 TopNWindowElimination 前给 FILTER 发布 10 万行估计，CBO 预处理缺失该步骤，
沿用窗口输入的 50 万行，导致小范围排名跨过原生 40 万行选择阈值。复用 RelationStatsExtractor
与已有窗口识别逻辑，在列生命周期分析前按预算补齐单谓词、单个无分区窗口、直接表扫描的缺失估计。
保留已有估计和原生决策阈值。禁用 join_order 或不运行消除时跳过，未扩展至复杂子树。

以 0c913c87c2b 加本次改动验证。native_window_rewrites.test 第 74 行先失败，修复后与
[cbo_normalize] 合计 5 项通过，覆盖前九名结果、较大排名范围和禁用 join_order。
开发 CBO 配置下 test/sql/optimizer/window_fusion.test 的限线程副本 1 项通过，仅改测试路径和
RESET threads 为 SET threads=2，保留全部断言。reldebug 单任务增量构建及定向测试最高 73°C。
此项关闭，后续按 S5 矩阵核对规则 38、41，不扩大计划形状比对。

## 共享规则入口与候选范围

2026-12-22，按 optimizer.cpp 的实际调用和开关核对历史序号及 65 个调用位置的新序号。
以下区分规则入口、可生成的候选和实际执行，不能从某一计划形状反推整项验收。

| 历史 → 当前 | 原生入口 | CBO 证据与缺口 |
|---|---|---|
| 38 → 43 | COMMON_SUBEXPRESSIONS | cse_optimizer.cpp 的 VisitOperator 只处理 Projection 和 Aggregate。native_rules.cpp 的 RegisterNativeCommonSubExpressionRules 对这两类复用 MayHaveCommonSubExpressions，以布局为依赖，排除 partitioned/auxiliary source。两类入口均已接入。求值安全、预算与内存证据见 [E1–E3](gporca_alignment_a5_6_expression_sharing.md)，不推断所有来源均可提取。 |
| 41 → 46 | COMMON_SUBPLAN | CommonSubplanOptimizer::Optimize 先归一连接过滤，再查找重复子树。CBO 对重复聚合有分支输出和聚合输出两种布局，支持集合及受支持的连接路径。memo.cpp 的 original_aggregate_path 以聚合为起点。连接作为两个聚合的父节点，不等于两个相同连接本身可共享。 |

尚需区分两类原生准入。CTEInlining::IsAggregateOrWindow 也接受窗口，另一路
CommonSubplanFinder::IsSelectiveMultiTablePlan 要求至少两个基表，估计输出至多 2048 行
或小于最大基表行数除以二。CBO 的上述两种聚合布局均不能直接证明无聚合的这两类共享。
下一步各取一个重复输入，对照原生、CBO 和显式物化，检查输出、扫描重复及资源收益。
原生准入条件只用于选对照。保留独立计划竞争、出现身份与预算检查，不按阈值强制物化。
[E4](gporca_alignment_a5_6_expression_sharing.md#自动共享与模式竞争) 的模式竞争及资源验收仍开放。

a51341c1e04 对应的 reldebug 增量构建运行下列标签共 19 项通过，零跳过，单 worker、最多两线程。
cbo_cse_client、cbo_shared_aggregate_client、cbo_shared_resume、cbo_shared_distinct_sets、
cbo_shared_union_distinct、cbo_shared_join_root、cbo_shared_properties、cbo_shared_publication。

### 无聚合共享的两组对照

9ce735d2c04，Linux reldebug shell SHA256
`df36e289d14217cd2945f2078884877330fd4f20034968dbf278956df960da1e`。
复用 baseline/run_baseline.py 的 run_cli、profiling_command、metric。每组独立内存库，
单线程，256MB，禁止自动加载和安装扩展，debug_cbo_budget=300000。建表和 ANALYZE 在查询外。

```sql
CREATE TABLE f AS SELECT i, i%10000 k FROM range(200000) t(i);
CREATE TABLE dim AS SELECT k,k%100 v FROM range(10000) t(k);
ANALYZE;
-- 两个独立的 Q
SELECT i, row_number() OVER (ORDER BY i DESC) AS x FROM f;
SELECT i,v AS x FROM f JOIN dim USING(k) WHERE v<2;
```

N 原生、A 开启 CBO 均执行 `SELECT count(*) n, sum(i*x)::BIGINT z FROM (FROM (Q) UNION ALL FROM (Q))`。
B 开启 CBO，前置 `WITH s AS MATERIALIZED (Q)`，两处 FROM 读取 s。每组 NAB 预热后 ABBA 两轮，
最后一次 N 只核对计划。逐次对照 Python 整数求和，窗口为 400000 行、2666666666600000，
连接为 8000 行、399804000，24 次均相符。仅核对这两个汇总值，未证明任意逐行等价。
[逐次 profile 摘要](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_shared_inputs.csv)中 A/B 各四次热态中位数如下。

| 输入 | 扫描行 A → B | 算子 CPU ms A → B | 查询 ms A → B | 峰值缓冲字节 A → B |
|---|---:|---:|---:|---:|
| 无分区排序窗口 | 400000 → 200000 | 24.09 → 13.83 | 31.62 → 18.10 | 11334656 → 7926240 |
| 选择性连接 | 420000 → 210000 | 1.45 → 0.98 | 66.56 → 42.81 | 13097792 → 8835504 |

A 有两次 WINDOW 或两次 HASH_JOIN。N、B 各一次，均为 DIRECT 和两个 CTE_SCAN，零 spill。
B 连接另有 FILTER，显式 CTE 会改变规划开销，不能把查询时间差全归给少一次连接。
本轮只定位重复工作，未做产品性能验收。优先处理窗口，复用 Memo 共享候选和消费位置证明，
先要求排序确定性，保留独立路径。多表连接随后复核来源、过滤和绑定映射。

### 重复排名窗口作为共享候选

在 c4d57b01319 加本次修改上复用 SharedScanProgress、SiblingOutputMatcher、位置证明和已有 CTE
成本竞争。只扩展整支共享，保留独立计划；聚合专用的上层映射遇到窗口即退出。
单个有序、无分区、无限额、无参数排序的 rank、dense_rank 对并列行给出相同排名。
row_number 还要求每个输入绑定均有直接整数排序键，确保可互换的行在输出载荷上也相同。
排序和输入检查可按预算暂停。保留原有来源、重复性、异常及易变性检查。
不推断一般函数依赖或其他窗口的共享安全性。

shared_ranking_window.test 第 23 行在旧版本出现两个 WINDOW。新版本与共享恢复、客户端、
发布测试 9 项通过。增加排序方向、NULL 和重复键后，与窗口改写、匹配、证明、中断及限额
测试 12 项通过，两批有重合。涵盖单独关闭规则、随机排序和未参与排序的载荷反例。

重算上表时按 CSV 的整数 run 3–10 取样，纠正原先按文件名排序误将第 10 次当成预热的问题。
显式窗口对照 CPU 降幅修正为 42.6%。新增 window_auto 组复用相同 SQL、数据和顺序，B 改为
CBO 自动选择，A 仅单独禁用 common_subplan，均不写显式 CTE。shell SHA256 为
`cfbcd1743230e8e6f7d1a9f2391a52a49eb16867348e25b8a67039ebfd1b0840`。
12 次汇总结果均相符。每次 A 有两个 WINDOW，B 和 N 各一个 WINDOW、两个 CTE_SCAN 和 DIRECT。
A → B 扫描 400000 → 200000 行，峰值缓冲 11334656 → 7926240 字节，零 spill，
热态算子 CPU 中位数 16.44 → 10.71 ms，查询 21.48 → 13.72 ms。该结果只覆盖上述输入，
未做全产品测量。下一项仍为选择性多表连接。

### 重复过滤连接与多表出现位置

S5 历史规则 41，53faaf9a024 加本轮修改。沿用 SharedScanProgress、SiblingOutputMatcher、
原组 CTE 竞争和 Memo::CollectEvaluationOccurrences。原先按一元链重建、只验证一个表，
首次允许连接后 Memo 仍因生产者含两个扫描拒绝。现按逆先序栈重建左右孩子，对照每个位置
的实际表身份，保留完整签名、输出槽和求值安全检查。首个被替换分支的扫描出现集合必须
等于生产者，其他消费者有同样扫描数，独立边完整保留，全树出现标识不可重复。布局排序
计入各扫描的工作量并支持预算恢复。仅在整支共享中接纳含显式过滤的普通 INNER 比较连接，
继续排除动态、采样、已合并或自带表过滤的扫描。未扩大外连接、无过滤连接或跨查询共享。

复用上节连接 SQL，A 为 CBO 禁用 common_subplan，B 为自动选择。原型 join_auto 在 20 万行
上减少一次连接，但 profile 查询中位数 65.56 → 72.33 ms。为区分执行节省和规划开销，
用 a5_6_cse_client_v1/run.py 的 Client、SETTINGS 同进程关闭 profile，固定维表 1 万行，
每规模单独建库，单线程 256MB，预算 300000，ABBA 预热一轮再测四轮。每次验证类型、行数与
加权和。令 m 为事实表行数除以 100，期望 4m、m × (100 × (m − 1) + 2)。
[逐次客户端结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_shared_join_client.csv) 的墙钟中位数如下。

| 事实表行数 | 原型 A → B ms | 最终 A → B ms |
|---|---:|---:|
| 20 万 | 82.54 → 89.03 | 81.08 → 81.61 |
| 200 万 | 92.31 → 96.52 | 93.97 → 92.84 |
| 800 万 | 134.12 → 119.89 | 131.46 → 117.22 |

搜索门槛采用本次有收益的保守规模，冻结扫描估计之和乘以减少的分支数至少 800 万行才
继续生成多扫描候选，未知时放弃。此值是当前规划开销下的经验门槛，不证明普遍盈亏点。
20 万行最终 A、B 区间 79.89–81.42、80.36–84.04 ms，差异仍有噪声，未认定提速。
[profile 的 join_admitted](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_shared_inputs.csv) 使用 800 万行，
热态 run 3–10。A → B 扫描 1602 万 → 801 万，HASH_JOIN 两次 → 一次，两个 CTE_SCAN
直接分发，算子 CPU 44.04 → 24.64 ms，峰值 162519872 → 158257584 字节，均零 spill。
原生对照仅核对结果和计划。该组支持限定域准入，未涵盖高并发和不同列宽。
只有产品样本揭示误判或规划开销发生实质变化才重新校准。

最终 reldebug shell 和 libduckdb.so 的 SHA256 分别为
`044ee1dd9cca80894b9810416b08fac721dac1675e6661fe14cfb49680bad1c8`、
`ae1b2d157b6a9d346cd14386bf54e85292ce5413ee3853cf38543ce5edda1655`。
shared_selective_join.test 覆盖小输入、右表替换、过滤差异、三表重复与 NULL、关闭规则。
与共享布局、恢复、发布等定向 23 项及相邻 20 项通过，零跳过，两批有重合。

### 本地动作执行及失败清理

补齐[原生动作准入与副作用](#原生动作准入与副作用2026-12-22)中的本地执行证据。
c6f1568f131 的 reldebug，新增 test/optimizer/cbo/local_action_effects.test 在普通及
warnings_as_errors 下各通过 1 项。开发 CBO 配置下 test/sql/vacuum/test_analyze.test
与 test/sql/table_function/create_external_resource.test 共 2 项通过，均零跳过。

- 44、45、59、60 通过 current_setting、NULL 排序和原表行数检查 PRAGMA、无表 VACUUM、
  SET 及 RESET。第 45 项还保留原生表统计测试。
- 52–54 对已挂载的本地库、缺失库和无连接 DISCONNECT 验证拒绝后仍可查询。
  复用原生测试的宏回调和 ExternalResource 日志。创建、拒绝重名、销毁、拒绝重复销毁后，
  注册表由一条变为空，成功销毁日志恰好一条。相邻原例另核对两次独立调用、超时和失败清理。
- 49、64 只在测试目录请求不存在的扩展，核对 LOAD、指定名称 UPDATE EXTENSIONS 的错误与
  后续查询。未发起网络连接、安装或更新。远程会话成功路径和真实扩展更新仍需集成环境验证。

### 范围与不等比较的表达式键

#6，8f798739644 加本轮修改。原测试扩展在单、双范围计算键直接搜索时无胜者，
客户端原生对照能执行但 CBO 未构造预期算法。复用 NativePhysicalPlanBuilder 的共用准入、
ExpressionBarrier 检查、原生列绑定及现有三种物理构造。复用 NativeScalarWalk 的左右键
节点数，初始与选定孩子均以各侧本地行数计价。哈希剩余条件按匹配对计价的逻辑不变。

- 嵌套循环允许安全的范围表达式，单条件也支持 <> 和 IS DISTINCT FROM。分段归并只新增
  单条件计算键，IEJoin 只新增双条件范围计算键。PhysicalRangeJoin 会重新排列条件，
  未将每匹配对计算的尾部表达式当作输入键。现有纯列多条件候选保留。
- 原 test/sql/join/semianti/nested_loop_semi_anti_interval.test 第 83 行在准备后失败。
  直接检查准备前后算子，发现相关 EXISTS 的过滤和叉积被改写为 INNER 比较连接，
  两侧为 normalized_interval(k)，<> 缺少实现。改后整份通过，原查询为 20、240。
- cbo_plan_selection.cpp 验证两种规模、剪枝开关、定价及实际选中算法。FULL 嵌套循环
  核对三类比较，分段归并及 IEJoin 对照 INNER、LEFT、FULL 和 NULL 的两次执行结果。
  可能抛错的窄化转换、易变表达式及屏障保留拒绝。未扩展 MARK、Delim、ASOF 或 OR 拆分。

Linux reldebug 单任务，最高采样 79°C。最终定向 C++ 9 项、相邻 C++ 15 项、开发 CBO
原文件 7 份通过，零跳过。iejoin_issue_6861.test:37、test_complex_range_join.test:430
仍保留原计划断言失败，分别期望 IE_JOIN 和 PIECEWISE_MERGE_JOIN。仅移除这两份文件
中 3、1 个 EXPLAIN 块的临时副本均通过，保留 4、14 个结果查询。未按计划文本调权。

### 单条件标量 MARK 的计算键

#6，18a0655b388 加本轮修改。Binder 在非相关量词比较中把左表达式与右列的类型转换
放入 MARK 条件。原先 sign(i)::INTEGER IN、<> ANY 和 INTEGER IN (SMALLINT) 均在
0、300000 两档预算前的 ShouldOptimize 检查失败。沿用比较键准入与按侧计价，只开放
单条件、无相关分组元数据、非嵌套结果的安全计算键。相关分组、行比较及多条件计算键
继续保留各自的 UNKNOWN 处理边界。未修改原生执行器和量词转换规则。

[cbo_mark_keys] 以空集、全 NULL、重复值含 NULL 和去掉 NULL 后的四种右表状态，
对照 IN、<> ANY、>= ALL、隐式转换及 NULLIF NOT IN。两档预算共 40 组直接准入、
固定构造与原生结果比较。ALL 可以在绑定时降层，不由 SQL 形式推断物理算法。
另以两侧 NULLIF 和 128 行输入固定分段归并 MARK，逐行对照标记和原始载荷。
Linux reldebug 单任务最高采样 74°C。定向与相邻 C++ 共 17 项通过，开发 CBO 下
test/sql/subquery/any_all 的 test_scalar_any_all、test_uncorrelated_any_subquery、
test_uncorrelated_all_subquery、test_scalar_in、test_simple_not_in、
test_multi_column_mark_join_nulls 六份原文件通过，零跳过。

### 相关 MARK 的标量等值键

#6 延续单条件 MARK。仅核对相关 IN / NOT IN 的最后一个标量等值条件，保留前缀分组键、
类型、表达式屏障和重复消除列检查。复用原生哈希连接的每组总数和非空数以及已有两侧
计算键定价。先在零和正常预算验证是否实际被拒绝，再与原生逐行比较空组、全 NULL、
混合和重复值。复验现有 MARK、Delim 和 any_all 相关 SQL。没有准入差异则停止。

5e0ffe72415 加本次改动及原并行工作区。原先 sign、NULLIF、整数与 SMALLINT 隐式转换
三类查询在预算 0 和 300000 下均被 ShouldOptimize 拒绝。现在仅在 MARK 元数据标记的
分组键之后允许最后一个等值计算键，沿用 HASH_JOIN 与 DELIM_HASH_JOIN。六组固定构造及
结果对照通过，含 NULL 分组列、NULL 探测、无候选及重复命中。Linux reldebug 串行构建，
最高采样 73°C。cbo_correlated_mark_keys、cbo_mark_keys、cbo_delim、cbo_mark_constant、
cbo_mark_filter、cbo_shared_mark_root 共 13 项通过，零跳过。

开发配置 test/sql/subquery/any_all 下 test_correlated_any_all、test_correlated_cte_in、
test_correlated_in_left_join_mark、test_correlated_tuple_in、test_multi_column_mark_join_nulls
均通过。test_correlated_mark_row_identity.test 默认通过，开发配置第 40 行在
explain_sql_strict 下报告聚合参数未保留。修改前 749c0d48ae36 和当前 shell 均复现，
关闭严格导出验证时两版第 40 行结果均与原文件一致。六份开发配置合计 5 通过、1 失败、
零跳过。保留严格 SQL 导出缺陷，后续沿选中树转逻辑视图的路径定位。

### 严格 SQL 导出的有序聚合

1c302ee7ec3 和原并行工作区。ordered_aggregate_export.test 第 17 行仅含单表 list 和两个排序键，
原版本同样报聚合参数未保留。PrepareAggregateCost 按物理实现绑定排序包装，
BindSortedAggregate 可以把排序键追加为参数并清空 ORDER BY。复用已经按选中孩子重绑的
逻辑快照，仅执行抽取安装物理聚合程序。SQL 导出和逻辑检查均保留逻辑参数。
复验最小例、分组和 FILTER、同参数排序、聚合重写、语句入口、客户端与原行身份 MARK。
涉及抽取公共头，按 Ninja 真实依赖串行更新 shell 和测试扩展，核查对象及编译参数。

NativeSelectionPurpose 从语句入口传到抽取器，EXPLAIN (SQL) 的子树和 OptimizeLogicalForInspection
沿用逻辑表达式。普通执行、EXPLAIN ANALYZE 和固定树测试仍安装已定价的执行程序。
未改 SQL 导出器、原生排序聚合、搜索空间或成本。Linux reldebug 单路更新 15 个依赖对象，
逐个核对 Ninja 头依赖、对象时间晚于引用头及 C++17 命令，最高采样 80°C。

ordered_aggregate_export、native_aggregate_rewrites 两份 SQL 通过。cbo_a5_sorted_preparation、
cbo_direct_statement、cbo_client、cbo_correlated_mark_keys 共 35 项通过。
原 test_correlated_mark_row_identity.test 在开发 CBO 预算 300000 下整份通过，含严格导出、
序列化、外部执行开关及跨块重复匹配。三批均零跳过。上一节第 40 行失败已修复。

### 第 33、49 项本地扩展加载与索引注册

4dda81fa0dc，Linux reldebug 串行重链 test/extension/loadable_extension_demo.duckdb_extension。
使用 original_cbo_config.json（debug_enable_cbo=true，预算 300000），下列原例两批 2+1 份通过，
零跳过。补充[本地动作执行及失败清理](#本地动作执行及失败清理)中缺少的成功路径。

- test/sql/extensions/load_use_extension_one_query.test 在同一 SQL 串中先 LOAD 再解析新语法，
  得到三行 QUACK，二次 LOAD 也成功。
- test/sql/index/duckdb_index_types.test 核对加载前只有内置 ART，加载后 DEMO_INDEX 的注册者为
  loadable_extension_demo。建索引后插入 100 行，等值条件命中一行。该类型复用 ART 构建回调，
  此例不证明查询使用索引扫描，也未覆盖自定义 create_plan。
- test/extension/test_extensible_filter.test 的 RowIdOptimizerExtension 改写 rowid_test_table 扫描。
  结果只含 3、4、5、7、9，优化计划包含 rowid_filter。HasOptimizerCallbacks 在搜索前拒绝接管，
  保留扩展优化回调。此项验证原生交付，不能据此关闭第 65 项 LogicalExtensionOperator 的物理构造。

只加载仓库内测试扩展。未安装或更新扩展，未触发远程会话。

### 第 65 项扩展算子物理构造

d95f0d7bf2b 加 test/optimizer/cbo_optimizer.cpp 的 [cbo_extension_operator]。
不注册优化器回调，先验证带投影的 range 查询能进入 CBO，再分别把单输入扩展放在根或投影下。
ShouldOptimize 和 CanOptimize 均拒绝整树，检查期间没有调用扩展构造。通过
PhysicalPlanGenerator::Plan 的 LOGICAL_EXTENSION_OPERATOR 分派调用扩展 CreatePlan，
由扩展构造孩子。将返回的物理树装入同类型的预处理语句，两次执行均得到 5、6、7，
构造计数始终为一。另在构造完孩子后抛错，原错误向上传递一次，回滚后连接仍能查询。

Linux reldebug 单路更新测试包，[cbo_extension_operator]、[cbo_optimizer]、[cbo_client]
共 60 项通过，零跳过。此例覆盖能力检查和原生物理分派，未通过解析插件注入 SQL。
CBO 局部变换中的 NativeFragmentInput 同样使用扩展枚举，但只表示已知输入占位，
不能据此接管任意扩展算子的绑定、成本或构造。

### 第 36、37 项后续语句与连接上的条件聚合

c484e65b1d5，开发配置预算 300000。为查明[原例分类](#第-3637-项原例分类)中的后续范围，
在测试目录外保留原文件顺序、设置、循环和标签，三份临时副本仅去掉 EXPLAIN 块，
分别保留 51、27、9 个 query 块，全部通过。另三份副本各只去掉首个未通过的计划断言。
guards 和 remove_redundant_order_keys 的后续断言通过，case_to_filter_aggregate.test:582
未出现 Join 下的 EXPORT_STATE 和 CASE。原文件不改。

原生 PartialAggregatePushdown 在 RewriteCaseToFilter 前运行，拒绝已经带 FILTER 的聚合。
CBO 在进入 Memo 前改写 CASE，阻止 single_side_aggregate_pushdown 匹配。新增 [cbo_case_join]
在改前无法从同一原始表达式生成两类候选。对无输入保序要求的分组聚合直接位于两扫描比较连接
上方的形态，启用部分聚合下推时延后 CASE 改写。原始表达式仍可选，原有下推规则与新增的
conditional_join_aggregate_filter 使用相同连接模式独立发出候选。后者复用原生改写器，
不依赖片段外统计，保留 DISTINCT 保护。首次验证发现辅助计数改变列数，捕获前须重新解析类型。

验证两种抽取树在重复维表键、NULL、未匹配事实行下得到 (1,40,20)、(2,0,0)，再次探索版本不变。
关闭 CASE 改写只生成部分聚合，关闭部分聚合则保留入口 FILTER 改写。原例第 582、590 行在
仅去掉第 412 行断言的临时副本通过。未调成本或指定胜者，不推断执行收益。

Linux reldebug 单任务构建最高采样 79°C。Ninja 依赖显示公共头对应 optimizer、optimizer_cbo、
test_cbo_native_rules 三个 unity 对象，编译命令均为 C++17，时间戳均晚于头。最终 C++ 1+9 项、
开发配置 native_aggregate_rewrites、rule_semantics 及条件聚合 distinct_filter、exactness、
statistics 五份通过。两份条件聚合后续副本复验通过。默认配置三份原文件通过，
开发配置原文件仍分别失败于 412、176、179 行，均无跳过。副本不代替原文件验收。

### 第 35 项外连接非保留侧计数

035e63d69f4 加本轮修改。原生 TryOwnerOuterCountPushdown 支持按保留侧等值键分组，
在另一侧预先 COUNT。原 CBO 单侧规则只调用 TryPushdownAggregate，后者要求聚合侧被保留。
[cbo_outer_count] 改前 LEFT、RIGHT 各两种 COUNT 均无候选。

复用 single_side_aggregate_pushdown 的绑定、冻结片段及现有入口检查。原生路径保留已观测键域、
压缩比和连接保留率判断。CBO 在同一片段尝试外连接计数和普通单侧下推，前者不按收益阈值
排除候选，也不向下层聚合填入原生启发式估值。先绑定上层 SUM 再转移孩子所有权，
绑定失败时普通单侧规则仍读取原树。保留原生单键、单聚合及直接列限制。

下层按非保留侧键计数，上层 SUM 保留重复键的重数。未匹配时 COUNT(*) 补 1，COUNT(列) 补 0。
两种方向各执行两种生成树，覆盖全 NULL 值、空匹配、重复及 NULL 保留键。产品搜索检查候选存在，
准备语句各执行两次。DISTINCT、FILTER、保留侧计数、SUM 和禁用开关均未生成此方案。

Linux reldebug，最高采样 79°C。Ninja 中 partial_aggregate_pushdown.hpp 对应 optimizer、
optimizer_cbo 和 test_cbo_aggregate 三个 unity 对象，命令均为 C++17，时间戳均晚于头。
定向 C++ 5+4 项通过。默认配置 partial_aggregate_pushdown.test 和
partial_aggregate_pushdown_throwing_argument.test 整份通过。开发配置预算 300000 单独执行
前者第 1142–1370 行原文，含高重复键、稀疏键、关闭规则和结果对照，全部通过，均无跳过。
该段不证明开发配置整份通过。双侧预聚合及投影融合仍需分别核对。

### 第 35 项双侧预聚合与重复次数

9059b74e836 加本轮修改。原生 TryDoubleEagerPushdown 可在 INNER 等值连接两侧按键聚合，
分别保留计数与状态，连接后按另一侧计数合并状态。改前 [cbo_double_eager] 的两侧度量查询
结果正确，但搜索未生成双参数 combine_aggr。新增 double_eager_aggregate_pushdown 绑定聚合和
比较连接，两个输入以组布局引用。沿用原生状态构造、溢出限制及 CBO 的作用域、易变和错误检查。
原生入口继续按键域和压缩比筛选。CBO 不给两层输入或新连接写入启发式行数，由统计和成本路径定价。

单侧度量原例现在有原始、单侧、双侧三个根，只保留两个扫描。再次探索版本不变，两个候选分别抽取
执行，含 NULL 的结果一致。两侧度量原例用 2 × 3 和 1 × 1 的匹配检查总数、两侧和与非空计数，
客户端重复执行两次。另查 DISTINCT、FILTER、跨侧表达式、HUGEINT 求和、外连接和禁用规则。
Linux reldebug，最高采样 79°C。partial_aggregate_pushdown.hpp 对应三个 Ninja 依赖对象均以
C++17 编译且晚于头。定向 9 项和相邻 8 项 C++ 通过，含原预算两种剪枝的 Q16。默认配置
partial_aggregate_pushdown 与 partial_aggregate_pushdown_throwing_argument 两份通过，均无跳过。

开发配置单独执行 partial_aggregate_pushdown.test 第 453–706、725–1141 行，
第 508 行 EXPLAIN 仍未选中 combine_aggr。临时副本仅移除这两段的 15 个 EXPLAIN 块，
28 个结果查询通过，含状态重数、多键、浮点容差与类型对照。不能据此认定每条均选中双侧方案。
第 707–724 行预期输出合计 98 亿次匹配，开发配置待确认选胜后再执行。

第 508 行计划先连 de_b、de_a，两表各 5000 行，每键各 100 行，实际应为 50 × 100 × 100 行，
估算只有 5000。RelationStatisticsHelper 的普通内连接路径在 relation_statistics_operator.cpp
取 max(left,right)。后续先核对可用键域、两侧方向及上限，比较有无放大时的估算和选胜，
不按 EXPLAIN 调权。此处尚未证明估算是唯一原因。

### 第 35 项重复键估算的边界

普通内连接的局部统计没有 JoinOrderOptimizer 的整个连接图。复用 RelationStats 的 total_domain、
CardinalityValue、StatisticsPropagator 的值域比较与 HyperLogLog 的误差率，在投影子列和缩放
列表统计之前，单个直接等值键按两侧行数乘积除以较大完整域估计。仅两侧均有观测域、无 NULL、
未证明互斥且考虑 HLL 误差后仍有重复时放大。同一对绑定的重复等式只计一次。不同绑定的额外
条件仍走原路径。保留独立的最大行数推导，点估计不证明键覆盖或唯一性。

开发配置预算 300000。50 键、两侧各 5000 行的连接，预期 500000，修改前 5000，修改后
EXPLAIN 为 555555（观测域 45）。首次直接用 HLL 时唯一侧对照误升至 5556，加入误差保护后
回到 5000。重复相同条件、真正的复合键、互斥范围和含 NULL 对照由 cbo_join_multiplicity
固定。Linux reldebug 最终构建峰值采样 75°C，定向 5 项及相邻 5 项 C++、默认两份
partial_aggregate_pushdown SQL 通过，无跳过。覆盖快照、原预算 Q16、原生独立连接统计和聚合候选。

开发配置原文件 453–515 行仍在 508 失败。只处理一个条件时计划换成重复同一等式，处理重复
等式后改为先连 de_a 与 de_dim，再以两个等式连接 de_b，顶层仍估 5000。707–724 行单独
EXPLAIN 也先连维表，顶层估 140000，未选预聚合，未执行大计数。此处关闭局部估算实验。
后续 #5/#6 需从已选孩子的等价键证明及聚合输入形状核对，不能仅凭同名列合并或调整成本权重。

### 第 27 项 IN 改写后的过滤 MARK

cbo_in_list 增查 SEMI 后先失败。第 17 项 InClauseRewriter 生成单列字面量 VALUES，
NativeFilterProperties::BuildRewriteSafety 的过滤区域模式没有 EXPRESSION_GET，导致已有
filter_mark_join 不能继续匹配。现仅在不透明组安全检查中识别 Dummy Scan 上的单列常量，
沿用局部表达式检查和孩子安全检查。逐行计费，暂停保留行位置，换成员清零。未扩大过滤区域展开。

正向 IN 可见 MARK、SEMI，关闭 mark_join_simplifier 只保留 MARK，关闭 in_clause 两者均无。
含 NULL 的 NOT IN 没有 ANTI，固定执行返回零行。cbo_safety_resume 复用原生 IN 改写产物，
将末行替换为易变表达式作反例。单步停止、异常、连续检查的工作量相同。Linux reldebug
最终定向 15 项通过，零跳过，含原预算 Q16 和 Delim 相邻回归。未推断 Delim 消除后的 MARK 命中。

开发配置 constant_mark_join.test 通过。test_try_in_clause.test 第 76 行仍选标量过滤，保留
既有计划差异。correlated_subquery_in_list_null.test 第 48 行在 Memo 前的二次准入报错。
默认配置两份均通过。分别禁用 in_clause 或 mark_join_simplifier 仍报错，单独关闭
filter_pushdown 或 cte_filter_pusher 均使整份通过。下一步定位输入准备生成的不支持形态。

### 相关域下推后的混合哈希键

第 27 项相邻回归 correlated_subquery_in_list_null.test 第 48 行初始 ShouldOptimize 成功。
NormalizeInput 后逐节点检查，内连接同时带 b IS NOT DISTINCT FROM b 和
b != (1 IN (SUBQUERY, 2))。逻辑快照合法，物理 HasImplementation 返回 false。
原 SupportsExpressionKey 只允许单条件嵌套循环的不等表达式，无法与等值哈希键共存。

PhysicalHashJoin 将比较键的左右表达式分别交给 probe_executor 和 join_key_executor，
physical_candidate.cpp 已分别按两侧键节点估价。普通 HASH_JOIN 现在允许同类型的计算型
不等、空值安全不等和四种范围比较，仍要求至少一个等值键，保留 ExpressionBarrier 对抛错、
易变、子查询和显式屏障的检查。未放宽 MARK、Delim 或递归探测。没有增加新的改写或执行器。

cbo_mixed_hash_keys 验证原相关查询及六种混合比较，固定执行包含 HASH_JOIN，逐行与原生结果一致。
左右均计算 sign，数据含重复分组、NULL 分组和 NULL 度量。开发配置预算 300000 下原 SQL 文件全过。
Linux reldebug 单任务构建最高采样 77°C。定向及相邻 C++ 10 项通过，含范围比较、MARK、
受限 CTE、IN 列表与 Q16 原预算，零跳过。

### 第 27 项 Delim 消除后的存在性判断

原生 Deliminator 清除 duplicate_eliminated_columns 并保留 mark_types。原 filter_mark_join
拒绝所有带 mark_types 的输入，导致 cbo_delim_mark 在两种方向均只找到普通 MARK。
沿用 ExistenceDomainUse::MatchRecovery 对相关键数量的判断，仅在全部条件均为相关键时
允许已有 MarkJoinSimplifier 继续证明。未消除的 Delim、不透明输入的未知非空性以及带额外比较的
量化 MARK 仍受保护。原始候选保留。

- delim_join_as_cte=false 时，重复键及 NULL 输入上 EXISTS 与 NOT EXISTS 各有 SEMI 和 ANTI
  参与竞争。分别关闭 deliminator 或 mark_join_simplifier，前者不再产生普通 MARK，后者只保留
  普通 MARK。六组固定胜者分别返回两行 1 或 2、NULL。相关 NOT IN 的非空组只有 NULL，
  空组仍通过，未产生 ANTI。定向与相邻 13 项通过，零跳过，含 Q16。Linux reldebug 峰值采样 81°C。
- 开发配置预算 300000，test_correlated_exists 与 test_correlated_exists_with_derived_table 通过。
  mark_join_simplifier.test 第 24 行已选 SEMI，条件保留 IS NOT DISTINCT FROM，未满足普通等号断言。
  mark_join_binding_locality.test 第 46 行外层仍为 MARK。两个文件后续断言未计入通过。
  不透明输入没有可直接使用的非空证明，不能按计划文本替换比较。未扩大绑定枚举。

### 第 35 项放大连接的阶段调度

270cd5d537c 后对第 707–724 行的同形输入检查物理成本记录，未执行原始大连接。
初始连接已估到 9800000000 行，但默认完整探索用满 37500 个单位，最终定价只看到一个逻辑
聚合成员。另一连接顺序有不同绑定的两个等式，仅估 140000 行。仅修正单键统计不能保证探索到聚合。
同一 300000 预算下，显式先探索聚合再定价、以及在两者之间开放全部规则两组均选出三个
聚合节点（左右各一下层，另有上层）。原顺序仅一个节点。

复用分组 MARK 的聚合阶段和最终 Memo 重新定价。仅默认策略下原本分阶段搜索的分组内连接图，
当保底计划的一元路径中首个分组聚合直接消费哈希连接，且已知估计输出超过两侧行数时，
在原完整探索前给聚合规则最多八分之一的查询额度。完整探索仍用八分之一，原复用路径仍用一半。
同一查询预算计费，显式策略、关闭部分聚合和未证明放大的普通连接不因本改动新增阶段。
没有指定赢家，没有改成本权重。不同绑定多等式低估仍归 #5，未由本次阶段调度解决。

Linux reldebug 单任务构建最高采样 77°C。cbo_large_multiplicity 在执行前要求固定树至少三个
分组聚合，结果为两个 4900000000。含普通三表定价、分组内存、显式策略、复用、双侧候选和原预算
Q16 共 11 项通过。另以两线程上限、开发配置 300000 检查 EXPLAIN，两例均为左右预聚合及
双参数 combine_aggr。原 partial_aggregate_pushdown.test 第 453–515、707–724 行各自原文运行，
两段均通过，零跳过。关闭第 508 行和大计数，未外推至整份文件或其他投影形状。

### 第 39 至 46 项联合复核

2026-12-22，aff9cb09779 所在工作区。按 optimizer.cpp 的 RunBuiltInOptimizers 调用顺序编号，
与物理分派序号分开。历史 38、41 对应此处 43、46。

| 调用位置 | 实际入口与复核范围 | 尚未证明的部分 |
|---|---|---|
| 39–41 | NativeRuleAdapter 在嵌套投影和可消除连接同时存在时按预算裁列，只有消除成功才再裁一次。Memo 另有局部裁列规则。 | 后续五份原例已通过，见第 39 至 41 项复盘。 |
| 42 | NativeRuleAdapter 在有多个分组键、非裸聚合根且无写入 CTE 时按预算复用 RemoveDuplicateGroups。 | 独立开关和原始文件已通过，见第 42 项复核。 |
| 43、44 | 公共表达式复用与列生命周期分别依赖绑定布局和局部分析，测试覆盖客户端、子树和预算。 | 保留分区及辅助来源限制，窗口后处理的全域布局另验。 |
| 45 | 普通 INNER 走连接图，CreateJoinOrientationRule 另处理左侧递归读取及受支持的外连接、SEMI 和 ANTI。 | 含任意条件、Delim、MARK 和可能抛错的比较键不从此规则推断可换向。 |
| 46 | 核对窗口和带连接的共享聚合，包括未匹配及 NULL 安全连接行。 | 独立与共享方案的资源准入仍按 #4、#9 验收。 |

Linux reldebug 串行核对构建，单 worker、最多两线程、零重试。以下标签并集 35 项通过，
零跳过，测试用时 50 秒。保留原始 SQL 断言，未用本批替代独立提交树验证。

- cbo_elimination、cbo_prune_join、cbo_a58_unused_aggregate_policy、cbo_column_lifetime
- cbo_cse_client、cbo_left_recursive_key、cbo_shared_join_root、cbo_shared_window、cbo_join_rules

### 嵌套投影的窗口输出与副作用

2026-12-22，f68476b7566 上复现。取 unused_window_columns.test 第 60–62 行建表和第 198 行至末尾。
默认配置通过，开发 CBO 预算 300000 在 count(*) 读取含未用 ntile(0) 的子查询时报参数错误。
无过滤时不会触发窗口消除前的裁列，未使用的表达式进入了执行器。

在 NativeRuleAdapter 的既有遍历识别直接读取窗口的嵌套投影。沿用入 Memo 前的
RemoveUnusedColumns 和必需工作计量，遵守 UNUSED_COLUMNS 开关，排除写入 CTE。
窗口表达式自身的易变性、绑定压缩及子投影需求仍由原生裁列器处理。没有新增规则或依赖。
首版用全树同时存在嵌套投影和窗口作条件，导致固定分区 UNION 在重审时被拒绝，已撤回该条件。

最终 Linux reldebug 串行增量构建，单 worker、最多两线程，最高采样 75°C。分区窗口、输入布局、
列生命周期、共享、规范化、连接及聚合裁列共 20 项通过。warnings_as_errors 下
native_window_rewrites.test 与 shared_ranking_window.test 均通过。新增的预算 0 和 300000
对照验证未使用的 ntile 不抛错、同层 nextval 恰好执行三次，读取 ntile 或禁用裁列时保留错误。
开发配置的原始片段与完整 unused_window_columns.test 均通过，片段不重复计数。各批零跳过。
仅关闭该执行错误，其他算子的未读输出及写入 CTE 不从该结果推断。

### 四份裁列原例的结果与计划分离

93fda4b9e1b。为确认首个计划断言之后的结果和副作用，在独立临时目录按 SQLLogicTest
语句边界仅去掉 EXPLAIN 块，保留初始化、循环、结果标签、哈希和序列断言。原文件未改。

| test/optimizer/unused_columns 下的文件 | 临时移除的计划断言 | 保留的 query 块（循环展开前） |
|---|---:|---:|
| cte_unused_columns.test | 4 | 1 |
| deliver_child_columns.test | 7 | 8 |
| distinct_on_projection_pushdown.test | 1 | 2 |
| unnest_unused_columns.test | 14 | 50 |

默认和开发 CBO 预算 300000 各 4 份通过，零跳过，含多消费者 CTE、表和 Parquet 的嵌套字段、
DISTINCT ON 结果与 UNNEST 易变表达式次数。仅排除本组已检查的结果差异。原文件第 19、32、36、12 行
计划门及后续计划断言仍保留，未由诊断副本替代。后续按列需求和实际读取量归因。

### 嵌套投影的 UNNEST 输出与求值

2026-12-23。在 f7b7b0fd8ac 独立树叠加已验收的扫描提示、AVG、VALUES 和投影测试改动。
开发 CBO 下原 unnest_unused_columns.test 第 12 行仍出现两个 list_value，
新增 unnest.test 第 113 行在预算 0 只读取 x 时对未读的 y 执行了非法转换。
NativeRuleAdapter 复用嵌套投影直接读取窗口时的必需裁列，扩展到直接读取 UNNEST。
沿用 UNUSED_COLUMNS、写入 CTE 排除和必需工作计量。列表长度和易变性由原生
MarkRequiredUnnestExpressions 判断，保留决定行数的最长列表、未知长度和易变调用。

仅新增上述测试和适配器变更，核对 33692 个跟踪文件后串行增量构建，最高采样 78°C。
开发 CBO 预算 300000 运行原 unnest_unused_columns.test（含 14 个计划断言）、
cbo/unnest.test 和 test/optimizer/unused_window_columns.test，3 项通过。
新增用例在 0 和 300000 两档验证只读 x 返回四行，读取 y 仍抛转换错误。
cbo_unnest、cbo_a5_unnest_source、cbo_column_lifetime 及 native_window_rewrites.test
共 7 项通过。各批零跳过。关闭四份原例中的 UNNEST，另三份仍开放。

### 多读取端、字段和有序聚合裁列

2026-12-23。延续上一节的独立树，开发 CBO 预算 300000，原文件
cte_unused_columns:19、deliver_child_columns:32、distinct_on_projection_pushdown:36
均重新复现。生产端仍保留 col1 至 col5，字段在整列扫描后提取，有序去重保留未读载荷。

NativeRuleAdapter 在原遍历中识别多列物化 CTE、嵌套投影的 STRUCT 输出、
含排序修饰的多聚合输出。绑定器已将有序 DISTINCT ON 转为按键分组及带排序的 first。
沿用 RemoveUnusedColumns 统一合并各消费者需求、向扫描传递字段、压缩聚合输出和重映射引用。
保留共享聚合输入保护、写入 CTE 排除、UNUSED_COLUMNS 开关与必需工作计量。
未更改 Memo 备选规则或成本权重。

叠加适配器后，三份原文件全通过，含表与 Parquet 两种来源。另测固定交付、分组读取、
递归 CTE、窗口、UNNEST、列生命周期及未用聚合策略等 29 项。补充 native_unused_aggregate.test
覆盖两读取端分别消费首尾两列，在预算 0 和 300000 下跳过中间列非法转换，序列只调用三次。
禁用裁列仍报转换错误。该文件与参数、共享安全、聚合复用、取消与绑定布局等 25 项通过。
三批选集去重 56 项，0 跳过。独立树各次核对 33692 个文件，串行构建与运行最高采样 75°C。
关闭四份裁列原例。未推断所有 CTE 模式均获准入，也未测量端到端耗时收益。

### 第 39 至 41 项重复不敏感连接消除

2026-12-23。独立增量树沿用上一节和两次 MARK 修复。普通 IN、去相关 NOT EXISTS
分别在第 92、257 行通过后，第 1271 行的 OR 仍读取 SINGLE 的右列。
NativeRuleAdapter 复用原有过滤器下穿投影检查。输入为 SINGLE、允许连接消除、
启用统计传播、无写入 CTE 且预留额外遍历预算成功时，在第一次连接消除前调用
FilterStatisticsOptimizer。其原生多绑定及全 NULL 资格和 Delim 限制保留。
本次仅消费过滤器简化后的列需求，不启动额外过滤下推。JoinElimination 仍须证明
未读且最多一匹配，不能仅凭 OR 恒真删除 SINGLE。

独立树各次复核 33692 文件，Linux 串行增量构建最高采样 77°C，单 worker、两线程上限。
开发配置 300000 下 join_elimination_duplicate_insensitive.test 整份通过，未修改原断言。
唯一键消除、标量子查询、抛错及相关 MARK 等 7 项通过。join_types、selected_join_filters、
predicate_equivalence、volatile_filter_join 共 4 项通过。各批零跳过。
新增 join_types 对照检查开启时消除查找、分别关闭统计传播或连接消除时保留，
重复键的标量子查询仍报告多行错误。关闭该文件原门，不外推到共享准入或全产品回归。

### 第 35 项等价键估算复核（2026-12-23）

固定连接顺序，原计划三种写法均估 5000、实际 500000。原生局部估算只能识别
相同绑定。复用 JoinEqualityGroups，在所选输入的 NativeStatisticsView 内保存等价组，
快照比较及散列包含组号。各子输入独立建组，先验证左右两侧各自等价，随后才把本次
内连接的直接等式加入输出证明。只在估算用副本中折叠冗余条件，沿用原有域和重复度保护。
最大行数、执行谓词、唯一性规则保持不变。

直接投影和透传列携带证明。首轮单测通过后，真实压缩计划仍在 TINYINT 还原 BIGINT
时失去证明。沿用原生连接过滤的 CastIsInvertibleForEquality 与 CanOverrideDefaultCast
检查，仅额外透传无自定义覆盖的可逆普通整数转换的等价关系，目标类型统计单独推导。
外部作用域拼接清空组号。撤销所选快照内一列的证明后估算回退至 5000，最大行数保持一致。

独立增量树核对 33692 文件，19 个头文件依赖对象已更新，单任务构建最高采样 84°C。
初始回归两种条件顺序均失败，最终 cbo_statistics 65 项通过、零跳过。开发 CBO 300000
下三种写法均估 555555、实际 500000，真实复合键估算和实际均 5000。
partial_aggregate_pushdown.test 第 453–515 行 SQL 独立回放，双向 EXCEPT ALL 均为零，
第 508 行 EXPLAIN 出现 combine_aggr。此记录仅覆盖该段，未据此关闭整份文件或产品门。

### 第 35 项单键选胜和投影原例复核（2026-12-23）

沿用 448a9eaad5b 的独立增量二进制（不含并行 RocksDB 提交），开发 CBO 300000，
两线程、单进程、5 秒查询截止。取 partial_aggregate_pushdown.test 第 6–21 行准备数据，
第 66、75、84 行去掉 EXPLAIN。用 disabled_optimizers 仅切换 partial_aggregate_pushdown，
每组交替正反序，首轮预热后各六轮。JSON profile 逐次确认开启时均有 combine_aggr，
关闭时均无。下表为中位数，时间单位 ms，无溢写。该轮用于定位，不能替代产品计时。

|原行与分组|下推|query.cpu_time|physical_planner.total_time|query.total_time|峰值缓冲字节|
|---|---|---:|---:|---:|---:|
|66 四列|开|0.707|67.160|69.859|9552856|
|66 四列|关|1.953|14.975|18.036|9552856|
|75 连接键|开|0.689|49.851|51.612|9528280|
|75 连接键|关|0.589|11.209|12.636|6906840|
|84 维度属性|开|0.656|48.412|49.972|9528280|
|84 维度属性|关|0.580|11.593|12.856|6918576|

第 75 和 84 行仍违反原计划否定断言。直接计划使用完美哈希聚合，分别 286、270 微秒。
下推后下层完美哈希聚合 311、304 微秒，上层普通哈希聚合另需 152、129 微秒，
连接仅节省 108、110 微秒。第 66 行直接普通哈希聚合需 1548 微秒，下推后两层为
299 和 168 微秒。#5 复核普通哈希的实际建表成本与直接完美哈希路径的差异，
以两例单键和一例四列为对照，保留全部合法候选。#9 复核同组三例规划增量，
不把规划耗时加入物理算子执行成本。停止扩大语料。

另取第 764–802 行及末尾投影查询，关闭与开启的原结果比较返回 0，重置开关后出现
双参数 combine_aggr。计划中的 c2 投影仍在右侧输入内。此例证明可选中双侧预聚合，
没有证明聚合与连接之间的投影链可融合。原生 FuseInterveningProjections 在 VisitOperator
中调用，现有两条 CBO 规则仅直接匹配连接，仍需独立核对该入口。

### 第 35 项聚合输入投影链（2026-12-23）

末尾 pj 原例的 c2 在连接右侧，不能检验两层中间投影。新增 cbo_aggregate_projection_chain
直接绑定聚合、两层投影、比较连接。修改前单侧和双侧合计 0 个候选，修改后两种均生成。
提取两条候选，关闭下推后分别执行，重复键的和为 120，另一组为 NULL。再次探索 Memo
版本不变。易变、可抛错、禁用及重复使用计算列的对照均未下推。

沿用 NativeBindingCursor 的递归帧。投影继续匹配自身，到达连接后沿用各规则原有的
扫描或组边界。只在冻结片段的副本中调用原生 FuseInterveningProjections，逐层检查
表达式和计算列使用次数，防止重复展开。拒绝时丢弃副本，原计划继续参与竞争。
单侧和双侧共用根条件，单侧保留原有状态导出能力。没有增加查询开关。

首次扩大匹配后 Q16 剪枝开启时在 300000 用尽预算。仅提前排除 DISTINCT 仍失败，
恢复原规则注册的独立对照两项均通过。CommonAggregateOptimizer 仅在发现重复表达式时
产生重映射，在原有可恢复合法性检查中排除不足两个聚合表达式的无效片段，避免复制。
最终 Q16 两种剪枝、候选成本图和固定根回放通过，保留预算和断言。未据此认定规划性能达标。

Linux reldebug 独立增量树核对 33692 文件。native_rule_adapter.hpp 依赖的 17 个 C++17
对象和一个 C++20 RocksDB 测试对象、partial_aggregate_pushdown.hpp 的三个 C++17 对象
均核对编译命令和时间。串行构建最高采样 81°C。最终定向 15 项、相邻 10 项通过，
零跳过，含默认配置两份 partial_aggregate_pushdown 及 throwing_argument 原文件。
开发配置 300000 另行回放 pj 段，结果差异为 0，末尾计划出现双参数 combine_aggr。

### 第 35 项哈希建表与连接键定价（2026-12-23）

第 66、75、84 行同分布回归在改前两项单键失败。RadixPartitionedHashTable::Sink
首次收到数据时调用 CreateHT，GroupedAggregateHashTable::Resize 通过 ClearPointerTable
填满初始槽位。原模型仅保留内存。现在复用 RadixHTMemoryConfig::SinkCapacity，
按每个非空表一次初始化计入启动与总 CPU，独立分组集分别计费，DISTINCT 按实际去重表
及过滤后输入计费。已知空输入不加，未按线程上限放大，也未假设后续必定扩容。

单独补入 262144 槽位后，两个单键的直接计划为 610346、604347，下推仍为
583121、578154。独立树临时抽取胜者分项，直接计划的哈希连接额外标量工作为
101000。执行器左右键由 ExpressionExecutor 计算，直接引用在无选区时只引用向量。
复用 NativeScalarWalk、IsBatchProjection 和 EstimateProjectionExpressionWork，
根为直接列或定宽常量的比较键按各自输入的批次数计费，选定子计划后重新读取批次。
计算键仍按行，残余谓词仍按候选对计费。保留探测、构建和输出行工作。未改系数或预算。

同前一轮三例协议，独立增量二进制上开启下推的六轮中位数如下。第 66 行仍选下推，
第 75、84 行均选直接完美哈希，关闭下推的对照六轮均无 combine_aggr。

|原行|执行 CPU ms|物理规划 ms|查询总时间 ms|峰值缓冲字节|
|---|---:|---:|---:|---:|
|66|0.736|77.441|80.350|9552856|
|75|0.601|47.793|49.318|6906840|
|84|0.587|55.773|57.189|6918576|

三例的关闭规则对照执行 CPU 分别为 1.896、0.582、0.572 ms，物理规划为
14.754、11.221、11.487 ms。两例峰值各降低 2621440 字节。规划差异仍交 #9，
本轮不证明端到端提速。开发 CBO 300000 下原文件已通过上述三处，停在第 324 行
多聚合 EXPLAIN，throwing_argument 第 39 行 TRY_CAST 正例仍未选下推。两处均保留
原断言，未将文件列为通过。默认配置两份文件整份通过。

原稀疏合法范围 0、1000 的计划变为完美哈希。单线程原生强制普通与允许完美哈希各六轮，
执行 CPU 中位数为 157.0、45.5 微秒。补充阈值 0、12、18 和 0、200000 的宽域对照，
禁用时保持普通哈希，宽域即使可用仍选普通哈希。DISTINCT 仍先以普通哈希去重，
再执行非 DISTINCT 聚合。分组集走稠密生产者时检查 UNION，保留两次固定根结果对照。

独立增量树核对 33692 文件。native_operator_view.hpp 的 21 个 C++17 对象及一个
C++20 测试对象核对命令和更新时间，串行构建最高采样 82°C。最终定向 47 项及相邻
21 项通过，零跳过，覆盖分组内存、恢复、对照选胜、集合操作、分区聚合和原预算 Q16。

### 第 35 项类型绑定与可执行候选（2026-12-23）

沿用 GPORCA 的变换准入、候选插入和 CostContext 定价分层，在现有
OptimizePhysicalSelectionForTesting 回调检查所有可执行且非强制属性的定价记录。
关闭剪枝、预算 300000，原第 324 行五聚合的同一上层合并状态数为 0，预期 5。
临时逐函数核查确认仅 min、max 的绑定实现与声明不同。BindMinMax 按实参类型
替换实现，声明本身没有状态大小回调。直接比较声明会拒绝整组。

继续先检查声明和实例均不可抛错。仅在声明比较不等、系统目录定义无状态大小回调、
有绑定回调、单个直接列参数且实现可导出状态时，使用 FunctionBinder 按原定义重绑。
BoundAggregateExpression::Equals 同时验证回调、属性、参数、绑定数据及导出模式。
不按函数名放行，不复用输入统计特化后的无错结论。修复后五聚合、TRY_CAST 和 CAST
分别有 5、1、0 个合并状态。保留原溢出负例及所有 SQL 原断言。

相邻 limited distinct 的八值分组例没有连接。原全树计数在预算 300000 时得到 2，
零预算为 1。EXPLAIN 确认共享 CTE 的 COUNT(DISTINCT) 消费者也执行完美哈希去重。
对两种预算均要求 LIMIT 直接输入恰有一个完美哈希分组，另分别检查全树 2、1 个
完美哈希及 2、0 个 CTE 扫描，保留 LIMITED_DISTINCT、线程数和两次固定执行结果检查。

独立增量树核对 33692 文件，串行构建采样最高 79°C。规则及候选 115 项通过，另一次
相邻验证 10 项通过（含重复的定价检查、Q16、溢出与宽十进制），均无跳过。
开发 CBO 预算 300000 原第 324 行计划通过，ROLLUP 双向结果检查通过，停在第 380 行
ROLLUP 计划断言。throwing_argument 第 39 行仍未选下推。两份默认配置整份通过。
本批只关闭第 324 行及 TRY_CAST 候选存在性，未验证两项剩余计划的执行收益。

### 第 35 项单侧下推与分组集（2026-12-23）

沿用 GPORCA 的变换承诺与实际候选生成分层。第 380 行已有原始分组集和共享输入路径，
但 MatchesPartialAggregate 与 PrepareCandidate 同时拒绝多个分组集。87a0c1b4568 上，
直接生成对重复分组集及空输入均返回失败，关闭剪枝、预算 300000 时五层 ROLLUP
没有包含五个合并状态的可执行 CostContext。

复用单侧下推已有的 CreateUpperGroups、CreateUpperAggregate 和 BuildFinalProjection。
下层按连接键及本侧所需列预聚合，上层按原序映射分组列，原样保留分组集及重复项。
本路径不展开分支，独立的分组集级联规则上限不变。双侧和外连接 owner count 仍分别
限制多个分组集。最终投影没有 GROUPING() 的额外输出映射，继续拒绝该形态。

改后原五层 ROLLUP 已有五个合并状态同时定价。直接执行重复分组集候选时关闭再次下推和
分组集展开，含重复连接键、NULL 度量，得到四个明细行和一个总计。空连接只返回一行，
SUM 为 NULL、COUNT 为 0。双侧生成和 GROUPING() 负例均通过。开发配置原第 380 行前
双向 EXCEPT ALL 通过，最终选择直接聚合，保留原 combine_aggr 断言失败，不据此调参。

独立增量树核对 33692 文件，串行构建最高采样 78°C。聚合、分组集、规则承诺、投影链、
Q16 等 16 项通过，零跳过。默认配置相邻 9 项通过，包含 partial_aggregate_pushdown、
throwing_argument、exported_state、grouping_sets_optimizer 和 grouping_sets_sum_having。
partial_aggregate_pushdown_exported_state_star_join 需要本树未构建的 tpcds，跳过 1 项，
仍待具备依赖的平台验收。

### 第 42 项独立开关复核（2026-12-23）

NativeRuleAdapter 沿用原生 RemoveDuplicateGroups，在入 Memo 前按预算处理。
此前与裁列、UNNEST 及过滤联合禁用，只检查最后遍历的聚合。现在单独切换 duplicate_groups，
使用既有 VisitLogicalCandidates 检查每个逻辑聚合。i 与 i+1 同时分组时，启用后保留
一键，禁用后保留两键。核对两种设置下的输出值、NULL 与重复键计数。分别按 i 和 i+1
分组时，省略基列仍须保留独立表达式的值及两行全 NULL 键，沿用原生多分组集保护。

独立增量树核对 33692 文件，cbo_duplicate_groups、cbo_prune_join、cbo_elimination、
cbo_grouping_sets 共 4 项通过。开发 CBO 预算 300000 下
test/sql/optimizer/test_duplicate_groups_optimizer.test 整份通过，均零跳过。
关闭独立开关缺口，未扩大裸聚合根或写入 CTE 的适用范围。

### 第 47 至 51 项独立开关与候选（2026-12-23）

复用 VisitLogicalCandidates 与 cbo_limit_order。原 limit_pushdown.test 第 18 行四行全取时，
Memo 已含 LIMIT 直接读取 GET 的形式。补充可能抛错的窄化转换负例，保留有偏移的序列、
8192 阈值及两种预算固定执行。分别禁用 limit_pushdown 和 row_group_pruner 时，
前者只阻止跨投影下推，后者只取消有序扫描选项。同时禁用的原检查仍保留。

第 49 项由 NativePhysicalCandidateProvider 冻结采样策略并检查变更，沿用 SYSTEM 扫描与
采样程序测试。第 50 项验证 TopN 关闭时保留排序、隐藏列、偏移及规则恢复。第 51 项
沿用独立禁用和有序、无序两种延迟取列候选的回放。未修改生产逻辑。
独立增量树核对 33692 文件，cbo_limit_order、cbo_late_fetch、cbo_sample_scan、cbo_topn、
cbo_topn_legal_resume、cbo_a5_sample_hint 共 17 项通过，零跳过。
保留 limit_pushdown.test 第 18 行与 late_materialization_table_filters.test 第 62 行
原计划差异，四行样本不作为调价依据。此批不替代宽表执行收益或后续语句验收。

### 第 52 至 65 项复核（2026-12-23）

按 optimizer.cpp 调用位置复核实际执行阶段。窗口消除和融合在 Memo 冻结前完成，
公共聚合等价表达式参与搜索，运行时连接过滤在选胜后配对。各入口验证范围如下。

| 位置 | 机制与验证 |
|---|---|
| 52、53 | NormalizeInput 提供窗口所需统计，native_aggregate_statistics 和计算投影候选按绑定消费统计。cbo_a58_count_statistics 与 cbo_placement 核查统计重写、移动和禁用。 |
| 54、55 | TopNWindowElimination::CreateAggregateOperator 每次只创建一个聚合表达式，多列参数先打包。WindowFusion 保存分区上限，不生成新的聚合列表。native_window_rewrites.test 覆盖独立开关、预算和副作用。 |
| 56、57、58 | 公共聚合规则处理已有重复列表。统计消除或窗口行号回取触发清除映射后二次裁列。局部列生命周期继续参与搜索。见下方固定执行。 |
| 59 | PrepareOperatorInputs 及扫描、关系过滤重建处使用 REORDER_FILTER。native_filter_order.test 覆盖异常和易变谓词顺序。 |
| 60 | native_partition_rules 按 PARTITIONED_EXECUTION 产生候选，cbo_partition_split 和 cbo_partition_cover 检查开关、顺序及隐藏列。 |
| 61 | ExtractPhysicalTree 后从选中实现收集端点，排除分阶段过滤及已下推投影的扫描。selected_join_filters.test 核对动态过滤、左连接保行与独立禁用。 |
| 62 | native_row_number_scan 受 ROW_NUMBER_REWRITER 控制，cbo_row_number_proof 核对匹配和求值屏障。 |
| 63、64 | 冻结前按类型、标量顺序调用读取器能力，cbo_reader_pushdown.test 覆盖列冲突与开关。 |
| 65 | GroupByTopKey 在 Memo 中匹配聚合与排序或限制，cbo_top_key_guards、multiple_pairs、rule、cancel 核查保护、配对、发布与取消。单次取消通过不排除间歇竞争。 |

新增 cbo_window_prune 固定执行例。分区行号取第一名且两次输出同一字符串时，分别启用和
禁用 common_aggregate。两种模式均只有一个分组聚合、两列输出，聚合输入不含字符串，
两个扫描合计只输出一个字符串列。两次执行同一固定计划核对三个分区的键、排序列及两份载荷。
因此此形态无需追加一次全树聚合去重。独立增量树核对 33692 文件，串行最高采样 72°C。
第 52–58 项 14 项通过（另含 cbo_a58_common_aggregate、cbo_a58_unused_aggregate_policy、
cbo_column_lifetime_subtree、native_unused_aggregate 和 native_aggregate_rewrites），
第 59–65 项 25 项通过，均零跳过。沿用此前投影放置、转换 CTE 回取与窗口融合的原计划差异，
未以本轮定向检查替代全候选域证明。

### ASOF 计算键及固定执行恢复（2026-12-23）

沿用已登记的 ASOF 表达式键缺口。53664438ce1 上，sign 等值分区加拓宽转换范围键
在原生排序和反向循环都执行成功，CBO 两处 ShouldOptimize 均拒绝。复用
SupportsExpressionKey 和现有两种物理构造。保留一个有向范围条件、键类型及排序规则一致、
连接方向和剩余条件限制。窄化转换、随机值和显式屏障拒绝接管，强制 IEJoin 仍交原生。
不新增候选类型、不展开普通连接重排。

复用 NativeScalarWalk 和 NativeComparisonJoinWork，按两侧实际输入分别计算键表达式，
直接引用按批，计算表达式按行。反向循环另计输入对的比较和剩余表达式。
关闭剪枝同时检查排序和循环 CostContext 的拓宽转换成本。循环匹配量仍为近似，
匹配后为 arg_min/max 再投影排序键的计算未单独展开，不声称成本模型已校准。

原测试使用可重绑的 PREPARE。改为 InstallFixedQuery 后，排序 ASOF 第二次执行在
PartitionedTupleData::Combine 访问已消费的分区，触发空指针内部错误。
PhysicalAsOfJoin 自建双侧流水线，过去没有执行普通 PhysicalJoin::BuildJoinPipelines
的状态清理。现在每次建流水线时释放旧算子和 sink 状态，并恢复右侧先执行。
补充首轮右侧完成后左侧报错的回归，后两次执行均命中正确行，核对物理根地址不变。
排序和循环计算键各两次固定执行，与原生结果一致。

独立增量树核对 33692 文件，串行最高采样 81°C。cbo_asof、cbo_asof_stats、
cbo_join_snapshot、cbo_join_multiplicity、cbo_q16_cost_graph 共 13 项通过。
默认和开发 CBO 300000 分别通过 10 份原 SQL，零跳过。覆盖 collation_loop_join、
inequalities、predicates、not_distinct_predicate、list_partition_key、nulls、integers、
filter_pushdown、setops 和空右输入。保留强制 IEJoin 与双侧源分区加速的原有边界。

### IEJoin 固定根重放（2026-12-23）

普通 PREPARE 可能重绑。固定物理根连续执行两次时，修复前第二次 INNER 计算键连接
在 iered.aE9m9P 报 index 2 within vector of size 2。IEJoin 单独构建两侧管线，
前一次执行的 sink 保存两张表和已走到 2 的输入游标。与普通连接一致，在构建时清空
op_state 和 sink_state。保留两种执行方式，9 组谓词各测 INNER、LEFT、FULL OUTER，
检查算法、固定根身份及两轮完整结果。

iegreen.hTlwlV 16 项通过，ieadj.vBQF65 默认 SQL 6/6。ieadj.7m6DXm 强制 CBO
预算 300000 为 5/6，test_iejoin_null_keys.test:23 的 EXPLAIN 期望 IE_JOIN，
实际 NESTED_LOOP_JOIN，后续语句未获该次验证。该差异留 #9，不据此调成本。

### #6 有序导出（2026-12-23）

COPY ORDER_BY 原来整句退回原生规划。ParseOrderByColumns 在 copy_to_select 前按位置绑定。
准入和固定构造复核每个引用的位置、类型及排序规则，沿用固定孩子完整布局检查。
可抛错、易变、子查询、屏障和不匹配的键保留原生路径。只优化关系输入，写入器仍由
原生 COPY 依据选定孩子和写入参数构造一次，保留批写限制。无新增依赖。

固定根测试显式要求 ShouldOptimize 和 incumbent，过滤后按第二列降序 NULLS FIRST、
第一列降序写出，回读 4、5、3、1、6、2。copyorder.xCDP6H 的 cbo_copy_out、
cbo_export_input 和原解析错误共 5/5，开发配置解析错误 1/1。两线程、预算 300000，
ordcheck.8ny4u2 文件核对 nocase 降序 C、B、a 和奇偶分区各五行降序。
单独 random() 无输入列被绑定器拒绝，random(), i 写出 0–4 各一次，只验证内容。
未覆盖路径表达式及统计回调，未测并行吞吐。

### #6 分区路径（2026-12-23）

PartitionPathBinder 绑定分区键序号，EvaluatePartitionPath 用同序的单行分区值求路径。
按 partition_columns 从最终输入构造分区类型，复用排序表达式的安全性、位置和类型检查，
路径另要求 VARCHAR 和非空分区键。沿用原生目录校验、重名检查和写入，不在规划中求值。

固定 CSV 根以 i、k、region 输入，按 region、k 分区。回读按 i 对应 a_1、a_0、
missing_1、missing_0，覆盖位置交换和 NULL。copypath.dmozoZ 导出和相邻 SQL 共 8/8，
pathsql.DZqCwU 开发配置 JSON、Parquet 分区路径与排序解析共 3/3，零跳过。

ParquetCopyToPropagateStatistics 通过 bind_data.write() 修改 not_null_columns。
原生传播按孩子绑定给出逐列可空统计，不能用基数估计推断无 NULL。在本次路径复核时，含该回调的 COPY
保留原生规划，Parquet 通过只证明兼容性。回调迁移需先证明选定孩子统计来源、
绑定数据所有权和单次调用。本轮关闭路径表达式，不扩展写入器或探测执行。无新增依赖。

### #6 写入统计（2026-12-23）

含 copy_to_propagate_statistics 的 COPY 不再整句退出。SelectPlan 在 NormalizeInput 的
原生统计传播期间接回写入节点，按原生孩子绑定读取统计并更新同一份写入绑定数据。
传播后分离孩子进入 Memo，避免在候选、定价或构造时重调。所选根恢复原输出顺序，
构造前逐列复核完整类型。沿用统计禁用和 DML CTE 边界，不把估计基数当作非空证明。

独立增量树 copystats.roXANs 验证 33698 个文件，串行 29 步。COPY、EXPORT 及相邻
SQL 9/9。测试回调记录 NULL 和非空列次序、开启一次和关闭零次、共享原绑定数据未改。
开发配置 statcheck.L5CbGK 4/4，零跳过。issue_22144 逐一检查表、视图、子查询导出的
Parquet schema 均为 REQUIRED、OPTIONAL、REQUIRED。其余三项为 JSON、Parquet 分区路径
及 ORDER_BY 解析。本轮 COPY 三处入口缺口关闭，未对任意第三方写入器作兼容性承诺。

### 第 26 项窗口自连接的选胜与重放（2026-12-23）

f44d384fc86 冻结版，两线程，预算 300000。winsel.0Rwbna 在 SearchInspection 中
从根上下文可执行记录沿实际孩子分别提取含 WINDOW、CTE 的最低总成本。
下表为打印精度下的工作单位，开关剪枝均得到相同的两列和胜者。

| 文件及 query 行 | WINDOW | 共享 CTE | 选中 |
| --- | ---: | ---: | --- |
| window_self_join_shared_input 第 14 行 | 30228.3 | 30268 | WINDOW |
| 同文件第 38 行 | 77403.3 | 44210.2 | 共享 CTE |
| test_window_self_join 第 16 行 | 105.112 | 117.975 | WINDOW |
| 同文件第 62 行 | 33.0469 | 59.0801 | WINDOW |

wind.80dRZr 开发配置原文件分别在 14、16 行失败，后者相对历史的 62 行提前。
只把 EXPLAIN 换为 statement ok 的临时副本保留全部 16、23 个结果查询块及循环，
两份通过。原文件未改。上述四例均有两种可执行根，关闭候选缺失疑问。
未比较执行耗时，保留计划差异，不据此调权重。

新增 cbo_shared_window 固定执行测试沿用第 38 行输入的三列和分组，确认一份扫描、
一个 CTE、两个读者。两次执行核对根地址、700 个键各出现一次、每组和及每分区总和。
winfixed.iM3ols 独立增量树两项 C++ 及两份默认 SQL 共 4/4，零跳过。
新增回归不计入此前的 1358 项。未改生产代码或引入依赖。

### 递归键探测的输出映射

完整键和部分键测试在 recurproj.WTRz1t 都被 IsSupported 拒绝。原生 TryBuildRecursiveKeyJoin
和 RecursiveCTEKeyJoinLayout 已支持双侧映射，直接复用。对带映射的 INNER 只允许等值和
空值安全等值条件，保留键身份、排序规则和作用域检查。带非等值残余的映射仍走通用连接，
因为过滤在探测后读取完整输入槽。没有更改左侧换向或小输入定价。

recurmap.0ECreL 实际选中两类探测，左侧输出 2、0、1，右侧输出 2、1。各固定执行两次，
完整键得到 1、0、0，部分键得到 1、1、0。残余反例拒绝准入。17 项通过，最高 76°C。
独立树未包含 f39114b1802 的 Rocks 变化。开发预算 300000 另跑三份原 SQL，
recursive_cte_key_identity_projection 通过，recursive_cte_key_probe 第 186 行在进入候选
枚举前被 UNION 布局检查拒绝，recursive_cte_key_union_plan 第 66 行选 HASH_JOIN。
原先第 775 行的记录不能代表当前首个失败。下一步修复裁列后的输入校验并复查原断言。

### 裁列后的 UNION ALL 输入类型

4d1f0d5eb51，递归键原第 186 行在 NormalizeInput 后出现 UNION ALL 的 column_count 为 1、
types 仍有 3 项，两个孩子、无比较类型或关联列。CanOptimizePlan 在 HasImplementation 拒绝，
尚未进入递归探测候选。原因是 RemoveUnusedColumns 已改布局，类型刷新却依赖可选的连接消除。
把原 ResolveOperatorTypes 移至最后一次裁列之后，保留集合操作的准入检查与中断检查。
未增加未裁列输入的遍历。

普通物化双读及单递归控制未复现。recursive_key_fallback.test 新增双递归输入，
两边仅值列不同，双向 EXCEPT ALL 的计数必须为 2。urec2.QydKn9 修改前同样拒绝，
urecfix.mbEpAk 改后通过。独立增量树核对 33705 份输入，串行最高 75°C，
集合、裁列、递归和两份默认原文件等 25 项通过，零跳过。未含 f39114b1802 Rocks 修改。

开发配置预算 300000 三份原文件另跑。identity_projection 通过，key_probe 越过第 186 行，
首败回到第 775 行 HASH_JOIN 断言。key_union_plan 第 66 行仍选 HASH_JOIN，
未满足 RECURSIVE_PARTIAL_KEY_JOIN。两处保留原断言。后续优先区分第 66 行是缺少候选还是成本选择。

### 递归探测的键提取与命中后过滤

8cbfaad5ac4，r66.YtJ0Bh 对 recursive_cte_key_union_plan.test 第 66 行原查询记录两种剪枝下的
可执行 CostContext。部分键候选存在。同一对输入的哈希连接键工作为 21，递归探测却按
26214.4 行计费。实际 ExtractProbeKeys 逐批引用输入列，只在归一化时执行表达式；
状态键已由递归表维护。BuildNativeRecursiveKeyJoin 在命中后才应用非等值列比较。

复用 NativeComparisonJoinWork 和 NativeScalarProperties。资格检查同时给出部分匹配与
残余数，直接列按探测批次计，归一化表达式保留逐行成本。命中数未知时按已有连接模型估算。
保留部分索引维护、扩容估算和一对多读取。未修改通用哈希连接或嵌套循环定价。

rprice.PidHS6 的两种剪枝下，键提取为 13 批。相同输入的递归探测总成本从 230046 降到
203845，哈希连接保持 220141，单位为模型工作量。递归根成本约 4.574 亿降到 4.411 亿，
上下文 20 增至 22。此对照不能证明墙钟收益。独立增量树 33705 项，最高 80°C，未含
f39114b1802 的 Rocks 改动。24 项通过，覆盖部分键有无残余、归一化、换向及原默认 SQL。
开发配置预算 300000 下 recursive_cte_key_union_plan.test 整份通过。recursive_cte_key_probe.test
仍在原第 775 行要求 HASH_JOIN，实际 NESTED_LOOP_JOIN。两批零跳过。通用回退结果与计划差异
仍按[既有记录](#递归状态的通用连接回退)分列，无新增误选证据时停止该方向。
