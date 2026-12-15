# A5.6 E3 共享候选的规划工作

2026-12-15。承接[原生客户端 ABBA](gporca_alignment_a5_6_cse_client_measurement.md)的规划预警，核对候选、Memo 工作量与 GPORCA 的登记路径。

## 定向观察

[诊断程序](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/probe.cpp)使用同一原生优化器 API 做两种观察。完整入口调用 `CostBasedOptimizer::Optimize`，要求搜索完成、物理图生成成功，再读取 `GetInfo()`。隔离入口保留原生输入准备、Memo、统计、物理候选及分阶段搜索，仅将规则表限制为 Projection、Aggregate 的 CSE 规则，另外读取 `SearchBudget` 的分项计数。两种观察都切换 CSE 规则和剪枝。隔离入口未登记过滤规则，因此高选择性查询保留独立 Filter，完整入口可以把过滤推进扫描。两者各自比较开关，分别解释其搜索行为。

输入复用客户端语料的单行 4 字节短串、单行长串过滤、长串聚合及无重复对照。使用同一现有 Linux RelWithDebInfo 优化库。源码头 `94a619f3d8091e5af97c16323cdfb0c16009936d`，库 SHA-256 为 `99afc23dd77d738147b33a16b27d419129ad0dffaec1ba15f7673ba11493ba61`，已有工作区差异的 SHA-256 为 `e38edcfd65d94445eff4aedfe3b62772a30c3be85d0190eeb437986b6c40b632`。单线程、256 MB，记录确定性预算计数。客户端页另有逐行结果校验和计时。

下表为启用剪枝时完整入口的结果。A 禁用 CSE，B 启用。

| 查询 | 可选工作 A → B | 必需工作 A → B | 逻辑候选 A → B | 登记组 A → B |
| --- | ---: | ---: | ---: | ---: |
| 单行短串 | 431 → 981 | 1,015 → 1,770 | 0 → 1 | 2 → 4 |
| 单行长串过滤 | 917 → 1,779 | 2,078 → 2,681 | 1 → 2 | 4 → 6 |
| 嵌套长串聚合 | 1,147 → 2,201 | 1,519 → 2,367 | 0 → 1 | 3 → 5 |
| 无重复聚合 | 1,147 → 1,301 | 1,519 → 1,519 | 0 → 0 | 3 → 3 |

短串新增的候选落选，最终成本与禁用侧一致。单行长串和嵌套聚合增加了共享候选并选出更低成本。关闭剪枝复测保留各侧的选择和候选数。无重复对照增加 154 个可选工作单位，既未增加逻辑候选，也未改变登记组数、物理图或必需工作。

隔离入口的短串对照增加的可选工作按 MATCH、GENERATE、INSERT、CONTEXT、DEPENDENCY、SCHEDULE 分别为 15、203、8、60、18、38。嵌套长串聚合分别增加 20、331、20、80、19、40。GENERATE 包含标量匹配后的生成以及物理候选和定价准备。现有计数能够区分新增工作所在的预算类别，具体函数的耗时占比继续待测。新增组数包含已并入目标组的临时根。

## 登记改造及验收边界

直接登记改造前，[Memo](../../src/optimizer/cbo/memo.cpp)的 `InsertEquivalentPlan` 和 `InsertEquivalentExpression` 都先走普通表达式登记，再合并结果组与目标组。对全新结果，合并保存所有组的回滚状态，确认求值出现、相关域、输出及依赖约束，然后调用 `RebuildExpressionIndex` 重建索引。CSE 增加一层计算投影，因此三个正例各新增两个组，一组承载共享计算，另一组是随后被合并的候选根。全局索引重建发生在候选比较之前，落选的短串也承担这项工作。该过程的函数耗时需要独立观测，表内预算计数覆盖的工作更广。

