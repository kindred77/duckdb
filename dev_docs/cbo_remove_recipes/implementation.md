# 分阶段实施单

[返回主入口](README.md) · [设计合同](architecture.md) · [验收矩阵](acceptance.md)

**给实施 agent 的第一项任务是 R0。** 先锁定当前工作交接后的基线，做一条可对照的纵向切片。R0–R3 保持原产品入口，新增通路仅在定向测试调用。R4 一次切换所有已支持的输入，R5 单独清理搜索期参数。阶段可分多个小提交，每个提交能编译、有对应证据。不能把过渡产物当成完成态。

## 每个切片的清理要求

迁移最后一个调用方时，同一提交删除废弃实现、声明、字段、重载、分支、开关、无用头文件和构建注册。同步迁移测试与活跃工具，保留原有行为和失败场景的断言。禁止以注释、条件编译、无人使用的兼容包装或备用入口保留旧代码。回退依靠 Git 提交。

| 时点 | 清理动作 |
|---|---|
| R0 | 盘点本次替换涉及的旧符号和调用方，区分原生共用代码、当前产品路径和临时对照设施 |
| R1–R3 | 每批删除已被共享原语取代的重复逻辑、用完的临时桥接和探针。旧产品入口仍在使用的部分保留至 R4 |
| R4 | 切换时一并移除旧抽取和构造入口、路径与地址索引、测试双跑适配器及只服务旧入口的辅助代码 |
| R5 | 逐族删除失去调用方的候选表访问和过渡字段。最后一族迁移时删除表、旧注册接口和临时双读校验 |
| R6 | 复核前面各阶段的删除证据。发现遗漏立即补删并复验 |

确需跨提交保留的过渡代码，在主入口记录符号、现有使用方、保留原因、删除触发条件和最迟阶段。触发条件满足即删除。先核对默认规划器、注册表、间接回调及平台分支，避免误删共用设施。

## R0　交接和基线

**输入**为当前 agent 的最终提交与未决清单。只读核对当前分支、远端、工作区、规范、原专项进度和 build 所有者。复核本方案参考版本之后的变更，特别是 `physical_candidate.cpp`、统计快照、布局、来源能力和测试。不要重置其他人的工作。遇到同一文件仍在改动时先划清交接边界。

1. 从 `src/include/duckdb/execution/native_physical_plan_builder.hpp` 枚举真实实现及变体，逐项映射候选生成、finalize、局部程序、抽取、Validate、实际构造、检查入口和测试。用[覆盖矩阵](acceptance.md)作起点。检查下列引用，补录新增调用点，包括非 CBO 的原生 helper 共用方。
2. 建立三个独立观测点。搜索出口记录 root 与有序子选择，当前抽取出口记录实现和程序摘要，原生构造后记录实际内核、布局及执行结果。使用现有 Catch 与 SQL 设施，补充测试内观察器。禁止从同一个新转换函数同时生成期望和实际值。
3. 选择可重复的对照输入，至少包括相同逻辑 Join 的两种固定实现、同组 ORDER、非恒等位置映射、预算为零、CTE、多次 PREPARE 以及一条动态过滤链。基线确认实际走 CBO，记录既有失败。性能样本按验收页分开计量。
4. 先为原有校验和失败时序补特征测试。新增接口的反例随实现先验证测试能捕获错误。原有限制、警告、异常类别与回调时序有歧义时以源码和复现为准。

~~~powershell
git status -sb
git rev-parse HEAD
rg -n 'NativePhysicalPlanRecipe|NativePhysicalCandidateRecipe|GetRecipe|StoreRecipe|recipe_index|\.recipes' src test tools benchmark extension
rg -n 'NativePlanSelection::Extract|NativePhysicalPlanBuilder::Plan|selected_builder|OptimizeLogicalForInspection' src test
rg -n 'ImplementationId|physical_expression|\.finalize|GetSourceCapabilities' src/optimizer/cbo src/include/duckdb/optimizer/cbo
~~~

**出口**在主入口登记基线 SHA、差异清单和原始观测摘要，按[验收判定表](acceptance.md)冻结一份有限清单。每项填写编号、所属阶段、适用实现或入口、具体用例与输入、平台和构建、预期结果、证据位置。已有测试能证明的直接引用。若已发生架构变化，先修订受影响步骤。不得用旧专项通过数字代替新基线。

**后续变更规则**。新发现必须能指向某项原合同和具体缺口，才可补充对应验证。记录触发证据、影响范围和停止条件。不得擅自删减失败项、降低阈值或用后续提交覆盖原基线。并行开发新增的能力不自动纳入本专项，若与切换入口冲突，先隔离增量或解决最小兼容问题，不能导致现有功能丢失。

## R1　从选中成本上下文抽取物理树

