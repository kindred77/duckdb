# A5 全族、规则和入口审计

> [Memo 输入性质与局部过滤检查点](gporca_alignment_a6_filter_memo_locality.md)已实现局部绑定、有限等价别名与较早驻留组复用，修复重复投影拆分及阶段种子成本回退。27项原生过滤、53项相邻控制、公共SQL默认/五配置及额外原生SQL通过；完整CBO **721通过/1个已知Q16失败、0跳过**。原CBO DISTINCT现为 **21通过/2失败**，新增过滤计划误排名已定位到被原生构造省略的恒等投影仍计价，优先继续修复；AVG、全族迁移及A5/A6仍开放。


> [原生过滤输入性质接口](gporca_alignment_a6_filter_input_properties.md)已验证：同步保证谓词/volatile 回调、子工作器继承和异常作用域恢复，复用同一原生有界推导服务。26项原生过滤、34项相邻控制及五份SQL默认/五配置通过；完整CBO **711通过/1失败、0跳过**，Q16和原DISTINCT/AVG门仍红。该接口切片纪元的生产规则仍使用完整FilterRegion；后续接入见上方局部过滤检查点。


> [不透明输入语义边界](gporca_alignment_a6_opaque_input.md)已移除片段中的假空表载体，布局输入不能伪造零基数或成为物理计划。八种SQL形态16次导出执行、33项控制及五份SQL的默认/五配置通过；切片纪元完整CBO **710通过/1失败、0跳过**，Q16搜索完成门及原DISTINCT/AVG计划门继续保留。关系过滤的局部依赖和原生性质输入仍待完成，不据此关闭Task8–10或A5/A6。


> [列生命周期局部变换](gporca_alignment_a6_column_locality.md)已通过23项定向/相邻控制，五份SQL的默认及五配置检查；切片纪元完整CBO **708通过/1失败、0跳过**，Q16搜索完成门仍失败；后续远程集成重建及23项控制见同页记录。原生列分析器不变，父层保留Filter/Join投影，独立子树由子Job探索；固定物理图证明volatile输入求值屏障保持。下一步继续原生过滤下推边界及候选准备工作，原计划/成本门、全族迁移与A6整体仍开放。


> [冻结扫描、规则完成记录与绑定别名切片](gporca_alignment_a6_scan_search_progress.md)已补四处真实缺口；18项底层及相邻控制、三份公共SQL的默认/三配置检查通过。完整CBO **705通过/1失败、0跳过**：原有702项及三个新底层测试通过，新增Q16完整搜索门仍红，原Q16第431行和AVG第38行计划门也保留。优先评估完整FilterRegion绑定乘积与原生全片段遍历的控制流程，保持原合法候选域，再继续原定成本校准、全族/规则/入口及A6验收；完整A5/A6未关闭。


状态：**Task 8 未完成**。库存基线以 `8820d787095` 纪元源码核对，替代对 389 旧纪元注册数的依赖；不改写旧结果，不改动工作区已有 S5 文档。见[源码绑定库存](acceptance/artifacts/alignment/a5_family_scope_v1/inventory.json)。这是静态证据，合并后[406 目标重建与完整 CBO 验证](gporca_alignment_a5_4_quantified_mark_scan_integration.md)已通过；此库存自身仍只提供静态证据。

## 内置调用点与扩展入口复核

