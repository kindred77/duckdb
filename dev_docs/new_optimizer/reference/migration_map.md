# GPORCA 框架机制迁移映射

2026-12-08 A0：已补齐 [类/方法/状态、所有权和适配例外对应表](../alignment/a0_a4/a0.md)，并固定 [73 个参考文件的指纹](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a0_reference_v1.json)及 [现有工作区处置清单](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a0_worktree_v1.json)。这是后续实现的目标合同；不表示 A1–A4 已实现。参考仓库更新后按对应表规定比较相关文件，不覆盖已封存指纹。

> 2026-12-08 路线更新：迁移标准已收紧为核心类职责、状态机与主要调用流程对齐，见 [新方向和优先级](../gporca_alignment.md)。下文为历史来源审计及机制映射，不能作为现有实现完全对齐的证明。A0 将逐项补齐类/方法/状态对应、更新来源指纹并登记适配例外；旧目标模块表不再单独决定新核心结构。

- 日期：2026-12-04。
- 状态：S0 源码审计与后续实现合同；本文中的目标模块、接口和测试均为待实现项。
- 关联：[设计](../design.md)、[实施计划](../history/implementation_plan.md)、[接口合同](interface_contracts.md)、[规则清单](rule_inventory.md)、[物理能力清单](physical_capabilities.md)、[基线](../acceptance/s0_baseline.md)。
- 范围：仅制定机制迁移与依赖替换清单；没有迁入代码、构建 GPORCA、改变 DuckDB 规划行为或验证新 CBO 的运行结果。

## 1. 来源与判定口径

### Linux 续做核对

用户指定本机参考根为 `/home/kindred/mywork/projects/cpp/yihudb/optimizer`。父仓库当前 HEAD 为 `f5c4417fa73826bd8e9b3f1f11b44a7d88d62af3`，`git status --short -- optimizer` 无输出；这是本地 YihuDB 身份，不是可靠的上游 ORCA commit。

对下列原 56 个来源文件重新计算原始字节 SHA-256，26 项相同、30 项不同；把本机 LF 转 CRLF 后，30 项仍未匹配，不能将差异仅归于换行。逐文件结果见 [本机指纹对照](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/gporca_linux/source_comparison.json)。机制迁入前逐项复核当前源码，不沿用旧行号作为新证据。原历史表及 hash 保留。

本机核心目录未找到 LICENSE/NOTICE/COPYING；继续检查父仓库后发现根 `COPYRIGHT` 明确声明 GPORCA 使用 Apache License 2.0，已保存声明和官方完整许可文本，见 [本机来源记录](../acceptance/artifacts/gporca_linux/README.md)。实际迁入仍须逐文件登记、保留适用原始版权和修改声明；不能据此把周边项目定制或其他第三方代码整体纳入。

本文用“事实”描述当前读到的源码，用“目标/提案/待验收”描述后续工作，不能把可参考机制理解为已经可直接链接的库。

| 输入 | 本轮确认 |
| --- | --- |
| DuckDB 产品源码基线 | `27798ef82f0b356d1f0b8f352e1208db99b99483`；设计/实施计划按此分析。S0 的实际构建、当前分支与平台证据归基线报告。 |
| 唯一 GPORCA 参考根 | `C:/mywork/projects/cpp/yihudb/optimizer`，下文 `libgpopt/`、`libgpos/`、`libnaucrates/` 均相对此根。只读取核心源码及该目录的构建文件；未读取周边 DuckDB/Velox 翻译层。 |
| 参考树身份 | 本机 `git rev-parse HEAD` 返回 `fatal: cannot change to 'C:/mywork/projects/cpp/yihudb'`，没有可靠 commit 身份，不推测上游版本。以文末逐文件 SHA-256 固定本轮实际内容。 |
| 适用规范 | 已读 DuckDB 根 `AGENTS.md` 和参考树父目录 `C:/mywork/projects/cpp/yihudb/AGENTS.md`。参考树只读，不执行其分支切换、pull、构建或提交规则。 |
| 既有现场 | `third_party/my_gporca/` 保持原样；不是本映射的来源，也不加入新框架构建闭包。 |

迁移主体是 DuckDB。Catalog、类型、函数、表达式、逻辑/物理算子、首批规则和执行能力全部来自 DuckDB。GPORCA 只提供 Memo、绑定枚举、任务依赖、上下文优化、属性搜索、成本组织与抽取的机制参考。不得新增 ORCA operator、MD、DXL 或 ORCA 风格“原生查询”作为适配层；Group ID、不可变候选记录与属性/成本记录只是搜索数据结构。

代码以 C++17 为基线。DuckDB `CMakeLists.txt:60–75` 已默认 C++17；参考树存在 C++20 API，不能以修改 DuckDB 语言标准或整库 vendor 的方式解决。

## 2. 当前核心并非独立的纯框架库

下表全部是源码事实；“处置”是本专项的迁移合同。它不是对纯上游 ORCA 差异的穷尽比较，本轮没有可信上游基线。

