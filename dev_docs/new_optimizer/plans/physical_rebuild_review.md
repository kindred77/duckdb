# 物理优化体系重建评审记录

[实施方案](physical_rebuild.md) · [五阶段进度](../gporca_alignment.md#物理算子架构改造)

## 1.1 参考实现调用链

核对本机 `../yihudb` 的 `af834b1187d219fbdaffe86ffe7f35c1d03c6a23`，optimizer 下跟踪文件与 HEAD 一致。下列路径相对 `optimizer/libgpopt/src`。仅登记职责与调用关系，独立实现，不复制参考代码。参考文件有 Greenplum 版权声明，本地仓库及 optimizer 顶层未查到独立 LICENSE 或 NOTICE，不据此推断授权。将来迁入任何源文本前需另核出处、授权、署名和通知要求。

| 调用点 | 参考行为 | 本仓库采用的边界 |
| --- | --- | --- |
| xforms/CXformImplementInnerJoin.cpp 的 Transform，engine/CEngine.cpp:451–542 | Xform 提交 HashJoin，NLJoin 是否随之生成取决于开关和已有结果。引擎将结果插入目标等价组 | 规则只生成合法备选，维持 DuckDB 已有候选集合与稳定平局顺序，不移植 GPDB 的剪枝偏好 |
| search/CGroupExpression.cpp:917–1000 | 比较算子、元数和输入组，只有明确可交换的输入才排序 | 默认物理槽敏感，HashJoin 交换探测与构建端必须生成独立表达式。逻辑来源只作证明，出现身份按易变性及副作用保留 |
| operators/CExpressionHandle.cpp:262–310、878，search/CJobGroupExpressionOptimization.cpp:201–225、469–549 | 视图附着表达式、组表达式或成本上下文，Job 按请求号、算子顺序和已完成子属性计算下一请求 | 视图有界借用，按物理槽索引。请求号与调度位置分离。上下文区分前序孩子影响，暂停恢复不能重做已付费工作 |
| ../include/gpopt/operators/CPhysicalHashJoin.h:257，operators/CPhysicalHashJoin.cpp:289、320、822、1094、1209 | 右侧先行，排序、重扫、分布及强制由算子定义 | 构建槽 1 先优化，探测槽仍为 0。单机只提交宿主可兑现的属性。无须伪造分布交换 |
| search/CJobGroupExpressionOptimization.cpp:679–711，search/CGroupExpression.cpp:394–446，cost/CCostModelGPDB.cpp:2240 | 先固定子上下文与选择，验证统计、上下文和计划后定价，再更新胜者。成本读取两侧行宽、行数和构建并行属性 | 族准备输入，估算器给局部分项，公共服务一次合成。保留本机资源口径，不移植参考常数 |
| search/CMemo.cpp:348–391，translate/CTranslatorExprToDXL.cpp:5122 | 从选中上下文按组表达式槽读取 PccChild，标量组另取代表。翻译读取外侧、内侧、标量谓词及键 | DuckDB 绑定标量由族持有，不造第三个关系输入。按选中槽抽取，谓词拆分和裁剪封口前完成，直接构造 DuckDB 对象 |

## 1.2 基线与替换矩阵

产品源码基线 `c99bd235b23`。留存 shell 为 `build/physical-rebuild/duckdb-c99bd235b23`，SHA-256 为 `abac5f5ecd74e61dd7b19e8799d453540ad65a9d214a9c6d275ffde41dbfad84`，与[修复后记录](physical_operator_contract.md#52-集成验收)一致。沿用该记录的单线程、1 GB、CBO 开启、11 例协议及计时边界。最终重新用留存 shell 与新版本同机交错运行。旧全标签首轮有三处失败，修复后仅定向复测，不能宣称基线全绿。

下表覆盖 native_implementation.hpp 的全部枚举，按目标族归口。每行迁移都要替换准入、请求、定价、恢复、绑定和映射，删除对应集中分派。额外身份 53、55 是有序采样，59 是强制物化。ORDER 同时覆盖强制排序，额外布局节点单独保留槽位证明。

| 步骤 | 基线实现 | 迁移和反例 |
| --- | --- | --- |
| 4.1 | TABLE_SCAN DUMMY_SCAN EMPTY_RESULT STAGED_TABLE_SCAN LOOKUP_TABLE_SCAN COLUMN_DATA_SCAN | 保留扫描回调和能力，冻结访问路径、分段布局与零列输出，CTE 引用需生产者 |
| 4.1 | FILTER STAGED_FILTER PROJECTION STREAMING_LIMIT | 选中过滤内核、投影省略、偏移与列顺序，禁止再推断 |
| 4.1 | TABLE_IN_OUT EXPRESSION_SCAN UNNEST PIVOT SECURE_VIEW | 区分折叠和运行期求值，保留屏障、异常顺序与分区列 |
| 3.1、4.2 | HASH_JOIN NESTED_LOOP_JOIN CROSS_PRODUCT PIECEWISE_MERGE_JOIN IE_JOIN BLOCKWISE_NL_JOIN | 算法与方向固定，独立孩子允许逆序调度，递归环境排除非法方案 |
| 4.2 | POSITIONAL_SCAN POSITIONAL_JOIN ASOF_JOIN ASOF_LOOP_JOIN | 直接输入证明及 ASOF 算法冻结，不进入原生阈值选择入口 |
| 4.2 | HASH_AGGREGATE PERFECT_HASH_AGGREGATE PARTITIONED_AGGREGATE UNGROUPED_AGGREGATE LIMITED_DISTINCT | 绑定前置投影、分区、状态内存与消费限制 |
| 4.2 | UNION_ALL UNION_DISTINCT EXCEPT_ALL EXCEPT_DISTINCT INTERSECT_ALL INTERSECT_DISTINCT | 顺序、重复列及多重集语义，计费不能漏掉宿主展开 |
| 4.3 | ORDER TOP_N TOP_KEY_FILTER WINDOW SAMPLE SAMPLE_SCAN | 空键透传、动态过滤端点、窗口分组及采样策略固定，保留随机数消费顺序 |
| 4.4 | MATERIALIZED_CTE RECURSIVE_UNION_ALL RECURSIVE_UNION RECURSIVE_KEY_JOIN DELIM_HASH_JOIN DELIM_SCAN | 生产者、递归域、重复消费与消费者顺序，拒绝跨作用域引用 |
| 4.4 | COPY_TO_FILE INSERT CREATE_TABLE_AS UPDATE DELETE_OPERATOR MERGE_INTO | 写入策略、目录能力、依赖、返回布局和副作用验证 |
| 4.4 | CREATE_TYPE EXPORT_DATABASE VACUUM SET_VARIABLE EXPLAIN PREPARE | 保留包装语义、检查视图和重绑定，不以重建逻辑树执行 |
| 3.2、4.4 | PUBLISHED | 一元链覆盖退回适配器，新增多输入合同及有版本的执行租约 |

**间接决策清单。** 以下定位均以基线为准。native_physical_plan_builder.cpp:180 调用 plan_cte.cpp:37–50，既有物化策略仍需补齐源顺序、批次与交换完成策略。:208–215 的 MERGE、INSERT、CTAS、COPY 分别进入 plan_merge_into.cpp:253–348 的嵌套目录动作、plan_insert.cpp:105–106 的并行与批次判断、plan_create_table.cpp:22–23 的写入选择、plan_copy_to_file.cpp:20–55 的模式回调。目录层按能力提供规划描述和固定构造器，禁止翻译时重跑策略。其他现有 Build、CreatePlan、Make 入口按上表逐族追至构造终点，5.1 验收须有逐入口复核证据。

**旧入口退出。** native_filter_rules、native_join_rules、native_rules 和 cost_based_optimizer 的 HasImplementation 改由规则注册服务回答。cost_based_optimizer 的 Provider 实例改为请求驱动的实现规则与搜索服务。native_plan_selection 的抽取器消除 Provider 引用，原生局部参数归各族。替换 SearchCandidate 回调和 CandidateLayout、FinalizationProgress 后删除旧 Provider、头文件、实现及构建引用。保留非 CBO 的原生规划入口和显式逻辑检查 API，不允许正常执行依赖检查视图。

## 1.3 设计决议与失败路径

- 注册快照拥有不可变的族定义、实现规则、成本服务和固定构造工厂。实现规则按逻辑模式匹配，生成物理定义、槽映射和覆盖证明。禁止从整数范围反推实现，保留原生平局次序作为独立排序键。无定义、重复身份、ABI 冲突在注册或插入前拒绝。
- 物理表达式持有定义及输入拓扑。只读视图分别附着表达式、Memo 或已定价上下文，检查版本、槽位与生命周期。算子提供请求枚举、孩子优化顺序、子要求、属性推导、强制及合法性。可暂停计算通过每个请求独占的族任务保存进度，禁止公共结构扩充族字段。请求生成不能按执行拓扑序号推断优化顺序。
- Job 负责预算、依赖、取消和前沿。取齐子选择后验证上下文，再由族生成冻结参数与成本输入。未知下界不剪枝。失败不发布部分胜者，重复恢复、取消和跨轮缓存失效按零预算及正常预算对照。保留现有调度器须先验证这些约束。
- CostContext 持有稳定选择。抽取逐出现实例绑定，唯一所有权交给封闭计划，只读语义可共享，动态状态不可共享。Translator 通过计划所携的确定性映射调用宿主构造，禁止读取候选表或最新目录。销毁搜索对象再翻译、撤销后拒绝、构造中途异常释放租约均为必测反例。
- 否决保留 Native Provider 并以虚函数转发的方案，因其仍控制可表达的输入拓扑和恢复数据。否决为自定义算法增加公共枚举分支，因其迫使每次扩展修改通用模块。第三阶段的独立双输入提供方必须能只靠注册运行，审查变更文件及执行结果后才放行第四阶段。

## 2.1 物理表达式与结构身份

`0710a792ccc` 将逻辑改写的独立实现保证交给冻结规则注册表。依赖特定子计划、递归上下文或发布版本的规则不能单凭根匹配提供此保证。65 项规则、物理 Memo、发布及抽取测试通过。

Memo 插入要求具体算子定义、匹配的族与合法元数，取消只靠编号插入和搜索临时补造算子的入口。保留物理槽、上下文版本和来源证明，定义比较使用类型与语义等值。已准备候选复用 Memo 中的规范实例。测试用显式算子提供调度夹具，产品路径不为测试放宽定义要求。

首次回归 94 通过、4 失败，暴露跨搜索复用时错误依赖对象地址。修复后同哈希同参数独立实例可接受，异参数必须拒绝。RelWithDebInfo 单 worker 103 项通过，无跳过，覆盖四项原失败、拒绝时原子性、结构碰撞、只读视图失效、槽位置换、重复输出、易变出现身份、预算与资源前沿。当前仍有原生实现枚举及来源映射，第三阶段须证明非原生多输入接入不依赖它们，第四、五阶段逐族清除旧路径。

## 2.2 请求与上下文

- `269895a2a01` 引入上下文合法性及强制判断。属性满足时直接交付，禁止强制时抛弃当前组合。CTE、递归和 Delim 的生产者角色、统计对与绑定需求归算子。作用域、取消、失效、恢复及强制相关 201 项通过。
- `7328a070681` 统一初始路径和 Job 的子请求入口。按物理槽提供前序选择，算子细化需求后再映射统计列。独立双输入测试覆盖双向调度及统计对影响，定向 49 项和补充 4 项通过。
- 对照 CPhysical 的 UlOptRequests，由定义声明请求数。普通探索按编号独立调度，未提交批次的请求游标保存在 Job 中。一个物理定义的有序和无序请求分别保留孩子，逐单位暂停与完整运行选择同一低价路径。上下文、依赖、阶段、取消、强制和发布回归 69 项通过。以上均为 RelWithDebInfo、单 worker、零跳过，各批次不累计。

保留的原生来源变体和 CTE 二次请求仍要按第四阶段矩阵迁移。本节覆盖通用机制，不替代逐族审查。

## 2.3 局部报价与胜者

- 对照 `CCostContext::CostCompute` 和 `CCostModelGPDB::CostChildren`，`ad245e9e42e` 从已选孩子逐槽构造局部输入，保留统计、批次和流水线信息。算子声明流式或先读完的输入。双输入用例在两线程、三次执行下，孩子总价 29 只加一次，无局部下界证明时下界为 29。对调阻塞槽后总价保持 47，启动价由 24 变为 16，阻塞端只向下游传递保留内存。峰值 42 在限额 41 时拒绝。报价、发布、剪枝、上下文和阶段定向 102 项通过。
- 算子声明定价后是否可能衍生请求以及是否继续尝试初始方案。CTE 自己判断嵌套回退。成本结果逐层携带准入状态，窗口内部阶段沿用相同合成过程。删除搜索层按算法判定剪枝和回退的代码及按计划编号维护的准入集合。验证条件内存恰好满足、父层超限、落选仍产生请求、逐单位恢复和固定选择。作用域、窗口、成本和搜索回归首轮 239 项通过，宽排序恢复 1 项失败。该测试手工提供了未定价的孩子，补充拒绝断言并按已定价状态构造正例，保留全部预算与排序断言，单独复测 1 项通过。两批均为 RelWithDebInfo、单 worker、零跳过，范围有交集。

本步覆盖通用报价及现有一元发布执行链。双输入局部成本用例尚未覆盖扩展注册和执行，归 3.2。旧族定价分支、生产者请求调度和集中准备状态按迁移矩阵退出。

## 3.1 HashJoin 样板

- `ComparisonToHashJoin` 生成 `PhysicalHashJoin`。槽 0 探测、槽 1 构建，先优化构建侧。通过 `8b3ddc7b75b` 的不可变比较定价程序重算选中孩子的键与残余工作，分组 MARK 与 Delim 的恢复数据由独立任务持有。双侧行数不变、构建批量由 3 变 1 时，直接键工作从 6 变 8。独立编译检查和定向 138 项通过，覆盖分组内存、NULL、混合键、作用域、恢复和成本合成。
- `696d59767bd` 在绑定列解析后封口键顺序、残余表达式、探测输出、构建载荷、过滤端点与两侧类型。原生入口共用准备逻辑。CBO 66 项和残余谓词 2 项通过，原生 SQL 4 项通过。另有 `hash_join_residual_predicates.test` 缺少 TPCH 跳过，自建表补查原生 LEFT Hash Join 的 NULL 安全键和两侧残余谓词，五行符合预期，未计作跳过项通过。
- `9be1a90516c` 将只读执行映射固定到每个抽取实例。封口后按物理槽构造，翻译器不再分派 HashJoin 与发布算法。HashJoin 和一元融合共用映射接口，实例绑定独占，销毁搜索对象后可执行。映射、发布、构造、Memo 和作用域定向 84 项通过。各批次均为 RelWithDebInfo、单 worker，范围有交集。

此步验证贯通路径。中央原生准入表、旧成本模型的资源分支和抽取器的 Provider 依赖仍按 4.2、4.4 和 5.1 的矩阵退出。构建温度一次达 90°C，下一次 83°C，启动测试前已降至 55°C。

## 3.2 双输入扩展

`853da90b0d9` 将发布定义、版本列表和执行工厂分离。注册定义给出物理槽与读取方式，版本带局部模型、证据、ABI 及确定绑定。直接多输入实现须保持原有输入槽，Memo 拒绝互换。融合覆盖限定一元链，保留扫描孩子的实际选择与单次成本。旧一元工厂已删除，发布、请求、Memo 和构造回归 95 项通过。

`610de707a99` 新增[独立双输入样例](../../../test/optimizer/cbo_binary_publication.cpp)。构建槽 1 先优化，第二个版本要求降序，验证只在构建侧产生强制排序，排序成本随选中的孩子计入一次。报价轮换后两个版本均能胜出。复用 DuckDB Cross Product，成功场景每个计划执行两次，每次检查 100 × 2 个组合的范围、总数和唯一性。

## 3.3 版本与架构复核

同一发布方、同一 ABI 的两个版本先后验证无报价、均落选、各自选中、预算暂停后目录换代、绑定前撤销、绑定失败及构造中途异常。验证报价记录中的版本和证据、搜索对象销毁后封口、翻译不再绑定、运行期持有租约及异常和计划销毁时释放。单独验证双输入后复核发布标签 3 项通过，含双输入 7 个场景及原一元版本与注册反例。RelWithDebInfo、单 worker、零跳过，各批次不累计。

复核 `git diff --name-only 853da90b0d9..610de707a99` 仅见测试模块及其 CMake 注册。发布第三个兼容版本只需在快照加入版本条目。此处证明扩展接口与生命周期，尚未接入自动训练或新执行 ABI。允许按矩阵开始第四阶段。旧 Provider、NativeAdmission 和宿主构造分派仍是明确的删除任务，第三阶段不代表整体架构验收。

## 4.1 访问路径

| 变更 | 核对项 | 独立回归 |
| --- | --- | --- |
| `23d3045508a` | Scan、Filter、Projection、Limit 和常量源自行提供封口与执行映射。融合过滤覆盖子树，验证零列输出、选中内核、投影省略和偏移顺序 | 214 项通过 |
| `47846594025` | 普通、分段、查找扫描及融合过滤共享查询内的来源事实。分区映射、字符串工作量和可选谓词分别由请求或选中输入任务保存进度 | 225 项通过 |
| `c56f9f96855` | 列位置由物理定义声明。投影定价按已选孩子组合输出布局，处理重复列、别名、表函数的相关输入、缓存批次和统计映射 | 257 项通过 |
| `961bd1dfe12` | 访问规则声明输入条件与结构校验。Limit 使用选中批次和偏移，表函数保留绑定进度，VALUES 按已选模式执行，列数据、CTE 引用、Pivot、Unnest 和安全视图使用固定映射 | 访问与相邻族 258 项通过，作用域及共享输入 201 项通过 |

各批次均为 RelWithDebInfo、单 worker、零跳过，范围有重叠。新增表函数测试以 16 列中一列需隐式转换的输入在每次检查时暂停，核对完成所需步数、输出类型、表达式、工作量和完成后拒绝重入。对照包含源竞争、事务分区、回调失败、输入顺序、动态 VALUES、CTE 和递归引用。大构建使用 Ninja -j2，批次串行，温度由构建与测试监控记录。未执行 sanitizer。

复查 4.1 矩阵中 15 个实现，通用 builder 中对应分支均已删除。原生规划仍调用共享的 BuildValues 和 BindCTEReference。前者接收已选模式，后者使用当前生产者作用域。CTE 生产者及跨作用域决策归 4.4。NativeAdmission 的过渡调用、共享注册和物理候选集中管理仍需在后续步骤退役。4.1 不代表旧体系已清除。

## 4.2 连接、聚合与集合运算

按第一阶段矩阵复核。递归键探测和 Delim 的作用域留在 4.4，普通比较键、输入角色与列存储成本共用现有服务。

| 提交 | 责任及验证依据 | 本批验证 |
| --- | --- | --- |
| `9def6ea98ca` | 从构造器删除该批算子分派。Join 在封口准备谓词、投影与输出布局。集合运算和原生入口共用 PreparedSetOperation，提前准备 NULL 安全比较、排序规则、ALL 行号窗口与投影。聚合提前绑定前置投影及执行注册 | 398 项通过，包括原生 ASOF、EXCEPT、INTERSECT 及排序规则 SQL |
| `4f6f96a6dbf` | 实现规则负责键、分组和集合形状。聚合任务负责哈希状态、分组集、共享去重、有限去重与分区证明。复用函数统计传播、字符串统计及列存储内存估算。ASOF Loop 绑定读取实际选中输入。对照 GPORCA search/CGroupExpression.cpp 的 SetOptimizationLevel，由定义声明优先级，Memo 插入时记录，种子与规则共用 | 独立语法检查后，合并编译发现嵌套循环连接同名冲突。显式限定宿主能力检查后重建成功，427 项通过 |
| `297776d1789` | 各执行映射在完整逻辑视图上验证局部参数。有限去重回查 LIMIT，最多跨一层投影。发布映射验证覆盖形状，公共遍历按实际覆盖深度检查副作用。全图校验完成才允许扫描绑定和列解析 | 首轮 409 项通过、1 项失败。通用元数检查遮盖了多输入错误的原始诊断。恢复先验证原生规则、再验证物理元数的顺序，保留断言，失败项及相邻范围复测 37 项通过 |

各批使用 reldebug、单 worker，均为定向回归，零跳过，范围重叠不累加。未跑 sanitizer。4.3 继续删除顺序、窗口与采样的集中分支，4.4 处理跨作用域消费和语句控制。CTE 读取路径仍识别连接及聚合，归 4.4。种子备选仍点名有限去重与位置扫描，连同候选管理器及注册版本归 5.1 清理。

## 4.3 排序、窗口与采样

沿用 2.2 的算子请求、2.3 的局部报价及 3.1 的执行映射。检查过请求时已知的布局和键、孩子选定后才能确定的统计和源属性。前者复用请求任务，后者由定价任务消费实际选中的输入，恢复游标由各任务持有。

| 提交 | 责任和边界 | 定向验证 |
| --- | --- | --- |
| `5a35bafdecd` | Window 与 Sample 分别生成执行参数、派生统计和局部成本。Sort、TopN、TopKey、Window 与 Sample 在封口后只使用已选映射。构造过程校验采样模式的输入能力，不能以其他模式代替 | 285 项通过 |
| `1b989bc0524` | 重复绑定采用规范输出中的首个位置。普通排序、分区 UNION、TopKey 与强制排序复用布局与顺序。强制排序细化基数时共享已冻结的键，发生执行绑定时逐实例复制 | 329 项通过，1 项预算断言失败。48 个键的注册仍逐键计费，取消重复复制后精确步数由 99 变为 51。新增对象共享断言，保留内容、基数及三档预算验证，原失败项复测通过 |
| `dd34a745dd5` | SourceRequests 按算子声明生成输入约束。Window、Sample 和 CTE 负责各自的变体及父子传递。注册表提供同实现的其他物理族。按族独立编号，保留工作预算与备选规模限制 | 475 项通过，含前两批交叉范围、CTE、输入上下文和搜索恢复 |

各批均为 reldebug、单 worker、零跳过，范围有重叠。未运行 sanitizer。跨 CTE 的消费分析和二次请求留给 4.4，强制器调度和旧候选体系删除归 5.1。

## 4.4 作用域、语句与发布

修正第一阶段 MERGE 清单。NativeAdmission 限定 DuckDB 表，实际进入 plan_merge_into.cpp 的 DuckCatalog::PlanMergeInto。通用 Catalog::PlanMergeInto 中嵌套规划动作属于其他目录实现。需固定 DuckDB 路径的追加动作串行化和 RETURNING 限制，同时保留其他目录的原生入口。COPY 模式回调、CTAS 目标存在性、INSERT 模式和 CTE 的交换属性均需在构造前确定。

| 提交 | 职责和检查 | 定向证据 |
| --- | --- | --- |
| `fcd8910ae9f` | 通过 ExecutionMapping 的输入访问接口处理独立 PREPARE、CTE 生产者及递归作用域。封口固定递归键和归一化布局、CTE 源能力及副作用、写入策略和 COPY 模式。CTAS、INSERT、MERGE、COPY 与原生路径共用拆开的绑定和构造函数。COPY 回调计数在翻译前后均为一次 | 347 项通过，1 项失败。快照接管逻辑树后，测试仍修改旧引用。改为破坏选中节点的物化策略，保留依赖回调之前必须拒绝的断言。构造相关 18 项复测通过 |
| `ed961ab1278` | 递归键匹配、CTE 读写成本、Delim 绑定和输入二次优化归族任务。搜索调度按算子给定的输入位置和任务推进，新增第二输入反例。提取时由固定映射共同绑定动态过滤端点，以选中布局安装聚合程序。每次优化捕获连接级发布快照，普通 SQL 验证双输入算子竞争、连接隔离、拒绝非法 ABI、替换、移除与已准备计划的租约 | 713 项通过，零跳过，含输入二次优化、发布、作用域、动态过滤、成本前沿、选优与构造 |

两个批次均为 reldebug、单 worker，范围有重叠，不累计。1.2 所列实现均已有物理定义、实现规则和执行映射。现有 SelfEvol 的过滤内核只参加局部报价，投影、连接和聚合执行登记保留独立宿主接口。新发布入口允许提交审核通过的完整实现与成本，测试采用独立扩展，未运行自动生成和训练。旧搜索服务、请求状态和构建引用的清理与逐入口复核归 5.1。

## 5.1 删除旧体系

### 搜索职责与所有权

- 删除 `physical_candidate.cpp/.hpp`、`NativePhysicalCandidateProvider`、`CandidateLayout`、`FinalizationProgress` 和旧构建条目。测试、RocksDB 入口和专项探针使用同一套接口。保留通用 PhysicalCandidateProvider 作为搜索依赖，允许调度测试提供合成实现。
- [PhysicalSearchSession](../../../src/optimizer/cbo/engine/physical_search_session.cpp)只组装查询期对象和转交调用。SearchSnapshot 固定策略、版本和元数据。ImplementationMatcher 负责规则与版本匹配，SeedPlanner 负责初始路径。主实现由注册规则声明，不能再从整数区间反推合法算子。语句规则在关系 Memo 之外创建固定根。
- [RequestScheduler](../../../src/optimizer/cbo/engine/request_scheduler.cpp)处理一次请求。ExpressionRequest 消费物理定义，InputRequirements 和 RequestProperties 按槽位传递输入、统计及属性。OrderEnforcer 和 PublishedRequest 分别适配强制器和发布合同。每个任务自己持有 RequestCursor，校验版本、预算、表达式、属性和环境后才能恢复。交错宽排序测试让两个不同请求在同一会话和预算中每次各推进一步，验证完成后游标释放。
- SearchCandidate 的四个行为回调改为 InputPolicy、StatisticsDemand、PropertyDerivation 和 QuoteProgram。复制报价只共享不可变程序。每次评价持有独立暂停状态，子选择、统计对或输入上下文变化时丢弃旧进度。[SelectedQuote](../../../src/optimizer/cbo/cost/selected_cost.cpp)在选中输入上调用族定价任务。RecipeCatalog 登记和校验冻结参数。[提取器](../../../src/optimizer/cbo/engine/native_plan_selection.cpp)仅依赖 SelectionCatalog 的版本与已选参数，按实际出现绑定列、覆盖及 CTE 作用域。排序键的复制和位置重绑归 OrderEmitter。
- 注册新发布版本只需提交满足现有 ABI 的实现与报价。新增 ABI 要提供对应的宿主执行支持。通用 Job 不持有具体算法状态，新增普通算子不改调度器。H=1 实测，保留拓扑校验，不声明多机交付。

### 逐入口复核

沿 [CBOPlanTranslator](../../../src/execution/physical_plan/native_physical_plan_builder.cpp) 进入所选映射，再追踪其调用的宿主构造。检查依据为 1.2 的全量清单和每个构造点实际读取的数据。下表中的校验失败均中止当前构造，不触发备选规划。

| 映射或入口 | 封口前已有的决定与允许的构造动作 |
| --- | --- |
| access_execution、pipeline_execution | 扫描版本、投影与过滤布局、过滤内核、VALUES 折叠方式及 TableInOut 输入转换已定。BuildNativeFilter 不传实验上下文。BuildValues、BindCTEReference、BuildNativeTableInOut、BuildNativeUnnest 消费相应布局。Pivot、SecureView、列扫描、空表和虚表直接构造 |
| hash_join_execution、join_execution、set_execution | 条件、投影、payload、Delim 作用域、左右角色和重数处理固定。定位扫描和 IEJoin 校验实际输入。CrossProduct 直接连接两个输入。PreparedSetOperation 按已确定的 UNION、窗口、连接、投影及去重组合展开 |
| PreparedAsOfLoop、PreparedRecursiveProbe | ASOF 反向连接、比较列、行号、聚合与输出槽在封口时重绑。递归状态键顺序来自报价，封口拆出残余谓词、排序探测键、绑定归一化和投影。构造核对实际状态扫描并安装已定的部分键索引。原生 PlanComparisonJoin 保留试选入口，CBO 不经过该入口 |
| aggregate_execution、order_execution | 分组、前置投影、聚合算法、分区、位数、提前终止、动态过滤对、排序键、窗口组与采样模式固定。宿主按模板展开，验证线程、分区或批次能力。允许执行期生成未指定的随机种子 |
| scope_execution | Delim 与 CTE 先安装可见范围再构造输入。物化策略、生产者输入能力、递归键与载荷程序已定。PREPARE 根据已定绑定条件开启独立 arena。普通根与独立根均使用封口捕获的验证模式 |
| statement_execution | COPY、CTAS、INSERT、MERGE 只取固定模式。DuckCatalog 的带输入 PlanDelete、PlanUpdate 只转换位置与构造。CreateType、Export、Vacuum、SetVariable、Explain 和 Prepare 的 BuildNative 入口接收已构造输入或准备数据 |
| published_execution | 只调用所选版本在封口时返回的工厂。租约随执行对象保留，禁止查询最新发布目录 |
| 非 CBO 入口 | ClientContext 在 ShouldOptimize 返回假时调用原生逻辑优化器和 PhysicalPlanGenerator。原生 CreatePlan、PlanInternal 和目录无输入重载仍服务此路径。OptimizeLogicalForInspection 供显式逻辑检查，生产翻译不调用它 |


### 5.1 证据

`84c443f360c`。首次定向运行 180 通过、1 失败。SQL 发布用例在 PREPARE 报未知算子族。加上两个根验证用例，修复前 3 项失败。原因为主实现比较前调用了不含语句的关系族查询，以及构造读取封口后已重置的验证设置。改为先匹配登记的主实现，独立根和普通根均消费已捕获的设置。修复后单 worker 运行 263 项，全部通过、零跳过，包括交错恢复、SQL 发布、根验证、原生与 CBO 的 ASOF 和递归键用例。src、test 与 scripts/new_optimizer 中旧文件、旧 Provider、NativeSelectedPhysicalNode、CandidateLayout 和 FinalizationProgress 引用为零。

### 5.2 集成验证范围与去重

本次对全部关系算子、语句、Memo 输入、搜索任务、公共头、执行绑定和宿主构造的修改明显超过优化器领域的 10%。分族证据来自多个中间版本，无法证明最终组合下共享组、跨域作用域、零预算、异常及租约路径互不干扰。旧体系的全标签记录仍有失败后仅定向复测的情况，不能作为重建版证据。

因此在 5.1 代码和定向检查稳定后，冻结源码、RelWithDebInfo 测试包与 shell，单 worker 串行运行以下范围。每个完整标签只跑一次，失败时按原因复测原项和相邻用例，保留原记录。

1. `[cbo]` 完整领域。覆盖其余规则、Memo、属性、成本、客户端、取消、资源和结果，按 runner 的测试身份去重。
2. `[selfevol]` 完整领域。过滤报价、投影/连接/聚合登记、作用域和版本生命周期涉及现有全部实验入口。独立发布测试无法验证这些宿主适配器。使用独立 bundle，避免重复 CBO 用例。
3. RocksDB 的 CBO 竞争、分段计划、身份、零输出与分段过滤五个相邻标签。实际存储扫描和统计回调只能通过对应 bundle 验证。本次不改存储内核，不重复其他存储用例。
4. [既定基线](../baseline/protocol.md) 11 例，同机静置至少 60 秒后 ABBA 交错。A 为 1.2 留存 shell，B 为最终集成 shell。两侧 CBO 开启、单线程、1 GB，核对输入、结果及二进制哈希。按 ClientContext 的两个不重叠计时区间加总 planner 与 physical_planner，后者包含 CBO 搜索、封口与翻译。原生优化器子计时不另加。仅对越过预定阈值的项目复测，无明显回退即停止。

不运行 sanitizer。保留 Linux 本机证据，不把定向 SQL、三个独立 bundle 或微基线外推为 DuckDB 全仓、多平台或性能专项验收。

## 5.2 集成验收

Linux x86_64、GCC、Ninja -j2、RelWithDebInfo、H=1。生产代码 `84c443f360c`，范围登记 `f94697c901e`，测试修正 `8fcf4c0d886`。五个 Ninja 目标核对后仅余常驻 SelfEvol 依赖检查。使用 `scripts/ci/run_tests.py build/reldebug/duckdb --workers 1` 分别指定隔离的 --test-bundle-root。构建、各批测试与采样串行，监测封装及各核心温度。未启用 sanitizer。

| 范围 | 结果及边界 |
| --- | --- |
| `[cbo]` | 1387 通过、2 失败、0 跳过。两项均在零预算时检查次数为零。SelectedRowEstimateInspector 只覆盖单候选入口，SeedPlanner 拆出后搜索经 GetSeedCandidates 取整个列表。仅修复测试，逐个包装列表里的候选，保留原行数、成本和检查次数断言 |
| CBO 复测 | selected_rows、union_selected_rows、union_routing、union_origins、seed_price、seed_pair、seed_alternatives、sort_resume 八个 cbo 标签，共 10 项全部通过，含上述两项。仅更新 CBO 测试包，shell 哈希不变。未重跑完整标签 |
| `[selfevol]` | 39 项全部通过，无跳过。覆盖已有宿主接点。多输入新算子与成本发布的验证由 CBO 独立扩展测试承担 |
| RocksDB | rocks_scan 下 cbo_competition、staged_plan、staged_identity、zero_output_plan、staged_filter 五项全通过，无跳过 |

### 产物 SHA-256

| 产物 | 哈希 |
| --- | --- |
| 集成 shell | `2ff8c085a7d304ce376a8bccb03091d607debb6a384afc277abc992027f1a210` |
| duckdb_tests 首跑 | `5481f20bf5f3196d411125e75ab1e33ffd898a18a34ae01e1a8a6c0c4f6abbb5` |
| duckdb_tests 复测 | `680a0309b30302dc519ea24e9ed4b603e703e66e4c0eb6a6b2ba2bd5301cc644` |
| yihudb_selfevol_tests | `b869e8f6ea274c502228bc805dded4e340b2646b2c251d76ed3750b60278d6e1` |
| yihudb_rocks_tests | `19684992a0a7d70060040604c8fd7a730f01c91969b466e4f3b4c17949374b68` |
| rocksdb | `6a08bedac39f1b9e3029bd8f42c8b176c2ed99824991d1b507b0b9b4ace03379` |

### 明显回退检查

2026-12-24 05:13 CST。沿 1.2 的 A 与上述 B 执行 ABBA。静置 61 秒，最高传感器读数由 56°C 降至 40°C，四轮开始时依次为 40、61、63、64°C，结束 63°C，无中断。四轮 fixture、cases 和 settings 一致，两侧各自的 shell 哈希稳定。每轮 11 例，每例两组，每组预热 2 次、测量 7 次，结果与 profile 均通过校验。本机原始数据位于忽略目录 `build/physical-rebuild/final-abba`。

逐例比较规划、查询与 buffer 峰值，共 33 项，均未触发门限。最大正向耗时差在 q07_topn，规划中位数从 3.316 到 4.383 ms，查询从 5.377 到 7.115 ms。同版 A 的噪声分别为 2.185、3.576 ms，对应门限为 6.555、10.729 ms。buffer 峰值无增加。这组样本不支持收益结论，不展开调优。

### 架构结论与保留范围

复核 1.2 清单、3.2–3.3 的独立扩展、4.4 的连接发布与 5.1 的构造调用链。原先集中候选实现已删除，调度器只区分普通表达式、强制器和发布合同。算子族持有专属属性、定价和执行布局。CBOPlanTranslator 递归消费固定映射，输入作用域及独立执行树由所选映射请求。生产 CBO 路径无旧候选回退。

本轮五阶段验收限于上述 Linux 单机架构与测试范围。未执行 DuckDB 全仓测试、跨平台或分布式验证。新增 ABI 仍需宿主适配。SelfEvol 自动训练及生成、原生逻辑规则全面迁移、旧优化器移除、默认切换和性能优化另行推进。