本地 GPORCA 参考 `af834b1187d219fbdaffe86ffe7f35c1d03c6a23` 中，`CEngine::PgroupInsert` 对中间节点递归登记并复用绑定叶，随后把规则的目标组交给 `CMemo::PgroupInsert`。新根表达式直接登记到目标组，已存在的匹配交由原有归并流程处理。对应的通用改造落在 Memo 登记层，由 CSE 和其他等价规则共用。

首批验证全新根、完整类型与输出坐标恒等、无环的情况。直接登记前复核求值出现和相关域，成功后发布成员、反向依赖、逻辑性质及晚到绑定失效。中间节点登记、预算中止、异常及回滚应是同一原子操作。遇到已有归属、非恒等输出坐标或需要同余归并的候选，继续走相应归并证明。验证同时覆盖同输出别名、交换槽位、volatile、错误传播和相关域的边界。

实际性能验收要求在两个单行控制中核对候选与成本、紧内存下的选择和独立候选、剪枝开关、无关组和表达式的重复处理量。验证同一个正例少建一个临时根组并避免当次全局索引重建，再用原客户端 ABBA 和 Unicode 留出检查规划及墙钟。

## 目标组直接登记

`InsertEquivalentExpression` 和 `InsertEquivalentPlan` 共用 Memo 的登记逻辑。根表达式经现有索引判定为全新、目标为规范组、完整类型和原始槽位吻合，且新孩子无法回到目标组时，复用归并的求值出现和相关域校验后直接发布到目标组。成员版本及祖先性质版本一起更新。已存在的候选、非恒等坐标、别名目标及循环约束继续消费原归并流程。直接登记仍计入 Memo 的逻辑表达式上限。

表达式获得独立的实例身份。同组成员进入规则历史、统计依赖与搜索 Job 时使用表达式身份，输出布局和依赖组继续使用组身份。属性失效先收集传递的父组，再批量更新版本。中间节点、索引和新父边在失败时随同原事务回滚。

原实现的八组固定 CSE 对照均复现候选根仍属于临时组、登记组多一个。改造后单并发重建 27 个目标，211 项定向及相邻测试通过，零跳过。覆盖单表达式及候选树直接登记、重复候选、预算拒绝、父组失效、独立表达式身份、非恒等和已有组归并、相关域、独立 volatile 出现以及紧内存的候选选择。构建和测试全程采样峰值 73°C。

[登记后计数](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/direct_insertion_work.tsv)与登记前使用同一诊断程序。在剪枝开关两侧，四组查询各自的逻辑候选数和选中成本保留。开启剪枝与 CSE 时，短串、单行长串过滤、长串聚合的可选工作分别从 981、1,779、2,201 降到 956、1,680、2,127。登记组数分别下降 1、2、1，表达式数一致。长串过滤所省的两个根分别来自过滤等价候选和 CSE 候选。无重复聚合在各开关下的工作和组数均与改造前一致。原 Q16 在开启和关闭剪枝时仍各消耗 300,000 单位并返回 `BUDGET_WITH_PLAN`。固定根执行和结果相关断言通过，原始预算门继续开放。

[客户端复测](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/direct_insertion_abba.json)沿用原语料、设置、CPU 亲和性和 ABBA 顺序，276 次采样全部通过值和类型校验，最高观测温度 59°C。两侧扫描行数、扫描行组数和缓冲池峰值均与登记前对应侧一致，六组均无 spill。长串聚合和 Unicode 留出的墙钟中位数分别从 39.572 降到 20.684 ms、从 131.210 降到 67.434 ms，均超过各自的改善阈值。六组均无超门限墙钟回退。五组的规划增量为 0.525–0.747 ms，仍超过 0.5 ms 预警线。此次结果完成登记改造的局部验收。候选准备和物理搜索的剩余规划开销继续在 E3 跟踪。

## 插入索引的回滚边界

逻辑计划导入、等价表达式和等价树登记的索引变更都是追加。成功路径沿用现有索引；失败时按插入前的表达式和组 ID 边界移除新增条目，保留原桶内顺序。实际归并仍先在自己的边界内恢复索引和成员，再由外层撤销本次追加。两侧已属于同一规范组时只验证输出映射。逻辑 ID、成员、统计来源、反向依赖以及回滚后的版本处理沿用现有保护。