| 已确认耦合 | 精确来源 | 处置与目标 |
| --- | --- | --- |
| 构建默认纳入三个库，核心互相包含/链接 | `CMakeLists.txt:4–6`；`libgpos/CMakeLists.txt:3–4`；`libgpopt/CMakeLists.txt:14–19`；`libnaucrates/CMakeLists.txt:14–23` 明确设置循环静态库重复链接次数 | 不复制这些 CMake。后续使用 DuckDB object/unity 构建；产品 CBO 依赖闭包不保留 gpopt/gpos/naucrates。 |
| 项目 Numeric 类型与实现库 | `libgpopt/CMakeLists.txt:17` 链接 `yihudb_numeric_value`；`libgpopt/include/gpopt/base/CTypeCapability.h:23,81`、`libgpopt/src/base/CTypeCapability.cpp:13,68`、`libnaucrates/src/md/CMDTypeGenericGPDB.cpp:20` 引用 `common/types/NumericDatum.h`/`yihudb::numeric` | 不迁入类型能力表、datum 编码或 Numeric 值。使用 DuckDB `LogicalType`、`Value`、已绑定函数、cast/比较能力与统计合同。 |
| Velox LIKE 与 re2 语义 | `libgpopt/CMakeLists.txt:21–26` 注入 `VELOX_INCLUDE_DIR`、链接 re2；`libgpopt/src/base/CFunctionCapability.cpp:1–2,498` 调用 Velox `likePatternToRe2` | 不迁入其函数证明/LIKE 实现。规则复用 DuckDB 已落地语义，不能因 DuckDB 自身也使用 re2 就接受 Velox 耦合。 |
| 本地能力/策略捕获及环境开关 | `libgpopt/include/gpopt/optimizer/COptimizerConfig.h:49–135` 的 `SPlanningInputs` 包含执行后端能力、driver 数、部分聚合预算；`libgpopt/src/optimizer/COptimizerConfig.cpp:87–140,187–192` 读取 GPORCA/YIHUDB 环境并从 TLS 取当前配置 | 仅参考“规划开始捕获不可变输入”机制。目标从 DuckDB 配置、事务、统计版本、资源和真实实现能力取得输入；不复制字段默认值、环境变量或后端资格判断。 |
| 名称为 native 的 API 仍以 ORCA 为语义主体 | `libgpopt/src/optimizer/CPlanningSession.cpp:24–32,103–115` 持有 `CMDAccessor`、`COptimizerConfig`、`CAutoOptCtxt`；`libgpopt/include/gpopt/optimizer/CPhysicalPlanContract.h:139–147` 返回后端计划合同 | 不将 `CPlanningSession`/`CNativeQuery`/`CPhysicalPlanContract` 当 DuckDB 规划接口。原生入口及 builder 按接口合同重构。 |
| C++20 来源 | `libgpopt/include/gpopt/base/CFunctionCapability.h:5,82` 和 `libgpopt/include/gpopt/optimizer/CPhysicalPlanContract.h:18,139` 使用 `std::span`；`libgpopt/src/metadata/CPlanningFacts.cpp:3,217`、`libnaucrates/src/xml/PlanningFactsXml.cpp:4,159–173` 使用 `std::bit_cast`；`libnaucrates/src/xml/ReplayExecutionPayload.cpp:4` 使用 `std::span` | 这些语义/归档层不迁入。任何后续抽取的纯机制接口均用 DuckDB 已有视图/容器或有明确存活期的 C++17 表达；实际以 C++17 编译验证，不能声称只改命名即可。 |
| GPDB 行数缩放与后端定制成本 | `libgpopt/src/base/CCostContext.cpp:682–768,779–829` 按分布、hosts/NDV 换算行数；`libgpopt/src/cost/CCostModelGPDB.cpp:78,219,407–473` 含 driver、tablet 扫描及 ORCA 物理算子分发表 | 不迁入公式、系数、分发表或隐式缩放。新模型显式区分 global/host/worker 行数、线程/机器、spill 和真实执行能力。 |
| GPOS 平台/动态加载配置 | `libgpos/CMakeLists.txt:18–29` 定义 worker 栈界并链接 dl/dlfcn-win32；`libnaucrates/CMakeLists.txt:24–31` 链接 pthread、配置 Darwin 动态符号 | 不继承这些平台配置；使用 DuckDB 平台封装及现有依赖。不能仅删除头文件后保留这些链接项。 |

## 3. 优化框架机制映射

目标路径中 `cbo/` 同时指 `src/include/duckdb/optimizer/cbo/` 的声明和 `src/optimizer/cbo/` 的实现；这些是后续阶段落点，不表示文件已经存在。表中的验证均待相应阶段执行。

