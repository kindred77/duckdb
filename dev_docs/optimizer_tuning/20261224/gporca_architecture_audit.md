# CBO 架构审计 · 2026-12-26

[返回主跟踪](主跟踪文档.md) · [产品对齐原则](../../new_optimizer/gporca_alignment.md)

## 结论和取舍

建议第一刀改 **CostContext 对请求身份的持有方式**。同一请求只持有一份不可变键，报价继续持有实际子选择。随后将逻辑统计的复用寿命与全部报价历史脱钩，再收缩历史。先做这两步能分别验证对象和行为，直接删除报价列表会改变统计命中。搜索调度主体已有 GPORCA 的主要依赖和状态，缺少重写整个调度器的依据。

| 顺序 | 发现 | 影响及证据边界 |
|---|---|---|
| 1 | 每条报价按值复制完整请求键，包括 CTE 生产者引用 | 九条样本存留 8072 条报价、2228 个请求。键值相等已逐条核对。可以消除复制，尚未测得耗时收益 |
| 2 | 全量报价历史兼做统计缓存的隐式所有者 | 3256 条报价只剩历史列表持有，其中 3136 条仍可执行。释放须保持重用、前沿和测试可观察性 |
| 3 | 阶段策略集中在入口，逻辑版本变更会整体清空请求与报价索引 | Q542 三阶段用满预算，Q484 两次得到相同根价。只能说明应分解工作，不能证明两个根相同或允许跨阶段复用 |
| 4 | 规范化、选后过滤和可选算子封口定价 | Q306 已有修复前后的实证。动态过滤和启用 OperatorPrices 后的选后决策尚需隔离 |
| 5 | 部分诊断、属性校验和绑定遍历重复 | 可局部精简。必须保留中断、警告、边界验证和独立调用合同 |

此次范围是架构审计。上表排序按证据强度、可删除对象和语义风险，不能视为端到端收益排序。Q628、逐条底线、整体收益仍按主跟踪处理。

## 基准与方法

- 当前仓库 `9ab7859de6e`，产品代码 `61dd7634b39`。参考为相邻 yihudb 仓库 `af834b1187d` 的 `optimizer/libgpopt`，该子树无工作区改动。它含本地计划统计、固定子选择和会话扩展。下文 GP 指这份源码，不外推其他 GPORCA 版本。
- D 和 H 分别以 [src/optimizer/cbo](../../../src/optimizer/cbo) 和 [src/include/duckdb/optimizer/cbo](../../../src/include/duckdb/optimizer/cbo) 为根。GP 默认以 libgpopt/src 为根。行号锁定上述版本。以主 Job 路径对照，同名类、递归优化入口和调试逻辑单独看均不足以判断实际执行。
- 检查普通 SELECT，从 ClientContext 到构造物理算子。另查 CTE、受限预算、绑定、计划失效和调试入口。没有逐一审计全部算子、外部扩展、写语句或分布式后端。未执行全量、未更改产品代码。
- 复用现有 r1/queries、planning-admission/meter.cpp 的测试驱动，仅保留驱动和观察回调，链接当前 libduckdb，不编译历史优化器实现。临时取证位于本机 `build/optimizer_tuning/20261224/architecture-audit/{audit.cpp,queries,identity,counts}`。库 SHA256 为 `a5717298b013e67c684e00c2632be11167dcb57ef74bc98ddf0b75eb02724b17`，与 anti-bounds/final 一致。单线程，16GB，九条只规划一次。观察入口为 DIRECT，调用相同的 SelectStatement/SelectPlan，未测 CLIENT 准入、Seal、Translate 或执行耗时。

## 真实调用链