单并发重建 6 个受影响目标，213 项定向和相邻用例通过，零跳过，整批采样峰值 67°C。覆盖候选树中途停止、别名和表达式 ID 重用、导入失败、同组非法输出映射、真实归并拒绝及 CSE 客户端选择。

[重复登记探针](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/append_index_probe.cpp)在预先填入的 Memo 中反复登记已有的同一逻辑表达式。每个窗口登记 256 次，快照准备、无关组构建和窗末 Memo 状态校验在计时窗外。每次运行取 9 个窗口的中位数，先预热两版库，再做两轮 ABBA。两版使用同一个探针及单个逻辑 CPU，逐次核对表达式与所属组，逐窗核对表达式数和 Memo 版本。

| 预置无关组数 | 修改前（µs/次） | 修改后（µs/次） |
| ---: | ---: | ---: |
| 0 | 2.043 | 1.918 |
| 1,000 | 57.729 | 1.896 |
| 4,000 | 231.070 | 1.895 |

在 1,000 和 4,000 组时，新版本的每次运行中位数都低于旧版本任何一次运行中位数。此计时覆盖重复候选登记，完整查询由客户端复测独立验收。[双库 ABBA 样本与哈希](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/append_index_abba.json)

重放时可沿用下方探针的编译命令，将源码换成 `append_index_probe.cpp`。用 `LD_LIBRARY_PATH` 分别指定两版 `libduckdb.so` 的目录，固定相同单 CPU，按 A、B 各预热一次后依次运行 ABBAABBA。A 为直接登记后的版本，B 为撤掉成功路径索引复制后的版本。

[客户端复测](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/append_index_client.json)的 276 次查询均通过值和列类型校验。扫描和缓冲池峰值均与上次对应侧一致，六组均无 spill，也无越过协议阈值的墙钟回退。长串聚合与 Unicode 留出的规则内对照仍高于改善阈值，分别从 32.216 降到 20.945 ms、从 129.602 降到 66.744 ms。启用 CSE 后仍有五组增加 0.529–0.712 ms 的规划时间，越过 0.5 ms 预警线。E3 继续核对标量分析、候选准备和物理搜索开销。

## 标量出现位置登记

表达式计数通过一次表操作定位类别。只读分析沿该类别记录首次位置，出现重复时才构建完整位置列表。输入列集合在有重复类别需要验证时建立。原生 RBO 替换也沿用首次查到的条目来读取共享槽。类型比较、短路、TRY 和可抛错检查沿用既有判定。

[标量探针](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/scalar_analysis_probe.cpp)使用真实绑定结果，记录了重复、嵌套、无重复、短路、易变和可抛错对照。嵌套表达式的预算检查次数由 172 降到 149，无重复对照由 57 降到 41，短路对照由 69 降到 67。简单重复和易变／可抛错对照分别保持 23 和 27 次。类别、位置序列和节点数均与基线一致。短路对照仍从首次无条件的 `lower(s)` 开始登记。[改造前](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/scalar_analysis_before.tsv) · [改造后](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/scalar_analysis_after.tsv)

[原生规划计数](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/scalar_analysis_native_work.tsv)与目标组直接登记基线比较。开启剪枝和 CSE 时，短串、单行长串过滤、嵌套聚合及无重复聚合分别少用 4、4、13、25 个可选工作单位。关闭及开启剪枝时，各个开关的候选数和选中成本都一致。单并发重建 6 个目标，148 项定向及相邻测试全部通过，零跳过，采样峰值 69°C。覆盖原生 CBO 规则、客户端以及 RBO 的短路、错误捕获和 volatile 聚合 FILTER。可用下方的编译命令将源码换为 `scalar_analysis_probe.cpp`，分别链接两版库重放标量计数。

