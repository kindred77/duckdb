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