| 位置 | GP | DuckDB 当前路径 |
|---|---|---|
| 准入与输入 | optimizer/CPlanningSession.cpp:251–356，base/CQueryContext.cpp:65 调 operators/CExpressionPreprocessor.cpp:6462 | src/main/client_context.cpp:404–436 先 ShouldOptimize，命中走 CLIENT。D optimizer/cost_based_optimizer.cpp:1193–1253、1603–1628 管语句和会话，1343–1459 建规则、准备用于搜索的输入、插入 Memo、构造统计与物理提供者 |
| 阶段和根任务 | engine/CEngine.cpp:1615、1869–1918 建根请求并运行 CScheduler，逐阶段提取和 FinalizeSearchStage | D optimizer/cost_based_optimizer.cpp:1409–1467 先生成 incumbent，默认策略再配置阶段。D engine/search_engine.cpp:2019–2197 按阶段建立或恢复根请求，MainJob:588 依赖 GroupOptimizationJob |
| 探索与实现 | search/CJobGroupOptimization.cpp:241、CJobGroupImplementation.cpp:192、CJobGroupExploration.cpp:190、CJobGroupExpressionExploration.cpp:223、CJobTransformation.cpp:161 | D engine/search_engine.cpp:1792 请求未实现的组。D search/memo_search.cpp:932、841、546、414、366 逐组逐表达式调度。实现需先满足探索依赖。不是先跑完所有规则再统一建物理树 |
| 属性与定价 | search/CJobGroupExpressionOptimization.cpp:348、593、625、677、735，base/CCostContext.cpp:267、336、682 | D engine/search_engine.cpp:1527–1754 遍历固定子选择、准备统计和属性，必要时登记强制算子，定价、比较、细化和继续下一组合 |
| 胜者 | search/CMemo.cpp:324–383 选根并沿 PccChild 提取，optimizer/CPlanningSession.cpp:338、440 保留计划并按需生成合同 | D engine/search_engine.cpp:2146–2186 比较有效阶段胜者。D engine/native_plan_selection.cpp:130–161、192–409 沿已选 children 提取。D translate/physical_plan_seal.cpp:195 封口，src/execution/physical_plan/native_physical_plan_builder.cpp:14–70 递归构造 |

准入与规范化后的检查面对两棵不同状态的树。CLIENT 已验证原始入口，DIRECT 需自己验证。NormalizeInput 后再次检查能力并收集 InputRuleEligibility 有独立职责。入口不满足时客户端可走原生路径，已进入搜索而没有可行计划则在 SelectPlan 抛出错误。验收仍须核实实际路径。

## 1. Memo、规则和调度

**保留按组组织和稳定 ID。** GP search/CMemo.cpp:189、258、557 管插入、去重及组合并，CGroup.cpp:341、378、504 管请求查找与插入。H search/memo.hpp:316–350、411–428 表明 Memo 拥有组与表达式，组持成员 ID、代表、排列、请求表和搜索状态，表达式持逻辑快照或物理描述、来源、子组及状态。D search/memo.cpp:1391、1428、2869、2997、3262、3423 分离逻辑插入、带映射归并和物理插入。DuckDB 还要恢复 ColumnBinding、列排列并支持归并回滚。用裸组号替代规范组和排列会丢失坐标。把嵌套结构拆成同名独立类本身没有收益。

**绑定的主要差别在原生改写。** GP search/CBinding.cpp:44、82、121 遍历模式并构造匹配，CGroupExpression.cpp:759 执行变换。D xforms/rule_registry.cpp:350–400、479–511、1157 处理规则集合、绑定历史和变换，native_rule_adapter.cpp:1471、1602、1637 分别枚举绑定并回插结果。native_rule_fragment.cpp:621 起按改写需要选择扫描绑定隔离或写时复制。保留无修改时共享和写入时隔离。优先让只读取子组事实的规则消费已有 MemoExpressionHandle，只有必须调用可变原生接口时才复制片段。尚未逐规则证明哪些复制可删。

**调度顺序已接近参考。** GP search/CScheduler.cpp:111–166 完成、恢复或挂起 Job。D search/search_scheduler.cpp:250、360、394–525 用任务键去重、依赖计数、等待者和可恢复队列。完成后释放 job，保留任务身份并依次唤醒等待者。D engine/search_engine.cpp:1787–1993 先实现、再按 HIGH/LOW 优化及降级，与 GP CJobGroupOptimization.cpp:191–321 对应。组完成、特定请求完成、单个报价完成分别描述不同对象，不能合并成一个状态位。表达式任务额外支持细化输入，局部预算可在登记依赖、比较前沿和报价中断。删除让出点前必须证明恢复位置、扣费和竞争顺序不变。