| 机制与来源事实 | 可复用的机制 | 必须切断的耦合 | DuckDB 原生替代与目标模块 | 验证方式 / 阶段 |
| --- | --- | --- | --- | --- |
| **Memo 插入/去重**：`libgpopt/src/search/CMemo.cpp:189–315`；`libgpopt/include/gpopt/search/CGroupExpression.h:108,199` 直接保存/接收 `COperator` | 按 operator 参数与 child group 组织候选、哈希查重、稳定组身份、逻辑组承载物理备选 | `COperator`、`CExpression`、`CDrvdProp`、`CGroupProxy`、GPOS 内嵌链/哈希访问器和原始指针所有权；不能复制 ORCA 类树以包装 DuckDB 节点 | 不可变 DuckDB 节点参数/表达式快照 + child Group ID，节点级原生复制和列映射；`cbo/memo`、`native_operator_view` | 同语义去重、输入顺序、NULL/类型/排序规则、自连接不同扫描、参数/函数身份；估计成本不改变语义身份；S1 白盒和 SQL 往返。 |
| **组合并与失效**：`libgpopt/src/search/CMemo.cpp:433,467,557`；`libgpopt/src/search/CGroup.cpp:1035,2049` | 发现等价组、归一化引用、rehash、统计及上下文失效；`libgpopt/src/search/CMemo.cpp:292–293` 的 revision/late binding 是当前实现细节 | 不能照搬指针重定向、派生属性取第一棵表达式或全局状态清理的假设；合并必须有输出列一一对应证明 | 规范 Group ID、显式输出映射与版本；使 hash、属性、stats、best 和规则触发缓存一起失效；`cbo/memo`、`search_engine` | 合并前后去重一致，旧 ID 可规范化，旧缓存不命中；自边/环、连续合并、相同形状不同列身份反例；S1/S3。 |
| **Binding 枚举**：`libgpopt/src/search/CBinding.cpp:44,82,150,246,288,367,411` | 组内候选游标、子绑定笛卡尔积、暂停/继续枚举、递归有限性；当前 `:59–65` 跳过循环依赖 | `CPattern`/`CPatternTree` 也是 ORCA operator；`PexprFinalize(:128)` 构造 ORCA `CExpression`，不能作为原生匹配结果 | 复用 DuckDB scalar matcher；关系匹配以原生类型/能力谓词及 child Group 约束返回只读绑定视图；`cbo/native_rule_adapter`、`rule_registry` | 小 Memo 与穷举绑定集合对比；多子/零子/多候选、递归环、取消、绑定预算；禁止每个绑定物化整棵可变计划；S2。 |
| **XformRegistry/规则触发**：`libgpopt/src/xforms/CXformFactory.cpp:92–135,141–325,341`；`libgpopt/src/xforms/CXform.cpp:100`；`libgpopt/src/search/CGroupExpression.cpp:759–857` | 稳定 Rule ID、按阶段/名称索引、合法性与 promise、触发去重、结果 sink、增量候选后的重新探索 | 不迁入 `Instantiate` 中任何具体 xform、`EXformId` 算子枚举或 `PxfsCandidates`；不保留 ORCA promise/兼容矩阵的具体语义 | DuckDB 规则按 normalization/exploration/implementation/finalization 注册；沿用现有禁用设置；合法性、生成与成本收益分开；`cbo/rule_registry`、`native_rule_adapter` | 注册唯一性、禁用/关闭语义、组变化后重触发；保留原方案与变换方案，NULL/volatile/throwing/相关性断言；规则来源逐项对照规则清单；S2/S5。 |
| **SearchScheduler**：`libgpopt/src/search/CScheduler.cpp:112,185,215,300,356,534`；`libgpopt/src/search/CJobQueue.cpp:42,72,141`；`libgpopt/src/search/CJob.cpp:33,54` | 任务依赖、子任务完成后唤醒、相同工作合并、状态机、探索闭包；本地 cycle 路径要求补探索而非简单标完成 | GPOS task/worker、引用计数式等待、intrusive queue/pool、TLS/trace；查询执行器调度和优化器依赖调度不能混为同一职责 | 首期查询内单线程、稳定任务顺序与 tie-break；Explore/Implement/Optimize/Enforce/Extract 状态及预算；`cbo/search_scheduler`、`search_engine` | 父子依赖、重复入队、休眠/唤醒、环和 late insertion；固定预算可复现；取消不吞异常；每个枚举/发射/插入循环计工作量；S2。 |
| **Optimization/Cost Contexts**：`libgpopt/src/base/COptimizationContext.cpp:119–169`；`libgpopt/src/search/CGroup.cpp:302,341,378,504`；`libgpopt/src/base/CCostContext.cpp:115–171` | 按请求缓存最佳方案；捕获选中的子上下文/子方案；相关统计上下文参与身份；当前 property-only lookup 对相关组明确拒绝（`libgpopt/src/search/CGroup.cpp:345–347`） | `CReqdPropPlan`、`CColRef`、`IStatistics`、DPE/CTE 特定信息；不能照搬只有属性/搜索阶段的 key 或让抽取重新查询不同的 child best | key 包含 Group、required properties、相关/统计上下文、拓扑/能力/资源与统计版本；BestPlan 固定 child selection；`cbo/search_engine`、`properties`、`statistics_provider` | 同组 Any/ordered、不同 outer stats/参数/Catalog 版本各自胜者；缓存相等与 hash 一致；修改兄弟候选不改变已选子方案；S3/S5。 |
| **Logical/Scalar Properties**：`libgpopt/src/base/CDrvdPropRelational.cpp:93–140,349,370,390,431`；`libgpopt/src/base/CDrvdPropScalar.cpp:80–117,160,190,312` | 关系/标量属性分离、按需派生和缓存：输出/使用列、outer refs、非空/约束/keys、函数行为与子查询 | 派生直接回调 CLogical/CScalar，列集、TableDescriptor、MD 约束和函数语义均为 ORCA；不能将这些作为第二套绑定语义 | 使用 DuckDB 原生表达式/LogicalOperator、ColumnBinding、Catalog 约束和函数能力；immutable payload 上只读派生逻辑/标量属性，语义屏障独立于估计；`cbo/properties`、`native_operator_view` | 自连接/相关作用域、重复列、NULL/函数副作用、secure view 与约束版本；logical/scalar 属性与物理 best 缓存分别失效；S1/S3。 |
| **Properties/Enforcers**：`libgpopt/src/base/CReqdPropPlan.cpp:122,166,416,450,477,516`；`libgpopt/src/base/CDrvdPropPlan.cpp:97,181`；`libgpopt/src/base/CEnfdOrder.cpp:72,113`、`libgpopt/src/base/CEnfdDistribution.cpp:78,129`、`libgpopt/src/base/CEnfdRewindability.cpp:70,111` | required/derived 分离、按 child 位置计算要求、satisfies/compatible 判断、补齐候选参与成本 | `CExpressionHandle`→`CPhysical` 虚函数、ORCA order/distribution/partition/rewind/CTE specs、MDId 与 Motion/Spool/Sort 算子 | DuckDB 列/类型、顺序含 NULL/排序规则及 local/global scope、重扫/物化、相关性；从首版建模 placement/topology；真实原生能力才能发 enforcer；`cbo/properties`、`physical_candidate` | 属性满足的正反例和 hash/equals；不同 child 要求；没有运行时的 Exchange 必须被排除；H=1 可执行，H>1 planner-only 明确标注；S3/S4/S7。 |
| **Statistics**：`libgpopt/include/gpopt/search/CGroup.h:167–175`；`libgpopt/src/search/CGroup.cpp:1620,2215`；`libgpopt/src/base/CCostContext.cpp:267`；`libnaucrates/include/naucrates/statistics/IStatistics.h:18–23,89`；`libnaucrates/src/statistics/CStatistics.cpp:26–28` | 查询级派生、按表达式/输入/outer 上下文缓存、来源和可信度、失效管理 | 不迁入 `IStatistics` 作为公共统计 API；其 histogram、datum、CColRef、MDAccessor、DXL/GPDB 统计编码不是中立框架 | DuckDB Catalog/表函数基础统计、NodeStatistics/现有 Join 基数服务；拆分 StatisticsPropagator 的只读推导和改树行为；`cbo/statistics_provider` | 无/过期/不可信统计、不同候选估计、相关输入、事务可见性、rebind；派生不得修改 Memo 或隐式全表扫描；S3/S5。 |
| **Cost/最优缓存**：`libgpopt/src/base/CCostContext.cpp:516–623,682–768`；`libgpopt/src/search/CGroupExpression.cpp:394`；`libgpopt/src/search/CGroup.cpp:302` | 自身/子成本组织、上下文 best 更新、有效候选状态、完整方案与成本解释 | `FBetterThan` 当前含强制三阶段聚合、分布优先等偏好；GPDB 系数、ORCA 算子分发、segments/hosts 缩放和本地 driver 默认值不能迁入 | 按 DuckDB 原生实现注册 estimator；非负标量总时延排序并记录 CPU/bytes/width/build/probe/agg/sort/materialize/memory/spill；确定性 tie-break 不改语义；`cbo/cost_model`、`physical_candidate` | 人工小候选排序 + 原生估价输入检查；startup/total、LIMIT/TopN、并行与内存；性能结论必须基于执行数据，不用人工成本证明速度；S3/S4/S6。 |
| **下界与剪枝**：`libgpopt/src/engine/CEngine.cpp:732,782–825`；`libgpopt/src/engine/CPartialPlan.cpp:147,288,320`；`libgpopt/src/search/CGroup.cpp:2347` | 在同一请求下用可靠下界与 incumbent 比较；可组合的部分方案下界缓存 | DPE 特殊许可、ORCA 属性子集键、GPDB 成本可加性、经验剪枝不能作为通用正确性依据 | 为当前原生成本合成证明下界；没有证明时不启用该剪枝。未来 pipeline 重叠/关键路径成本必须重审下界；`cbo/cost_model`、`search_engine` | 小空间穷举对照开/关剪枝；未知统计、资源拒绝、同成本、预算边界；保证不丢最优可行方案；S3。 |
| **Engine/阶段与预算**：`libgpopt/src/engine/CEngine.cpp:314,1425,1447,1633,1687,1869`；`libgpopt/src/search/CGroupExpression.cpp:813–845` | 阶段生命周期、探索闭包、实现、属性优化、搜索状态统计 | 不复制 `CQueryContext`、预处理/具体规则流程、TLS 元数据、bindThreshold 的边界语义或隐藏环境策略 | 原生 CostBasedOptimizer 统一入口；预算覆盖匹配、候选和上下文；显式 feasible incumbent/预算耗尽/无可行方案/取消；`cbo/cost_based_optimizer`、`search_engine` | 两个可比较原生候选；预算只返回已验证 incumbent，无 incumbent 明确失败；内部错误不伪装超预算；禁止吞错回整套旧 optimizer；S2–S4。 |
| **Extract/最终构造**：`libgpopt/src/search/CMemo.cpp:324–397`；`libgpopt/src/engine/CEngine.cpp:1983` | 沿 root winner 和选定 child contexts 递归抽取、校验所需属性、统计与成本随胜者关联 | 当前输出仍为 ORCA `CExpression`，含 `EopPhysicalComputeScalar` 投影裁剪；不迁入 DXL、contract translator 或在抽取时重选子算法 | BestPlan → 原生构造服务 → 一个 DuckDB PhysicalPlan；复用布局、列引用解析、CTE/递归、依赖收集与 Arena；`cbo/physical_candidate`、`native_physical_plan_builder` | 抽取的算法/方向/enforcer 与定价记录相同；native root Verify、列映射、类型、重复行和 NULL；EXPLAIN/逻辑诊断无执行副作用；S4/S5。 |