[客户端 ABBA](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/scalar_analysis_client.json)的 276 次查询均通过值和列类型校验，扫描、峰值缓冲以及临时空间与索引改造后的对应侧一致。六组均无超门限墙钟回退，长串聚合和 Unicode 留出仍分别达到 45% 和 49% 的规则内墙钟收益。五组规划增量仍为 0.534–0.726 ms，超过 0.5 ms 门限。E3 继续定位候选准备和物理搜索开销。

## 复用父表达式的易变性结论

原生 `IsVolatile()` 返回 false 时已判定其枚举子表达式为非易变。CSE 计数阶段把这个结论传递给后代，否则逐个检查孩子。聚合 FILTER 仍依据自身的易变性决定是否按已登记的内联位置复用。RBO 替换阶段可能正在改写表达式，继续按当时的表达式检查。原有深度、不可见 lambda、短路和错误捕获保护保持有效。

[探针](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/volatile_walk_probe.cpp)增加易变父表达式下的可共享子树及重复聚合 FILTER。七组对照的类别、出现位置和节点数相同。嵌套、短路、混合易变及聚合 FILTER 的预算检查分别从 149、67、67、98 降为 137、65、63、86。简单重复、无重复和易变／可抛错三个对照的检查数一致。[改造前](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/volatile_walk_before.tsv) · [改造后](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/volatile_walk_after.tsv)

[原生规划计数](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/volatile_walk_native_work.tsv)显示两种剪枝模式的候选数及选中成本一致。开启剪枝时，嵌套聚合与无重复聚合的可选工作分别从 2,114 和 1,276 降为 2,101 和 1,266。单并发重建 6 个目标并通过 148 项定向及相邻测试，零跳过，采样峰值 68°C。探针可沿用下方的编译命令，源码换为 `volatile_walk_probe.cpp`。

[客户端 ABBA](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/volatile_walk_client.json)的 276 次采样全部通过结果和类型校验，扫描、缓冲峰值和临时空间与前一版本对应侧一致。六组没有超门限墙钟回退。嵌套聚合和 Unicode 留出的墙钟中位数分别为 31.627 → 24.149 ms 和 136.805 → 70.558 ms，超过各自改善门限。五组启用规则后的规划增量仍为 0.537–0.739 ms。剩余开销继续在 E3 验收。

## 复用投影候选的统计和表达式分类

投影初估读取一次子组统计，同时提供行宽、行数、字符串扫描工作和字符串结果内存的输入。初估保留子组原始坐标，最终定价仍读取选定子计划及其统计版本，并按选定坐标计算字符串工作和内存。准备候选时记录投影是否全为列引用，最终定价用这一结论决定是否检查投影省略。可省略的投影仍需匹配选定列的物理位置、类型和 collation。

[原生规划计数](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/projection_cost_input_work.tsv)显示四组查询在两种剪枝模式下候选数和选中成本一致。启用 CSE 与剪枝时，短串、单行长串过滤、嵌套聚合的必需工作分别减少 81、81、18 单位，可选工作分别减少 6、11、3 单位。无重复聚合的必需和可选工作各减少 2 单位。单并发重建 6 个目标，124 项定向及相邻测试和 1 项选中计划统计测试通过，零跳过。投影省略、列换序、collation、选中子计划的分数行数和紧内存选择均有对照。

[客户端 ABBA](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/projection_cost_input_client.json)的 276 次结果和类型校验全部通过。两侧扫描、缓冲峰值和临时空间与上一版对应侧一致，六组均无超门限墙钟回退。长串聚合与 Unicode 留出的墙钟中位数分别为 37.948 → 20.482 ms 和 133.795 → 69.089 ms，均超过改善门限。四组规划增量仍超过各自门限，E3 继续开放。

## 统计视图复用紧凑列映射

Memo 的组统计推导、选中计划快照、CTE 和表函数输入复用紧凑列映射。同序映射保留两份已有列数组，仅更新绑定。换序用同一映射移动列统计和关系元数据，再用逆映射更新唯一键。选中子计划仍按映射检查类型和 collation，快照的版本和依赖检查继续适用。SAMPLE 自行提供跨算子列位置，沿用显式映射入口。

