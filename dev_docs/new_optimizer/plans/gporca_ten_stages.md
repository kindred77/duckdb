# CBO 对齐 GPORCA 的十阶段重构方案

[主跟踪文档](../gporca_alignment.md#当前剩余事项的统一执行顺序) · 实施中，启动基线见主清单 · 本地基线 `cbo_20261204@eecf49ca3d0`

## 目标与决策

将表达式身份、属性推导、搜索状态机、成本竞争和计划抽取对齐 GPORCA。阶段 1–6 合为**一个核心架构专项**，只有一个集成出口。阶段 7–10 在这一基础上迁移逻辑变换、统计推导、连接枚举和成本模型。阶段号表示依赖顺序，与主文档的 A0–A7、规则 P0–P5 和产品验收编号相互独立。

不因历史兼容工作量、改动文件数量或投入回报降低对齐目标。以实现职责、所有权、调用顺序、等价关系和可观察行为验收。保留 DuckDB 的类型、表达式语义、内存管理、取消和向量执行，保留 Rocks 与 SelfEvol 扩展。工程投入不设上限，运行时搜索仍须遵守预算和资源限制。

- [物理算子重建](physical_rebuild.md)和[规则统一](implementation_rule_dispatch.md)的验收作为基线。前者已移除集中式候选提供方，后者已有静态规则集合、动态发布、绑定与多结果。只迁移仍有差距的职责，不能重复申报已完成项。
- 本方案将规则专项当时独立保留的跨 origin 等价去重纳入阶段 2，直接以正确性和结构对齐验收。保留原始验证记录。主文档现有 A5.6、A6、A7、[S5 覆盖矩阵](../acceptance/s5_coverage_matrix.md)和[S5/S6 产品门](s5_s6.md)继续有效，不能用核心架构验收替代。
- 每项偏离都要登记上游路径与函数、本地入口、差异原因、影响和验证用例。仅接受可复现的宿主语义、资源、平台或扩展约束。默认切换、分布式运行时和自动训练另行决策，不能据单机结果宣称覆盖。

## 参考源码和基线

上游固定为 [Apache Cloudberry GPORCA](https://github.com/apache/cloudberry/tree/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca)。下文上游路径默认相对 libgpopt/src，本地路径默认相对 [src/optimizer/cbo](../../../src/optimizer/cbo)，接口见 [CBO 头文件](../../../src/include/duckdb/optimizer/cbo)。实施时记录实际提交与此基线的差异，沿用[既有机制映射](../reference/migration_map.md)，不覆盖历史指纹。

| 阶段 | 上游关键入口 | 本地优先检查点 |
| --- | --- | --- |
| 1 | [CExpressionHandle](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/operators/CExpressionHandle.cpp)、CExpression、COperator | [MemoExpressionHandle](../../../src/optimizer/cbo/search/memo_expression_handle.cpp)、operators、metadata |
| 2 | [CMemo](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/search/CMemo.cpp)、[CGroupExpression::Matches](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/search/CGroupExpression.cpp#L915-L956) | [Memo](../../../src/optimizer/cbo/search/memo.cpp#L3487-L3558)、NextImplementation |
| 3 | [CReqdPropPlan](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/base/CReqdPropPlan.cpp)、[PcrsChildReqd](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/operators/CPhysical.cpp#L565-L625) | [InputRequirements](../../../src/optimizer/cbo/engine/input_requirements.cpp#L13-L166)、base/properties.cpp、engine/request_properties.cpp |
| 4 | [COptimizationContext](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/base/COptimizationContext.cpp)、[CCostContext](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/base/CCostContext.cpp)、[PccComputeCost](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/search/CGroupExpression.cpp#L443-L505) | [SearchEngine](../../../src/optimizer/cbo/engine/search_engine.cpp#L984-L1125)、cost/selected_cost.cpp |
| 5 | [CXformResult](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/xforms/CXformResult.cpp)、CMemo::PexprExtract | [ExpressionRequest](../../../src/optimizer/cbo/engine/expression_request.cpp)、engine/recipe_builder.cpp、engine/recipe_catalog.cpp、translate/physical_plan_seal.cpp |
| 6 | [CSearchStage](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/search/CSearchStage.cpp)、[CJobGroupExpressionOptimization](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/search/CJobGroupExpressionOptimization.cpp)、[CEngine](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/engine/CEngine.cpp#L729-L803) | [优化入口](../../../src/optimizer/cbo/optimizer/cost_based_optimizer.cpp#L1021-L1110)、search/memo_search.cpp、search/search_scheduler.cpp |
| 7 | [CBinding](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/search/CBinding.cpp)、[CXformPushGbBelowJoin](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/xforms/CXformPushGbBelowJoin.cpp) | [聚合下推](../../../src/optimizer/cbo/xforms/native_rules.cpp#L2184-L2204)、xforms/native_rule_adapter.cpp、native_rule_fragment.cpp |
| 8 | libnaucrates 的 [Filter](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libnaucrates/src/statistics/CFilterStatsProcessor.cpp)、[Join](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libnaucrates/src/statistics/CJoinStatsProcessor.cpp)、[GroupBy](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libnaucrates/src/statistics/CGroupByStatsProcessor.cpp)、[ScaleFactor](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libnaucrates/src/statistics/CScaleFactorUtils.cpp) | [统计提供方](../../../src/optimizer/cbo/metadata/statistics_provider.cpp)、[扫描估算](../../../src/optimizer/relation_statistics/relation_statistics_scan.cpp) |
| 9 | [CLogicalNAryJoin](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/operators/CLogicalNAryJoin.cpp#L211-L215)、[DPv2](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/xforms/CXformExpandNAryJoinDPv2.cpp#L142-L149) | [Join 图枚举](../../../src/optimizer/cbo/xforms/native_join_rules.cpp#L58-L108)、CreateNativeJoinRule |
| 10 | [libgpdbcost 的 CCostModelGPDB](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpdbcost/src/CCostModelGPDB.cpp) | [CostModel](../../../src/optimizer/cbo/cost/cost_model.cpp)、cost 下的各算子模型及 Rocks 扫描工作量接口 |

### 本次源码复核与适用边界

本次静态复核以 DuckDB `2b45a6ad558` 和本地 `yihudb@40cf0a183924` 的 `optimizer/libgpopt` 为准，只读 GPORCA 内核。上表 Cloudberry 固定版本继续作为上游基准。下表按函数定位，本地分支的扩展需与上游分列，不能据此声称已跑过上游对照。

| 源码证据 | 影响及处理阶段 |
| --- | --- |
| `CPhysical::UpdateOptRequests/LookupRequest` 将属性请求组合映射到请求号，`CPhysicalHashJoin::Ped` 根据已选输入请求分布。本地 `GroupOptimizationJob` 为各请求复制完整 candidate 入堆 | 1、3、6 让算子声明并解码合法组合，按需枚举请求，保持优先级、子优化顺序和预算可恢复性 |
| `CEnfdProp::FEnforce/FOptimize` 有四种决策，`CEngine` 同时检查顺序、分布、重扫和分区传播。本地 `PhysicalOperator::Enforce` 只有三态，`PhysicalSearchSession::GetEnforcers` 在已满足时直接返回，`RequestScheduler::Prepare` 仅生成 Sort | 3、5、6 一起改决策、生成、Memo 身份与调度。只加 Motion 类型仍会漏掉可选强化路径 |
| 本地 GPORCA `CGroupExpression::FCostContextExists` 还比较 `UlOptReq` 和 `FMatchesChildSelections`，`CMemo::PexprExtractSelectedPlan` 沿固定选择抽取。DuckDB `ExpressionOptimizationJob` 迭代子 frontier | 4、5 仅比较父子上下文 ID 会误复用。保留峰值内存及不同属性的非支配解，抽取时不得重新查当前 best |
| `CGroup::PgexprBestPromise`、`CCostContext::FNeedsNewStats` 和 `CEngine::FSafeToPruneWithDPEStats` 分别处理统计来源、重推和剪枝安全。本地 `SelectedQuote`、`PriceCost` 和 CTE 输入细化可能改变估计 | 4、6、8 明确统计有效范围和下界证明，禁止把实现规则的 promise 当成统计置信度 |
| `CJobGroupOptimization::Init` 关联上下文及等待队列。本地 `EnsureContextTask`、`RefreshRoot`、`ContinueSeed` 和 `REFINE_INPUT` 管理复用、重建和补充请求 | 6 验证共享请求只调度一个有效任务、唤醒全部等待者并处理失效，保留 DuckDB 的低预算可执行保底 |

## 核心架构专项（阶段 1–6）

### 统一调用流程与迁移约束

1. 查询入口固定配置、元数据、统计版本和发布快照。导入一次绑定语义，建立逻辑表达式及 Memo 等价组。
2. 逻辑算子声明候选集合，加入动态规则集合，按探索或实现类别、阶段与开关筛选。对合法绑定运行变换，消费当前规则的结果后释放临时对象。
3. Memo 持有不可变算子及子组引用。Group 查找优化上下文。物理表达式针对具体优化请求推导子要求，按照算子规定顺序优化子组。
4. 基于已选子上下文验证可行性、属性、统计和资源，插入必要的强制算子。对有效组合查重、定价和更新胜者。Job 只持有进度与临时状态。
5. 由根胜者沿子上下文抽取物理树，固定布局、输入角色和执行版本。Translator 只执行冻结的映射，不能重新选择算法。

**共用基线。** 改造前在同一提交分别记录普通 Scan–Filter–Project、Hash Join–Aggregate、排序与 TopN、CTE 重扫、Rocks staged/lookup 和 SelfEvol 融合的完整调用链。区分初始计划、常规竞争、属性强制与发布路径。记录构造、复制、共享、释放和暂停恢复位置。现有名称相似不代表重复分配，先核实所有者。选 Scan 和二输入 Join 作贯穿六阶段的首批样例，随后覆盖全部物理族、语句包装和强制器。各阶段可独立提交和复测，禁止长期双写或让第二套优化器作生产兜底。

### 核心阶段补充验收

以下五项随对应阶段验收，阶段 1–6 集成时联合复查。

| 阶段 | 要求 | 必须出示的对照 |
| --- | --- | --- |
| 2、4、5 | 分开物理语义、请求、成本组合、调度顺序、平价选胜和诊断来源。替换 PreferPlan、LaterCandidate 和重复检查对唯一 origin 与 RecipeCatalog 登记次序的依赖 | 颠倒登记和合组次序，对比完整与逐步恢复的规范候选、平价胜者及低预算调度轨迹 |
| 3、4、6 | 对照 CEngine::FCheckReqdProps，在子优化前排除可证明非法、冗余、不兼容或无进展的请求。依赖子选择的判断保留在 ValidContext 和属性强制检查 | 缺属性用列、空顺序 Sort 等反例不启动子优化和报价。未知属性保留竞争，子选择后再检验 |
| 3、5 | 分列逻辑输出、父请求、算子使用、实际读取、物理交付和统计需求。同步迁移 BindSelectedLayout 的全宽假设 | 从原生及 Rocks 扫描经 Join、CTE、聚合、SelfEvol 到抽取、Seal、Translator 和执行核对列映射、宽度与计费。中间节点不为恢复布局补回无用列 |
| 4、5 | 在依赖确定的最早位置分物理表达式、请求、实际子选择组合查重。覆盖 PrepareCost 中先于 PriceCost 的工作 | 分别计数定义构造、请求准备、统计推导、参数登记、报价、最终定价。改变统计、绑定、能力、发布版本或子选择时验证失效 |
| 4、5 | 分离查重信息与完整 CostContext 所有权。追踪创建、定价、支配、失效、抽取和释放，避免 cost_contexts 为诊断保留全部落选及剪枝对象 | 压测多组合并记录存活数、高水位和保留字节。非支配解及父计划固定子解仍可抽取，无主对象和取消后的临时对象及时释放 |

其他复核建议仅作技术参考，不增加独立工作包。

### 分布式扩展合同（贯穿十阶段）

落实[总体设计第 12 节](../design.md#12-分布式前置设计)。本轮完成优化器接口、通用属性机制及隔离的规划验证。单机生产仍仅交付本机可执行计划。沿用 `LocalTopology`、分布属性、现有物理表达式、Job 与成本模型，禁止另建分布式 Memo、调度器或选胜路径。下表是各阶段的退出条件，1–6 的框架验证不等待后续校准。

| 阶段 | 必须交付和验证的行为 |
| --- | --- |
| 1–2 | Handle 可读取每个输入要求、已选兄弟的真实派生属性、拓扑及能力快照。区分 host 与 worker、本机并行与跨机分布。输出放置、分布键及其类型、相等语义、Hash 标识、NULL 归属、复制语义和 Motion 目标按实际执行语义参与物理判等。父要求不写进共享算子。跨组重映射失败拒绝复用。宿主元数据仍取自 DuckDB。 |
| 3 | 区分分布描述和匹配策略，对照 `CEnfdDistribution::FCompatible` 验证 Exact、Satisfy、Subset 的方向及适用类型。列出 ANY、单点、Hash、复制和未知分布的满足矩阵及不支持项。ANY 表示无要求，未知分布不能证明共置。不同分区映射、哈希语义或 NULL 语义不得误判共置，复制行不能重复计入逻辑结果。 |
| 3–4 | 算子逐输入声明要求并推导输出。用等值 Hash Join 验证共置、广播合法侧、单侧或双侧重分布、集中五类请求。按已选侧分布和等价键映射另一侧。投影丢失分布键时降级，外连接保留侧、相关输入、CTE 共享和未解决的分区依赖按合法性限制。区分全局与局部顺序，普通 Gather 不保证全局有序。 |
| 4–5 | 拓扑、放置、匹配策略和可用能力变化时隔离上下文或验证失效。以同一物理树表达 Gather、Broadcast、Hash Redistribute 及有序汇聚的语义和输入输出要求。区分单机 CTE 的 `ExchangeFlow` 与跨机 Motion。无执行映射的模拟计划只允许在测试中检查抽取树，不能成为生产 seed、best 或进入 Seal 和执行器。 |
| 6 | 将 `InputRequirements::SupportsRequest` 等处的单机限制归入宿主能力检查，保留生产拒绝行为。用测试提供方注入多机能力和确定性报价，走同一套请求、强制、剪枝、恢复及抽取流程。能力缺失时明确不可行，禁止伪造满足、忽略 Motion 或降为本地计划。 |
| 7–9 | Xform 保留分布键的列血缘和依赖。统计区分全局、各节点及最重节点行数、宽度和倾斜，未知值显式标记。Join 枚举结果及局部/最终聚合可提出不同分布请求，逻辑估价不得提前消除必要的物理竞争。聚合拆分需先验证可合并性。 |
| 10 | 为本地搬运、跨机发送和接收、广播扇出、序列化、并行关键路径、内存及溢写保留独立计量输入。区分总传输量与最慢节点负载，明确由哪个节点计费。使用合成价格检查相对排序和下界，未测网络参数不作为生产标定值。 |

**最小验收。** H=1 对照现有结果、计划及开销，并拒绝仅多机可行的请求。H=2 和 H>2 在隔离测试中改变表大小、共置、倾斜和报价，让不同合法方案分别取胜。固定一个小图穷举合法组合，对照完整、逐步恢复和关闭剪枝的结果。增加一次发布算子与内置算子在不同分布要求下竞争的验证。无能力、版本变化及非法广播反例必须被拒绝。以后提供新 Motion 的算子、价格及执行映射应可复用这些接口，不改 Memo 判等框架、上下文查找、Job 状态机或抽取算法。

**范围止于规划。** 本轮不要求真实网络传输、运行时 Fragment/Stage 调度、跨节点事务、故障恢复或真实集群性能验收。不得为测试开放可由生产 SQL 启用的模拟开关。

### 阶段 1　表达式、算子与统一访问

**问题。** 本地已有 MemoExpressionHandle、逻辑快照和类型化物理算子，但请求、成本和翻译仍各自读取来源、槽位和输入。先确定读取边界，避免后续把整套候选状态搬进另一对象。

- 对照 COperator、CLogical、CPhysical，逐族列出语义参数、Hash/Matches、输入角色、输出映射及属性接口。物理定义不持有某次搜索的成本、可变执行对象或 Job 进度。
- 扩展现有 Handle，使绑定树、GroupExpression、已选 CostContext 三种来源按同一语义读取子节点、标量使用列、关系属性和统计。说明每种来源允许的读取，缺失子计划时禁止用代表成员代替胜者。保留预算、版本及作用域校验。
- 明确 CExpression 对应的变换结果与抽取树寿命。Memo 引用不可变定义，临时绑定随规则释放，执行树取得独立所有权。保留 DuckDB 类型、排序规则、相关列、易变性和异常语义。

**退出检查。** 对三种来源比较同一表达式的列与统计映射。覆盖未绑定输入、重复列、相关子查询、无效版本、取消和恢复。给出每个旧字段的唯一写入者、读者及迁移去向。

### 阶段 2　Memo、Group 与跨来源去重

**问题。** 当前物理 Hash 与相等检查均包含 logical origin，implementation_link 和 NextImplementation 按唯一来源遍历。仅删 Hash 字段会造成漏查或错误复用。

- 对照 CMemo 插入、重复组识别、合组和重新索引流程。先将物理枚举迁到规范 Group 的成员集合，再迁移种子、调度、统计、发布请求和抽取中依赖 origin 的读取。来源变换和原始逻辑表达式只承担追踪及规则兼容性职责。
- 在规范坐标下定义算子语义与子组等价，哈希碰撞后完整判等。默认输入有序。只有算子明确允许且列映射、条件、构建侧与探测侧均可正确重映射时才规范化输入顺序。合组时重新定位父引用、检查循环并维护统计与上下文有效性。
- 将实际影响执行的参数、列绑定、融合路径语义、发布代次、ABI 和版本放入物理定义。上下文相关统计与成本留在上下文。不能因来源不同永久分裂等价项，也不能将可用条件不同的实现误合并。逐族迁出 origin 依赖后删除唯一来源链及其重复索引。

**退出检查。** 两条不同逻辑路径产生语义相同的 Hash Join，只保留一个物理成员，两条路径可得到同一正确结果。交换敏感 Join、不同残余谓词、列映射、动态版本必须可区分。追加、合组、取消、回滚和恢复后对比规范化的完整候选集合。

### 阶段 3　属性体系与候选级列裁剪

**问题。** InputRequirements::AppendColumns 当前按 Group 布局填充全部槽位。已有 RemoveUnusedColumns 能提前缩窄布局，但不能单独证明各物理请求按需读列。

- 建立关系、标量和计划派生属性与关系、计划要求的对应表，覆盖输出列、使用列、定义列、键、函数依赖、约束、最大基数、外部引用、顺序、分布、重扫、CTE 与分区传播。复用宿主列身份，跨 Group 用显式映射处理别名、自连接和重复输出。
- 按 PcrsChildReqd，将父需求与本节点使用列合并，扣除本地定义，和该子组输出取交。逐个输入补足连接键、过滤、分组、排序、窗口、行标识及隐式执行依赖。统计需求独立传递，不能仅为估算把列加入执行输出。
- 分离扫描实际读列、过滤后输出及用户列顺序。向原生和 Rocks 传递列集合并据此重算宽度、解码、内存和 IO。表函数不支持投影时按实际全读计价。保持 COUNT(*) 零输出、隐藏列、staged 回表及主键定位要求。
- 对齐属性满足判断与强制器生成。验证顺序、重扫、分区和 CTE 输入之间的约束。单机无法交付的分布属性明确判不可行，不能伪造满足性。

**退出检查。** 同一 Group 分别请求窄列和宽列，检查上下文、物理 scan.column_ids、projection_ids、Rocks 实际读页及成本。用 100 列表执行只投影 a、b 且按 c 过滤的查询，区分过滤必读、元数据已消除过滤和不支持下推三种情况。覆盖跨输入同名列、外连接 NULL、窗口和多消费者 CTE。

**强制属性的共同协议。** 对照 `CEnfdProp`、`CEnfdDistribution::Epet`、`CEngine::FValidCTEAndPartitionProperties`。先检查输出列、CTE 生产者与消费者、分区依赖、作用域及宿主能力，再按属性决定是否生成强制器、是否允许原组合直接定价。禁止把普通属性不满足一律当成可以 Sort 修复。

| 单项决策 | 原组合直接定价 | 枚举对应强制器 |
| --- | --- | --- |
| Unnecessary | 是 | 否 |
| Optional | 是 | 是 |
| Required | 否 | 是 |
| Prohibited | 否 | 否，当前组合退出 |

任一禁止项先终止当前组合。其他情况下，仅当所有属性允许时才直接定价。对需要或可选的强化生成独立物理表达式，按子要求继续优化并重新推导**全部**属性。用“重分布破坏顺序，需要上层再排序”验证组合与次序。禁止原组原要求无进展递归，已活跃的相同请求不得环等。验证选择性强化时原方案仍参选，强制器在本轮能被调度且只计费一次。检查 `EnforcedOrder`、Memo 插入和发布校验等全部调用点，通用化不得放宽外部算子冒充强制器的限制。未提供真实实现的类别只做合同验证。

### 阶段 4　OptimizationContext、CostContext 和选胜

- 以 Group、搜索阶段和等价计划要求查找 OptimizationContext。核对 Hash 与 Matches 的一致性，统计依赖、外部绑定、环境或版本可能改变结果时隔离或重新验证。沿用现有请求查找，不再创建平行缓存。
- 对照 PccComputeCost，先验证上下文，再在当前 GroupExpression 内按父优化上下文、优化请求号、有序子上下文及**实际选中的子 CostContext** 查重。使用稳定标识及有效代次，不能只看当前 best 或子组 ID。若压缩键，须证明等价。相同请求下有两个 frontier 成员时，分别组合和定价，重复访问同一选择才复用。在绑定、统计或所选子解失效时重新验证或定价，防止 ABA 式的编号复用。
- 对未命中组合创建 CostContext，关联表达式、优化请求及子上下文。对齐 costing、costed、无效及按下界剪枝的处理。无效组合不参与选胜，剪枝下界不得作为可执行成本。通过 PccInsertBest 对应入口维护当前最优，平价选择稳定。
- 将 engine/search_engine.cpp 中种子准备复用与最终定价复用分开计数。比较启用和关闭下界剪枝的结果，验证局部价格与子成本只累计一次。保持低预算首个可执行方案，不能把首个方案当作搜索已完成。

**统计和剪枝。** 区分组基线统计、依赖已选子计划的统计与算子自推统计。记录使用列、作用域和有效代次。按算子规定的优化顺序推导请求，按逻辑输入槽存储选择。子优化前、已选部分孩子后及完整组合分别审查下界。仅在剩余选择都不可能改善可比解时剪枝。若分区消除、CTE 输入细化、外部模型或子统计变化使下界不可靠，跳过该次剪枝。不得因成本较低而淘汰满足不同属性或低内存要求的唯一解。

**退出检查。** 同一有效组合从种子和常规路径到达时，统计查重命中与真实定价次数。改变子顺序、属性、统计、阶段、发布版本分别验证。小图完整枚举作独立对照，覆盖低内存、无候选、强制器、取消和逐步恢复。加入同一子上下文中低成本高内存与高成本低内存两条路径，父级只有后者可行。抽取前改变子 best，仍须执行父级定价时固定的组合。

### 阶段 5　物理候选链清理和计划抽取

[当前成本入口](../../../src/optimizer/cbo/engine/search_engine.cpp#L1082-L1125)仍有候选初始化、最终报价和向上下文回填。历史 Recipes 专项已经移除的旧物理计划路径不重新引入。本阶段检查仍在生产调用链上的对象，按下表迁移。

| 现有对象或路径 | 目标归属与删除条件 |
| --- | --- |
| ImplementationTemplate、PhysicalExpressionDescriptor | 单条规则产出表达式，Memo 接管算子和子组。保留必要插入参数，删除同一语义的多次转换 |
| SearchCandidate、SearchCandidateBatch | 物理身份来自 GroupExpression，要求来自 OptimizationContext，子选择与成本来自 CostContext。枚举位置仅归 Job，移除并行保存完整候选的容器 |
| PendingRecipe、RecipeBuilder | 输出布局与子要求由算子推导。可暂停的准备进度移至现有 Job，消除二次组装和重复身份校验 |
| RecipeCatalog、NativeCandidateParameters | 不可变定义由 Memo 复用，请求参数按上下文保存，执行工厂在封闭阶段绑定。逐项迁移参数复用和版本检查后移除独立注册表 |
| FinalizedCandidate、QuoteProgram | 保留算子局部模型和必要的延迟估价。完成校验后一次写入 CostContext，暂停、失败不能暴露部分结果。删除整份结果来回复制 |
| PublishedRequest、原生请求、强制器 | 共用属性和成本竞争入口。发布路径仅提供绑定证据、模型及执行映射，强制器保留其合法性和防环约束 |

沿根上下文的胜者抽取所选子计划，恢复列顺序、物化、输入方向和输出类型。每个执行实例独立持有可变状态。Translator 只能展开已确定并计价的布局，不得调用旧优化器或再次挑选实现。

#### 候选链与转换次数

当前内置请求从 `ExpressionRequest::Build` 经 `RecipeBuilder::CompleteCandidate`、`RecipeCatalog::Register`、`SelectedCost::FinalizePlanCost` 准备，再由 `SelectedQuote::Evaluate` 生成结果。发布请求另有 `PublishedQuote`。分开画出准备、定价和抽取三段，区分引用、移动及深拷贝。目标路径如下。

1. 每个 Xform 结果只向 Memo 提交一次，得到规范物理成员。Job 只携带成员引用、请求号、上下文、优先级和恢复位置。将 `candidate_heap` 中按请求复制整份候选的路径改为轻量索引或游标，保留确定性顺序。允许短命的单次绑定结果和算子局部工作区。
2. 子选择就绪后，校验、查重、估价、提交均围绕同一 CostContext。每个相同且仍有效的完整组合最多完成一次最终定价。暂停可以保存部分工作，恢复不能重复提交。取消和失败不得污染已发布结果。记录下界、预估、重新验证与真实定价各自的次数。
3. 由 `NativePlanSelection::ExtractPhysicalTree` 沿固定选择抽取一次，按执行实例冻结布局及版本，`Seal` 后只消费一次。审计 `RestoreLayout`、`WithLogicalView` 和 `ConsumeLogicalTree` 的使用方。保留宿主语义、诊断及独立可变执行状态所需的转换，分别计数。生产搜索和翻译禁止经完整逻辑树往返重新决策。第 7 阶段负责迁移旧逻辑规则内部的片段往返。

在相同输入与候选覆盖下，分别记录每个实现、请求、有效组合和执行实例的完整对象构造、复制字节、参数登记、定价及计划抽取次数。迁移后按请求复制完整候选、独立 Recipe 登记、整份报价结果往返回填三项均为零。对原来有重复工作的 Scan 和 Join 样例给出减少量与分配画像。若某项基线只有移动或引用，如实记录，禁止将少一层函数调用折算为性能收益。

**退出检查。** 用调用图、源码引用、构建清单及分配画像证明旧生产路径退出。比较每个有效候选的参数注册、对象分配、共享引用、逻辑树复制和定价次数。逐个复核不再使用的文件、头文件、测试替身及调试入口，禁止仅以更名或文件缩短验收。

### 阶段 6　搜索引擎、Job 和阶段策略

**现状。** cost_based_optimizer.cpp 按扫描、过滤后聚合连接、主导排序等形状构造 early_rules。基线还覆盖单次引用 CTE 内联后暴露的有序扫描，以及多分支 DISTINCT 在输入展开前的优先定价。其目的包括避免预算耗尽前漏掉有价值的候选。迁移必须保住这些收益。

1. 对照 CEngine、CSearchStage、CJobGroupOptimization、CJobGroupExpressionOptimization 和 CJobTransformation，列出本地探索、实现、子优化、强制和定价 Job 的入口、依赖、等待、唤醒、完成及终止条件。将现有状态逐项映射，禁止跨阶段读取未完成胜者。
2. 内置算子声明候选集合。与当前快照的动态集合取并，再与变换类别及阶段集合取交。规则负责合法性、FCompatible 和 Exfp，阶段负责可用集合、时间和成本阈值。promise 不代替成本。入口只装配策略、初始化、执行和返回计划。
3. 对 ClassifyOrderedScan、FilteredJoinThreshold、CTEBuildThreshold、DominantConsumerSort 及其他 early_rules 分支逐条建立行为对照。覆盖不透明 Join 子图外围的 Hash Join。把适用性迁入对应变换、预算分配迁入阶段、物理下界迁入成本机制。删除主入口中特定 SQL 形状的规则列表拼接。若回退，修正对应机制，保留失败记录。
4. 保留宿主零预算、单步恢复、超时与中断要求。对强制工作和可选工作分别记账。恢复不得重复生成、扣费或遗漏候选，处于暂停的 Job 不得被标记成已经穷尽。
5. 同一有效上下文只允许一个负责推进的 Job，多个父任务挂接同一依赖。区分等待、预算暂停、真正完成和失效。测试菱形依赖、同组不同请求、合组后旧任务返回、加入新物理成员和强制器、CTE 细化。以规范候选集合核对无遗漏、无重复提交、无悬挂等待，不能只核对最终胜者。
6. 保留低预算 Seed 语义。`VisitSeeds` 目前跳过发布规则，首个内置可行解与正式开放竞争分别验收。`RefreshRoot` 对未变的有效上下文复用准备结果，版本变化须判定依赖是否仍有效，禁止无条件重跑或强行复用旧 ID。阶段截止只能返回已完成、版本有效、可执行的根胜者。用户取消、内部错误和无可行解按宿主语义处理，不能吞异常返回保底。

**退出检查。** 覆盖多分支 DISTINCT 提前定价、单用 CTE 内联、有序范围、TopN、分组复用、过滤后连接、递归 CTE 和动态扩展。记录各阶段可用规则、绑定、剪枝、首个可执行计划、最终胜者及预算消耗。完整预算、有限预算、逐步恢复分别比较。

### 核心专项唯一集成出口

- [分布式扩展合同](#分布式扩展合同贯穿十阶段)、[SelfEvol 合同](#selfevol-全程兼容合同)和[旧代码退出检查](#旧代码退出检查)中适用于阶段 1–6 的条目均须验证。此处验证规划能力与执行隔离，不要求多机交付。
- 六阶段共同提交一份端到端对照，从同一 SQL 的绑定、变换、Memo、属性请求、成本组合到抽取和执行，列出前后对象的所有者和去向。SelfEvol 必须在相同路径中实际赢过和输给内置方案。
- 阶段 2 的来源解耦、阶段 3 的列映射和阶段 4 的成本复用必须联合验证。例如两个逻辑来源生成同一 Join，再提出宽窄两种列要求，应共享等价物理定义、分别定价并输出正确列序。
- 完成下文共用验收。旧实现的调用点、配置、临时适配、编译引用均已处置。任何未决的候选缺失、错误属性、恢复不一致或未解释的显著性能回退均阻止专项关闭。后四阶段不得用来推迟上述责任。

## 后续四阶段

### 阶段 7　逻辑 Xform 全面迁移

**目标。** 复用 P0–P5 已建的统一规则机制。消除为调用旧优化器而反复执行的 Memo 绑定、片段复制、整树重写和重新导入。

1. 清点每条规则的模式、作用域、依赖、异常和列映射，追踪 NativeRuleFragment::ResumeBindingCopy、CreateFrozenFragmentGenerator 和旧 Optimizer 调用。保留通用类型、函数和表达式语义工具，退出只为旧流程服务的树转换。
2. 先迁移 single_side_aggregate_pushdown。对照 CXformPushGbBelowJoin，用组叶表达关系输入，通过键、函数依赖、使用列、聚合可分解性及重复行语义验证合法性。保留原候选和下推候选竞争。验证空输入、NULL、DISTINCT、过滤聚合、溢出、外连接及易变表达式。
3. 逐族迁移过滤与投影、Join 交换与结合、消除、Distinct、多阶段聚合、窗口、子查询去相关和 CTE 内联或物化。每条规则给出上游对应项、正反例和合法绑定集合。复杂绑定用 CBinding 对应的现有游标，保留 IsApplyOnce、按结果停止与预算暂停的不同语义。

**退出检查。** 旧规则和新规则差分测试后删除旧入口。统计每次绑定的计划片段复制次数及字节，区分转换所需新节点与整树往返。逐条覆盖禁用开关、触发顺序和异常传播。旧优化器默认入口切换另验。

### 阶段 8　统计和基数估算

1. 对齐 CStatistics、CHistogram、CBucket 的列域语义。登记行数、宽度、空值比例、边界开闭、桶频率、NDV、剩余质量、高频值来源和缺失标记。避免高频值同时进入桶与剩余质量。原生、Rocks 和外部扫描均经现有提供方接入，缺失时保留可解释的回退。
2. 按 Filter、Join、GroupBy、Project、Limit 的顺序推导输出统计。处理同列范围交并、等值类、多谓词阻尼、连接两侧重叠域、空输入和外连接保留行。区分上游可选算法和默认开关，阻尼不能替代已知相关性。统计准备失败不等于零行。
3. 对照当前 RefineCaseGroups、RefineFilteredKeyJoin、EstimateNumericRangeRows 等修正，保留反例和旧估算轨迹。统一扫描下推和残余谓词的选择率归属，避免重复扣减。只在通用推导覆盖原用例后移除特判。
4. Rocks 的 Delta、删除和快照需标明统计适用范围。近似统计只能参加估算，不能作为跳过 RG 的正确性证明。验证更新前后、旧快照、失效及重新采集。

**退出检查。** 在均匀、热点、相关列、缺失统计和真实留出集上逐节点比对实际行数。正行数记录 Q-error 的中位、P95、最大值，零行误判单列。检查非负、NULL 与频率守恒、NDV 边界和结果一致性。分别报告基数改善、计划变化与实际耗时。

### 阶段 9　N-ary Join 与多策略枚举

**现状。** native_join_rules.cpp 的一条 Join 图规则限 2–8 个关系，还受 32 个绑定、65536 工作量及剩余预算比例限制。这是该规则的边界，不能将其解释为 SQL 只能连接八张表。

1. 对齐 CLogicalNAryJoin，将可安全重排的连接区转换为多输入逻辑表达式。保留输入 Group、列归属、谓词所需关系集合、依赖和输出映射。隔离有副作用、相关输入和无法证明安全的外连接边界。覆盖投影、过滤和聚合子树。
2. 按上游 ExpandNAryJoin、MinCard、Greedy、DP、DPv2 分别登记适用条件、枚举顺序、剪枝与预算。先接通可执行基线，再扩展搜索。DPv2 的 Top-K 结果经统一 XformResult 交给 Memo，逻辑估价不能直接覆盖物理胜者。
3. 对照上游配置和实测决定策略阈值。替换固定 8 表拒绝前必须处理子集表示、溢出、断连图和资源上限。受限搜索保留合法 incumbent，禁止通过静默缺失谓词或任意笛卡尔积换取计划。

**退出检查。** 对 2–8 表小图用独立穷举核对合法集合和可比目标下的最优成本。覆盖 8/9 表边界、12 表以上星型、链、环、雪花和断连图。对启发式或 Top-K 路径报告候选覆盖、最优差距、规划峰值与执行时间，不声称全局最优。检查 Outer、Semi、Anti、NULL 及相关语义。

### 阶段 10　成本模型与宿主校准

1. 对照 CCostModelGPDB 的算子分派、局部代价、子成本合成和资源因素。逐项列出本地公式、计量单位、输入来源和与宿主不同之处。固定同一输入下的局部成本、累计成本和剪枝下界，防止重复计费。
2. 按扫描与解码、过滤与投影、Hash Join、聚合、排序与 TopN、窗口、物化与重扫分组校准。纳入实际读取列宽、向量批次、压缩、冷热缓存、构建侧、倾斜、可回收内存、溢写、并行效率以及 Rocks 的页读取、Delta 合并和回表。保留最近排序、窗口和临时编码的反例。
3. SelfEvol 报价与内置算子采用同一单位、行数口径及资源准入。融合成本包含边界转换和实际发生的编译或绑定开销，避免对已覆盖算子重复计价。版本与证据一并冻结。禁止直接移植 GPDB 常数或将单机成本外推成网络成本。

**退出检查。** 用固定基数先隔离成本模型误差，再使用估算基数测端到端行为。对合法候选做受控执行，记录预测排序、最快实测方案、实际胜者耗时比和内存预测误差。校准集与留出集分离，按硬件、线程数及内存档位报告。检查下界剪枝前后最优结果一致。

## SelfEvol 全程兼容合同

基线已具备[探索和物理发布快照](../../../src/optimizer/cbo/xforms/publication_snapshot.cpp#L58-L105)、[物理发布校验](../../../src/optimizer/cbo/xforms/rule_registry.cpp#L117-L158)和[固定执行映射](../../../src/optimizer/cbo/translate/published_execution.cpp)。两类扩展均为必须保留的能力。以下为本地扩展边界。

| 环节 | 必须保持的行为 | 验证 |
| --- | --- | --- |
| 发布 | 探索变换沿用 ExplorationPublication 的宿主审核、代次和证据。物理定义沿用 PhysicalPublication 校验。同族可有多个变换。替换一类不能清空另一类 | 缺审核、重复名称、无效 ABI、错误输入和失败替换均不污染原快照 |
| 发现 | 内置候选与动态候选取并，再与类别和阶段集合取交。静态枚举、动态槽、物理族和执行版本分别标识 | 空快照复现内置基线。错阶段、禁用和无关根不触发规则 |
| 绑定 | 支持单次多候选、多输入单节点和一元链融合。现有模式长度 1–32，多节点要求单输入。保留副作用、列布局及顺序屏障 | 测试非代表路径、融合前后等价、多规则同族和版本去重。当前 ABI 不支持的形状明确拒绝 |
| 竞争 | 共用 Memo、属性、统计、成本和资源检查，缺模型版本不参选。每个合法版本有独立身份 | 固定 SQL 改变报价，使内置、版本 A、版本 B 各赢一次。检查低内存淘汰和较晚生成候选胜出 |
| 封闭与执行 | Capture 后的查询保持快照。所选模型、证据、ABI 和执行工厂一致。绑定失败不得静默改选最新版 | 查询一捕获 A，替换 B 后查询二捕获 B，撤销后查询三只见内置。交叉暂停、恢复和执行，核对实际工厂与结果 |

在现有 ABI 内，新增经审核的探索规则、物理实现或模型版本，不能要求修改内置枚举、Memo、搜索器、成本主分派或 Translator。用独立提供方验证通用扩展接口，同时运行真实 SelfEvol 接点。测试提供方不能代替真实执行覆盖。新 ABI 或未支持的执行形状需单独说明宿主工作。

### SelfEvol 实施与回归顺序

目前有两类接点。通用发布走 `PublicationSnapshot::Capture/Register`、`ImplementationMatcher::MatchPublication`、`PublishedRequest` 和 `PublicationMapping::Seal/Translate`。已有宿主适配还包括 [GetFilterOffer 与 BindChosen](../../../src/selfevol/integration/filter_binding.cpp)、[过滤估价](../../../src/optimizer/cbo/cost/filter_cost.cpp)和[执行安装](../../../src/optimizer/cbo/translate/access_execution.cpp)。先记录真实接点调用方，标明仅观察、登记、参与定价或实际执行。不得把登记当成新物理实现胜出，也不得在删除 Recipe 或 PublishedQuote 时丢失模型和工厂的持有者。

| 改动时点 | 不能推迟到最终回归才验证的行为 |
| --- | --- |
| 1–2 身份与所有权 | 同一输入经不同 origin 产生等价实现可去重。融合覆盖的操作、输入顺序、列绑定、合法性条件、提供方、代次、ABI、模型或版本不同则防止串用。清除临时 Binding 和搜索会话后，已选执行实例仍持有所需对象。追踪用路径与影响执行的语义分开存放。 |
| 3–4 属性和成本 | 用独立的双输入提供方和真实 Filter 接点分别验证。要求声明输入消费、列、顺序和分布能力，无证明不得透传。确认发布版本、局部模型与定价组合一致。低价、平价、高价、模型缺失和内存不足均有对照，真实胜者验证绑定及执行结果，落选者不得安装内核。 |
| 5–6 封闭与调度 | 在 Capture 后、定价暂停时、Seal 后分别替换或撤销发布。绑定前按合同检查撤销，失败明确返回，不改绑其他版本。已封闭实例持有选定工厂及其寿命凭据，交错执行后检查释放。核对零预算内置保底、正常预算动态胜出、恢复后无重复发布及同版本重复计价。 |
| 7–10 扩展回归 | 新增一条经审核的探索变换及一个含两个版本的物理族，验证阶段筛选、统计输入、融合边界和统一成本单位。保留投影、Join、聚合等已有登记及反馈覆盖。扩展提供方的变更清单不得包含为该算子新增的核心分支。 |

复用 [双输入发布测试](../../../test/optimizer/cbo_binary_publication.cpp)、[计划选择测试](../../../test/optimizer/cbo_plan_selection.cpp)及现有 SelfEvol 测试。明确哪些证据来自测试提供方，哪些来自真实宿主接点。至少用一个真实 SelfEvol 实现完成报价、与内置互有胜负、绑定、执行及资源释放的闭环。若打通真实路径还需适配，放在 SelfEvol 集成层，不在 Memo、搜索器或 Translator 增加提供方名称判断。仅静态注册成功或标签全绿不足以证明此项。

## 旧代码退出检查

每个替换切片在主清单的对应阶段记录一行，字段为旧职责和符号、全部调用方、新唯一入口、仍需保留的宿主用途、删除提交、静态检查与行为证据。先记录基线命中，再迁移全部生产读写端。最后一个调用方切换时同步删除旧实现、临时适配、配置及编译引用。跨提交过渡须指明剩余调用方、负责阶段与移除条件，相关阶段不得带着未处理的过渡层关闭。

| 最迟阶段 | 必须证明退出的生产路径 |
| --- | --- |
| 1–2 | 多套语义读取、依赖唯一 origin 的物理遍历、`implementation_link` 及重复索引。保留合法来源追踪与经过验证的宿主列映射。 |
| 3–4 | 无条件全槽请求、用单一布尔满足性代替各属性强制决策的路径、绕过完整组合校验的重复定价。保留实际全读的源。 |
| 5–6 | 按第 5 阶段表逐项核对，覆盖 Seed、普通实现、强制器、动态发布、统计细化、计划抽取和执行绑定。移除独立参数注册表、完整候选复制、只识别排序的通用调度分支及入口按 SQL 形状拼接规则。保留 Sort 的具体实现。 |
| 7–10 | 已迁移 Xform 的旧树往返、被通用统计覆盖的特判、已替换的枚举及重复计价通路。逐族以差分证据确认后删除，不能误删原生优化器仍使用的公共工具、宿主 ABI 保留编号或回归反例。 |

每次切换执行三项检查，缺一项不得登记为已退出。

1. **静态引用和构建。** 复用既有 S6 依赖审计和构建清单，补查源码、头文件、扩展、注册表、工厂回调、设置、生成输入、CMake 和测试。对退出符号核对零生产引用，逐项解释允许保留的引用。对改名或间接分派按职责追踪。检查新构建依赖和链接目标，不能只查文本。
2. **行为证据。** 在切换前记录可命中旧路径的输入和计数，切换后用相同输入核对新入口实际命中、规范候选、结果、异常、恢复和实际执行工厂。临时探针在交付前移除。旧测试替身迁到新接口，差分对照优先用冻结基线，禁止生产双跑或旧路径回退。
3. **集成复查。** 复核删除清单、构建图、前后调用图和阶段 5 的转换计数。无调用者的遗留文件、旧入口仍可由配置开启、存在未解释的并行实现或实际扩展路径缺证据，均阻止关闭。回退采用可独立撤销的提交，恢复后重新验收受影响切片。

## 共用验收与交付

1. **固定输入。** 每阶段记录基线与候选提交、上游文件及函数、平台、构建选项、线程、数据种子、统计快照、规则集合、预算与内存上限。先保存现有行为和失败案例，针对新增能力建立能揭露差异的测试。优先复用 [CBO 测试](../../../test/optimizer)、[既有验收方法](physical_rebuild_review.md)和当前产品门。
2. **三条对照线。** 结果和错误语义与 DuckDB 参考执行比较。表达式、属性、状态机和算法与固定 GPORCA 源码及可运行同域样例比较。候选覆盖、定价次数和性能与改造前同配置比较。不同宿主不要求计划文本或绝对成本相同。未执行的上游实验明确标注。
3. **验证矩阵。** 每个切片跑直接关联的单元和 SQL 测试。核心出口及最终集成复跑完整 CBO、SelfEvol 和 Rocks 相关标签，补充 TPC-H、TPC-DS、复杂 Join、宽表、倾斜、空输入及资源压力。覆盖 CBO 开关、规则禁用、零预算、逐步恢复、并发发布、低内存和中断。记录失败、跳过及修复后的完整复测范围。
4. **指标。** 按查询记录计划 CPU、墙钟、分配次数与字节、峰值内存、逻辑树复制、Group 和表达式数量、规范化候选、上下文创建与复用、定价及剪枝次数、实际读列和执行时间。对照版本交替运行，独立报告预热、冷态、样本分布及同版噪声。复用既有显著回退判据，新增场景先冻结判据再测量。
5. **关闭和回退。** 语义不一致、非法合并、遗漏合法候选、版本串用、资源越界或可复现的未解释回退阻止关闭。等价去重按语义集合比较，局部预算差异必须解释。禁止靠缩小搜索范围、削弱断言或过滤慢样本通过。按可回退提交拆分，失败定位到最早引入差异的切片。只允许测试对照保留旧实现，生产切换后删除替代路径。证据按主跟踪文档登记，原始日志和数据不入库。