不要求逐文件保留，但必须保留可核查的核心职责和流程对应。`CMemo`、`CGroup`、`CEngine`、`CCostContext`、`CReqdPropPlan` 本身已有算子/MD/统计/运行时耦合，不能列为“复制后仅改 include”的文件；这些耦合通过原生边界替换，不能据此省略对应的框架语义。

## 4. GPOS 基础设施逐项替换

下表的来源事实只说明现有机制；替代接口须遵守 DuckDB 生命周期和异常合同。任何过渡 shim 都不能成为新产品 CBO 依赖闭包的一部分。

| GPOS 机制及精确来源 | 需要去掉的约束 | DuckDB/C++17 目标与落点 | 待验收证据 |
| --- | --- | --- | --- |
| **Alloc/Pool**：`libgpos/include/gpos/memory/CMemoryPool.h:72,313–339`；`libgpopt/src/search/CMemo.cpp:46` | `GPOS_NEW/DELETE` 配对、pool manager 隐式反查、pool 附带的 task/error 行为 | 查询内 Memo owner + DuckDB `Allocator::Get(context)`，声明见 `src/include/duckdb/common/allocator.hpp:94–120`；适用时使用 `src/include/duckdb/storage/arena_allocator.hpp:63,158–170`；`cbo/memo`/入口统一管理 | 异常/取消/插入失败后无遗留；Arena 回收不替代非平凡对象析构，使用明确析构登记或 RAII owner；计入查询规划预算和峰值内存；S1/S2。 |
| **Refcount**：`libgpos/include/gpos/common/CRefCount.h:38–110`；数组的 `CleanupRelease` 见 `libgpos/include/gpos/common/CDynamicPtrArray.h:55–57` | 每次 AddRef/Release、裸指针借用/转移、引用环、析构依赖 ITask 异常状态 | DuckDB `unique_ptr` 独占拥有；Group/Expression/Context 以稳定 ID 互指；短期 `reference`/`optional_ptr` 只在 owner 存活内使用。只在确有共享所有权时用 shared_ptr；`cbo/memo`/contexts | 合并/异常/重入后无悬垂；销毁顺序可解释；借用不会逃逸查询；不简单把每个 CRefCount 替换为 shared_ptr；S1/S3。 |
| **Containers**：`libgpos/include/gpos/common/CHashMap.h:44,140`；`libgpos/include/gpos/common/CDynamicPtrArray.h:85,161–187` | CleanupFn 编码所有权、指针键和容器 Release、intrusive offset 链/池 | DuckDB `vector`、`unordered_map`/`unordered_set`、稳定 ID 索引和显式 key hash/equals，相关已有封装见 `src/include/duckdb/common/vector.hpp:20`、`src/include/duckdb/common/unordered_map.hpp:14`；全部 CBO 模块 | erase/rehash/扩容不破坏稳定引用；ID 溢出/失效处理；可复现遍历不依赖哈希桶顺序；S1–S3。 |
| **Exceptions/asserts**：`libgpos/include/gpos/error/CException.h:23,36–71`；`libgpopt/src/xforms/CXformFactory.cpp:393–415` 将异常转换为 GPOS 结果码 | GPOS_TRY/CATCH、Exma/Exmi、task error context、吞内部错误后状态混淆 | RAII + DuckDB exception 类（`src/include/duckdb/common/exception.hpp:197,335,359`）及 `D_ASSERT`；预算/能力不满足使用显式结果，OOM/中断/内部错误保持各自语义；入口/调度/抽取 | 故障注入断言清理和错误种类；用户输入不触发程序断言；不捕获后静默重跑旧 planner；S2/S4。 |
| **TLS/上下文**：`libgpopt/include/gpopt/base/COptCtxt.h:44–46,298–303`；`libgpopt/src/base/CAutoOptCtxt.cpp:69,100,115–116`；`libgpos/src/task/CTaskLocalStorage.cpp:76` | 隐式 ITask::Self/TLS 元数据、当前配置与生命周期；全局 current 指针会破坏嵌套规划 | 显式查询级 PlanningContext，持 ClientContext/Binder 的受控引用、配置快照、Catalog/统计版本及能力；接口注入而非新建 ORCA context；`cbo/cost_based_optimizer`、`search_engine` | 嵌套/并行连接隔离，EXPLAIN、PREPARE/rebind 与后置 hook 重新导入不串上下文；缓存不跨查询持有临时 Catalog/Binder 引用；S3/S5。 |
| **Cancel/栈界**：`libgpos/include/gpos/task/IWorker.h:21–33`；`libgpos/include/gpos/task/CTask.h:197–231`；`libgpopt/src/search/CBinding.cpp:153–154,414–415` | GPOS worker/task、暂停 abort、固定 worker stack 和最大检查间隔；不能机械保留宏位置 | 主循环、绑定/候选/上下文枚举调用 DuckDB `ClientContext::InterruptCheck()`（`src/main/client_context.cpp:1186–1208`）；大递归改显式 worklist/深度界；预算和用户取消分开；`search_scheduler`/所有长循环 | 规划中取消、预算刚好耗尽、深层/循环输入；不会以执行期 max_execution_time 代替规划循环覆盖；等待处按现有 BlockingInterruptCheck 合同；S2/S3。 |
| **Sync/任务设施**：`libgpos/include/gpos/common/CSyncHashtable.h:56`、`libgpos/include/gpos/common/CSyncHashtableAccessorBase.h:35–65`、`libgpos/include/gpos/common/CSyncPool.h:44`、`libgpos/include/gpos/common/CSyncList.h:36`；`libgpopt/src/search/CScheduler.cpp:33,185` | 不按类名假定线程安全：当前 hashtable accessor 构造/析构未见锁；RefCount 为普通加减。不得保留 intrusive 对象池或为单线程首版搬整套 worker pool | 首期规划 owner 单线程管理状态，复用普通 DuckDB 容器；未来并行共享状态才采用 DuckDB mutex/atomic 与 TaskScheduler，显式定义发布、取消和等待关系；`cbo/search_scheduler` | 单线程确定性；多连接无共享可变状态；后续并行化前审计所有读写/唤醒/取消/销毁入口，并做线程验证；S2，实际并行另列验收。 |
| **Trace/配置/诊断**：`libgpos/include/gpos/task/ITask.h:19–21`；`libgpopt/src/search/CScheduler.cpp:571`；`libgpopt/src/search/CGroupExpression.cpp:768–774`；`libgpopt/src/optimizer/COptimizerConfig.cpp:187–192` | TLS trace bit、GPORCA 环境开关、宽字符串日志、额外 minidump/DXL 系统 | DuckDB 配置/禁用规则、QueryProfiler 规划 phase（现有入口 `src/optimizer/optimizer.cpp:94`）、logger（`src/include/duckdb/logging/logger.hpp:39–49`）；`cbo/search_engine`/入口 | 默认不产生 warning；EXPLAIN/profiler 汇报阶段时间、Memo/上下文/候选数及停止原因；固定输入可复现；诊断开关不改变未授权的规则语义；S2/S5/S6。 |