**主要文件**为 `src/optimizer/cbo/engine/native_plan_selection.cpp` 及对应头、`test/optimizer/cbo_plan_selection.cpp`。必要时为 builder 可见的轻量节点定义独立头，避免包含环。

R1–R3 保持现有 NativeSelectedPlan 给旧入口使用，新入口以独立根节点所有权和诊断返回。R4 保留持有物理根和诊断的 NativePhysicalSelection 并删除旧 NativeSelectedPlan。禁止给同一结果同时填充 logical、recipes 和物理根。公共节点定义只依赖轻量原生参数，builder 头可前置声明结果类型，含不完整类型的拥有者在完整定义可见处析构。不要让 search_engine.hpp 包含 builder 或让 builder 反向包含 provider。

1. 复用 NativePlanSelection 手续和 CheckPlan 校验，新增仅测试进入的物理抽取入口。暂用受检的 provider.GetRecipe 读取**最终**参数。局部记录仅在抽取栈内引用搜索对象。禁止先执行旧 Extract 再 zip logical 与 recipes 拼树。
2. 先通 DummyScan / Get → Filter → Projection，随后加入两个孩子的固定 Join、同组 ORDER、共享 child 两次出现。给出最小树的结构和反例。示意流程如下，伪代码中的 Own 只取需要的值和经审计可共享的不可变数据。

~~~text
Extract(raw_group, selected, scope):
    CheckCurrentAndCharge()
    VerifySelection(raw_group, selected, scope)
    EnterActiveCostContext(selected)
    physical = memo.GetPhysicalExpression(selected.physical_expression)
    params = Own(CheckedFinalParameters(selected))
    for slot in physical child slots:
        EnterChildScopeIfNeeded(slot, selected)
        child[slot] = Extract(raw_child_group[slot], selected.children[slot], scope)
        LeaveChildScopeIfNeeded()
    node = AssembleSelectedNode(physical, params, child, raw_group, scope)
    VerifyOutputAndCurrent(node)
    LeaveActiveCostContext()
    return node
~~~

3. 普通边保留来源表达式原始 child group。enforcer 的物理孩子需同代表组，向下沿用当前使用方的原组坐标。不得在 enforcer 上复用普通逻辑算子的 arity、重复复制其语义或消耗两次孩子。scope 的进入和退出需异常安全。
4. 结构和参数脱离 Memo 后可读。抽取只收录胜者可达节点，按实际展开次数计数。保持深度 1000、节点 100000 等现有限制及边界比较方式，覆盖插入的布局节点、包装节点和重复出现的子树。

**出口**独立比对父选择和抽取树，证明非 child.best、多次出现、阶段和版本错误、循环、取消、可选预算耗尽正确处理。本阶段允许局部语义尚未解析，未覆盖族在测试入口明确报错。按设计合同核对 seed 和 frontier 的请求归属，保留已选 child 的强引用至抽取结束。不要给提前剪枝的记录强加完整孩子要求。

## R2　布局、程序冻结与逻辑检查

**主要文件**为 `native_rule_fragment.cpp`、`native_plan_selection.cpp`、`cost_based_optimizer.cpp`，原生 verifier、binding 和各族 program 仅在共享原语确有缺口时修改。

1. 抽出 CopyNode 中的本地列重映射、实例 ID 分配、投影修复和根布局处理。保留规则匹配用 MemoBinding、opaque 输入、回调和可选工作统计。执行抽取不把物理树压回 MemoBinding。对照原位置映射验证每个槽和类型，特别是多层 alias、重复列、CTE producer 和 aggregate program。
2. 实现所有族的节点参数、明确的布局节点、选中 enforcer 和来源证明。复用既有 Copy、Bind、Validate。把 Attach 中的聚合统计与表达式处理移至布局完成点，把 FreezeBoundaryPrograms 中的全树配对与动态过滤安装移至列引用转位置之前。保留 NativeFrozenPlanScope 的环境校验。
3. 按[设计合同](architecture.md)实现临时原生视图或等价共享 helper。验证结构恢复、异常销毁和没有重复深拷贝。不得把原生辅助程序内部的目标定位扩大为通用实现查找。无 SQL 需求时不渲染逻辑计划。
4. 实现消费式逻辑导出。OptimizeLogicalForInspection 不做执行列解析、不创建 PhysicalOperator、不调用最终依赖回调。EXPLAIN SQL 和 optimized-only 分支按原条件提前得到结果节点，其他分支先渲染所需逻辑内容。PREPARE 保存原语义和已选孩子。包装仅增加根，不改子树身份。
5. 保持 SelectPlan 的 info.implementations 观察范围及原先前序顺序，包含布局与 enforcer，语句外包装不混入内层序列。保留 selected_cost、stage、work、时间边界和 warning 所有权。不能同时在逻辑导出和物理构造重复发警告。