回归测试先复现同序路径重建两份列数组，再分别覆盖显式映射和 Memo 别名的同序、换序、类型、collation 及唯一键。另有反例覆盖重复槽和越界唯一键，Memo 测试确认两次相反的换序合成为同序映射。公共头文件的依赖闭包单并发重建 27 个目标，145 项定向及相邻测试全部通过，零跳过，采样峰值 73°C。

[原生规划计数](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/statistics_remap_work.tsv)覆盖四组查询、CSE 开关、剪枝开关和两个规划入口。对照的逻辑候选数及选中成本一致。启用 CSE 和剪枝时，生产入口的短串、单行长串过滤、嵌套聚合和无重复聚合分别减少 92、142、108 和 66 个必需工作单位。四组的可选工作量一致。

[客户端 ABBA](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/statistics_remap_client.json)的 276 次查询全部通过结果和列类型校验，扫描量、缓冲峰值和临时空间与上一版的对应侧一致。六组均无超门限墙钟回退，长串聚合和 Unicode 留出的墙钟中位数分别为 33.376 → 21.663 ms 和 127.746 → 65.830 ms，达到各自改善门限。五组开启规则后的规划增量为 0.533–0.702 ms，仍超过各自门限。选中统计快照的导出复制及其开销留在 E3 继续验收。测量采样峰值 66°C。

## 统计快照共用列数组

`NativeStatisticsSnapshot` 只保存冻结视图中的列数组。定价、统计对的类型检查和选中子计划布局校验通过只读访问器读取这一数组。冻结和导出先复制视图，再在目标数组中逐列复制统计对象。关系列的 `base_stats`、`list_stats`、`value_bounds` 也独立复制，保留外部修改隔离。选中子计划先按冻结快照验证绑定、类型、collation 和行数，再为原生推导导出可改写的统计视图。

单并发重建受公共头文件布局变化影响的 24 个目标，148 项定向及相邻测试全部通过，零跳过，采样峰值 73°C。测试覆盖源元数据和导出副本的修改隔离、快照身份、CTE 和外部引用、选中计划的类型与列坐标、上下文定价和阶段实现。四组查询的 48 行原生诊断与[前版计数](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/statistics_remap_work.tsv)逐字节一致。

[分配探针](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/snapshot_columns_probe.cpp)分别测量 1、17、65 列快照的构造和导出，用有统计和无统计两种输入计数当前线程的 C++ `operator new` 调用与申请字节。65 列两种输入的构造均少 9 次分配及 12,800 字节，导出均少 8 次分配及 10,200 字节。探针沿用下方编译命令，源码换为 `snapshot_columns_probe.cpp`。[原始分配计数](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/snapshot_columns_allocations.tsv)

[客户端 ABBA](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/snapshot_columns_client.json)的 276 次查询全部通过结果和列类型校验。扫描、缓冲峰值和临时空间与前版对应侧一致，六组均无超门限墙钟回退。长串聚合和 Unicode 留出仍达到墙钟改善门限。五组开启规则后的规划增量为 0.513–0.716 ms，仍超过门限。测量采样峰值 67°C。E3 继续核对选中输入的导出和下游推导开销。

## 重放和原始记录

按本机温控要求用单个编译进程，编译与运行串行。以下在仓库根目录重放。输出列 `production` 后依次为可选工作、必需工作、逻辑候选、登记组、表达式、优化上下文、剪枝数及成本。行 `incumbent` 后是六类可选工作和必需工作。行 `isolated` 先记录规则候选、登记组、表达式、优化上下文、剪枝数和成本，再记录相同的预算列。诊断覆盖四个查询、CSE 开关及剪枝开关，两个规划入口各执行 16 次。

```bash
work=$(mktemp -d)
c++ -O1 -DNDEBUG -std=c++17 -Wl,-rpath,"$PWD/build/reldebug/src" -I src/include \
  dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/probe.cpp \
  -L build/reldebug/src -lduckdb -o "$work/probe"
taskset -c 0 "$work/probe"
```

