# A5.6 E3 共享候选的规划工作

2026-12-15。承接[原生客户端 ABBA](gporca_alignment_a5_6_cse_client_measurement.md)的规划预警，核对候选、Memo 工作量与 GPORCA 的登记路径。

## 短查询规划开销的一次性归因

2026-12-18 调整。已执行，见[本轮结论](#接口统一与短查询归因结论)。目标是解释短串共享候选落选、单行长串过滤共享候选胜出时的规划增量，并决定是否有足够证据另立热点任务。下文历史记录仅作为对照。

1. **冻结范围**　记录提交、二进制、配置、机器和输入指纹。沿用[客户端协议](gporca_alignment_a5_6_cse_client_measurement.md)的单线程六组语料。短串与单行过滤为目标，宽投影、长串聚合、无重复表达式和 Unicode 留出为对照。保持 CBO 开启，仅切换 CSE。开关差表示共享的净开销，不能据此归功于某次接口修改。
2. **限定轮次**　两个独立进程各按原协议预热、A/A 和 ABBA，墙钟与 profiler 分开。首次预警由第二进程复核。仅采样污染或两轮结论不一致时允许一次追加复测，保留无效原因。到限仍不确定则标记证据不足，停止追加样本，不扩语料、不调门限。
3. **逐例归因**　核对结果、列类型、扫描和执行图。报告 A/B 中位数、绝对差、相对差、噪声和峰值。规划取 planner.total_time 与 physical_planner.total_time 之和。沿用[现有比较门](baseline/protocol.md#比较门与噪声)，规划增量超过 `max(20% × A, 0.5 ms, 3 × 噪声)`、总查询增量超过 `max(10% × A, 2 ms, 3 × 噪声)` 分别调查。噪声取 MAD 和窗口中位数差的较大值。不得以整体均值覆盖单例。
4. **解释增量**　同版运行现有 72 条规划探针，按 CSE、剪枝开关和入口对照候选数、胜者成本、可选及必需工作。对目标查询做一次分段计时，区分候选准备、Memo 匹配与登记、统计推导、定价和抽取，列出未解释部分。计数用于定位，不能替代客户端耗时。对照剪枝开关下同一候选空间的胜者和成本，保留逐例记录及运行命令。

**关闭与转交**

- 结果、类型、候选覆盖、剪枝安全和资源门通过，且目标增量落在噪声内或未出现可重复且可归因的热点时，记录结论并停止复制优化。已解释的必要搜索成本须单列，保留仍触发的预警。
- 出现稳定超门回退、语义差异或证据不足，记录复现条件、受影响入口和未通过的门，转给第 3、8 或 9 项。达到轮次上限即结束本轮采样，未通过的验收项保持开放。不得将本轮结束等同于 A5.6 或 A6 通过。
- 仅在新剖析能重复定位到具体复制调用、量化其耗时或资源占比，并有同口径对照支持可消除成本时，另列有范围和验收条件的优化任务。单凭代码中仍有复制、工作计数下降或旧预警，均不追加切片。主线按[统一优先级](gporca_alignment.md#当前剩余事项的统一执行顺序)继续。


## 定向观察

[诊断程序](../../scripts/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/probe.cpp)使用同一原生优化器 API 做两种观察。完整入口调用 `CostBasedOptimizer::Optimize`，要求搜索完成、物理图生成成功，再读取 `GetInfo()`。隔离入口保留原生输入准备、Memo、统计、物理候选及分阶段搜索，仅将规则表限制为 Projection、Aggregate 的 CSE 规则，另外读取 `SearchBudget` 的分项计数。两种观察都切换 CSE 规则和剪枝。隔离入口未登记过滤规则，因此高选择性查询保留独立 Filter，完整入口可以把过滤推进扫描。两者各自比较开关，分别解释其搜索行为。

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

[登记后计数](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/direct_insertion_work.tsv)与登记前使用同一诊断程序。在剪枝开关两侧，四组查询各自的逻辑候选数和选中成本保留。开启剪枝与 CSE 时，短串、单行长串过滤、长串聚合的可选工作分别从 981、1,779、2,201 降到 956、1,680、2,127。登记组数分别下降 1、2、1，表达式数一致。长串过滤所省的两个根分别来自过滤等价候选和 CSE 候选。无重复聚合在各开关下的工作和组数均与改造前一致。原 Q16 在开启和关闭剪枝时仍各消耗 300,000 单位并返回 `BUDGET_WITH_PLAN`。固定根执行和结果相关断言通过，原始预算门继续开放。

[客户端复测](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/direct_insertion_abba.json)沿用原语料、设置、CPU 亲和性和 ABBA 顺序，276 次采样全部通过值和类型校验，最高观测温度 59°C。两侧扫描行数、扫描行组数和缓冲池峰值均与登记前对应侧一致，六组均无 spill。长串聚合和 Unicode 留出的墙钟中位数分别从 39.572 降到 20.684 ms、从 131.210 降到 67.434 ms，均超过各自的改善阈值。六组均无超门限墙钟回退。五组的规划增量为 0.525–0.747 ms，仍超过 0.5 ms 预警线。此次结果完成登记改造的局部验收。候选准备和物理搜索的剩余规划开销继续在 E3 跟踪。

## 插入索引的回滚边界

逻辑计划导入、等价表达式和等价树登记的索引变更都是追加。成功路径沿用现有索引；失败时按插入前的表达式和组 ID 边界移除新增条目，保留原桶内顺序。实际归并仍先在自己的边界内恢复索引和成员，再由外层撤销本次追加。两侧已属于同一规范组时只验证输出映射。逻辑 ID、成员、统计来源、反向依赖以及回滚后的版本处理沿用现有保护。

单并发重建 6 个受影响目标，213 项定向和相邻用例通过，零跳过，整批采样峰值 67°C。覆盖候选树中途停止、别名和表达式 ID 重用、导入失败、同组非法输出映射、真实归并拒绝及 CSE 客户端选择。

[重复登记探针](../../scripts/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/append_index_probe.cpp)在预先填入的 Memo 中反复登记已有的同一逻辑表达式。每个窗口登记 256 次，快照准备、无关组构建和窗末 Memo 状态校验在计时窗外。每次运行取 9 个窗口的中位数，先预热两版库，再做两轮 ABBA。两版使用同一个探针及单个逻辑 CPU，逐次核对表达式与所属组，逐窗核对表达式数和 Memo 版本。

| 预置无关组数 | 修改前（µs/次） | 修改后（µs/次） |
| ---: | ---: | ---: |
| 0 | 2.043 | 1.918 |
| 1,000 | 57.729 | 1.896 |
| 4,000 | 231.070 | 1.895 |

在 1,000 和 4,000 组时，新版本的每次运行中位数都低于旧版本任何一次运行中位数。此计时覆盖重复候选登记，完整查询由客户端复测独立验收。[双库 ABBA 样本与哈希](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/append_index_abba.json)

重放时可沿用下方探针的编译命令，将源码换成 `append_index_probe.cpp`。用 `LD_LIBRARY_PATH` 分别指定两版 `libduckdb.so` 的目录，固定相同单 CPU，按 A、B 各预热一次后依次运行 ABBAABBA。A 为直接登记后的版本，B 为撤掉成功路径索引复制后的版本。

[客户端复测](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/append_index_client.json)的 276 次查询均通过值和列类型校验。扫描和缓冲池峰值均与上次对应侧一致，六组均无 spill，也无越过协议阈值的墙钟回退。长串聚合与 Unicode 留出的规则内对照仍高于改善阈值，分别从 32.216 降到 20.945 ms、从 129.602 降到 66.744 ms。启用 CSE 后仍有五组增加 0.529–0.712 ms 的规划时间，越过 0.5 ms 预警线。E3 继续核对标量分析、候选准备和物理搜索开销。

## 标量出现位置登记

表达式计数通过一次表操作定位类别。只读分析沿该类别记录首次位置，出现重复时才构建完整位置列表。输入列集合在有重复类别需要验证时建立。原生 RBO 替换也沿用首次查到的条目来读取共享槽。类型比较、短路、TRY 和可抛错检查沿用既有判定。

[标量探针](../../scripts/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/scalar_analysis_probe.cpp)使用真实绑定结果，记录了重复、嵌套、无重复、短路、易变和可抛错对照。嵌套表达式的预算检查次数由 172 降到 149，无重复对照由 57 降到 41，短路对照由 69 降到 67。简单重复和易变／可抛错对照分别保持 23 和 27 次。类别、位置序列和节点数均与基线一致。短路对照仍从首次无条件的 `lower(s)` 开始登记。[改造前](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/scalar_analysis_before.tsv) · [改造后](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/scalar_analysis_after.tsv)

[原生规划计数](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/scalar_analysis_native_work.tsv)与目标组直接登记基线比较。开启剪枝和 CSE 时，短串、单行长串过滤、嵌套聚合及无重复聚合分别少用 4、4、13、25 个可选工作单位。关闭及开启剪枝时，各个开关的候选数和选中成本都一致。单并发重建 6 个目标，148 项定向及相邻测试全部通过，零跳过，采样峰值 69°C。覆盖原生 CBO 规则、客户端以及 RBO 的短路、错误捕获和 volatile 聚合 FILTER。可用下方的编译命令将源码换为 `scalar_analysis_probe.cpp`，分别链接两版库重放标量计数。

[客户端 ABBA](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/scalar_analysis_client.json)的 276 次查询均通过值和列类型校验，扫描、峰值缓冲以及临时空间与索引改造后的对应侧一致。六组均无超门限墙钟回退，长串聚合和 Unicode 留出仍分别达到 45% 和 49% 的规则内墙钟收益。五组规划增量仍为 0.534–0.726 ms，超过 0.5 ms 门限。E3 继续定位候选准备和物理搜索开销。

## 复用父表达式的易变性结论

原生 `IsVolatile()` 返回 false 时已判定其枚举子表达式为非易变。CSE 计数阶段把这个结论传递给后代，否则逐个检查孩子。聚合 FILTER 仍依据自身的易变性决定是否按已登记的内联位置复用。RBO 替换阶段可能正在改写表达式，继续按当时的表达式检查。原有深度、不可见 lambda、短路和错误捕获保护保持有效。

[探针](../../scripts/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/volatile_walk_probe.cpp)增加易变父表达式下的可共享子树及重复聚合 FILTER。七组对照的类别、出现位置和节点数相同。嵌套、短路、混合易变及聚合 FILTER 的预算检查分别从 149、67、67、98 降为 137、65、63、86。简单重复、无重复和易变／可抛错三个对照的检查数一致。[改造前](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/volatile_walk_before.tsv) · [改造后](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/volatile_walk_after.tsv)

[原生规划计数](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/volatile_walk_native_work.tsv)显示两种剪枝模式的候选数及选中成本一致。开启剪枝时，嵌套聚合与无重复聚合的可选工作分别从 2,114 和 1,276 降为 2,101 和 1,266。单并发重建 6 个目标并通过 148 项定向及相邻测试，零跳过，采样峰值 68°C。探针可沿用下方的编译命令，源码换为 `volatile_walk_probe.cpp`。

[客户端 ABBA](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/volatile_walk_client.json)的 276 次采样全部通过结果和类型校验，扫描、缓冲峰值和临时空间与前一版本对应侧一致。六组没有超门限墙钟回退。嵌套聚合和 Unicode 留出的墙钟中位数分别为 31.627 → 24.149 ms 和 136.805 → 70.558 ms，超过各自改善门限。五组启用规则后的规划增量仍为 0.537–0.739 ms。剩余开销继续在 E3 验收。

## 复用投影候选的统计和表达式分类

投影初估读取一次子组统计，同时提供行宽、行数、字符串扫描工作和字符串结果内存的输入。初估保留子组原始坐标，最终定价仍读取选定子计划及其统计版本，并按选定坐标计算字符串工作和内存。准备候选时记录投影是否全为列引用，最终定价用这一结论决定是否检查投影省略。可省略的投影仍需匹配选定列的物理位置、类型和 collation。

[原生规划计数](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/projection_cost_input_work.tsv)显示四组查询在两种剪枝模式下候选数和选中成本一致。启用 CSE 与剪枝时，短串、单行长串过滤、嵌套聚合的必需工作分别减少 81、81、18 单位，可选工作分别减少 6、11、3 单位。无重复聚合的必需和可选工作各减少 2 单位。单并发重建 6 个目标，124 项定向及相邻测试和 1 项选中计划统计测试通过，零跳过。投影省略、列换序、collation、选中子计划的分数行数和紧内存选择均有对照。

[客户端 ABBA](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/projection_cost_input_client.json)的 276 次结果和类型校验全部通过。两侧扫描、缓冲峰值和临时空间与上一版对应侧一致，六组均无超门限墙钟回退。长串聚合与 Unicode 留出的墙钟中位数分别为 37.948 → 20.482 ms 和 133.795 → 69.089 ms，均超过改善门限。四组规划增量仍超过各自门限，E3 继续开放。

## 统计视图复用紧凑列映射

Memo 的组统计推导、选中计划快照、CTE 和表函数输入复用紧凑列映射。同序映射保留两份已有列数组，仅更新绑定。换序用同一映射移动列统计和关系元数据，再用逆映射更新唯一键。选中子计划仍按映射检查类型和 collation，快照的版本和依赖检查继续适用。SAMPLE 自行提供跨算子列位置，沿用显式映射入口。

回归测试先复现同序路径重建两份列数组，再分别覆盖显式映射和 Memo 别名的同序、换序、类型、collation 及唯一键。另有反例覆盖重复槽和越界唯一键，Memo 测试确认两次相反的换序合成为同序映射。公共头文件的依赖闭包单并发重建 27 个目标，145 项定向及相邻测试全部通过，零跳过，采样峰值 73°C。

[原生规划计数](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/statistics_remap_work.tsv)覆盖四组查询、CSE 开关、剪枝开关和两个规划入口。对照的逻辑候选数及选中成本一致。启用 CSE 和剪枝时，生产入口的短串、单行长串过滤、嵌套聚合和无重复聚合分别减少 92、142、108 和 66 个必需工作单位。四组的可选工作量一致。

[客户端 ABBA](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/statistics_remap_client.json)的 276 次查询全部通过结果和列类型校验，扫描量、缓冲峰值和临时空间与上一版的对应侧一致。六组均无超门限墙钟回退，长串聚合和 Unicode 留出的墙钟中位数分别为 33.376 → 21.663 ms 和 127.746 → 65.830 ms，达到各自改善门限。五组开启规则后的规划增量为 0.533–0.702 ms，仍超过各自门限。选中统计快照的导出复制及其开销留在 E3 继续验收。测量采样峰值 66°C。

## 统计快照共用列数组

`NativeStatisticsSnapshot` 只保存冻结视图中的列数组。定价、统计对的类型检查和选中子计划布局校验通过只读访问器读取这一数组。冻结和导出先复制视图，再在目标数组中逐列复制统计对象。关系列的 `base_stats`、`list_stats`、`value_bounds` 也独立复制，保留外部修改隔离。选中子计划先按冻结快照验证绑定、类型、collation 和行数，再为原生推导导出可改写的统计视图。

单并发重建受公共头文件布局变化影响的 24 个目标，148 项定向及相邻测试全部通过，零跳过，采样峰值 73°C。测试覆盖源元数据和导出副本的修改隔离、快照身份、CTE 和外部引用、选中计划的类型与列坐标、上下文定价和阶段实现。四组查询的 48 行原生诊断与[前版计数](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/statistics_remap_work.tsv)逐字节一致。

[分配探针](../../scripts/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/snapshot_columns_probe.cpp)分别测量 1、17、65 列快照的构造和导出，用有统计和无统计两种输入计数当前线程的 C++ `operator new` 调用与申请字节。65 列两种输入的构造均少 9 次分配及 12,800 字节，导出均少 8 次分配及 10,200 字节。探针沿用下方编译命令，源码换为 `snapshot_columns_probe.cpp`。[原始分配计数](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/snapshot_columns_allocations.tsv)

[客户端 ABBA](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/snapshot_columns_client.json)的 276 次查询全部通过结果和列类型校验。扫描、缓冲峰值和临时空间与前版对应侧一致，六组均无超门限墙钟回退。长串聚合和 Unicode 留出仍达到墙钟改善门限。五组开启规则后的规划增量为 0.513–0.716 ms，仍超过门限。测量采样峰值 67°C。E3 继续核对选中输入的导出和下游推导开销。

## 重放和原始记录

按本机温控要求用单个编译进程，编译与运行串行。以下在仓库根目录重放。输出列 `production` 后依次为可选工作、必需工作、逻辑候选、登记组、表达式、优化上下文、剪枝数及成本。行 `incumbent` 后是六类可选工作和必需工作。行 `isolated` 先记录规则候选、登记组、表达式、优化上下文、剪枝数和成本，再记录相同的预算列。诊断覆盖四个查询、CSE 开关及剪枝开关，两个规划入口各执行 16 次。

```bash
work=$(mktemp -d)
c++ -O1 -DNDEBUG -std=c++17 -Wl,-rpath,"$PWD/build/reldebug/src" -I src/include \
  scripts/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/probe.cpp \
  -L build/reldebug/src -lduckdb -o "$work/probe"
taskset -c 0 "$work/probe"
```

[原始计数](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/work.tsv)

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

[分项记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/cse_phases.tsv)对应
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

## 代表扫描的统计快照复用

CostContext 先取组快照，再请求选中表达式的统计。没有输入的代表 GET 也会从表达式缓存复制
统计，按相同组坐标重映射、冻结和序列化，最终比较相等再回到组快照。现在无外层或 CTE 输入、
无分区来源和估计、无实际或传入孩子的代表扫描直接走 GetGroupStatisticsSnapshot。
该入口验证查询、事务、目录和 Memo 版本，按请求组身份保留别名坐标。物理修正仍在推导之后独立应用。

64 列扫描在已知和未知行数下均先复现额外 515 个必需工作单位。改后返回同一快照，
增量低于一次逐列遍历。外层输入仍登记依赖，错误孩子和已结束事务仍拒绝。85 项定向与相邻
检查通过，无跳过，含统计、上下文、分区、CSE、SAMPLE、阶段切换与原 Q16 预算门。
[改后规划记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/representative_scan.tsv)
与改前 48 条逐列比较，仅必需工作改变。开启 CSE 和剪枝后，短串 1558 → 1453，
单行长串过滤 2373 → 2268，重复聚合 2207 → 2142，无重复聚合 1432 → 1380。

## 同一优化上下文复用种子的逻辑统计

正式定价复用当前 OptimizationContext 已有的 seed_plan。要求两侧均推导计划统计、逻辑表达式一致、
不属于属性强制算子、孩子数量相同，逐位置核对组、当前和基线快照对象以及统计归属。
种子的组快照还须与当前统计服务返回的规范快照为同一对象。阶段、外层及 CTE 输入由同一上下文限定。
命中后仍走 DeriveStatistics 的已持有快照检查，复核查询版本、组及传递依赖，重新执行候选终结与定价。
不增加跨上下文索引。RefineStatistics 接受物理统计对后标记该成本上下文，禁止从它复用逻辑统计。

`[cbo_seed_pair]` 将子计划的当前与基线行数设为 10、100。剪枝开关下旧实现均重复建立两份快照。
修复后相同输入的正式终结看到原对象。若种子物理终结将两侧都修正为 3，正式终结仍看到 10、100。
公共头依赖清单与实际重建的 17 个对象一致，逐个核对时间戳和 C++17 优化编译命令。117 项定向及
相邻检查通过，无跳过，含阶段、统计身份、不同子计划前沿、CSE、SAMPLE、LIMITED DISTINCT 和 Q16 原预算。
[48 条探针记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/seed_pair.tsv)
相对代表扫描复用版仅必需工作量变化。开启剪枝和 CSE 后，短串、单行过滤、重复聚合与无重复聚合
分别为 1453 → 1310、2268 → 2053、2142 → 1957 和 1380 → 1220。

## 聚合候选复用输入列统计

初次定价把计算输入成本时已读取的子组列统计移交给聚合候选。函数元数据、字符串扫描和完美哈希
按需共用同一份列视图。选中子计划后重新建立局部视图，从当前统计快照和槽映射读取，保留版本、
组归属及布局校验。LIMITED DISTINCT 的完美哈希资格检查也复用本次元数据准备的输入。
不跨候选、阶段或统计对保存视图，FILTER 和 DISTINCT 的关系统计仍按原路径读取。

131 项定向检查通过，无跳过，含宽表分组键、关闭统计传播、分区及排序聚合、Q16 和 CSE。
[48 条记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/aggregate_inputs.tsv)
对照 seed_pair.tsv 仅聚合必需工作量下降，剪枝开关一致。完整入口重复聚合启用 CSE 时
1957 → 1886，禁用时 1220 → 1168，无重复对照两侧均为 1220 → 1168。
共享候选的增量从 737 降到 718。预算计数不能证明客户端规划预警解除。

## 子请求坐标与投影定价

复查 `NativePhysicalCandidateProvider::State::Build`、`PrepareStatisticsRequests` 和
`SearchEngine::State::MakeKey`。物理表达式登记保留原始子组 ID，统计列按原始坐标请求。
原生物理属性曾先转到规范组，再由 MakeKey 按原始子组重映射，混合类型列交换后会丢失种子计划。

- 一般候选、LIMITED DISTINCT、Window、Sample 均通过现有 `Columns(child, work)` 读取原布局。
  下发的顺序、单值分区、排序绑定与成本输入也用原坐标，由 MakeKey 统一映射子请求。
  选中计划返回规范组属性，父算子通过 Memo 的槽映射推导输出，保留重复列的首个可见位置。
- 投影复用绑定表和输出遍历，直接记录字符串扫描槽、大小写转换输出和定长向量成本，
  移除两次单独的输出扫描以及字符串定价的反向槽映射。选中统计仍由 FunctionInputColumns 校验。
- `[cbo_projection_omission]` 增加 INTEGER 和 VARCHAR 混排的 `a, lower(b)`。
  修复前交换两列后有无 LIMIT、预算 0 和 100000 四种组合均无种子。修复后检查内联字符串
  输出向量内存、计划省略条件、下界及两次固定计划执行。顺序用例另行检查原始请求和规范交付。

[48 条记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/projection_inputs.tsv)
对照 aggregate_inputs.tsv，候选、组、表达式、上下文、剪枝数和选中成本一致。隔离入口的
可选工作变化仅在 GENERATE。开启剪枝与 CSE 的完整入口如下。

| 查询 | 可选工作 | 必需工作 |
| --- | ---: | ---: |
| 单行短串 | 873 → 854 | 1310 → 1288 |
| 单行长串过滤 | 1464 → 1445 | 2053 → 2031 |
| 重复聚合 | 1909 → 1903 | 1886 → 1878 |
| 无重复聚合 | 1175 → 1171 | 1168 → 1164 |

181 项定向测试通过，无跳过。工作量下降幅度有限，保留客户端规划预警和原预算门。

## 外层共享后的内层求值域

复查 `CountExpressions`、`SelectSharedOccurrences` 和 `CommonExpressionProjection`。
对于两处 `f(f(v))` 和另外两处 `f(v)`，旧规则选中外层后跳过整个内层类别。
再次对改写后的父投影应用规则，才产生第二个候选，叠加一层计算投影。
在另两处内层引用之前插入一处 CASE 条件引用，也能复现两次登记。

- 复用原生计数时已有的短路状态。只读分析为各类记录条件位置的升序下标，
  不改变原始访问顺序、标量身份、错误捕获和 FILTER 代表的选择。
- 按外层优先检查路径覆盖。遇到未覆盖的必求值位置后，等待另一处未覆盖的位置，
  才把两条路径移入原有映射。去掉临时下标数组和路径深拷贝，每次访问和插入仍检查预算。
  同层计算全部使用原输入，保留独立计划。新建子投影仍可参加后续探索。
- `[cbo_cse_candidate]` 用 4,097 行的原生函数计数。原式与候选分别提取执行，
  核对每行、列名、类型、计算槽及再次应用父规则后的登记数。只在两个不同 CASE 分支
  出现的内层引用各处理 100 行。先出现的条件引用不能充当后面独立引用的必求值证明。

| 两处外层以外的内层引用 | 原计划处理值数 | 单层候选处理值数 |
| --- | ---: | ---: |
| 两处必求值 | 24,582 | 12,291 |
| 两处条件各命中 100 行 | 16,588 | 8,394 |
| 先命中 100 行，再两处必求值 | 24,682 | 12,391 |

首版在第一处被覆盖后仍检查唯一剩余位置，重复聚合多消耗两次 GENERATE。
最终版复用第一处覆盖检查，剩余不足两处时直接结束。
[48 条规划记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/nested_occurrences.tsv)
对照 projection_inputs.tsv，开启共享的短串、单行过滤和重复聚合在剪枝开关两侧均少一次
GENERATE，其他计数与选中成本一致。该探针只核对原有负载，不据此关闭客户端规划预警。

基于 60a53891dce 的定向验证通过 12 项 CSE、153 项规则及相邻回归和 4 个原生 SQL 文件，
各批有重叠，无跳过。公共头 cse_optimizer.hpp 的 5 个依赖对象均核对编译参数和时间戳。
历史 volatile_walk_after.tsv 的聚合分析为 86 次检查，当前为 74 次。将 60a53891dce
的分析源码及头文件单独编入 volatile_walk_probe.cpp 对照程序，核实使用本地 Analyze 符号。
新旧七组输出逐字节一致，含聚合的 74 次检查，历史差异不计作本轮收益。

## 代表投影复用组统计

在 ab1a41ab991 上拆分统计耗时，区分组快照与选中计划的基线统计。
短串开启 CSE 后，后者的配对增量为 122、119 微秒，单行过滤为 108、102 微秒。
同一代表投影已经按代表子组推导过一次，选中相同子组输入后又复制、重映射、
重新推导和冻结，再与组快照比较。

- 只在无外层和 CTE 输入、无分区来源或估计、无相关引用的代表投影上复用。
  检查当前会话和 Memo 版本后，父组及唯一子组均须已在本提供者的组快照缓存中，
  所选子快照须与原输入组缓存为同一对象。独立构造的相等快照仍完整推导。
- 两条路径共用 ValidatePlanStatisticsChild，保留依赖、槽映射、列类型、排序规则、
  宽度和行数检查。物理修正仍由后续步骤负责。测试另给相同数值的孩子附加外部依赖，
  确认父组已缓存时仍传播该依赖，外部组变化后原结果失效。
- `[cbo_representative_projection]` 的 64 列已知及未知行数对照，改前各需 964 个必需工作单位。
  改后均低于独立推导的一半。检查独立结果等值、复用对象身份、外层依赖、错误子组及事务失效。
  统计、搜索、阶段、CSE、SAMPLE、过滤进度等定向回归共 121 项通过，无跳过。

[48 条工作量记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/representative_projection.tsv)
与 nested_occurrences.tsv 逐列核对，全部只降低必需工作量。启用剪枝的完整入口如下。

| 查询 | CSE 关闭，改前 → 改后 | CSE 开启，改前 → 改后 |
| --- | ---: | ---: |
| 短串 | 708 → 614 | 1288 → 1112 |
| 单行过滤 | 1562 → 1422 | 2031 → 1857 |
| 重复聚合 | 1164 → 1094 | 1878 → 1751 |
| 无重复聚合 | 1164 → 1094 | 1164 → 1094 |

[分段记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/representative_projection_phases.tsv)
沿用短串落选候选的单核交替协议。first、second 为改前，third、fourth 为改后。
沿用同一个插桩程序，切换动态库。另分出 canonical、baseline、seed_candidates、
estimate 和 begin_costing，分别计组统计、选中计划基线统计、种子候选生成、
成本估算及开始定价。分段为独占时间，不能与原先未拆分的同名父区间直接比较。

四轮各去掉两次预热，共 768 个正式样本，均与对应未插桩入口的可选及必需工作、
候选数和选中成本一致。改后两轮短串 baseline 增量为 34、33 微秒，单行过滤为
79、76 微秒，重复聚合为 35、34 微秒。重复聚合总增量仍为 634、614 微秒，
其中规则生成贡献 165、163 微秒。下一步按规则拆分生成开销。各轮均为同版开关对照，
未交替运行不同版本，未重测客户端，不据此关闭规划预警。

## 聚合压缩和分区的根条件

重复聚合引入共享投影后，原聚合与新聚合都没有分组键。DuckDB 的
`CompressedMaterialization::CompressAggregate` 对空分组键直接返回，
`PartitionedExecutionGetColumns` 也不支持全局聚合。在 CBO 中，原先到这一步前已进行
绑定、片段复制或元数据推导。这些限制只依赖当前逻辑算子，移到各自的
`root_predicate`，在按算子类型和孩子数量查找规则后逐表达式检查。

- 压缩只排除没有分组键的聚合。分区还排除要求保持输入顺序、有多个分组集或
  分组函数的聚合。删除生成阶段重复的顺序检查。保留小输入、候选键、列映射和
  数据范围等依赖输入的后续判定。
- `[cbo_compression_root]` 以同一个带基数回调的扫描和 count(*) 对照有无分组键。
  改前无键压缩仍触发一次并读取一次元数据。改后无键时两条规则都不触发且不读统计。
  有键时各触发并读取一次，整数键产生压缩候选，小表不产生分区候选。
  真实大表分区、压缩、原生规则、统计、搜索、CSE 和过滤进度等 196 项通过，无跳过。
- [48 条规划记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/aggregate_root.tsv)
  对照 representative_projection.tsv，仅完整入口的聚合查询工作量变化。
  剪枝开关两侧，重复聚合开启 CSE 后可选工作量 1902 → 1750，必需工作量 1751 → 1676。
  关闭 CSE 后分别为 1065 → 998、1094 → 1057。候选、上下文、剪枝数和成本一致。
  只登记 CSE 规则的隔离入口不包含这两条规则。

[按规则分段](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/aggregate_root_phases.tsv)
沿用上一节四轮协议，改前为 28307b42db9。把 generate 计时区间按注册名拆分，
两侧均未调用的规则不列行。768 个正式样本与对应未插桩完整入口的工作量、候选数、
选中成本逐项一致。重复聚合的压缩和范围分区在改前两轮均从关闭 CSE 的各一次升至
开启时的各两次，增量分别约 39 和 4 微秒，改后两侧均为零。
改后重复聚合总增量仍有 602、584 微秒。单行过滤的 native_relation_filter_pushdown
增量为 110、107 微秒，后续需区分可从孩子取得的谓词与无谓词路径。
未交替运行不同版本，保留客户端预警。

## 无过滤来源的聚合绑定

依据[聚合自身与输入的过滤来源](gporca_alignment_a6_filter_region_promise.md#聚合自身与输入的过滤来源)
在局部匹配后排除无谓词可改写的绑定。
[48 条规划记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/aggregate_filter.tsv)
相对 aggregate_root.tsv 仅 8 条完整入口记录的可选工作量变化。
两种剪枝模式下，重复聚合开启 CSE 后由 1750 降至 1721，关闭时由 998 降至 979。
无重复聚合两侧均减少 19。必需工作量、候选、上下文、剪枝数和选中成本一致。

[改后分段](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/aggregate_filter_phases.tsv)
使用上一节同一插桩程序，third、fourth 分别与 aggregate_root_phases.tsv 的同名轮次对照。
384 个正式样本与改后未插桩入口的工作量、候选数和选中成本一致。重复聚合的
native_relation_filter_pushdown 在 CSE 关闭时从 2 次降至 0 次，开启时从 4 次降至 1 次。
两轮配对增量分别为 17、18 微秒。单行过滤仍从关闭时 4 次升到开启时 8 次，
增量为 106、107 微秒，需继续定位有实际谓词时的重复工作。保留客户端预警。

217 项定向回归通过，含 Q16 两种剪枝模式和原预算。另跑 filter_region、
native_aggregate_rewrites、native_grouped_distinct、native_ungrouped_distinct 和
aggregate_alternatives 五个 SQL 文件，全部通过，两批均无跳过。

## 单行过滤绑定对照

在 a42968ea6e7 的完整入口按绑定记录 native_relation_filter_pushdown 的算子链、
已有扫描条件、复杂回调、生成消耗和暂存候选数。沿用同一诊断程序，记录启用剪枝的
单行过滤查询。改后仅跳过[无新谓词的普通叶子扫描](gporca_alignment_a6_filter_region_promise.md#叶子扫描已附带过滤条件)
及其上方没有其他过滤来源的投影链。

| CSE | 进入生成次数 | 跳过的绑定在生成内部消耗的工作量 | 仍生成候选的绑定在生成内部消耗的工作量 |
| --- | ---: | --- | --- |
| 关闭 | 4 → 2 | 3、8 | 18、21 |
| 开启 | 8 → 4 | 3、8、8、13 | 18、21、21、29 |

跳过的每个绑定原先均未暂存候选，另节省一次进入 generate 的扣费。
保留的绑定顺序和工作量一致，每个暂存一个候选，最终登记数量仍以 Memo 去重为准。
[48 条规划记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/scan_filter.tsv)
对照 aggregate_filter.tsv，只有单行过滤的四条完整入口记录变化，剪枝开关两侧的
可选工作量在 CSE 关闭时减少 13，开启时减少 36。其他字段均一致。

[两轮分段](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/scan_filter_phases.tsv)
沿用上一节程序和协议，384 个正式样本与未插桩完整入口一致。
单行过滤的关系过滤生成配对增量分别为 84、85 微秒，完整规划增量为 475、486 微秒。
这些是插桩测量，未交替比较不同版本，仍需按客户端协议复测。
217 项定向回归、上一节五个 SQL 文件和 scan_pushdown.test 全部通过，无跳过。

## 物理候选只读表达式估计

候选登记、Window 和 Sample 读取行数时，命中有效表达式统计后无需冻结两套列数组。
GetExpressionEstimate 沿用查询、组版本与依赖检查，按值返回整数行数、行宽、未知行数标志、
变长标志和独立的分组集行数。未命中仍走完整推导。需要列统计或选中子计划的路径继续使用完整视图。
定向测试覆盖 64 列、已知和未知基数、冷暖读取、失效以及分组集顺序与副本隔离。
243 项 C++ 和 6 个 SQL 文件通过，无跳过。

同一版 probe.cpp 分别链接 ad25237dd57 工作区保留库与本次修改后的库，使用各自版本的头文件。
默认 48 条记录逐字节复核，传入 `--extended` 增加宽投影和 Unicode 留出。
[修改前](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/expression_estimate_before.tsv)
与[修改后](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/expression_estimate_after.tsv)
各 72 条，覆盖三种入口、剪枝和共享开关。全部记录仅必需工作量下降，其他记录字段一致。
下表取开启剪枝的完整入口。

| 查询 | 关闭共享，前 → 后 | 开启共享，前 → 后 |
| --- | ---: | ---: |
| 短串 | 614 → 580 | 1112 → 1067 |
| 单行过滤 | 1422 → 1365 | 1857 → 1792 |
| 重复聚合 | 1057 → 1021 | 1676 → 1631 |
| 无重复聚合 | 1057 → 1021 | 1057 → 1021 |
| 宽投影 | 1422 → 1365 | 1857 → 1792 |
| Unicode 留出 | 1081 → 1045 | 1714 → 1669 |

两项聚合预警样本中，开启共享相对关闭共享的额外必需工作量均只减少 9。
仍需核对输入统计读取与聚合定价，并按客户端 ABBA 协议复测规划耗时。

## 代表输入与选中输入的聚合准备耗时

使用[只读估计客户端复测](gporca_alignment_a5_6_cse_client_measurement.md#只读表达式估计后的客户端复测)
同一动态库和上文短串分段协议。临时插桩另编入 physical_candidate.cpp，probe.cpp 传入
`--extended`。两进程各六组查询，交替 BAAB、ABBA，每组预热两轮再测十二轮。
576 条正式样本逐条匹配 expression_estimate_after.tsv 开启剪枝的完整入口工作量、
逻辑候选数和选中成本。未改生产代码。

[分段记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/aggregate_preparation_phases.tsv)
用 representative 和 selected 区分 PrepareAggregateCost 两种输入。metadata 为 PrepareFunctionMetadata，
scalar 为标量性质推导，reuse 为重复工作量识别，pricing 从计算状态表达式数开始直到返回，
aggregate 为其余互斥时间。下表单位为微秒，先在每次调用内合计所需分段，再按每轮两次 B
均值减两次 A 均值取十二轮中位数。各列中位数不能直接相加。

| 查询和进程 | 代表输入增量 | 选中输入增量 | 两路径合计增量 | CBO 总增量 |
| --- | ---: | ---: | ---: | ---: |
| 长串聚合 1 | 36.540 | 36.345 | 72.523 | 569.419 |
| 长串聚合 2 | 38.111 | 36.008 | 74.534 | 564.514 |
| Unicode 留出 1 | 40.245 | 38.633 | 79.287 | 581.957 |
| Unicode 留出 2 | 40.463 | 39.773 | 80.863 | 589.940 |
| 无重复 1 | −0.011 | 0.260 | −0.697 | 10.320 |
| 无重复 2 | 0.223 | 0.039 | −0.415 | 11.422 |

两组重复聚合的两条路径分别从 4 次增至 6 次。单路径最大增量均为 metadata（22.6–26.6 微秒）。
整个聚合准备只占总增量约 13%–14%。扣除嵌套计时后，seed_candidates 仍从 6 次增至 10 次，
增加约 65 微秒，prepare 从 14 次增至 20 次，增加 43–49 微秒。
下一步按表达式、上下文和输入统计来源核对种子与正式准备的重合，拆分算子复制与统计传播。
次数相同不能证明统计相同，禁止据此跨选中子计划复用绑定或跳过传播。插桩耗时只用于定位，
仍以未插桩客户端判定规划预警。

## 阶段切换时的聚合种子

同一动态库，分开执行身份追踪与计时。[身份记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/aggregate_seed_identity.tsv)
取首轮 BAAB，每种查询每侧两次调用序列一致，只列出现聚合的查询，每侧保留一份。
每次查询独立按出现顺序编号实现版本和统计快照地址，地址只作观察。seed 表示种子路径，
selected 区分选中输入和代表输入，identity:revision 为子组身份和性质修订号。
首个短串预热多一个可选和一个必需工作单位，其余 23 条与完整入口一致。

长串和 Unicode 两侧第 0 阶段均在上下文 1 先做种子再做正式准备。第 1 阶段先在上下文 4
为原输入生成种子。关闭共享时直接在该上下文正式准备。开启共享时实现版本变化，
上下文 1 重新分配，原表达式 1 重新生成种子并正式准备，另有表达式 11 引用投影 10。
子组 0 的性质版本仍为 1:1，但原输入的选中统计已换快照。无重复聚合两侧均无此切换。
不能用上下文编号或局部组版本单独判定可复用。

[分段记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/aggregate_metadata_phases.tsv)
沿用上一节协议，576 条正式样本均匹配未插桩入口。copy 和 propagate 从 metadata 中单独扣出。
两轮两条路径各自的配对增量，长串聚合复制为 5.2–5.7 微秒，统计传播为 11.5–12.8 微秒，
Unicode 复制为 5.6–6.7 微秒，传播为 13.2–14.6 微秒。优先验证后续阶段能否在根组刷新时
再生成种子，覆盖探索前后停止、版本变化、剪枝开关和无变化对照。

## 后续阶段在刷新根组时生成种子

前一阶段已有方案、当前阶段启用探索规则、根组尚未实现且未设置阶段时间限制时，
OptimizeStage 先建立根上下文。GroupOptimizationJob 在实现完成后通过 RefreshRoot
对当前版本生成必需种子。若在此之前耗尽预算，同样先刷新再返回。
保留原有上下文同步、失效、选中子计划传播及胜者版本检查。首阶段、无前序方案、
无探索、已实现或显式计时仍在 Begin 中生成，保证计时前已有必需方案。
没有跨版本传递候选，未提高可选额度。

根组版本测试覆盖剪枝开关、正常完成和实现阶段耗尽预算。单阶段和默认两阶段仅在初始版本
与发布后的新版本各取一次根种子；显式计时第二阶段仍在发布前多取一次。
另外验证完成后相同末阶段再次请求不增加可选工作量。
246 项定向回归通过，另跑 32 项阶段和调度器检查（标签有交集），7 个 SQL 文件通过，均无跳过。

[修改后记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/deferred_seed.tsv)
与 expression_estimate_after.tsv 的 72 条逐项比较，24 条完整入口、12 条隔离入口的必需工作量下降，
其他字段完全一致，初始方案入口不变。剪枝开关两侧的完整入口结果相同如下。

| 查询 | 关闭共享，前 → 后 | 开启共享，前 → 后 |
| --- | ---: | ---: |
| 短串 | 580 → 579 | 1067 → 964 |
| 单行过滤及宽投影 | 1365 → 1169 | 1792 → 1596 |
| 长串聚合 | 1021 → 1020 | 1631 → 1380 |
| 无重复 | 1021 → 1020 | 1021 → 1020 |
| Unicode 留出 | 1045 → 1044 | 1669 → 1408 |

两组重复聚合开启共享的额外必需工作量分别减少 250、260。单行过滤及宽投影两侧同幅下降，
不能推出开关间的时间差缩小。规划预警以客户端复测为准。

## 分析与生成共用输入列索引

`CommonSubExpressionOptimizer::Analyze` 原先在发现重复后建立输入绑定集合，
`CommonExpressionProjection` 再遍历同一列布局建立首槽位索引。现在分析阶段直接建立
`column_binding_map_t`，同时用于可见性检查和透传列重写。索引随分析结果持有，生成器只在
这次规则回调内借用。无重复时不填充索引。重复绑定保留首槽位，仍按原顺序核对重复列的类型
和 collation，冲突时放弃生成。可见性、条件求值、别名及中断检查保留。

[复测记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/input_slots.tsv)
与 deferred_seed.tsv 共 72 对。剪枝开关两侧，完整入口各五条仅可选工作量下降，隔离入口
各五条仅 GENERATE 下降。短串、单行过滤、宽投影各减少 2，长串聚合、Unicode 留出各减少 1。
其余 52 条完全一致，包括全部初始方案、关闭共享及无重复查询。候选数、组数、表达式数、
上下文数、剪枝数和胜出成本未变。这只消除一次索引构建，短串与单行过滤的客户端相对开销仍待复测。

325 项定向和相邻检查、7 个 SQL 文件通过，无跳过。覆盖投影、聚合输入换序与重复绑定、
无表达式对时的单遍退出、易变 FILTER、错误捕获、TRY 和窗口表达式。

## 索引复用后的物理规划分段

针对[客户端预警](gporca_alignment_a5_6_cse_client_measurement.md#输入列索引复用后的客户端复测)，
在 cf1fe0203f0 工作区使用同一动态库和 probe.cpp 的六组输入。独立可执行文件对调度、
规则生成、物理候选、搜索与构造做互斥计时，进入内层区间时暂停外层。新增 CSE 分析、
选择、重写与最终物理构造分段。单线程、单核、256 MB，开启剪枝，A 关闭共享，B 开启共享。
每轮独立静置 60 秒，交替 BAAB 和 ABBA 共 14 组，丢弃前两组。两轮 576 个正式样本的可选和
必需工作量、候选数与胜出成本均与 input_slots.tsv 一致。插桩包含计时成本，不能代替客户端预警门。

[分段记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/input_slots_phases.tsv)
列出各段调用数、两侧中位数和配对增量。下表为两轮增量，单位微秒。每次调用先合计相关互斥区间，
再对每组两侧均值的差取中位数。各列只摘录部分环节，不能直接相加还原总量。

| 查询 | CSE 规则生成 | 种子候选与物理模板准备 | 统计派生含组和基线 | 关系过滤生成 | 提取与物理构造 | 规划总计 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 短串 | 23.07 / 23.51 | 115.94 / 118.58 | 84.91 / 86.53 | 0 / 0 | −0.90 / −0.45 | 365.94 / 369.19 |
| 单行过滤 | 20.87 / 21.79 | 56.48 / 66.15 | 105.41 / 103.44 | 86.91 / 91.40 | 4.36 / 5.25 | 479.53 / 494.55 |
| Unicode 留出 | 51.56 / 52.00 | 94.09 / 95.70 | 39.14 / 38.31 | 18.09 / 18.21 | 0.62 / −0.16 | 459.88 / 457.55 |

候选准备只合计 seed_candidates 与 prepare，嵌套的聚合准备已单列。短串 canonical 和 baseline
读取次数均从 4 增至 6，单行过滤均从 8 增至 12。优先核对组统计和固定孩子派生的等价条件，
以及种子与物理模板在同一请求下可共用的准备工作。保留有谓词的过滤候选和原预算。

## 同源统计的校验和规范化

沿用 SameStatisticsSnapshot 对当前与基线做身份快速判断，外层输入、CTE 和普通孩子共用。
派生和物理细化结束时，若当前与基线持有同一快照，只与组快照做一次比较。
细化还需验证依赖来源。只有来源和结果分别为同一对象时才省去第二次校验。
来源不同而输出相同的反例仍须拒绝不一致的依赖，并保留原统计。单列无依赖的同源细化
修复前计 3 个必需工作单位，预期为 2。此处只涉及校验和比较，没有跳过候选或统计推导。

325 项回归通过，无跳过，单列细化工作量为 2，异源反例按预期拒绝。
修改后的 72 条规划记录与 input_slots.tsv 逐字节一致。快照相等比较没有独立工作量计数，
这六组未体现同源细化的记账差异。本轮不能据此宣称已消除规划预警或改善客户端耗时。

## 代表孩子的只读估计

物理候选 Build、LIMITED DISTINCT 输入和排序强制算子在只读取代价关系时，
沿用 GetExpressionEstimate 读取所属组的代表表达式。与 GetGroupStatistics 相同，
先由 Memo 解析代表表达式。槽位重排不影响总行宽、变长标志、行数及其已知性，
因此命中有效统计后无需复制和重映射原生列及关系域。未命中时仍完整推导。
需要读列的聚合和字符串扫描投影保留原路径，最终定价仍读取实际选中的孩子。
种子与物理模板共用估计入口，未缓存跨请求的计划或回调。

`[cbo_child_estimate]` 在 64 列扫描上只投影末列，交叉验证已知与未知行数、整数与字符串。
先用完整组统计作参照，分别核对种子和物理模板的本地行数、全局行数、未知标志、行宽及变长标志。
热模板准备的必需工作量修复前四组均为 196，修复后均低于 64，未重复请求扫描基数。
337 项定向和相邻回归通过，无跳过。

[改后记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/child_estimate.tsv)
与 input_slots.tsv 逐项比较，72 条中完整入口 22 条、隔离入口 22 条、初始方案 20 条仅必需工作量下降，
另 8 条完全相同。开启剪枝和共享时，短串 964 → 958，单行过滤和宽投影 1596 → 1566，
长串聚合 1380 → 1356，Unicode 留出 1408 → 1384。两组重复聚合在关闭共享时也减少 24，
无法由此推断开关间的时间差缩小。保留原规划预警。

## 代表输入复用组列快照

需要读取列的聚合、字符串投影与窗口函数准备改用统计提供器现有的 GetGroupStatisticsSnapshot。
FunctionInputColumns 在准备期间持有不可变快照。代表输入沿用组原始槽位与 estimated_rows，
选中孩子沿用 Memo 槽位映射、未知标志和 GetCardinalityForPlan。两种行数口径保持独立。
组快照由查询内提供器持有，Memo 版本或逻辑性质代次变化时按原合同失效。
函数回调仍取得所需列的独立副本，DISTINCT 和过滤条件所需的关系统计仍单独读取。
首次建立组快照会冻结和序列化元数据，未对只使用一次的任意输入承诺收益。

`[cbo_dense_range_reuse]` 在完美哈希聚合的 64 列输入上分别把分组键放在首列和末列。
热准备的必需工作量在开启统计传播时原为 201，关闭时原为 200。复用后四组均低于 64，
键范围仍为 −2 到 1。341 项定向及相邻检查通过，无跳过。

[改后记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/representative_columns.tsv)
与 child_estimate.tsv 的 72 条记录逐项比较，均仅必需工作量下降。两种剪枝模式的完整入口中，
短串、单行过滤与宽投影关闭共享减少 32，开启减少 48。长串和 Unicode 重复聚合关闭减少 20，
开启减少 35。无重复聚合均减少 20。客户端规划预警仍按独立测量判定。

## 完美哈希分组键的局部读取和范围移交

关闭统计传播时，完美哈希聚合需要从输入列恢复直接分组键的范围。旧路径逐列匹配绑定，
`[cbo_dense_range_reuse]` 在 64 列输入上的热准备消耗为首列 86、末列 149 个 GENERATE 单位。
现在从算子快照的 local 依赖取原输入槽，仍按 ColumnBinding 匹配，通过 FunctionInputColumns
读取对应的代表或选中输入，保留同绑定的槽顺序。开启传播、直接复用已推导范围的路径不变。
两种设置均要求首末列热准备的生成工作量相等，必需工作量小于 64，范围保持 −2 到 1。
首次构建依赖仍要检查完整布局，多键查找仍与引用列数有关。

候选定价结束后将临时聚合算子的私有分组统计移交只读候选，省去逐键深拷贝。输入统计仍独立，
选中计划提取时仍复制为可写对象。LIMITED DISTINCT 仅检查完美哈希资格及分配容量，
无需构造候选用的范围数组。该对照不量化执行耗时或内存峰值。

## 同一请求复用投影种子的准备结果

[分段测量](#索引复用后的物理规划分段)表明短串查询的种子候选与模板准备占据较大增量。
种子已经按当前请求构造完整投影候选，登记到物理表达式后，原 Group Job 仍按同一请求再次调用
PrepareCandidate。对齐按 OptimizationContext 和 GroupExpression 调度的流程，保留表达式 Job。

- SearchCandidate 的 complete_for_template 默认关闭。仅当种子覆盖该模板在该请求下的完整候选批次，
  且其回调可以再次执行时才可声明。普通投影和普通过滤可声明，数据源约束见下节。扩展提供器若增加额外候选或修改种子专用
  回调，需关闭此声明。其他算子、强制算子、多实现和未提供种子的路径保持原有准备流程。
- 子依赖可行并完成种子提交后，每个上下文最多持有一份准备结果。仅当物理表达式 ID 相同才移动取出，
  消费后释放。阶段、所需性质、环境、统计及实现版本和输入都属于上下文身份。Memo 变化后沿用
  RefreshRoot 清除旧上下文。未消费的准备结果随上下文释放，不跨查询保留。
- 两种来源仍统一核对模板、孩子、实现和强制属性，保留调度与中断检查。表达式 Job 重新请求孩子、
  按所选输入派生统计并终结定价，不直接采用种子成本。原查询预算和剪枝门不变。

`[cbo_implementation_jobs]` 在根投影发布新等价成员后检查每个成员的正式准备次数。
修复前六个正常完成组合中，代表投影单阶段重复准备一次，双阶段重复两次。
修复后代表投影均为零，新成员均为一次。保留实现额度耗尽、显式计时、剪枝开关、
胜者版本和相同末阶段重入检查。

[改后记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/projection_seed.tsv)
与 representative_columns.tsv 的 72 条记录对照。24 条初始方案完全一致，24 条隔离入口仅
GENERATE 和必需工作量下降，24 条完整入口仅可选和必需工作量下降。开启剪枝及共享时，
短串可选工作量 851 → 769，单行过滤 1406 → 1324，长串聚合 1720 → 1668，
Unicode 留出 1785 → 1733。关闭共享时前两组各减少 60，后两组各减少 38。

定向及相邻 358 项通过，补充入口、TopN、固定关系、Join 恢复、单源和八个 SQL 文件等
54 项通过。两批有交集，均无跳过。尚未据此推断客户端墙钟改善。

## 区分普通模板和数据源请求

SourceSeedCandidates 在 Build 之后改写孩子请求，另分配从 1 开始的 optimization_request。
这类种子不能覆盖 PrepareCandidate 生成的普通请求 0。复用已有 HasNativeSourceRequest 分类，
仅普通 PROJECTION 和 FILTER 可声明 complete_for_template。STAGED_FILTER 等其他实现仍独立准备。
子请求路由、物理模板登记、剪枝及预算上限不变。

`[cbo_filter_seed]` 对同一 range 过滤投影切换 single_source 和剪枝。修正前两组有约束的
投影都跳过普通模板准备，赢家请求为 1。另两组普通过滤各重复准备一次。修正后有约束时
投影和过滤各准备一次，普通请求均复用准备结果，四组赢家请求均为 0。未据此推断原计划返回错误结果。

[工作量记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/filter_seed.tsv)
与 projection_seed.tsv 按四列键对齐。24 条初始方案完全一致，隔离及完整入口各 24 条的
候选、组、表达式、上下文、剪枝数和最优成本均相同。完整入口 selective 与 wide_projection
各减少 30 可选、12 必需工作单位，其余场景增加 4 或 6 可选单位。历史对照跨越共享规则等变动，
不把差额全部归因于本次修改。定向 4 项通过，含定向的相关回归 361 项通过，零跳过。

## 按属性传递方向构建槽位映射

原生物理候选 Build 复用 MemoSlotMapping 和快照绑定。原先所有实现均按输出宽度分配正向表，
一元实现还按输入宽度分配逆向表。现在仅传递属性的实现构造双向表，Order 和 TopN 只需要
从输入键到输出的逆向表。分区聚合按输入绑定定位分组键，无需再遍历聚合输出建立两张表。

一次输出遍历同时填充正向和逆向位置。重复列取最小规范输出槽，避免父组换序后误选
第一个原始槽。下发排序仍使用孩子原始位置，向上派生分区来源使用孩子规范位置。
排序成本读取完成后将孩子请求移入回调，派生回调接管属性和槽位向量，不借用局部对象。

`[cbo_projection_slots]` 将 b,b,a 与 a,b,b 按逆序归并，叠加孩子换序开关，并保留 b,a 对照。
逐个投影检查下发顺序与分区键、首个规范输出和每列分区来源。物理候选、搜索、统计、集合与
CTE 等 375 项通过。扩展上述测试后另跑槽位、唯一键、TopN、抽取和压缩 29 项通过，
两批有交集，均零跳过。

改前重新运行 probe.cpp --extended 与 filter_seed.tsv 逐字节一致。
[改后记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/slot_direction.tsv)
的 72 条记录仅工作量变化。完整入口开启共享与剪枝时，短串必需工作量 898 → 890，
过滤 1494 → 1482，重复聚合 1305 → 1300，Unicode 留出 1333 → 1328。
候选、组、表达式、上下文、剪枝数及最优成本不变。未据此推断端到端加速。

## 共享规则绑定前的根条件

同一条共享规则也会匹配改写后的计算投影和消费投影。仅凭生成来源排除它们会漏掉
嵌套的共享机会。改用原生 CommonSubExpressionOptimizer 的 SkipCSESubtree 分类和
NativeRuleDefinition::root_predicate，在登记依赖及创建转换任务前按冻结算子判断。

只排除能证明至多一次可计数标量求值的情形。列、常量等跳过项不计数，直接以这些叶子为参数的
单个普通函数最多提供一次。聚合调用本身不参与共享，简单分组键和叶子参数不提供重复计算。
有 FILTER、聚合内排序、复杂分组键、嵌套计算或无法判定的节点仍进入完整分析。浅层检查总共
最多查看 STANDARD_VECTOR_SIZE 个根和直接输入，超过范围仍使用原预算控制的分析。这个上限
只约束预检工作，未改变共享资格、规则注册顺序、默认预算或原生 RBO 路径。

`[cbo_cse_root]` 的纯列与常量投影、单函数投影、普通聚合此前直接应用规则分别消耗
20、19、20 个工作单位。改后都不触发绑定，计数为零。两个函数、单个外层函数内重复、
跨聚合参数及参数与 FILTER 重复的四组仍各产生一个候选。含原生 CSE SQL、规则、
统计、搜索、物理候选和阶段等 455 项通过，零跳过。

[改后记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/cse_root.tsv)
与 slot_direction.tsv 的 72 条记录对齐。初始计划与关闭共享的记录完全一致。
完整入口开启共享时，两种剪枝模式下短串 770 → 723、过滤及宽投影 1291 → 1244
（以上为开启剪枝的数值，两种模式各减少 47），三个聚合场景各减少 23。
候选、组、表达式、上下文、剪枝数、最优成本和必需工作量不变。
预检本身有 CPU 成本，工作量计数不能代替客户端计时。

## 根条件后的候选构建分段

在 79e9577fff5 复用索引复用后的物理规划分段流程。两份独立插桩程序各跑两轮，每轮按六组输入、
开启剪枝、单线程单核、256 MB、14 个交替 BAAB 和 ABBA 块去掉前两块。每份 576 个正式样本
逐一匹配 cse_root.tsv 的可选及必需工作量、逻辑候选数和胜出成本。
区间互斥，进入内层暂停外层，表中为每块两侧均值差的中位数，单位微秒。

[第一份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/cse_root_phases.tsv)
将 Build、PrepareStatisticsRequests、FinalizePlanCost 安装回调、根刷新、请求键、上下文和提交单列。
短串规划总增量 347.56 / 350.13，Build 占 113.84 / 116.32，回调安装仅约 2。
单行过滤总增量 459.91 / 462.20，关系过滤下推增加 87.94 / 91.95，基线统计增加 77.50 / 78.55。

[第二份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/cse_root_build.tsv)
继续在 Build 内分离表达式估计、代表孩子快照、输入输出列和各算子其余工作。两次测量不能相加。

| 查询 | 表达式估计 | 代表孩子快照 | 组统计 | 基线统计 | 候选发布 | 规划总计 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 短串 | 84.60 / 86.14 | 15.14 / 14.58 | 33.22 / 33.22 | 31.40 / 31.35 | 12.95 / 12.76 | 352.17 / 350.43 |
| 单行过滤 | 27.82 / 26.44 | 0.31 / 0.28 | 15.58 / 15.69 | 77.22 / 78.95 | 42.71 / 41.30 | 465.97 / 456.75 |

短串输入输出列读取增量合计约 1 微秒。优先核对表达式缓存与组快照之间的重复冻结，
保留组归并后的列重排、逻辑依赖版本与对外复制隔离。单行过滤还需单独核对下推重访，
不能按生成次数禁止再应用。插桩只用于定位，客户端验收沿用原协议。

## 组快照复用缓存的列元数据

当代表表达式统计已经缓存、组快照尚未建立时，DeriveGroup 先深拷贝缓存统计，
随后 CreateSnapshot 再深拷贝一次。现在 FindCurrentStatistics 验证到有效缓存后，
仅复制视图容器，由同一个 RemapGroupStatistics 重排槽位、改写绑定和唯一键位置。
重排不修改共享的 BaseStatistics。CreateSnapshot 仍捕获逻辑依赖并冻结独立元数据。
缓存失效或未命中时仍走 DeriveGroup，普通调用者导出的统计仍有独立副本。

`[cbo_expression_estimate]` 覆盖 64 列、行数已知或未知、整数或字符串四组。
以同一份完整表达式统计直接构造的快照为对照，检查完整快照相等和再次读取的对象身份。
改前组快照消耗 516 单位，四组都超过直接构造加两列数组遍历的 450 单位边界。
改后均低于该边界。统计、别名布局、Memo、候选、搜索和客户端等 492 项通过，零跳过。

[72 条工作量记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/group_freeze.tsv)
与 cse_root.tsv 对照，仅必需工作量减少。完整入口开启剪枝及共享时，短串 890 → 861、
单行过滤 1482 → 1443、重复聚合 1300 → 1271、Unicode 留出 1328 → 1299。
[分段复测](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/group_freeze_phases.tsv)
复用上节第二份计时程序和新动态库，576 个正式样本匹配改后未插桩入口。
短串组统计增量为 31.81 / 30.50 微秒，表达式估计仍为 87.75 / 85.83 微秒，
规划总增量 353.00 / 345.09 微秒。单行过滤规划总增量 480.85 / 449.17 微秒。
未见稳定的整体耗时改善。下一步区分表达式估计的缓存命中、版本变更后重新推导与原生传播开销。

## 代表投影的输入版本校验

`fe75e210bc6` 只复用查询内代表投影的表达式估计。每个缓存项增加固定大小的可选表达式身份和输入组版本。
组版本变化时，先验证原组身份、当前代表表达式身份及唯一输入组的身份和修订号，
再检查既有 CTE、分区等依赖。组快照仍然失效，按当前版本重新发布。扫描和带选定子计划的推导不走此路径。

`[cbo_member_estimate]` 对 64 列 INTEGER、VARCHAR 投影各连续加入两个等价成员。
修改前重复推导触发 774 个强制工作单位，修改后每次少于 64，扫描回调累计一次。
改变输入组后必须重新推导，回调累计两次。相关回归 493 项通过，零跳过。

[未插桩记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/member_estimate.tsv)
与上节 group_freeze 的 72 行逐列比较，仅 production 14 行与 isolated 10 行的强制工作量改变。
启用共享时短串 production 从 861 降至 822，单行过滤和宽投影 1443 → 1445，
重复聚合 1271 → 1273，Unicode 留出 1299 → 1301。校验未命中也有开销。

[两轮分段复测](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/member_estimate_phases.tsv)
沿用上节计时程序，576 个正式样本与本轮未插桩记录相符。短串开启共享相对关闭的表达式估计增量
为 43.89 / 45.14 微秒，规划总增量为 305.42 / 308.94 微秒。单行过滤规划总增量仍为
461.86 / 458.58 微秒。跨版本未交替运行，不能据此认定端到端提速。下一步继续定位过滤路径中
输入变化引起的重新推导，保持输入版本失效检查。

## 过滤区域复用冻结的表达式列表

`bbc0b84dc9b` 从 CopyNode 传递输入绑定未变且没有实例重绑的证明。
Projection 和 Filter 的标量列表由 CopyOperatorWithoutChildren 原序复制，满足证明时跳过改写前的
两份引用列表和逐式比较。改写后仍按序与冻结列表比较，重绑路径保留副本，扫描边界检查照常执行。
别名换序回归分别验证一次重绑、一次直接复用，执行均输出 9、7。507 项通过，零跳过。
未插桩 72 行与 member_estimate.tsv 逐字节相同。

[两轮分段](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/filter_copy_phases.tsv)
用新回调签名重编上节计时程序，576 个正式样本与未插桩入口相符。
单行过滤仍执行 2 / 4 次下推，开启共享相对关闭的下推增量为 85.51 / 85.24 微秒，
总增量 457.52 / 443.55 微秒。跨版本差距小，不据此认定客户端提速。
基线统计还占 77.59 / 77.07 微秒增量，下一步核对代表过滤与选中输入的统计归属。

## 代表过滤的基线统计

`b07b5f26f00` 将代表投影的规范快照复用扩展到代表过滤。要求输入和父组均已有当前提供者的组快照，
选中的唯一输入与对应组快照为同一对象，且无外层、CTE 输入、关联列、分区覆盖来源或分区估计。
仍检查查询版本、组依赖、槽位、列类型和排序规则。值相等的独立快照继续单独推导。

`[cbo_representative_projection]` 覆盖行数已知和未知的 64 列输入，过滤第 0 列后按 63、0 输出。
改前相同输入与独立输入均花费 282 个强制工作单位。改后前者复用父组对象，花费低于独立输入的一半，
后者与父组值相同。外层依赖保留，异组和过期输入仍拒绝。507 项通过，无跳过。

[未插桩对照](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/filter_statistics.tsv)
相对 member_estimate.tsv 的 72 行仅 selective、wide_projection 的 24 行强制工作量变化。
两种剪枝设置下，production 关闭和开启共享分别从 1051、1445 降到 985、1379，
isolated 从 752、1063 降到 686、997，incumbent 均从 342 降到 309。
两侧等量节省，仍须分别衡量共享引入的额外成本。

[两轮分段](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/filter_statistics_phases.tsv)
沿用上节计时程序，576 个正式样本与未插桩记录相符。单行过滤关闭共享时基线统计为
64.48 / 63.41 微秒，开启时为 143.62 / 141.62 微秒。配对增量仍有 77.74 / 79.04 微秒，
规划总增量 464.81 / 457.29 微秒。不同版本未交替运行。下一步按表达式身份与输入快照归属
拆分开启共享后多出的四次基线推导，单列非代表表达式和选中输入变化。

## 非代表成员的基线推导

用 probe.cpp 的六个查询，切换共享与剪枝。在 CostContext::DeriveStatistics 内包围基线
GetPlanStatisticsSnapshot 调用读取强制工作量，按单次 Optimize 中快照对象首次出现的顺序编号，
保留引用至该次结束以免地址复用。child_group/baseline 记录子计划的组快照和基线快照编号，
child_delta 比较当前与基线输入。此处只跟踪身份与工作量，不计时。
[180 次调用](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/member_baseline_trace.tsv)
改前改后的表达式、顺序和对象关系逐项匹配，两侧各 24 条完整入口输出均与对应未插桩版本一致。

单行过滤开启剪枝，启用共享后从 8 次增至 12 次。下面的表达式与快照编号仅用于定位该次执行。

| 新增调用 | 表达式 | 子组 / 子基线 | 强制工作量 | 处理 |
| ---: | ---: | --- | --- | --- |
| 7 | 7 | 5 / 5 | 4 → 4 | 代表投影已有组快照 |
| 10 | 7 | 5 / 8 | 40 → 40 | 下推扫描改变输入，重新推导 |
| 11 | 8 | 7 / 7 | 49 → 25 | 非代表投影命中自身估计 |
| 12 | 8 | 7 / 10 | 49 → 50 | 校验后重新推导 |

`08485c7458a` 对非代表投影和过滤沿用上节的输入身份、作用域和分区限制。只读取提供者中
该成员仍有效的估计，继续验证输入、重映射输出、继承依赖并冻结新快照。不能用父组代表的值替换。
`[cbo_member_estimate]` 覆盖两次新增成员、64 列整数和变长输入。修改前独立输入与规范输入
各消耗 965，改后规范输入节省超过 64 个单位。结果与独立推导相等，且与父组快照对象不同。
相关回归 507 项通过，零跳过。

[未插桩结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/member_baseline.tsv)
相对 filter_statistics.tsv 的 72 行，仅开启共享的 6 条 production 和 6 条 isolated 强制工作量变化。
两种剪枝设置下，短串完整搜索从 822 降到 798，单行过滤与宽投影从 1379 降到 1356。
三者隔离入口各减少 24。初始计划、可选预算、候选、剪枝和最优成本均不变。

[两轮分段](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/member_baseline_phases.tsv)
沿用上节计时程序，576 个正式样本匹配改后未插桩入口。短串开启共享的基线统计增量为
20.99 / 21.51 微秒，规划总增量 293.26 / 296.78 微秒。单行过滤对应为
68.91 / 72.00 和 446.94 / 448.57 微秒。未做跨版本交替客户端测量。
后续对不同输入保留重新推导，优先核对选中输入的列元数据复制与输出冻结成本。

## 改写扫描的列快照

`a4b4936f4b1` 在选中的非代表叶子扫描上读取自身仍有效的表达式统计。原路径经
GetExpressionStatistics 先为对外使用深拷贝一次，再由快照构造函数复制一次。内部发布只需按目标组
重排槽位和绑定，继承扫描依赖，再由构造函数隔离元数据。保持原有无外层输入、无 CTE 输入、
无分区覆盖和分区估计的限制。代表扫描继续返回组快照，缓存未命中仍执行完整推导。

`[cbo_leaf_freeze]` 用 AddScanExpression 保留来源身份。64 列整数扫描改前命中缓存后仍消耗
515 个强制工作单位，改后低于 448。逐列快照与直接冻结结果相等，修改导出的范围上界后再次发布
仍与原快照相等，基数回调共执行一次。含扫描下推、统计及相邻回归的 512 项通过，零跳过。

[180 次调用](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/scan_member_trace.tsv)
沿用上节身份追踪程序，仅 8 次非代表 SEQ_SCAN 的强制工作量由 22 降至 16。调用顺序和快照关系不变。
[72 行规划对照](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/scan_member.tsv)
相对 member_baseline.tsv 只有单行过滤和宽投影的 8 条 production 强制工作量变化。
两种剪枝设置下，关闭共享为 985 → 979，开启为 1356 → 1350。两侧等量减少，
无法解释共享增量。本轮未测客户端耗时。不同子输入的投影仍需重新推导。

## 过滤输入能力检查

原生过滤模板检查子组是否含支持分阶段过滤的扫描。此前检查位置归单个模板任务所有，
初始计划、再次枚举和准备每个物理候选都会重扫。48 个等价投影的输入组中，模板已生成，
给 32 个工作单位仍无法准备普通过滤候选。

NativePhysicalCandidateProvider 在同一 Memo 版本和逻辑修订号内，按归并后的输入组保存进度。
找到回调即可确认支持，全部检查完成才能确认不支持。完成后释放成员列表。版本变化同时丢弃
未完成的检查和已有结论。仅复用输入能力，不缓存请求、物理候选或回调结果，仍校验模板版本、
实际选中子计划和扫描提供者。移除模板游标中的过滤专用字段。

`[cbo_filter_capability]` 首轮检查 13 个成员后中断，不发布模板。新一轮只检查余下 35 个，
再计一次模板生成。32 个工作单位内可以准备候选。加入第 49 个等价投影后重新检查全组。
单独的扫描使用测试回调验证普通与分阶段两个模板均可准备，再次枚举仅支付两个模板的生成开销。
此用例不执行存储回调。含相邻回归共 541 项通过，零跳过，未运行 RocksDB 套件。

[72 行规划对照](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/filter_capability.tsv)
由 probe.cpp --extended 生成。逐字段与 scan_member.tsv 核对，仅 selective 和 wide_projection
的工作量减少。两种剪枝配置下，production 可选和强制工作各少 1，isolated 强制工作少 1，
GENERATE 在关闭共享时少 2、开启时少 1。所有候选数量、组、表达式、上下文、剪枝数及选中
成本均未变化。本次没有测量客户端耗时。

## CTE 消费端统计重绑定

A5 Task 8.2。普通推导在递归返回后先检查 Memo 版本和性质世代，选中计划先检查生产者身份及快照版本。
两条路径都按生产者原始槽位读取输入，直接写入消费端冻结的输出绑定。列、域和唯一键共用一次映射，
逐列核对含排序规则的类型，清除仅对生产者有效的分组集行数。省去复制 CTE 引用算子和再次复制
关系统计的步骤。可变输入隔离和发布时冻结仍保留。

回归覆盖生产者别名换序、两个消费者、已知和未知行数。将一个可变消费结果的上界改为 99 后，
从同一生产者重新推导的两个别名都必须保留上界 2，同时保留域、唯一键和半连接证据。
定向 107 项和相邻回归 640 项分别通过，零跳过。72 组规划输出与[规划基线](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/wide_aggregate.tsv) 逐字节一致。

## 宽列统计继承

A5 Task 8.2。原先每个输出都从头调用 RelationStats::FindColumn，1024 列逆序两遍需要
1,049,600 次绑定比较。将 AggregateProofProgress 的增量查找提取为 BindingPrefixIndex。
统计推导为每个用到的宽输入独立维护已读前缀。每个新槽位计一次强制工作，连续同表且从零开始的
前缀仅存长度和表号，后续乱序槽位按首次出现入表。按原孩子次序匹配，完整类型一致才继承。
即使继承的元数据为空也不补写。保留常量、分组和其他未继承列的原有来源，避免提前复制再覆盖。
聚合证明沿用原检查点和跨轮恢复。统计索引仅活到当前算子推导结束。

首版逐槽哈希让 1024 列取末列多分配 1032 次。现将输入或输出至多 16 列的情况保留在线性查找，
该界限是局部实现选择，未据此断言普适最优。宽输入逆序时每个绑定只读取一次。
非连续布局最多为每个访问过的槽位保留一个映射项，空间随同时推导的宽输入总列数线性增长。
密集输入每个单孩子多一次 80 字节分配。未修改搜索预算上限，新增检查点计入 mandatory。

[定向探针](../../scripts/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/binding_prefix_probe.cpp)
复用 snapshot_columns_probe 的线程分配计数，覆盖其未测的 GetPlanStatistics 调用。
同一 reldebug 探针分别加载 b3730cff03c 和本次动态库，Build ID 前缀为 5cc233a0 和 0ffd7363。
用与 probe.cpp 相同的编译及链接参数，依次运行旧、新、新、旧，共四轮。
[原始记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/binding_prefix.tsv)
含第 0 轮预热。每进程每种形状预热一次再取 31 次中位数，下表取其余三轮每侧六个值的中位数。
窗口不含 Memo 构造、孩子快照准备、结果销毁或 SQL 执行。分配仅统计当前线程普通 operator new。

| 输入列 → 逆序输出列 | 旧 / 新耗时 µs | 旧 / 新分配字节 | 旧 / 新强制工作 |
| --- | ---: | ---: | ---: |
| 8 → 8 | 5.81 / 5.95 | 9504 / 9504 | 75 / 75 |
| 256 → 256 | 158.98 / 113.06 | 277152 / 277232 | 2307 / 2563 |
| 1024 → 1 | 177.53 / 180.47 | 346392 / 346392 | 4104 / 4104 |
| 1024 → 1024 | 1315.56 / 508.41 | 1107504 / 1107584 | 9219 / 10243 |
| 1024 → 2048 | 2523.11 / 866.05 | 1869360 / 1869440 | 14339 / 15363 |

两组 1024 列宽输出分别节省约 61% 和 66% 的推导时间。窄对照与单列输出中位数分别高
2.4% 和 1.7%。未测乱序输入哈希表的峰值和端到端 SQL 收益。

定向 206 项和相邻 642 项分别通过，零跳过。新增用例覆盖重复绑定、乱序、检查点中断恢复和
64 列逆序重复投影的下界来源。72 组规划输出与 wide_aggregate.tsv 逐字节相同。

## 分组元数据的输入列与相关引用

分组元数据推导在外层引用重绑定后收集各分组表达式的列绑定，按输入布局顺序为每个绑定复制
第一份可用统计。绑定数组、类型和元数据一致性仍逐列校验，统计传播器保留同绑定类型冲突检查。
聚合实参及 FILTER 的函数统计另行准备。未发现相关引用时，BindOuterStatistics 跳过为临时表号
避让而遍历孩子列和获取输出绑定的步骤。存在相关引用时仍检查标量引用、输入和输出的全部表号。

`[cbo_group_key_bound]` 用 1 列和 64 列的不同数值范围验证末列分组。普通分组估计 5 行，
附加空分组集后估计 6 行。64 列选中输入的末列范围为 73 至 76，两个用例的必需工作量均从
395 降至 320 以下。186 项专项、23 项相关及 667 项相邻回归通过，零跳过。

[本次记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/group_metadata_inputs.tsv)
相对 [上次记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/filter_output_index.tsv)
的 72 行均仅必需工作量下降。完整入口减少 5 至 41，初始计划减少 5 至 10，独立搜索减少 5 至 28。
记录反映两项改动的合计影响，未测量内存峰值或端到端耗时。

## 选中聚合输入的快照复用

聚合与投影、过滤共用选中输入的身份检查。只有当前提供器持有的同一份子组快照才可命中，
仍校验版本、所属组、列布局和类型。外层作用域、CTE 输入、相关列和分区特殊来源不走该路径。
代表表达式可以直接返回已有组快照。同组其他表达式只能读取自身有效的估计，仍须按组坐标
重新映射并继承依赖。内容相同但独立创建的输入仍单独推导。

`[cbo_representative_projection]` 覆盖已知及未知行数的 64 列普通分组和分组集。修改前四组
均消耗 274 个必需工作单位。修改后均命中组快照，工作量低于独立推导的一半。
`[cbo_group_key_bound]` 将选中输入的键范围替换为 −7 至 −4，确认替代范围生效且原快照仍可用。
发布同组新表达式后旧快照失效，新成员的快照与独立推导等值，输出使用组坐标。
186 项专项、23 项相关及 667 项相邻回归通过，零跳过。

[本次记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/aggregate_snapshot_reuse.tsv)
对照 [上一版](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/group_metadata_inputs.tsv)，
72 行中 36 行不变，36 行仅必需工作量减少。完整入口与独立搜索各减少 68 至 87，
初始计划减少 34 或 36。此处只比较规划工作量。

## 代表输入直接重绑到父算子

推导父表达式时，按原子组槽位到代表表达式的映射重排统计，直接写入父算子快照记录的输入绑定。
列来源复用该映射，不再先写组原始绑定再逐列覆盖。开始前按孩子数预留存储，保证收集的关系统计
引用在追加后续孩子时仍有效。选中子计划沿用原有校验和重排，公开组统计仍使用组原始绑定。

`[cbo_parent_input_remap]` 固定 64 列输入，交叉验证首末列和已知、未知行数。修改前四组均耗费
266 个必需工作单位，修改后均低于 256。核对每列独有的最小值、扫描回调次数及选中计划的快照
等值性。187 项专项、23 项相关和 668 项相邻回归通过，零跳过，含合并后换序的 UNION 来源检查。

[本次记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/parent_input_remap.tsv)
相对 [上一版](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/aggregate_snapshot_reuse.tsv)
的 72 行均仅必需工作量减少。完整入口开启剪枝时，短串关闭与开启共享分别从 516、784 降至
514、778，单行过滤从 955、1308 降至 947、1296。两组共享的额外工作均减少 4 个单位，
不能据此推断客户端耗时改善。

## 有序输入的统计快照复用

排序、窗口和 LIMIT 沿用一元算子的快照身份检查。只有当前提供者的子组快照才允许代表表达式
直接返回已缓存的父组统计。内容相等的独立快照仍重新推导。保留作用域、版本、列布局和分区检查。

`[cbo_representative_projection]` 在 64 列、已知和未知行数下覆盖排序重排首末列、
`row_number()` 和 `LIMIT 7 OFFSET 2`。修改前三者分别耗费 213、781、772 个必需工作单位，
修改后均低于独立推导的一半。替代输入改为 3 行时分别得到 3、3、1 行，切回原输入仍命中原快照。
另验证外层依赖保留、异组输入和过期快照拒绝。92 项专项和 683 项相邻回归通过，零跳过。
[72 行规划记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/parent_input_remap.tsv)
逐字节不变，工作量下降仅在上述定向用例中得到验证。

## 选中输入直接按目标列复制

选中子计划、CTE 消费者、SAMPLE 和只读取关系统计的定价路径共用列映射检查。按目标顺序写入
绑定并隔离列表、基础统计和取值边界，保留只读原生列元数据。换序时使用逆映射转换唯一键坐标。
已持有可移动视图的路径仍在同序时复用原数组。

`[cbo_statistics_remapping]` 覆盖同序、交换、重复槽拒绝、排序规则及副本修改隔离。
两列和三个唯一键位置的 Memo 映射消耗 6 个必需工作单位，包含一次快照读取。
92 项专项和 683 项相邻回归通过，零跳过。

[新记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/selected_input_remap.tsv)
与[上一版](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/parent_input_remap.tsv)
相比，72 行中只有单行过滤和宽投影的 8 行完整入口记录变化。两种剪枝设置下，关闭共享时
必需工作量从 947 降到 945，开启时从 1296 降到 1290。其余字段一致，未测客户端耗时。

## 分区与压缩规则的统计读取

压缩计划和分区范围计算只取所属组的行数，复用 GetExpressionEstimate 读取组代表表达式。
列置换不改变行数。压缩输入仍需要逐列填充可变的 statistics_map，后续改用下节的只读列接口。

HasConstantOrderPrefix 在查询和版本检查后，用 FindCurrentStatistics 读取代表表达式的列。
缓存未命中仍经 DeriveExpression 完整推导。通过 GetSlotMapping 将排序输入槽映射到代表布局，
只在本次检查中借用列元数据，保留类型、排序规则、NULL 和精确边界检查。
同组映射无需构建置换。别名组仍需解析映射，按绑定定位排序键也仍可能线性查找。

[cbo_order_prefix_read] 以 64 列投影、三个排序键交叉检查前两列中不同的 NULL 位置。
热读首键修复前两例均为 195 个必需工作单位，修复后均低于 64。交换前两列并归并到新代表组后，
首键和双键结论保持一致。事务结束后仍拒绝读取。70 项定向、692 项相邻回归通过，零跳过。
72 条规划记录与 nested_case_conversion.tsv 逐字节一致，本次未测量客户端耗时。

## 共享只读统计列与压缩恢复

原物理候选内部的 FunctionInputColumns 只接受完整快照。将其提取为 NativeStatisticsColumns，
供压缩输入、排序前缀和物理候选共用。GetGroupColumns 先检查查询及统计依赖，缺失时推导代表表达式。
通过 shared_ptr 的别名构造保留缓存条目或快照的所有权，仅暴露不可变列和行数，
按 MemoSlotMapping 从调用组的原始槽读取。视图在暂停期间也会保留所属条目的依赖，
不能将旧视图当作修订后的新证明。恢复仍由规则的版本和作用域检查控制。

压缩按原有 GENERATE 预算逐列调用 ToUnique，统计副本供后续修改使用。去掉此前完整组视图的
原生列深拷贝、关系域复制及重排。物理候选读取代表输入列也复用此入口。
已选孩子仍用其快照、映射和未知行数标记，种子需要完整快照的路径不变。

[cbo_expression_estimate] 覆盖 64 列、已知与未知行数、整数与字符串，热取列视图的必需工作量低于列数。
[cbo_statistics] 核对缓存指针复用、修改副本的 NULL 边界、归并后换位及旧视图的有效期。
[cbo_compression_resume] 比较分段与直接生成的排序、分组集及双输入连接候选。
Linux reldebug 串行重建核对 18 个对象对公共头的依赖与时间戳，74 项定向和 692 项相邻回归通过，
零跳过。72 条规划记录与 nested_case_conversion.tsv 一致，未测峰值内存或客户端耗时。

## 代表输入的关系统计副本

FunctionInputRelation 为相关 MARK 的分组数、聚合 FILTER 和 DISTINCT 提供关系统计。
已选孩子通过 CopyRelationStatistics 按父输入坐标复制关系域。代表输入此前调用
GetGroupStatistics 并只保留 relation，命中缓存仍会深拷贝所有原生列，再重排两套列。

CopyGroupRelation 在查询与依赖检查之后复用 CopyMappedRelation，按调用组的原始绑定
一次完成关系域复制、列坐标和唯一键重映射。list_stats、base_stats 和 value_bounds
仍与缓存隔离。冷读继续沿用 DeriveGroup 并移出独立的关系域。需要完整视图的测试保留
GetGroupStatistics，当前生产候选已没有通过该接口丢弃原生列的调用。

[cbo_expression_estimate] 的 64 列输入交叉覆盖已知与未知行数、整数与字符串。
热读必需工作量由四组各 194 降至各低于 128，核对基数表示、上界、保留率、唯一键和绑定。
[cbo_scan_stats] 修改冷读及热读返回的数值上界，再次读取仍得到原始值，未重复调用源统计。
另核对交换列归并、事务结束拒绝及已选快照的唯一键位置。

Linux reldebug 串行重建核对公共头对应的 18 个对象、编译命令和时间戳。
81 项定向、692 项相邻回归通过，零跳过。72 条规划记录与 nested_case_conversion.tsv
逐字节一致，未据此推算客户端延迟或内存峰值。

## 接口统一与短查询归因结论

2026-12-18。统计批次 `f8638efe13c` 将组和选中计划的槽映射与关系域复制合并，原生元数据仍深拷贝。
直接构造快照保持隔离。64 列热读的四种组快照及非代表扫描原先比直接构造多出至少一整次列遍历，
改后均低于此界。列换位、唯一键、元数据变更隔离和依赖失效随 87 项定向及 692 项相邻回归通过，
零跳过。核对公共头对应的 18 个对象及编译命令。[72 条记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/mapped_snapshot.tsv)
相对 nested_case_conversion.tsv 均仅必需工作量下降。重放逐字节一致，六组各自固定 CSE 时开关剪枝的逻辑候选数、组数、表达式数和胜者成本一致。

### 客户端结果

[三轮逐例记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/bounded_attribution.json)含库与脚本指纹、语料、设置、A/B 中位数、相对差、噪声、门限、峰值和算子投影摘要。
复用本地 Linux reldebug 库，构建时包含原有工作区改动，后续同步了非 CBO 提交。库指纹在测量前后相同。
这组数据仅比较同库关闭和开启 CSE，不代表干净提交树验收或接口改造的墙钟收益。
单核单线程，前两轮长串聚合规划预警不一致，按上限追加一轮。828 个样本均通过结果和列元数据校验，
扫描行数和行组数两侧峰值一致，无溢写，缓冲池峰值未增加。下表为 B 减 A 的中位数差，单位 ms。

| 用例 | 规划，按轮次 | 总查询，按轮次 | 结论 |
| --- | --- | --- | --- |
| 短串 | +0.289 / +0.281 / +0.286 | +0.293 / +0.289 / +0.282 | 共享候选落选，仍为单层投影 |
| 单行过滤 | +0.458 / +0.447 / +0.452 | +0.461 / +0.408 / +0.482 | 共享胜出，增加一层投影 |
| 宽投影 | +0.443 / +0.450 / +0.443 | −1.627 / −1.490 / −1.389 | 墙钟下降未过绝对改善门 |
| 长串聚合 | +0.509 / +0.453 / +0.519 | −6.791 / −8.353 / −7.483 | 第一、三轮规划预警，转第 9 项 |
| 无重复 | +0.022 / +0.015 / +0.005 | −0.169 / +1.062 / +0.053 | 未触发回退门 |
| Unicode 留出 | +0.478 / +0.479 / +0.476 | −61.659 / −63.548 / −61.449 | 三轮总查询均改善 |

### 归因与停止依据

开启剪枝后，短串可选工作 340 → 720，必需工作 511 → 769，逻辑候选 0 → 1，胜者成本仍为 8.01171875。
单行过滤分别为 691 → 1239、934 → 1273、1 → 2，成本 265.51171875 → 138.26171875。
短串和单行过滤总查询分别增加约 37–39% 和 28–35%，增量可重复，三轮均未触发原规划或总查询门。

按[原分段方法](#短串落选候选的分段耗时)限定两个目标，单进程预热两轮，交替 BAAB/ABBA 测 12 轮。
96 条有效记录与未插桩的工作量、候选数和成本相符。配对增量中位数如下，单位 µs，分项中位数不可直接相加。

| 用例 | 探索匹配与变换 | 生成 | 发布 | 统计 | 种子 | 候选准备 | 优化任务 | 最终定价 | 抽取 | 其他未细分 | 总计 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 短串 | 41.0 | 23.6 | 9.2 | 56.3 | 18.5 | 51.2 | 56.0 | 10.6 | −0.8 | 23.3 | 291.5 |
| 单行过滤 | 62.2 | 112.8 | 37.8 | 89.8 | −0.9 | 36.4 | 69.0 | 16.5 | 3.7 | 19.0 | 448.6 |

短串开销分布在统计、优化与准备，单行过滤以生成和统计为主。分段计时含插桩开销，未分离单个复制调用。
未获得可消除复制成本的独立证据，到此停止。长串聚合规划差异仍需产品门复核，保留实际总耗时下降约 24–29% 的对照，不追加本轮测量。

复现时使用上文固定库和同目录 probe.cpp，按客户端协议为每轮指定新的输出目录。分段使用上述临时诊断构建。

```bash
d=dev_docs/new_optimizer/acceptance/artifacts/alignment
python3 "$d/a5_6_cse_client_v1/run.py" --library build/reldebug/src/libduckdb.so --output "$run"
"$probe" --extended > "$work"
taskset -c 0 "$timed" > "$phases"
```