**出口**全族可抽取且断开搜索对象。检查视图的列、类型、别名、collation、实现和警告均与基线匹配。关闭新入口时，原生逻辑规则和正常非 CBO 规划仍有相邻对照。

## R3　物理节点驱动的直接构造

**主要文件**为 `src/execution/physical_plan/native_physical_plan_builder.cpp`、`src/execution/physical_plan_generator.cpp`、对应头和 `src/execution/physical_plan/plan_*.cpp`。沿用 NativePhysicalPlanBuilder 作为原生构造边界。新增一次性消费物理根的 `Plan(context, root, dependencies)`，先供测试。此阶段不要直接替换产品入口。

### R3.1　完整预检与生命周期

- 先整树预检，再构造。把 NativeImplementationRejection / IsSupported 的同一合法性规则提供给候选和构造器。依赖真实 children 的检查在受限视图中或通过显式输入布局执行，禁止空壳直接传旧接口。遍历自顶向下传递 LimitedDistinct 权限、CTE 作用域，结合自底向上的布局和局部证明。取消从根重走每条路径。
- 复用 ResolveAndPlan、PlanInternal 中类型、列解析、profiler 和 arena 的独立步骤。处理 root estimate、debug vector、Verify、dependencies 输出。保留 LogicalPlanProperties 的副作用、递归和非重复标记。属性应在表达式被 move 前采集，并正确处理省略节点返回同一物理对象的情况。
- 静态错误即使出现在最后一个子树，也不能提前触发前一个子树的原生依赖回调。需要实际 PhysicalOperator 的后置条件在构造后检查。保持 context.InterruptCheck、配置变更和重入保护，不暴露半成品。

### R3.2　按构造模式逐批打通

| 批次 | 交付内容 | 必查陷阱 |
|---|---|---|
| a | 普通扫描、空输入、Filter、Projection、Order、Limit、Unnest | 先跑穿最短 SQL，投影可省略、零列和警告不能丢 |
| b | Hash/NestedLoop Join、Cross、聚合、集合运算 | 按已选内核构造，允许既有辅助投影、窗口和聚合展开 |
| c | Window、Sample、TopN、TopKey、分阶段扫描、Table In/Out | 共享 program，融合输入不重复构造，表输入独立解析 |
| d | 物化 CTE/引用、EXPLAIN、PREPARE | 生产者先于消费者，PREPARE 独立 arena，按参数条件跳过构造 |

对 `plan_projection.cpp` 等当前先调用 CreatePlanRecursive 再构造的函数，抽出接收局部参数和**已构造孩子**的共享原语。旧入口仍自行递归，新入口只通过选中物理边递归。无孩子且没有重选逻辑的原生函数可直接复用。不得把整套旧 generator switch 复制到 CBO。CTE、PREPARE 和融合算子由专门的已选分支决定孩子何时、在哪个 arena 构造。

### R3.3　原生接口适配检查

以下约束随上表对应批次完成，直接计入 G2/G3。

| 源码接口 | 已核实的限制和接法 |
|---|---|
| `plan_top_n.cpp`、`plan_top_key_filter.cpp` | 两个 Build 都调用 ValidateSignature(logical, true)，仍检查 logical.children.size()。在有真实孩子的视图上做 Bind 和构造前 Validate。拆出已绑定参数检查，使用物理节点 arity 和实际 child.types，保留上下文、排序签名、动态过滤状态及警告检查，复用 BuildNativeTopN / BuildNativeTopKeyFilter。不能将无孩子壳直接传旧 Build |
| `plan_get.cpp` 的 CreateTableInOutPlan | ColumnBindingResolver 在 LOGICAL_GET 处不递归，旧 helper 内部 ResolveAndPlan 会再次进入规划。把表输入作为独立解析根，在该边执行原有解析及子根收尾语义一次，由已选构造器在同一 generator 中构造一次。抽出接收已建 child 和非空冻结 input_plan 的共用函数，禁止无孩子 Get 落入普通扫描 |
| `TableScanPlan::Bind` | `extension/rocksdb/execution/rocks_scan.cpp` 的 StagedFilterPlan 会沿 Filter → Projection → Get 校验谓词和列并绑定来源。预检须在真实子树上、位置解析前执行一次。随后按选中边找到对应 Get 执行融合，不能再建一遍孩子。保留存储接口，勿复制扩展逻辑进 CBO |
| `physical_plan_generator.cpp`、`plan_cte.cpp` | LogicalPlanProperties 在 generator 的 cpp 内定义，依赖真实子树。复用其遍历或抽出共享计算，在拆开视图前保存各节点副作用、递归及可重复性事实。CTE 在同一 generator 先登记工作表、构造 producer、登记顺序和 exchange，再构造 query。保留策略和 ValidateProducer。禁止在无孩子壳上重新统计子树 |
| `plan_prepare.cpp`、`plan_explain.cpp` | 已按外层解析过的 PREPARE 子树只做相当于 PlanInternal 的已选构造和校验，使用独立 arena，不能再次改写列引用。需要重绑时不提前构造。EXPLAIN 的逻辑渲染和物理渲染分离，逻辑提前返回分支不构造被解释的子计划 |