[原始计数](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/work.tsv)

## 可见性检查排除无法成对的表达式

Memo 分析先验证整棵表达式树的深度、子查询和 Lambda 边界。这次遍历同时记录是否至少有
两个节点可能进入出现次数表。沿用 DuckDB 计数时排除列引用、常量、参数和 Lambda 的判定。
聚合节点自身不参与计数，其参数、过滤和排序表达式仍参与。可见性遍历继续检查所有后代，
即使计数会跳过某棵子树。这样只会多算潜在节点，不会把能成对的节点漏掉。

不足两个时返回成功的空分析，省去建立出现次数表、重复遍历和哈希。可见性失败或预算停止
仍返回未完成。两个及以上节点继续使用原顺序、类型、排序规则及求值安全检查。
原生 DuckDB 改写与 Memo 分析共用排除条件，提前结束只在 Memo 分析生效。

`[cbo_cse_single_pass]` 在两列投影和两个聚合中分别使用零个或一个 lower，
给出入口加每个可见节点一次检查的阶段预算。旧实现四种组合均在第二轮耗尽额度。
修复后四种组合返回空分析。38 项 CBO 用例及 3 项 SQL 对照通过，无跳过，
包含原 Q16 预算、重复候选执行、排序规则、异常捕获、易变聚合过滤及 TRY。

在 67631023afa 与本次改动之间，用上文同一探针和两版库比较 48 条记录。
启用剪枝和 CSE 时，完整入口可选工作按短串、长串过滤、重复聚合、无重复聚合依次由
883、1474、1930、1182 降至 873、1464、1909、1175。关闭剪枝的降幅相同。
隔离入口只有 GENERATE 减少相同数量。候选、组、表达式、上下文、剪枝数、最终成本及必需工作
均未变，禁用 CSE 及初始计划记录逐项一致。该对照没有测量客户端墙钟。

## 短串落选候选的分段耗时

[分项记录](acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/cse_phases.tsv)对应
`48d73c44eb7` 和[客户端复测](gporca_alignment_a5_6_cse_client_measurement.md#可见性检查优化后的两轮复测)
的同一库。诊断在临时目录将 search_engine、cost_based_optimizer、rule_registry、search_scheduler
四个实现与上文 probe.cpp 的完整入口编为单个 Linux C++17 可执行文件，使用 -O3、-DNDEBUG、
-rdynamic 和原动态库。未改生产构建。单线程单核，两个独立进程各静置 60 秒，
按原四个查询顺序交替 BAAB 和 ABBA，A 关闭 CSE，B 开启，均启用剪枝。
每个进程预热两轮，再测 12 轮。两个进程首个预热的短串 B 均比旧探针多一个可选及一个必需工作单位。
384 个正式样本与未插桩完整入口的可选、必需工作、候选数和选中成本逐条一致。

计时从 Optimize 入口到返回计划的释放。steady_clock 进入子区间即暂停父区间。
调度器按任务类型计 Execute，另分出规则 generate、逐个候选发布、Seed、PrepareCandidate、
CostContext::DeriveStatistics、候选 finalize 和 ExtractPhysicalTree。other 为剩余时间。
各侧取单次中位数，差值取每轮两次 B 均值减两次 A 均值的中位数，单位微秒，不能把各列中位数直接相加。
这是诊断构建的相对归因，包含计时开销，未独立测量纯 Memo 插入或物理执行。

短串查询总增量为 534 和 553 微秒，统计推导从 8 次增至 13 次，贡献 218 和 229 微秒。
种子处理扣除嵌套区间后增加 107 和 112 微秒，候选准备增加 54 和 55 微秒，
规则生成约 24 微秒，登记约 12 微秒。无重复聚合总增量仅 7 和 12 微秒。
优先核对代表叶子与规范组统计的重复推导，其次检查同阶段种子和正式定价对同一统计输入的读取。
保留非代表表达式、外层和 CTE 依赖、分区来源及物理修正后的独立统计。