DuckDB 最终物理计划的 Arena 生命周期不能复用成 Memo 的悬垂借用：`src/include/duckdb/execution/physical_plan_generator.hpp:38–77` 已有 `PhysicalPlan::Make`、算子析构登记和 root 所有权。最终 builder 延续这一原生合同；Memo 可在计划构造后销毁，最终计划不得引用搜索临时对象。

## 5. 后续迁移顺序与依赖门

1. **S1：身份和所有权先落地。** 在原生快照、列映射、稳定 ID 上实现 Memo；使用 DuckDB 内存/容器/异常，不先引入 GPOS 再等待清理。
2. **S2：规则与调度接入。** 只适配规则清单中的 DuckDB 规则；实现绑定、候选 sink、任务闭包、预算与取消。规则修改独占树片段，已插入 payload 不可变。
3. **S3：上下文统一。** 原生属性、只读统计、成本、best/child selection 及已证明剪枝一起接入。缺统计、无可行方案、取消和预算终止均有不同结果。
4. **S4：单个原生构造链。** 从 Native Physical Candidate 抽取，使用 DuckDB 原生构造、布局和 CTE 服务直接建立 PhysicalPlan；算法在搜索中选定，builder 不再选择一次。
5. **S5–S7：覆盖与收敛。** 全部旧规则/规划入口归属闭合，完成成本校准、平台和外部行为验证后再考虑默认切换；H>1 合同不等于分布式运行时已实现。