**出口**在测试内分别从独立输入构造基线与新计划，完成[验收矩阵](acceptance.md)。不得在同一次用户查询中双建、双执行、重复调用有副作用的 callback。通用构造路径不依赖旧 selected_builder。所有在册实现都有正例或可核实的内部入口覆盖，拒绝项有反例。

## R4　产品切换与删除路径回放

1. 在同一可回退切片中改 SelectPlan、SelectStatement、Optimize、OptimizeLogicalForInspection，启用新构造重载。更新活跃测试、直接调用方和当前使用的诊断工具。旧证据快照不改写。
2. 删除 NativePhysicalPlanRecipe、NativeSelectedPlan 的 logical/recipes 双输出、路径前缀修改、Collect、地址反查实现和 programs 的表、旧重载。移除只为回调服务的 selected_builder 构造、字段和递归分支，包括 plan_cte、plan_prepare 中的依赖。保留默认规划器正常行为和不相关的元数据缓存。
3. 把测试内旧构造对照改为独立的期望值、原生计划断言和 R0 证据。迁移原路径损坏测试为错误 arity、节点参数错配、错子槽、错误 producer 等语义反例。不能保留生产兼容层只为旧测试运行。
4. 覆盖真实 ClientContext 路径，验证开关关闭、准入外输入仍按原策略处理。已准入的错误不得退回旧优化器或新旧入口混搭。

保持 `src/main/client_context.cpp` 的 CreatePreparedStatementInternal 调用合同。复用语句继续持有原计划所有者，未绑定参数的语句按原入口提前返回。已准入时 Optimize 直接交付执行层 PhysicalPlan。保持 names、types、value_map 和计时范围。OptimizeLogicalForInspection 另作直接接口测试，不能用它证明客户端实际走了 CBO。

**出口**产品路径只剩一条。R4 仍允许抽取器读取搜索期 GetRecipe，R5 必须移除。记录最后一个切换前可回退提交和切换提交。

## R5　移除候选参数旁表

1. 从 R0 的基线核对 `physical_candidate.cpp` 所有 Register、StoreRecipe、直接 vector 访问、finalize lambda、GetSourceCapabilities 和 seed 特殊分支。先将实现身份分配与参数所有权分离。重点核对 CopyNativeSampleInput、FinalizePlanCost 捕获的 base 和 FinalizeStagedFilter 二次替换结果。每次更换实现 ID 都须同步更新冻结参数，禁止闭包继续依赖旧表。
2. 在 `search_engine.hpp/.cpp` 和 `physical_candidate.hpp/.cpp` 增加[候选参数合同](architecture.md)。先转通用注册、无 finalize、seed 和 ORDER，再转 child-dependent finalize、Window、Sample、聚合、扫描、CTE 及来源查询。测试中可短期对照两种取值，产品只保留单一权威。
3. 抽取直接读取 CostContext 的最终只读参数。删除 NativePhysicalCandidateRecipe、GetRecipe、StoreRecipe 和按实现 ID 定位参数的容器。注册去重与资源上限移入创建过程，保留既有 ID 稳定性和所有 stale 拒绝条件。确认 callback 未形成 provider → 参数 → provider 引用环。
4. 对比阶段结果、候选顺序、同价决胜、受限工作下的胜者和峰值内存。特别检查 search 中大量失败候选的释放、注册次数、限额及最近 agent 的局部统计读取。参数不得随每个 CostContext 深拷贝。

**出口**选中记录不经 provider ID 查表即可取得其实现数据，仍在活跃 Memo 中校验身份和时效。检查真实搜索与测试 provider。无新重选，无搜索策略修改。

## R6　收口与回退

先核对 R0 清单，复用仍有效的阶段证据。仅补缺失、失效或相互矛盾的证据。每个失败项回到所属阶段处理，修复后只重开受影响项。没有新证据时不重复相同实验或另开架构探索。确实无法判定时，按验收页报告阻塞和解除条件。

按[验收页](acceptance.md)逐项复核并在本目录保存小型报告。若遇失败，沿 R0 观测点定位首次差异。在 R4 前留在原产品入口，R4 后先隔离 R5 的参数差异，必要时按依赖逆序回退本专项切片，保留其他 agent 的增量。不得重置共享分支、静默降级、跳过失败用例或长期维护两条选优路径。仅文档完成不代表任何实现阶段通过。