**阶段切换与恢复要分开。** SearchStage::Validate 要求一次序列内 ID 唯一，OptimizeStage:2078 恢复还要求同阶段、同根请求、同 Memo revision。因此一次默认序列从阶段 1 到 2 不会续跑上一阶段的任务；同阶段再次调用仍可能恢复。GP CEngine.cpp:1720 清理探索历史、重置组状态，CGroup::PocLookupBestForRequest 可跨阶段查找匹配的请求。当前实现也比较旧根，但必须通过统计和实现版本检查。不能把旧胜者跨版本无条件复用。

## 2. 请求身份、报价与实际保留量

GP base/COptimizationContext.cpp:119–169 按阶段、组和请求属性匹配，有外部引用时再比统计输入。GP base/CCostContext.cpp:50–110 引用请求、表达式和子项，析构释放。GP search/CGroupExpression.cpp:269–297 判定相同请求和子选择是否已报价，310–380 按请求号及计划统计相关的子选择比较、保留更好者，394–449 执行定价。参考实现也保存多个成本上下文。

D engine/search_engine.cpp:313–330、372–469、664–690、729–819 规范化请求、散列定位再完整比较。组的表指向会话中的 OptimizationContextId。上下文持有完整键，键包含物理需求、环境、版本、阶段、关系统计列、外层与 CTE 统计以及生产者计划。生产者按对象身份和执行策略区分，校验其实际统计对。相同行数或相同输出列均不足以合并。

**观测方法。** 在 SelectPlan 已得 best、尚未 ExtractPhysicalTree 的回调中，遍历 GetContextCount 和各 cost_contexts。用 const 引用取记录，计数 use_count() == 1，核对 context ID 和键值相等。胜者按 children 可达的不同 CostContextId 计数。前沿为各请求 frontier.size() 之和。不同查询不共享会话。表中各列有交集，不能相加当作对象总量。

| SQL | 存留请求 | 列表记录 | 仅列表强持有 | 其中可执行 | 前沿 | 胜者 | 前沿比较计数 |
|---|---:|---:|---:|---:|---:|---:|---:|
| Q808 | 8 | 16 | 8 | 8 | 8 | 4 | 8 |
| Q363 | 18 | 90 | 35 | 34 | 53 | 5 | 147 |
| Q748 | 22 | 60 | 21 | 19 | 35 | 6 | 94 |
| Q05 | 9 | 38 | 11 | 11 | 27 | 3 | 41 |
| Q740 | 92 | 233 | 98 | 98 | 134 | 8 | 253 |
| Q484 | 183 | 1444 | 612 | 612 | 831 | 15 | 20276 |
| Q542 | 1845 | 5976 | 2367 | 2255 | 3521 | 20 | 13789 |
| Q306 | 45 | 199 | 98 | 95 | 99 | 5 | 213 |
| Q307 | 6 | 16 | 6 | 4 | 8 | 3 | 14 |
| 合计 | 2228 | 8072 | 3256 | 3136 | 4716 | 69 | 34835 |

这些是九个结束点的合计。版本失效已清理的对象、尚未发布的报价、历史阶段根单独持有的图未完整计入。Q484 的比较计数高于 Q542，不能按报价数推算前沿比较开销，更不能只保留最低总价。父节点还区分批次、统计、完成阶段和内存释放情况，见 D engine/search_engine.cpp:333–359、1141–1319。

### 2.1 首选改动：共享请求键，保持搜索行为

H engine/search_engine.hpp:99–168 和 D engine/search_engine.cpp:986–1009。BeginCosting 已写 context ID，又执行 `cost->key = context.key`。本机 sizeof(CostContext) 为 1896 B，键为 480 B。Q542 的 5976 份内嵌键占约 2.74 MiB，另在这些键中数到 17061 个 required.columns 元素、11196 个 cte_plans 元素。它们是重复出现的元素数，并非不同列数或不同生产者数量。

建议在请求唯一化成功时冻结键，让请求与报价共享同一不可变值。保留 ID 作为当前表中的定位符。不要让报价强持有包含 best 的可变请求对象，否则容易形成环。也不能只存 ID 或借用请求字段，因为 SynchronizeInputs 可清空上下文，而 SearchResult、阶段结果、CTE 生产者和固定子选择仍可能持有报价。提取时仍要读取 key.stage、group、required、版本及输入。保留这些校验。