以 7f4111bb018 为基线，在 src/optimizer/optimizer.cpp 的 RunBuiltInOptimizers 函数内，
按出现顺序提取 RunOptimizer 的 OptimizerType 参数，保留重复位置，与 [S5 矩阵](acceptance/s5_coverage_matrix.md)
最后一表逐项相等，共 65 项。历史 38/41 分别对应当前 43 COMMON_SUBEXPRESSIONS、46 COMMON_SUBPLAN。
这只核对库存，候选语义和成本证据仍随 #6、#3、#5 逐项验收。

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
[48 条基线](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/nested_occurrences.tsv)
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
| Join 的其余实现 | 普通 comparison Join 已接 HASH、NESTED_LOOP、[分段归并](#范围连接的分段归并)、[双范围 IEJoin](#双范围-iejoin)和[分块嵌套循环](#分块嵌套循环)，[位置连接](#位置连接)已接两种物理实现。[OR 自动准入](#or-拆分候选与自动准入)仍待复核。[ASOF 物理路径](#asof-连接)已接排序与反转循环，[非默认 Delim](#delim-连接)已接哈希、去重扫描和[完整消除候选](#deliminator-规则)。 | 对照原生合法算法和共享状态，逐族提供配方、真实子请求/统计、成本资源及固定执行；不能把新增枚举当完成。 |
| 递归/特殊共享状态 | [递归 CTE](#递归-cte) 已登记非相关逻辑节点，工作表和累积表分别校验并推导统计，客户端尚未放行。 | 接入成本和固定构造，复用原生工作表与累积表，验证生命周期、失败恢复和相关输入。 |
| 其他关系节点与动作输入 | [常量 VALUES](#常量-values)和[含原生关系输入的动态 VALUES](#动态-values)复用原生投影、列数据扫描或表达式扫描。原始 CHUNK_GET、PIVOT、SECURE_VIEW、DML/COPY/DDL/扩展节点仍需逐项核对。 | 随 Delim 迁移验证相关 EXPRESSION_GET。分别核对语义必需 lowering、固定语句包装、动作 sink 与需要搜索的关系孩子。 |
| mandatory aggregate 准备入口 | [已验证的原生准备流程](gporca_alignment_a5_mandatory_entry.md)在完整、参数已绑定的 Planner 中先 lowering，再由只读 Can/Should 检查实际展开图；删除 CBO 中滞后重复调用。 | 当前 histogram/mode/entropy 六组合、真实直接 CBO 与正常公共执行已验证，并保留原生 SQL PREPARE 重绑定；其余族和未知扩展展开图继续逐项准入，不能用 fallback 关闭迁移。 |
| 规则与后处理 | 当前有九个注册入口；[聚合基础候选及原生输入准备](gporca_alignment_a5_aggregate_alternatives.md)已有运行证据，仍未逐项对应原有全部顶层和表达式规则。 | 逐项核对规则合法性、禁用策略、发生身份、volatile/副作用、列映射以及成本相关准备/后处理，保留原有 S5 清单完整范围。 |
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
  必须有等值列键，MARK 不接受剩余谓词，其他实现保留各自约束。原生统计提供输入和输出估计，
  初始和选定子计划均按键比较数计两侧工作量。缺少过滤前命中对数时，剩余谓词以探测行数和输出行数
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
  163 项通过，零跳过。客户端仍拒绝递归输入。
- 迭代统计只依赖种子组，避免经迭代分支形成统计环。工作表和累积表按各自类型重新估算宽度，
  共用原生 RecursiveReferenceStats，仅保留基数估计，丢弃值域、空值性、唯一性及最大行数。
  递归结果与原生连接排序共用种子行数加单轮行数乘 1000 的估算。该系数不作为执行上限。
- 定向 3 项及含定向相邻回归 167 项通过，零跳过，单任务构建最高采样 75°C。
  USING KEY 两种 UNION 模式下选定种子 7 行、代表种子 1 行互不污染，缺失选定输入时拒绝推导。
  相关递归和失败恢复仍待验。
- 普通 UNION ALL 与 UNION 独立计价。迭代子计划的 CPU、读写和溢写工作按原生轮数估计，
  种子完成后可开始输出。两张轮换表按最大单轮与下一轮容量计，引用累积表时另计历史副本，
  UNION 另要求去重哈希表内存。峰值不乘轮数，不承诺可溢写。剪枝下界只收一次各子计划成本，
  精确内存模式拒绝估算值。单任务构建最高采样 79°C，20 个头文件依赖对象无过期，
  定向 51 项、含定向回归 224 项通过，零跳过。待接候选和固定物理构造，USING KEY 状态另计。