每个切片的新增 CBO 代码须在 C++17 下编译，并检查直接 include、传递 include、链接目标和公开 API。禁入项包括 `gpos/`、`gpopt/`、`naucrates/`、ORCA operator/MD/DXL、`yihudb_numeric_value`、Velox、参考树专用环境策略及复制来的 C++20 API。DuckDB 原有第三方库按原用途保留；检查的是新增耦合，不是全库按字符串清空。

可复用的是算法和控制合同；本阶段不要求提交任何 ORCA 类签名的兼容 shim。若后续某段纯算法确需临时移植，必须先列出其完整依赖闭包、原生替代与删除条件，并在同一切片中完成基础设施替换和验证。

## 6. 来源、版权与许可保留

本轮没有复制产品代码。已见原始文件版权，例如 `libgpopt/src/search/CMemo.cpp:1–10` 的 EMC、`libgpopt/src/search/CBinding.cpp:1–10` 的 Greenplum、`libnaucrates/include/naucrates/statistics/IStatistics.h:1–10` 的 Pivotal，以及 `libgpos/include/gpos/memory/CMemoryPool.h:1–12` 的 Greenplum/EMC。实际移植或改写衍生代码时，保留适用来源、原版权、许可及 NOTICE；重命名和去 GPOS 不消除这些义务。

本轮在允许读取的参考核心内递归查找 `LICENSE`、`LICENSE.txt`、`LICENSE.md`、`NOTICE`、`NOTICE.txt`、`COPYING` 未获得完整许可文件；也没有可靠 ORCA commit。因而本文不推断许可版本，不把“有版权头”当作许可已核实。**首次迁入代码前**须把实际来源的完整适用许可/NOTICE 与来源证据补齐，记录文件 hash 和条款保留落点；这是后续代码迁移门，不阻止本轮源码分析文档交付。不为补许可证扩大到周边翻译层。