可省上限按复制和存储衡量。新增持有成本包括指针、控制块和每个请求的分配。小查询可能不划算。首个实验仅替换键的所有权，拒绝同时改散列、等价关系、预算、规则或统计。先测试跨阶段旧结果、CTE 和中断后读键，再对照九条每阶段工作、请求、报价、赢家及有序子选择。若分配和复制无净改善或搜索轨迹改变，撤回并重新判断。

### 2.2 第二项：分开历史记录与统计依赖

D engine/search_engine.cpp:1029–1038 对每次发布追加强引用，包括被剪枝和不可行的记录。生产 src 下对 cost_contexts 的直接使用只有声明和追加，测试观察器大量遍历它。与此同时 State:529 的 logical_statistics 是弱引用表，1081–1087 锁定历史报价，1135 保存可复用来源。列表实际延长了统计来源的寿命。Q542 的 2367 个仅列表持有对象，其结构体大小合计约 4.28 MiB，与键的估算重叠。该数既不代表可立即释放的 RSS，也不保证报价在此前未被使用。

将历史强引用改为仅在有检查需求时保留之前，先量化弱引用命中中有多少来自仅列表持有者。若依赖显著，优先沿用当前逻辑统计表，只保留命中所需的不可变派生输入与结果，避免通过 children 留住整个计划图。沿用版本失效与资源上界。校验总命中、统计内容、子项次序、剪枝、预算、前沿和获胜参数。禁止把 use_count 当作生产策略。若独立保存统计反而扩大保留集或改变搜索，则停止。

GP 的报价去重也不能直接照搬。当前种子与正式报价允许不同回调和参数，模板一致不保证同价。第二轮 planning-price 已量过部分固定组合，Q542 的该类可省时间仅约 3.65 ms。上述两项针对内存所有权，不重新做种子跳价实验。

## 3. 搜索阶段、统计与物理属性

**策略与引擎。** GP search/CSearchStage.cpp:130 默认单阶段开放探索，CEngine 可以接受多阶段策略。D optimizer/cost_based_optimizer.cpp:232–257、1011–1176 由 InputRuleEligibility 同时记录输入特征、修改禁用集合、按初始价和形态配置阶段。默认阶段 0 的探索集合为空，仍有实现和定价。后续按条件提前定价、限制展开、重新定价。显式配置需保留独立行为。参考默认值不能替代 DuckDB 的有界搜索。

**失效范围。** D search/memo.cpp:1391–1425、3262–3338、3740 区分逻辑版本、修订、组属性与来源。D metadata/statistics_provider.cpp:609–618 在版本或属性纪元变化时清理组统计和依赖构建。D engine/search_engine.cpp:559–585 依据统计或实现版本变化清理请求、逻辑统计表和上下文，RebindRoot 按原请求重建。物理模板登记与逻辑变更应分别看待。这里存在组级证据与会话级失效范围不同的现象，未证明可缩小失效范围。

| 样本 | 各阶段可选工作 | 各阶段根价（约） | 观察点仍在表内的请求 |
|---|---|---|---|
| Q542 | 4096 / 37500 / 258309 | 7.963 亿 / 7.963 亿 / 7.963 亿 | 阶段 1 有 33，阶段 2 有 1812 |
| Q484 | 642 / 10018 / 4096 / 52708 | 10.362 亿 / 366 万 / 10.362 亿 / 366 万 | 阶段 2 有 5，阶段 3 有 178 |
| Q740 | 1287 / 6615 / 4096 / 5755 | 2.517 亿 / 588 万 / 2.517 亿 / 588 万 | 阶段 2 有 12，阶段 3 有 80 |

Q542 总预算 300000 含阶段前 95，前两阶段分别触及局部上限，最后总预算耗尽仍有胜者，最终选阶段 1。Q484、Q740 的末阶段恢复了早期低价。不可按同价删除末阶段。下一次仅对已观察到的失效边界计数，分别记录逻辑成员新增、组归并、来源变化、模板变化、可见变换集合与请求依赖。优先找同版同一派生可重复使用的证据。跨阶段持有旧报价还需证明统计、属性、候选完备性、实际生产者及预算合同，不能去掉 stage 字段做缓存命中。

**物理职责。** GP operators/CExpressionHandle.cpp:304、323、525，CPhysical.cpp:1120–1177 和 engine/CEngine.cpp:2241 将派生、算子需求与强制属性判定协作完成。DuckDB H operators/physical_operator.hpp:100–263 声明请求数、子序、输入需求、细化、属性与成本入口。D engine/physical_search_session.cpp:8–24 组装快照、请求、模板、报价和种子，request_scheduler.cpp:7 负责可恢复的候选准备，并不调度 Job。expression_request.cpp:18 和 request_properties.cpp:98 负责请求与列映射。recipe_catalog.cpp:24 对有限类型的参数做复用。search_engine.cpp:1192–1263 在子选择确定后剪枝和调用 cost/cost_model.cpp:771。DuckDB 的资源与批次成本有独立语义，不照搬 GP 系数。

- 具体重复点为 H operators/physical_operator.hpp 的 Enforce 调用 Satisfies 后，D engine/search_engine.cpp:1612–1620 在 REQUIRED 路径调用 physical_search_session.cpp:84，后者再次检查同一属性。D base/properties.cpp:185 还会校验两侧并逐列查找。若后续测得显著，再把已判定的需求传给枚举入口。直接调用 GetEnforcers 的测试仍需合法性检查，提取时的校验也应保留。
- D engine/request_scheduler.cpp:7 与 search/search_scheduler.cpp:250 的命名容易混淆。前者宜随职责整理改为表达候选准备的名称，例如 CandidatePreparation。规则资格、是否能生成候选、阶段是否启用、当前是否有预算必须分开解释。优先消除重复决定，避免单独开展批量改名。

## 4. 规范化、胜者提取与翻译边界

### 进入 Memo 前

D xforms/native_rule_adapter.cpp:366–840 同时检查输入特征、调用原生化简、裁列、统计与窗口等优化。参考也有 CExpressionPreprocessor，不能因存在预处理就判定越界。关键是可选物理形态是否在竞争前被固定。

Q306 是可复核反例。主跟踪 anti-orientation 的首次原型为证明反连接不相交而使用 FULL。src/optimizer/statistics_propagator.cpp:237–242 还会调用 CompressedMaterialization，投影改变变换来源，D xforms/native_rules.cpp:1587–1597 限制已变换连接的再次交换。结果是过滤后的低价方向消失。当前 D xforms/native_rule_adapter.cpp:733–735、765–780 只为连接判界时走 FILTER_SIMPLIFICATION，修复后两块 B 执行约 12–13 ms。已有其他 FULL 请求时仍会进入完整路径。不能从该例推断所有压缩都应关闭。

建议在已有规范化入口区分语义必需、精确消除、能改变候选形态的预处理。对每个 FULL 调用核实真正的消费者，以混合触发反例证明是否提前锁定物理选择。只有被证明丢失候选时才把可选变换迁回对应 Xform，避免重复生成和双轨并存。

### 胜者和逻辑视图

H operators/physical_plan.hpp:61–109 由 PhysicalExpression 共享算子定义、独占绑定和子树。D engine/native_plan_selection.cpp:192–235 复查版本、需求、阶段和物理来源，409 附近按选中的生产者恢复 CTE 实例。物理计划按出现位置独立绑定，同一成本节点可有多个使用位置，不能直接共享可变执行节点。

WithLogicalView:573 通过 TakeLogicalTree 和 RestoreLogicalView 临时移动逻辑算子、挂接覆盖链并恢复。应按移动、校验、容器和遍历计量，不能按整树深复制估算。普通路径在存在 TopN 绑定、连接过滤或验证时共同进入一次，Seal 对最终语句根再进入一次，EXPLAIN 展示另有消费者。后者要处理语句包装、独立输入、作用域、绑定解析和副作用，不能直接删掉。若要合并，先证实同一最终语句、相同作用域和操作先后关系。

### 两处选后决策