以下 SHA-256 覆盖本映射直接引用的参考核心文件，按原始字节计算，包含本地修改及行尾；它证明本轮读到的内容身份，不证明其纯上游归属或许可完整。后续开始某个机制前重新计算，对不上时重新审计行号/语义并更新来源，而不是沿用本表假定源码未变。

```text
5b8f57e44a4532576e63a9b77b7262fe260c010b5943b25f752bf28bc3ce74f8  CMakeLists.txt
62dbf027ebe6464fb286774955d2b94b0fcff02bdd7bbaf27be495a8d7cfacf9  libgpopt/CMakeLists.txt
9715ba6732891e90f5d9ae6ba688fea1bbd114cf28c80c894b27c4425ef1bbda  libgpopt/include/gpopt/base/CFunctionCapability.h
5defc7811553e76ff24c7bc2c56f974c07bcdb63cb95d7827abc4258007539c9  libgpopt/include/gpopt/base/COptCtxt.h
e48e3c961601139d95fe219f55e92bf88e62c6119191a75505638137e18d855e  libgpopt/include/gpopt/base/CTypeCapability.h
9833478ecb2fcf633150df015e393a79f80fd4f0931d9fd6ae920f0ac2ab9eb4  libgpopt/include/gpopt/optimizer/COptimizerConfig.h
00c894847a4cc12fc042ed81e5677fef7352648029295b3315fc3f3ba9bb16d5  libgpopt/include/gpopt/optimizer/CPhysicalPlanContract.h
9949757c55bfcc21c675df4c29b45190a8a8da1d3e49104c51bf92733ee9eee5  libgpopt/include/gpopt/search/CGroup.h
8cbcf43e53af08d98a101bcaca6fbbfc98d44ec0508a11e605b9cc7133e88321  libgpopt/include/gpopt/search/CGroupExpression.h
688ac84387ba76cf6dfc18d65557cec3da33fc595d4f873867066838cfe8b643  libgpopt/src/base/CAutoOptCtxt.cpp
36811b3bb816620aeb9bae6742dcbd1f26f7710622db19cc3842c434d277e1f7  libgpopt/src/base/CCostContext.cpp
b0e048445e279c4b556fc70d4a3f914aef4dbad67734194cde463ca68e033ddb  libgpopt/src/base/CDrvdPropPlan.cpp
461bd1cb3ee9100440a828b9ee1d55a80de1d8295fff3f8dafa6a41b5e721ed7  libgpopt/src/base/CDrvdPropRelational.cpp
f1a4a0865deb0bcd7ef12b8360557e897dd056dcf5d24c3b556b8f32dbb544ba  libgpopt/src/base/CDrvdPropScalar.cpp
86878c96d720b768c15889545f8ab89998fd53fad2d5b2e9f3378878bacbfced  libgpopt/src/base/CEnfdDistribution.cpp
6ed5a8b5f22cb347c3f3b65970a85d6ccb8bdb9159abcb17102422983ca869ce  libgpopt/src/base/CEnfdOrder.cpp
d8b8e56b3a904bb892e51bf9c85b961fae6954716dd1c85160fd43463e7c6a64  libgpopt/src/base/CEnfdRewindability.cpp
a0e4cbd5354c755bbf6c9841b22ac5f2af340b2e1bc80bccef460f64a2fe33ec  libgpopt/src/base/CFunctionCapability.cpp
8009e672e47457396d1c8c903b917c8becc8434f1fab8498b0eb73b77c0ca40c  libgpopt/src/base/COptimizationContext.cpp
25f405235eca67ce0a4c525a96aedd6eb2a09c54fc0fe584203f53c8dc3d563c  libgpopt/src/base/CReqdPropPlan.cpp
cef7d5c2a2ec419c78c0386d85797643794c1e47e8a52bec8a6873edb556a25f  libgpopt/src/base/CTypeCapability.cpp
521459b3308878ed7d9bc9d8e27a6273ba47eccb1cb626dd97644066b487aebf  libgpopt/src/cost/CCostModelGPDB.cpp
e5914f3a5499931b280008d8f4cab9def0f9f8abd6b4c5a5d27c7e666ca2bcba  libgpopt/src/engine/CEngine.cpp
593befecd3daae279b5106d44b7a37e5e2168b25b0d0088a52c4019d9f357cfd  libgpopt/src/engine/CPartialPlan.cpp
4939ac883cd1cc84f371447d5fc019c2b4bfcf7f3def6756817960786c2bb546  libgpopt/src/metadata/CPlanningFacts.cpp
73ec1b2b1e4d746552a8b2409120cf3ec6e10fc7fd099800fbcdad6736e3c892  libgpopt/src/optimizer/COptimizerConfig.cpp
3a068e155e463cbd214914528c4238401de5f85f8b5866901088c6e58404290d  libgpopt/src/optimizer/CPlanningSession.cpp
08154f419e9a33e69a39805056c819a35ceae3e152f673d00f4778b85a4f41f4  libgpopt/src/search/CBinding.cpp
4995b5954bb24ed5f9ed9097bac50f536cde6bb5fd389520a4a54b05c6f7a1e6  libgpopt/src/search/CGroup.cpp
8acb20c361421489b29eabbca4a689eef08653a3cd346fa9f17e0b9ca03c345a  libgpopt/src/search/CGroupExpression.cpp
f1613a6da12549573f0f3f4bd4a9979961f1d208b7eaaea9eb8c2d267f2660f1  libgpopt/src/search/CJob.cpp
f3b08c4e53e5fb685082c2536f42c1497987043d37b2a0279464bb7b9d239914  libgpopt/src/search/CJobQueue.cpp
b2c8df38424f105170ebf570557ebb44b0f2a7b8db41b4992371a32ca1efc039  libgpopt/src/search/CMemo.cpp
fa1c8fed97b736683008c143e09b8cdd2904c73db8bdd46188362a3917a681ff  libgpopt/src/search/CScheduler.cpp
9730ea6b97a1c1ec4caaecc11c66cbc76925dea7f93ecb5129f2364f31dd8a5c  libgpopt/src/xforms/CXform.cpp
a618e455115ba177293d71a7d5c14548d3fa46f027d9f31d8454ebcf54412b0a  libgpopt/src/xforms/CXformFactory.cpp
d7287447dbbea68edf75bb5e852ec33822262043e9b760dcd7c0af69afd28600  libgpos/CMakeLists.txt
bd6deb76b6cde6fe65a74dcf30d975fb21e6e3dbb50d8ad241ef60c5fc0e77d4  libgpos/include/gpos/common/CDynamicPtrArray.h
3dade3fa0eec55dce15b60c5045b5629969889f843807bb63a6d8456fc21c2ab  libgpos/include/gpos/common/CHashMap.h
8e8c192cfe045667eba8d3218d9fb3678667908ad59d278ae7d93a84048d7fb9  libgpos/include/gpos/common/CRefCount.h
4db265232b6ff55324d45597e74708ea3d21eef7df2d2b0594cfed04c0da99b1  libgpos/include/gpos/common/CSyncHashtable.h
9667df66b6afb0ab579079efa78b2f4ee9a397d5ff51a614bc52c5d9cf11053e  libgpos/include/gpos/common/CSyncHashtableAccessorBase.h
ed20f74c97c0b4fb1060e6928213d89c50904c9ca7a95e32a59198fc5fa21a7d  libgpos/include/gpos/common/CSyncList.h
88b410d122656d2c394fe340b9f815585b952827a961104ec0993f5fc8c9c34d  libgpos/include/gpos/common/CSyncPool.h
b7497eb8a0bd18f6381dabf68b46d5a94370f01ad3519102abf3bf934dddabb2  libgpos/include/gpos/error/CException.h
a4a9844bda9f03d94131a16ffe4c6f30c30bbdc31e9259e7eac31bc206383eab  libgpos/include/gpos/memory/CMemoryPool.h
e78a4ef66e1b7cbd65933c38ad3472c07c8fed7175f9ba1216400618b3494c66  libgpos/include/gpos/task/CTask.h
68c6293b9ad32ca9ee052bf3477c1a9567cebd3fb85b2734a2f3507e3d839723  libgpos/include/gpos/task/ITask.h
fd6744e709af48e15eb11d5f4695f17df9807134532bb9da3a7aa841fe7b50b3  libgpos/include/gpos/task/IWorker.h
990fd0d0dffe8be9bcefbe7fa292311e0e7d0f0c2491b2534d684b13b7430e78  libgpos/src/task/CTaskLocalStorage.cpp
32a85595703fe421eff7e1b3bd17fa8519deadbe516d74569c5b8e4414fb7526  libnaucrates/CMakeLists.txt
450e5227b8c0c335d49268daeb35e132836fd8c8912569aa3a3bd55619696151  libnaucrates/include/naucrates/statistics/IStatistics.h
4d1d9d70781bcd8c1d349f9ab5151e49106134b2d76b97aaa0d846ba492f8e4f  libnaucrates/src/md/CMDTypeGenericGPDB.cpp
f57871bd51a1efe0b6f060a06de0ddc9b1ce74f167553e265fd3d8b2e9bd1d35  libnaucrates/src/statistics/CStatistics.cpp
4d182092672855509571b6f935a00036519d3169d153cdee3852f2165d23730e  libnaucrates/src/xml/PlanningFactsXml.cpp
cf56de5dc504e5e85a78f94a08d3f20d1c8163a872b29f8202fc0ab8e288dd2b  libnaucrates/src/xml/ReplayExecutionPayload.cpp
```

复核单项可使用 `Get-FileHash -Algorithm SHA256 -LiteralPath (Join-Path $orca_root $source_path)`；`$orca_root` 为 §1 的唯一参考根，`$source_path` 为清单右列。保全/更新清单时必须保留路径和原始字节，不能只复制这个 hash 表声称源文件已归档。

## 7. 本轮检查与尚未执行项

已进行只读源码定位、关键函数检查、直接外部 include/CMake/C++20 使用检查及来源文件 hash。命令类别为 `Get-Content`、`rg -n`、限定核心的 `rg --files`/`Get-ChildItem` 和 `Get-FileHash -Algorithm SHA256`。参考树的 Git 身份查询失败已在 §1 明确记录；没有执行分支同步。

本文未运行任何 CBO 测试或性能实验，未构建/链接 GPORCA，也未验证“移除 GPOS 后可编译”。§3–5 的测试、原生 API 接入、完整传递依赖验证、许可补齐和性能结果都属于后续阶段；不能将映射覆盖完整等同于 S1–S7 已完成。S0 其余接口/规则/能力和基线门的状态以关联文档为准。