1. **连接过滤。** D engine/native_plan_selection.cpp:381–394 按选中实现收集端点，146–156 对恢复出的树调用 JoinFilterPushdownOptimizer。src/optimizer/join_filter_pushdown_optimizer.cpp:1126–1150 在部分路径按估计决定是否采集最小最大值，随后调整条件次序，1210–1268 绑定动态过滤目标。选中端点限制了操作范围，且 selected 路径跳过 MakeRedundantProbeFiltersAdaptive。可确认部分资格和工作在胜者确定后决定，未证实因此造成错排。若候选之间可达目标或过滤收益不同，应在候选定价前公开这些差异，提取只绑定确定目标。运行时按真实数据执行安全检查仍有必要。
2. **可选算子定价。** 顺着 D translate/hash_join_execution.cpp:29、access_execution.cpp:171、aggregate_execution.cpp:148–151 的 Seal 继续看，src/selfevol/integration/filter_binding.cpp:493–501 的 Bind 调到 252–297 的 Select，在安装 OperatorPrices 时调用 Price 并返回注册回调。src/selfevol/integration/maintenance_binding.cpp:347–355 提供安装入口，src/execution/operator/projection/physical_projection.cpp:85–90 的 Allowed 使用注册结果。说明启用该机制时，封口仍能按价格决定已选物理算子是否使用一种计算实现。这里没有重选连接树，未安装该状态的普通路径直接返回空注册。此次未启用该功能，也未据此归因九条样本。若此选择属于产品优化策略，应让候选携带冻结的可用性、价格与选择，Seal 只核验并登记。若只用于试验，应证明试验隔离和关闭时的等价性。不要把计算实现的试验权限直接并入 SQL 语义身份。

**区分 Seal 与 Translate。** H translate/execution_mapping.hpp:26–50 的同一映射接口跨 Extract、Rebind、Validate、Seal 和 Construct。D translate/physical_plan_seal.cpp:195–206 先解析绑定再冻结。真正的 CBOPlanTranslator::Translate 之后构建器调用已选 mapping.Construct，校验类型和来源。抽查的哈希连接、聚合与顺序实现按冻结形态构造，未发现此入口重新竞争物理树。仅审查 Translate 函数会漏掉前述 Seal 阶段的定价调用。建议按调用时机界定责任，不按目录名判断。

### 诊断与适用范围

D optimizer/cost_based_optimizer.cpp:1475–1504、1528–1557 在常规路径也读取候选记录、构造 alternatives、重走选中出现位置并收集实现与警告。src/main/client_context.cpp:432–433 只取完成状态和 outcome，测试及其他直接调用者可读取完整 GetInfo。可以先拆出必须交付的警告和结果状态，再评估是否按观察需求生成明细。不能直接删除遍历或改变 GetInfo 可观察性。

Q628 的严格差异仍独立开放。H base/properties.hpp:76–109 的 OrderSpec、源顺序及批次能力不能直接证明同一哈希键内逐行次序。既有 aggregate-feed 显示即便同方向、同分块，仍有 97 组不同。未证明构建链首个置换来源之前，不引入无来源的“等序”属性，不从相同物理类型推断浮点逐值一致。

## 5. 执行建议和验收门槛

1. 先只做请求键所有权实验。复用 test/optimizer/cbo_search_engine.cpp:370、410、714、899、1075、6773、6924、6992 现有请求隔离、合并、前沿、预算、生产者及断点测试。增加跨清表后读取旧结果的反例，核查销毁、异常、访问旧对象和 ID 重用。保持 SearchResult 语义及已有资源上限。用相同九条规划输入对照，测键副本和实际分配，观察器耗时排除在正式窗口外。
2. 第一项通过后再查历史列表的存活依赖。保持 test/optimizer/cbo_plan_selection.cpp、cbo_physical_candidates.cpp 的固定根检查能力。新旧版本的统计复用、请求、固定子项、赢家、预算停止点应逐项解释。内存收益按实际分配和峰值单独报告，不能把结构体大小相加当作 RSS 改善。
3. 阶段失效与选后决策分别立项。前者先证明可共享工作且不丢掉更优候选，后者先补启用、关闭、状态变化和计划重用的绑定检查。禁止将多个机制放入同一次性能对照。若出现正确性问题，优先处理。若没有能区分方案的证据，保留当前行为。

本审计完成即结束本阶段。以上为下一轮建议，未声称已实施。原始 804 条、浮点逐值、逐条 E/X、规划 P、整体净收益、成本竞争与留出要求均不变。
