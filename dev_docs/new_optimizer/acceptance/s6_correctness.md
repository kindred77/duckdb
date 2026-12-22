# S6 正确性验收记录（未通过）

## 2026-12-22 历史失败与后续语句复核

沿用 17473dca9e2 对应工作区的 Linux reldebug，含原并行修改，之后同步的 RocksDB 变更未重编。
shell SHA256 为 59d2b3bd6a72f3ffa5d40d825bd58514e32521c1178dd73334f78f7946e396fb。
shell、库、test 扩展和测试 bundle 前后哈希一致。使用现有 SQL runner、一个 worker、两颗逻辑 CPU
亲和性及初始 max-threads 2，文件内显式设置保留，setop 可设 4 线程，递归探测可设 8 线程。
三批最高采样 47°C，短批次采样不代表瞬时峰值。采用[开发配置](artifacts/alignment/a6_grouped_distinct_work_v1/original_cbo_config.json)，
预算 300000，未强制指定物理实现。默认、开发模式均无跳过。

| 原文件 | 默认 | 开发 CBO |
|---|---|---|
| test/optimizer/partitioned_execution_coverage.test | 通过 | 通过，含旧第 44 行 |
| test/sql/setops/compression_expression_collation.test | 通过 | 通过，含旧第 69 行 |
| test/optimizer/setop_all_aggregate.test | 通过 | 旧第 64 行嵌套列通过，第 90 行首次失败 |
| test/optimizer/avg_rewrite_profitability.test | 通过 | 第 38 行首次失败 |

第 90 行两侧扫描均有 i = 7，实际为双窗口加 ANTI 哈希连接，期望 Union、Group By 和 Unnest。
第 38 行保留 avg(x) 和 sum_no_overflow(x)，未按断言拆分复用。两份整文件仍失败。
不凭计划形态差异调整成本系数。上表只更新这些文件的本地证据，不替代历史版本记录或独立提交树验收。

为核对首次失败以后的结果，在本地副本中仅将 EXPLAIN 查询块变为执行原 SQL 的 statement ok，
其余语句、期望值、排序和循环不变。按同一开发配置运行五份副本均通过，零跳过。
以下数目按源文件 query 块统计，未展开循环。副本的 EXPLAIN 成功仅说明可执行，未验证计划文本。

| 文件 | EXPLAIN 块 | 其余结果块 |
|---|---:|---:|
| avg_rewrite_profitability | 25 | 10 |
| setop_all_aggregate | 57 | 90 |
| recursive_cte_key_probe | 12 | 36 |
| recursive_cte_key_union_plan | 5 | 0 |
| test_between_tostring | 16 | 9 |

后三份原文件本批未重跑，既有部分键候选和投影表达式计划缺口仍开放。
设置变化或降级可能令部分语句走原生路径，结果一致不证明每条语句都走 CBO。

## 2026-12-07 源码绑定结果

2026-12-07 当前融合采样worker成本修复后的[完整默认快测](artifacts/p4/default_after_scan_workers_v1/result.json)已终态封存10项材料：**10440通过、0失败、229跳过（19部分），2571秒**，合计10669项与枚举相同。19269项源码、33项声明运行输入、驱动和affinity前后完全一致，并与391项CBO定向纪元及真实worker GREEN同源/同产物；最高CPU70°C，无热保护中断。runner1、启动threads2、两核affinity，保留完整concurrentloop角色，没有新增排除/重试。229条件跳过及19部分跳过不视为执行通过。当前只完成默认fast reldebug范围；11793项star清单仅枚举，旧star结果仍绑定旧产品。release/allunit、断言、全配置/vector/平台、三个CBO-enabled原生形态失败及完整P0–P4保持开放。

以下记录保留各历史纪元的实际失败、修正与复验边界。

2026-12-07 首轮完整默认快测已结束并[封存失败证据](artifacts/p4/full_default_389_first_v1/result.json)：**10436通过、1失败、229跳过（19部分）**，2133秒。10666项完整选择全部完成，33项声明运行输入及源码/驱动/affinity前后不变。唯一失败是 `reset_threads.test:18` 把启动覆盖后的2当作默认值，原生RESET返回计算默认20。快测失败后，原11790项star队列未启动；没有将该首轮记为通过。

[测试修订证据](artifacts/p4/reset_threads_override_v1/result.json)已封存29项材料。SQL先移除启动覆盖再记录计算默认，保留设置42后RESET与标签比较，并显式检查SET确实写入42；独立API控制以 `DBConfig::GetSystemMaxThreads()` 为期望，启动时设置不同值并检查RESET恢复系统计算默认，避免只凭两次RESET自洽。两预算值1/2及原生默认的SQL、API控制全部通过；settings家族 **63通过、1跳过**。仅改两个测试文件，产品源码/核心库不变，测试bundle已重建。

完整 **11791项** `'*'`选择已[终态封存](artifacts/p4/allunit_after_reset_first_v1/result.json)：**11393通过、10失败、388跳过（24部分）**，7195秒。含全部10667项快测及1124项额外选择；总数核对一致，源码/33项声明运行输入/驱动/affinity前后不变，最高82°C，无重试或新增排除。十处失败均为需要3–8角色重叠的并发夹具：8处checkpoint快照/时序断言，2处shared-transaction加入时事务已中止。源码显示 `--max-test-threads 2` 会随机排列角色并按两角色分批等待，可能破坏这些合同；该批自身不能区分调度干扰与产品错误，后续独立对照如下。独立 [concurrent_roles_control_v1](artifacts/p4/concurrent_roles_control_v1/result.json) 保留全部角色并发，仍为runner1、两核affinity、启动threads2和热保护；**十项全部通过、无跳过**，13项材料封存，源码及33运行输入与原批次完全一致，前后身份/驱动/affinity核对通过。该对照支持角色分批破坏时序的诊断，未修改任何产品或测试文件。[allunit_role_complete_v1](artifacts/p4/allunit_role_complete_v1/result.json)全部star复验已终态通过：**11403通过、0失败、388跳过（24部分），6994秒**。去除max-test-threads，保留其余约束；11791项总数与枚举一致，源码/33运行输入与前两批相同，前后身份/驱动/affinity检查全部通过，最高84°C。8项材料封存，driver1656522/child1656911已退出，冻结解除。原失败批次保持失败；当前reldebug完整选择范围已通过，388项依赖/平台条件跳过和24部分跳过仍是覆盖缺口，不能视作实际执行通过。这是现有reldebug范围，literal release/断言/config/vector/平台门分开。

线程参数解释已核实：本测试框架的 `--max-threads` 是启动配置覆盖，显式SET/RESET仍可改变设置；历史命令原样保留，不据参数名声称每条查询均被硬限制。当前两个逻辑CPU的affinity与热保护持续有效；仅RESET默认值的无启动线程覆盖定向控制只执行scalar设置查询。

[P4技术依赖子集v12](artifacts/s6/dependency_audit_v12/result.json)已封存28项材料，87份文件/14个C++17单元/1883编译依赖/六项完整许可载体核对通过；完整来源、out-of-line链接、实际载体和平台门仍开放。静态[S5注册库存](artifacts/p4/candidate_dispatch_inventory_389_v1.json)校正了台账过时的SAMPLE/Window未接入表述，不据静态枚举关闭分派或入口。


2026-12-07 SAMPLE受控源的[真实worker执行](artifacts/p2/sample_worker_execution_v1/result.json)已封存33项材料，仅增加测试，产品源码/核心库不变。65536行带NULL/变长列的原生源声明MaxThreads2，记录实际产数线程ID/每线程行数和管线实际线程上限；有界5秒握手为每个worker预留真实数据。物理树核对恰有一个采样器且直接消费被观测TABLE_SCAN，排除中间物化掩盖采样管线串行。10种方法/形式/seed×零/正常预算×原生/固定CBO×两次执行共80次（每引擎40）：4种unseeded形式共32次实际两个worker，seeded五形式及普通SYSTEM行数共48次实际单worker。每次在规划owner销毁后核对根身份、源状态销毁、必须读完时的消费行数、reservoir及行数目标的精确样本量及全部返回ID唯一性/NULL/变长值，seeded同根重复成员相同。

完整CBO390通过；采样默认/CBO-enabled各17通过+1条件跳过、warnings16+1跳过；native56通过/3既有形态失败，失败正文与389纪元逐字一致，五项检查全部完成且源码/五项声明运行输入/驱动/affinity前后相同。另核对前置完整star的33项运行输入，只有test bundle改变，产品源码均相同。保留树检查补强中的链表接口编译错误及修正，不冒充产品RED。显式无线程构建排除此线程观测用例，不据此声称无线程平台验证。

这里关闭的是受控NO_ORDER、不支持reader采样下推的普通采样管线worker观测子项；内置融合SAMPLE_SCAN/各batch模式的实际worker、并行取消竞态、未知统计/资源、RSS/默认分配器/spill、等价/分区源、性能校准及工作包1–10继续开放。前置完整star仍绑定其原测试源码/bundle，未把新增测试bundle记为完整star已重跑。步骤3–4、完整SAMPLE与P0–P4均不判完成。

2026-12-07 前置产品基线为[SYSTEM 行数采样模式竞争](artifacts/p1/sample_mode_competition_v1/result.json)：完整 CBO **389 通过**；采样默认/CBO 各 **17 通过、1 条件跳过**，warnings **16 通过、1 条件跳过**，native **56 通过、3 个既有失败**。三份失败正文与 388 纪元逐字相同。最终五项全部完成，源码、五运行输入、驱动及 affinity 前后一致；48 项归档 SHA、3 份当前源码及格式核对通过。独立只读审查未发现 Critical/Important 问题，记录已归档。

有效 RED 为：100 万行、SYSTEM 500000 行、1 MiB 搜索预算、关闭扫描下推、零可选预算时没有 best plan。旧 ordered 路径要求 child 明确不支持 batch，遗漏了同一个 batch-capable 输入上的合法串行包装。当前普通/扫描融合各新增独立身份的 ordered streaming 物理候选，进入 mandatory、optional 和源要求搜索；保留原 batch 候选，不以伪造 child 的否定能力证明换模式。构造允许保序输入使用 ordered streaming，其他不兼容模式仍拒绝。

串行包装及普通 SYSTEM 行数采样的 child 成本环境限制 `max_threads=1`；扫描融合的 batch/parallel 包装则按其实际并行能力计价。采样语义输入基数、rate、seed 和执行采样算法未变。新测试检查所选 child 仍是同一个 TABLE_SCAN、batch 支持仍为 true、子成本环境串行；1 MiB 搜索估计可行，64 MiB 上的明确输出属性要求仍能选择 batch。

实际引擎 `memory_limit='4MB'` 下，两预算×下推开关×两次重复，共 **8 次固定 CBO 与 8 次独立完整原生执行**，规划 owner 先销毁、根身份逐次检查，count=500000 和独立 seed 行号奇偶求和均通过。1 MiB 是搜索资源估计，4 MB 是实际引擎记账设置；没有据此声称 RSS/DefaultAllocator 硬界或完整 spill 校准。

新增竞争后默认可选择 streaming，旧取消测试的自然赢家断言失效。该测试现通过测试专用 provider 给真实搜索增加消费者源属性要求，要求 batch 自身提供的输出能力；不改 recipe 或成本，仍实际构造并取消三种包装，48 次取消/48 次恢复控制通过。原有模式测试也用明确属性请求验证 batch 保留。失败与修正过程已保留，无公开头文件/ABI 改动；运行身份已更新，完整依赖/平台/独立探针及 P0–P4 总体门继续开放。

此前绑定的扫描取消增量为[SYSTEM 扫描融合取消](artifacts/p0/sample_scan_cancel_v1/result.json)：完整 CBO **388 通过**；采样默认/CBO 各 **17 通过、1 条件跳过**，warnings **16 通过、1 条件跳过**，native **56 通过、3 个既有失败**。三份失败正文与 387 纪元逐字相同。最终五项全部完成，源码、五运行输入、驱动及 affinity 前后一致；41 项归档 SHA、当前测试源码/格式核对通过。生产实现未改动。

4,194,304 行内置表扫描，SYSTEM 50% 与 2097152 行、seed42、三种线程/保序设置、两预算、独立完整原生/CBO 固定根、两循环，共 **48 次扫描进度已出现后的 INTERRUPT 与 48 次同根恢复**；每个引擎各 24 次取消及 24 次恢复。所有物理根均只有一个已采样扫描、无独立 STREAMING_SAMPLE；行数形式只有一个 LIMIT。CBO 检查 BATCH/STREAMING_ORDERED/STREAMING_PARALLEL，原生参考按其实际默认策略检查。

使用当前 Submit/QueryResult 接口，明确 Materialize 后逐任务执行。`threads==external_threads` 关闭自主后台 worker，便于固定取消时点。中断前要求结果非终态、所有管线进度已知且有效、累计正进度低于总量和完整扫描基数界限，并且没有管线完成；避免把启动阶段或扫描后的其他阶段当作扫描中途。规划 owner 已销毁，执行逐次核对物理根身份；恢复后的 count/SUM 对照独立 seed 分块或行号奇偶数学结果。

首轮夹具要求原生无过滤扫描选 BATCH，和默认 `UseBatchLimit` 策略冲突。修正后保留 CBO 的合法 BATCH，并分别检查默认原生 streaming 包装，没有改执行器或放宽结果断言。随后补强扫描进度判据并重新完成定向及五项回归，保留所有中间记录。本子项不证明真实 worker 分工、并发取消竞态、RSS/低内存/spill，也不证明两种合法包装具有相同资源开销；低内存模式竞争须继续取得实际反例及校准证据。

此前绑定的受控源取消增量为[采样处理中途取消与 SQL 重绑定](artifacts/p0/sample_mid_cancel_rebind_v1/result.json)：完整 CBO **387 通过**；采样默认/CBO 各 **17 通过、1 条件跳过**，warnings **16 通过、1 条件跳过**，native **56 通过、3 个既有失败**。三份失败正文与 386 纪元逐字相同。最终五项全部完成，源码、五运行输入、驱动及 affinity 前后一致；27 项归档 SHA、2 份当前测试源码及格式核对通过。生产实现保持不变。

可观测原生表函数在第四次拉取时触发中断，此前已输出三个完整向量。五种采样形式、两预算、独立完整原生/CBO 固定根、两循环共完成 **40 次处理中途 INTERRUPT 与 40 次同根恢复**，其中每个引擎各 20 次取消和 20 次成功。规划阶段未创建 reader；每查询新建一个 reader，取消时精确输出 `3*STANDARD_VECTOR_SIZE` 行，恢复时读完 100000 行，query 返回后 active reader 为零。两循环每根只初始化四次，规划 owner 先销毁，执行时根身份逐次核对。

Reservoir 在中断点的 BufferManager 记账占用高于规划前基线，确认已有采样分配；成功恢复后销毁 prepared 物理计划，记账恢复基线。这里允许原生固定计划在两次执行之间持有 sink state，没有要求取消返回时立即清空其所有缓冲。此证据不覆盖 RSS、DefaultAllocator 的 selection vector、全部变宽堆、低内存/spill 或外部中断延迟。源 MaxThreads=1，不关闭真实并行或 SYSTEM 扫描融合取消门。

SQL PREPARE/EXECUTE 覆盖三种 100% 采样方法，参数变化、插入数据、ALTER 增列、DROP 诊断及同名表重建后的类型/列数变化；不靠用户重做 PREPARE 绕过重绑定。采样前 sequence 两次 100 行 reservoir 样本累计调用 1000/2000 次；采样后累计 100/200 次，求和为 5050/15050。默认/CBO/禁优化定向控制和最终 warnings 配置通过。这些是具体入口/副作用子项，不能代替完整 API、hook、Catalog、DML/DDL 及特殊上下文验收。

以下记录保留各自当时的输入和结论；未关闭项目以最新范围和总工作包为准。

此前绑定的大输入增量为[采样大输入与执行错误恢复](artifacts/p2/sample_large_inputs_v1/result.json)：完整 CBO **386 通过**；采样默认/CBO 各 **16 通过、1 条件跳过**，warnings **15 通过、1 条件跳过**，native **56 通过、3 个既有失败**。三份失败正文与 384 生命周期纪元逐字相同。最终五项全部完成，源码、五运行输入、驱动及 affinity 前后一致；66 项归档 SHA、2 份当前测试源码及格式核对通过。生产实现与 384 纪元相同。

524,288 行、多行组、NULL/string/LIST 输入覆盖五种有效 seeded 形式及 unseeded reservoir 行数形式，两预算与扫描下推开关交叉，共 24 配置各执行两次，48 次固定 CBO 与 48 次独立完整原生参考执行。每一返回行检查 ID/字符串/嵌套值/NULL/唯一性/采样量；40 次 seeded 样本完整成员集合与原生、重复执行一致。两个物理根均逐次核对，规划 owner 先销毁。线程配置为 2；没有记录实际 worker 分工，部分 seeded 方法按原生合同串行，不能据此关闭完整并行门。

事务精度 SQL 覆盖 10 种目标行数、两个种子和两种存储组合，共 40 次样本检查：100003 事务本地行，随后 100003 已提交+100003 本地行，结果只允许每存储区至多一行的舍入损失；默认/CBO/warnings 和禁用优化器控制通过。执行错误测试覆盖五形式、两预算、两循环：20 次执行入口 INTERRUPT、20 次 CONVERSION、20 次更新数据后同根成功执行，验证异常类型和完整恢复结果。不以重新规划充当状态恢复。

首轮夹具对 NULL 使用普通 Value equality，已改为 NotDistinctFrom；逐值 Collection.GetValue 重复展开结果集，缓存 GetRows 后保持逐行检查并将专项耗时从 79 秒降至 2 秒。新 SQL 的弃用占位符经格式器修正后重新完成定向和五项完整验证，旧记录保留。中途取消、RSS/泄漏/spill、低内存、完整重绑定/副作用、未知统计、等价输入及平台门仍开放。

2026-12-07 后续成本增量已封存：[采样率敏感的输出成本](artifacts/p1/sample_output_cost_v1/result.json)，26 项归档 SHA 核对。SYSTEM 行数形式按冻结的原生采样率乘以所选输入的 global/local 成本行数，再以目标行数封顶；不修改语义采样率。有效 RED 为期望 40、实际 200，GREEN 同时检查父投影与 recipe 基数，实际固定根仍返回与原生相同的 100 行。完整 CBO 380、采样默认/CBO 各 15+1 条件跳过、warnings 14+1 条件跳过、native 56/3，三个失败正文与此前相同。这是行数成本估计验证，尚无耗时/RSS 排名校准结论。

前序源码绑定增量为[采样扫描生命周期](artifacts/p0/sample_state_lifecycle_v1/result.json)：完整 CBO **384 通过**，采样默认/CBO 各 **15 通过、1 条件跳过**，warnings **14 通过、1 条件跳过**，native **56 通过、3 个既有失败**；三份失败正文与上述成本纪元逐字一致。五项全部完成，源码/五运行输入/驱动/affinity 前后一致，41 项归档 SHA 与 3 份当前源码格式核对通过。

四项有效 RED→GREEN 修正非 repeatable 百分比扫描错误重置种子、单 reader 的 persistent/local 随机流断裂、重新初始化遗留采样配置，以及事务本地大行号经 double 转换丢失单位增量而漏采。行数选择先以二进制模乘计算有界相位，再处理向量内偏移，不依赖 long double 精度。两个 reader 的可变随机状态仍独立。混合 5000 已提交/5000 事务内新增数据，回滚后只剩 5000 行；零/正常预算、行数/百分比与重复执行共完成 16 次固定 CBO 根及 16 次固定原生参考执行，根身份和完整 seeded 数学结果均检查。

首轮 GREEN 的原生参考夹具并未固定物理根：SAMPLE PREPARE 因 always-rebind 可能不保留计划，单改标志不能使延迟构造的参考变成固定计划。最终通过独立完整原生 Planner.Optimize 和 PhysicalPlanGenerator 构造参考根，没有覆盖基数或采样率，两边根身份均逐次检查。错误夹具、诊断失败及修正过程保留。本项只关闭上述状态/精度控制，不关闭全部取消、错误清理、重绑定、任意采样率/大数据并行及资源门。


此前封存的候选增量为 [SAMPLE 候选与扫描下推](artifacts/p2/sample_candidates_scan_v1/result.json)：完整 CBO **380 通过**；采样默认/CBO-enabled 各 **15 通过、1 条件跳过**；warnings **14 通过、1 条件跳过**；native 定向 **56 通过、3 个既有失败**，正文与 368 纪元逐字相同。最终五项全部完成，源码、五项明确运行文件、驱动及 affinity 前后一致；242 项归档 SHA、23 份当前源码 SHA/格式核对通过。总体功能门保持开放。

原生有效采样方法、三种行数包装与 SYSTEM 扫描融合已接入固定 recipe。普通矩阵及模式控制完成 268 次固定执行，扫描矩阵 384 次、原生基数反例 4 次、非法融合输入控制 8 次，共 664 次固定 CBO 根执行、324 次原生对照；规划 owner 销毁后的根身份、typed NULL/string/list、seed 分配和零预算均有检查。扫描矩阵覆盖开关、过滤、线程、seed 和行数/百分比；不支持下推的 reader、已带采样选项的实际 Get 保持普通外层采样，内层 seed 不被覆盖。

原 SQL 的 SYSTEM 下推形态断言保持不变。继续运行到 `test_system_rows.test:167` 后发现语义反例：成本选择性把输入估计折为 2000，错误地把原生采样率 0.02 改为 0.1，返回 200 而非 100。当前从实际所选快照图按原生 `EstimateCardinality` 冻结独立的 `input_cardinality`，保持原生语义；未使用 Memo 代表或 worker 除数。原生参考不再覆盖基数，固定根的 100 行和完整元组均通过。此前受控成本输入对照、编译/夹具错误及所有失败纪元保留，不将它们描述为完整原生兼容性通过。

eager reservoir 最低占用、未填满状态估计、线程容量、阻塞启动及原生分区边界均有反例修正；峰值仍为估计。完整低内存/RSS/spill/取消/重绑定、实际大数据并行、等价/分区输入的采样语义、输出量成本校准、全部族/规则/入口及全量/平台门继续。依赖审计 v11 为历史，新增 ABI 的独立探针须重编；P0–P4 未完成，P5 排除。

### 前置 374 项候选与内存增量

2026-12-07 当前为尚未整体验收的 `sample_candidates_v1`。完整 CBO **374 通过**；采样默认 **15 通过、1 条件跳过**；CBO-enabled **13 通过、2 失败、1 条件跳过**；warnings **14 通过、1 条件跳过**；native 定向 **56 通过、3 个既有失败**，失败正文与 368 纪元逐字相同。五项均完成，源码、五项明确运行文件、驱动及 affinity 前后一致。本地原始记录在 `build/cbo-progress/sample_candidates_v1/verification_fill/`，总体状态为 failed，不冒充已封存全绿验收。

全部原生采样方法的固定候选实际执行已有覆盖：240 次方法矩阵执行、120 次带 seed 的原生对照及 28 次模式专项执行；检查固定根、规划 owner 销毁、NULL/string/list 内容和 RNG。新增 6 项定向测试通过；线程容量、阻塞启动、原生分区边界及 reservoir 未填满时的内存估计均由实际反例驱动修正。大采样上限/小输入 SQL 已恢复通过，eager 选择向量仍计入最低占用。

剩余新失败明确为 `sampling_pushdown.test:22`、`test_system_rows.test:25` 的 SYSTEM 扫描下推缺口，原 SQL 断言不变。完整资源/RSS/取消/重绑定、其余族/规则/入口、全量/平台及 P0–P4 门保持开放；依赖审计 v11 仍为历史。详见 [SAMPLE 实施计划](../sample_execution_plan.md)。

### 前置 368 项精确源声明纪元

2026-12-07 最新源码为[精确源声明与反向要求](artifacts/p2/sample_source_exact_v1/result.json)。新增声明区分未知与true/false，更新属性匹配、缓存/候选身份、enforcer替换和原生生产端。bare单源、batch=false备选及Window需要更贵多源child的0预算反例通过；producer112组矩阵也将明确声明与实际源数量/batch比对。

当前完整CBO **368通过**；采样默认/CBO-enabled各 **15通过、1条件skip**，warnings **14通过、1条件skip**（另有配置过滤）；native **56通过、3失败**，正文与364纪元相同。最终五项完成，源码/五项运行文件/驱动/affinity前后不变；58项归档及7份当前源码/格式核对通过。

4项新回归有效RED→GREEN。三棵24行计划与一棵12行Window计划在两预算下各固定执行2次，共16次；规划owner销毁后保持根身份，完整手写元组及row_number集合通过。Get+Empty输入实际保留多个source，未添加额外scan出现次数；混合UNION两方向/两预算否定分支通过。首轮未Resolve空节点引发Memo类型计数错误是夹具失败，修正后才取得该Window的真实NoPlan RED。首个GREEN与补充覆盖/最终队列只有测试源码/bundle差异，分别绑定身份。

上述不是物理CBO SAMPLE执行，完整方法/模式、统计/成本/资源/取消/重绑定及全default/star/assert/config/vector/平台门仍开放。属性/BestPlan/enforcer布局已变，旧独立C++探针需重编；v11依赖审计仍历史，P0–P4不判完成。

### 前置364项原生正向源要求纪元

2026-12-07 最新源码为[原生正向源要求与必要child备选](artifacts/p2/sample_source_requests_v1/result.json)。支持batch/保序及精确source-order请求准入；已有组表达式/原生实现可在零预算选择更贵但有能力的child。UNION所有child与CROSS/NLJ probe的batch要求分开，order按首个非INSERTION分支。Window阻塞预描述导致row_number零预算无计划的有效RED已通过单源streaming分支修正；真实child定稿检查保持。

当前完整CBO **364通过**；采样默认/CBO-enabled各 **15通过、1条件skip**，warnings **14通过、1条件skip**（另有配置过滤）；native **56通过、3失败**，正文与362纪元相同。最终五项全部完成，源码/五项明确运行文件/驱动/affinity前后一致；50项归档SHA及两份当前源码/格式核对通过。

新定向两项包含20组查询×两预算物理树对照和12次固定prepared实际执行。固定根在Memo/Binder销毁后执行，手写12行结果及根身份通过；真实FIXED_ORDER的batchtrue/false各选不同SYSTEM-row描述模式，但未构造或执行CBO SAMPLE。首个编译失败、被Memo求值次数保护拒绝的错误独立scan夹具以及后续有效RED均保留。裸single_source旧种子路径、反向batch/多源证明、完整SAMPLE资源/状态/取消/重绑定及全量default/star/assert/config/vector/平台门仍开放，P0–P4不判完成。

### 前置362项原生源属性生产端纪元

2026-12-07 最新源码为[原生源属性推导与策略失效](artifacts/p2/sample_source_derivation_v1/result.json)。逐节点源映射由已选图API、普通derive、冻结Window定稿及native排序enforcer共用；源batch声明、精确source-order和保序策略与实际物理树对照。28组query×零/正常预算×保序设置开/关共112组，超过200个子树观察、10种implementation正控、多源batch正控及策略变化拒绝均通过。矩阵只规划/构造，12行CTAS为执行setup。

当前完整CBO **362通过**；快速采样默认/CBO-enabled各 **15通过、1条件跳过**，warnings **14通过、1条件跳过**（另有配置过滤）；native **56通过、3失败**，失败正文与361纪元相同。最终五项全部完成，源码/五项明确运行文件/驱动/affinity前后不变；42项归档SHA和两份当前源码/格式核对通过。

初次定向两项GREEN后，完整CBO发现9个既有用例回归：种子筛选会在child未选定时调用derive，新源helper错误访问child0。增加完整arity门后重新构建并跑完整五项，9项恢复，失败队列及准确源码保留。前置[源属性框架361纪元](artifacts/p2/sample_source_properties_v1/result.json)已覆盖要求匹配、上下文及剪枝；当前仅补生产端。SupportsRequest与能力敏感child请求、物理CBO SAMPLE、完整资源/取消/重绑定及全default/star/assert/config/vector/平台门仍开放，P0–P4不判完成。

### 前置357项已选图源能力纪元

2026-12-07 最新源码为 [已选图源能力与上下文隔离](artifacts/p2/sample_source_caps_v1/result.json)。新增纯元数据API，从已选recipe图计算原生source order与所有source的batch-index声明；验证每个节点的provider/statistics版本、recipe身份/arity和图界限，并在返回前复核版本。HashJoin继承的NO_ORDER与跨上下文拒绝分别有有效RED→GREEN，不放宽物理树比对。

当前完整 CBO **357 通过**；16份显式快速采样SQL默认/CBO-enabled各 **15通过、1 exact_vector_size跳过**，warnings **14通过、1同条件跳过**（另有配置过滤）；native **56通过、3失败**，两次357队列的失败正文均与前置356纪元逐字相同。最终五项全部完成、源码/五项明确运行文件/驱动/affinity前后不变；62项归档SHA及三份当前源码/格式核对通过。

新回归的25组query×零/正常预算对每个选中子树物理构造后比对，超过100次原生order/batch检查，10项implementation正向计数及多source支持batch的例子均通过；元数据查询不推进RNG、不消耗optional work、不改变Memo。负向控制包括过期Memo、根provider/statistics和子provider版本错误。12行CTAS是执行的setup，矩阵查询只规划/构造，没有数据执行或性能/RSS结论。

首次测试编译失败因缺头文件/显式ProjectionIndex，不作产品RED。随后缺描述器、Join继承顺序映射错误、接受foreign selection三种有效失败均保留；失败测试内部尚未到达的矩阵项不算通过，完整覆盖取最终tag。该API只提供源事实前置能力，不能据此关闭物理CBO SAMPLE provider、required/derived、统计/成本或资源/取消/重绑定。以下356及更早记录为对应历史输入，P0–P4继续。

### 前置 356 项共享采样构造纪元

2026-12-07 最新增量为 [共享 SAMPLE lowering 与固定构造](artifacts/p2/sample_lowering_v1/result.json)：缺少描述器的两个有效 RED 转为 GREEN，新增 recipe 深复制、SYSTEM 行数 rate/LIMIT 模式及构造能力验证。默认原生 `plan_sample.cpp` 也使用同一服务，保持在消耗 child 前取基数；metadata 不分配 seed，构造只给未分配 seed 取一次全局随机种子，能力/recipe 错误在取种子前拒绝。

当前完整 CBO **356 通过**；快速采样默认 / CBO-enabled 各 **15 通过、1 exact_vector_size 跳过**，warnings **14 通过、1 同条件跳过**（另有既有配置过滤）。native **56 通过、3 失败**，正文与前置 352 纪元逐字相同。最终五项队列全部完成，源码/五项明确运行文件、驱动、affinity 前后不变，48项归档SHA与三份当前源码/格式核对通过。

四项 C++ 回归包含 40 组描述配置、8 组仅构造用的能力/seed控制、16组非包装构造/seed/repeatable控制及畸形recipe拒绝。另对真实空表的10组方法/百分比/seed配置，绕过逻辑优化直接物理规划，断言保留一个实际采样算子，安装prepared根后各执行两次：20次均为BIGINT单行0且没有重绑定。能力模拟scan未用于执行；实际空表执行检查共享原生服务，不证明物理CBO候选已接入。

初始 GREEN 后只有测试及测试bundle改变，产品代码与另四项明确运行文件逐字不变；最终完整队列重新绑定扩展后测试纪元。355项中间队列及其输入保留；其测试源码由删除后续添加部分重建，并核对为当时记录的准确SHA，不伪称当时已快照。物理provider/属性/统计/成本、完整低内存/取消/并行/重绑定仍按[采样计划](../sample_execution_plan.md)步骤3–4开放，P0–P4全范围继续。

### 前置 352 项 SAMPLE 快照纪元

2026-12-07 最新源码增量为 [SAMPLE 快照与独立求值](artifacts/p2/sample_traits_v1/result.json)：有效 RED 是 `Memo has no native snapshot trait for SAMPLE`，随后补原生 SampleOptions 拥有式复制、独立求值出现次数。三种方法×有/无显式 seed 的六组配置检查 method/size/percentage/seed/repeatable/rate、销毁与修改后的深复制独立性、输入绑定/类型及零 optional 预算导出；导出前的连接 RNG 与独立参考引擎一致，实际 native logical export 可执行。

当前完整 CBO **352 通过**；16 份显式快速采样 SQL 在默认 / CBO-enabled 下各 **15 通过、1 exact_vector_size 跳过**，warnings 配置 **14 通过、1 同条件跳过**（另有既有配置过滤）。原生定向仍 **56 通过、3 失败**，三份正文与前置 351 纪元逐字相同。五项队列全部执行，源码/五项引擎及测试运行文件、驱动、affinity 前后一致；25 项归档 SHA、两份当前源码及格式核对通过。

该增量只改快照实现与其测试；没有把快速采样 SQL 通过解释为每条均走新物理 SAMPLE 候选。共享 lowering/固定 recipe、候选/属性/统计/成本和完整资源、随机状态/重绑定/并行合同仍按 [SAMPLE 计划](../sample_execution_plan.md) 步骤2–4开放。下面 351 项的原始低内存修正与完整 Window 队列是前置纪元，不冒充本轮重跑；全 default/star/assert/config/vector/平台及 P0–P4 全范围继续。

### 前置 351 项聚合资源纪元

2026-12-07 当前封存结果为 [native_aggregate_memory_v1](artifacts/p0/native_aggregate_memory_v1/result.json)。原生 hash 聚合布局、hash 容量、块取整、最低占用和状态所有权已接入成本；原始 5M 持久化数据的 256MB 分组数、256MB 键/状态校验和、64MB 键/状态校验和均通过。此前 `aggregate_memory.test_slow:40` 的资源拒绝已修正，不能再列为当前失败。校验和通过不代表全部元组比较、RSS 或性能标定完成。

| 当前源码验证范围 | 结果 |
| --- | --- |
| 完整 `[cbo]` | **351 通过** |
| warnings / disabled 定向集 | 各 **16 通过** |
| 23 份 Window 慢测，默认 / CBO-enabled | 各 20 通过、3 tpch 缺依赖跳过 |
| 常规 Window 默认 / CBO-enabled | 各 102 通过、1 tpch 缺依赖跳过 |
| 禁优化配置 Window | 100 通过 |
| deferred 定向 SQL | 1 通过 |
| native_enabled 定向集 | **56 通过、3 失败** |

十项检查全部执行完毕，源码、五项明确引擎/测试运行文件、驱动和 affinity 前后一致。三份 native 失败正文与 union_rows_v1 逐字相同，仍为 partitioned_execution_coverage:44、setop_all_aggregate:90、compression_expression_collation:69；总体功能门继续开放。185 项归档包含失败日志、构建温控记录、不同源码纪元 manifest 和当前 16 份源码，不将失败状态改写为通过。

小内存边界包含 4MB 小表成功、1MB 空输入/空 grouping set、实际非空原生 OOM、有序 FIRST、DISTINCT 和 grouping sets。零预算 seed 原先仅取首个 deferred hash，错过可行 perfect：两个框架反例和实际 SQL 均先失败后通过；现在只检查原表达式的有界物理种子，并完整验证 child 要求，保留可行 fallback，不增加 optional 规则预算。永久用例使用 TINYINT 结构值域以覆盖禁统计配置；另对原 INTEGER 用例、同一只读数据库复验，原生/正常预算 CBO/零预算 CBO 均返回 `100,100`。

条件运行时分配标记 `memory_check_deferred`，普通已获资源准入的计划优先，严格 known-memory 拒绝未知/延后检查；实际执行仍由原生 BufferManager 执行同一内存限制。小表原生/CBO 在 1/2MB 均实际 OOM、4/8MB 均成功的诊断保留；不能把容量 reservation 当作所有小查询必占内存。当前只接入 hash profile，其他聚合族、变宽/未知 arena、完整 RSS/spill/取消清理及性能排名尚未关闭。

初始 focus 的完整源码内容未全部快照，但源码 hash 与库身份保留；`deferred_model__` 引擎副本来自后续修改，不能冒充初始源码。旧独立 C++ 探针 ABI 已过期，需重新编译才能用于新纪元。历史完整默认 10383 通过不能作为当前源码的完整默认复验。P0–P4 全范围继续，P5 不在本轮范围。

## 前置资源修正与诊断纪元（历史）

下列“当前”措辞描述各自当时输入，不能替代上面的最新绑定结果。

2026-12-07 当前新增[源阶段内存回收成本/搜索前沿前置修正](artifacts/p0/spill_memory_v1/result.json)：四项新框架测试经有效 RED→GREEN，覆盖父子共享可回收状态、常驻超限和 pinned source 拒绝、跨祖先分配的候选保留，以及大估计值在 100 字节限制下错误返回 128 字节峰值的数值反例。新能力默认关闭，普通原生候选尚未启用；未修改原生聚合布局/最低保留/spill 描述，因此不能据此关闭低内存产品缺口。

当前完整 CBO 选择为 **342 通过、1 失败**，唯一失败为新增 `aggregate_memory.test_slow:40`；warnings 定向集为 **14 通过、1 失败**，同一新增 SQL 失败；disabled 定向集 **15 通过**；native 定向集 **56 通过、3 失败**，三份失败正文与 union_rows_v1 逐字相同。主队列、warnings 跟进因真实失败停止，未执行计划项如实保留；随后相同源码/五运行文件的剩余队列完成 disabled/native，没有为得到全绿排除新测试或重跑先前检查。原始 SQL 后续 256MB/64MB 校验和仍未在当前 CBO 路径运行到；禁优化配置通过不等于新路径通过。此段以下的完整 Window/慢测及 338 通过计数为前置 union_rows_v1 纪元，本轮未全部重跑。

2026-12-07 新发现的优先 P0：[256MB 聚合对照](artifacts/p0/aggregate_low_memory_v1/result.json) 中，原生入口在单线程/只读同一持久化 5M 数据上返回5000000个分组，当前CBO报无可行物理计划。源码与下述338队列相同，五引擎/测试文件及实际八项输入、驱动、affinity均不变；数据库在两个只读查询前后SHA相同。原因仍待最小/工作集内存、spill能力和child生命周期追踪，不能仅据can_spill静态默认断言已定位。此资源功能失败未关闭，优先于实际性能排名。

后续[决定性内存追踪与正式回归 RED](artifacts/p0/aggregate_memory_diagnosis_v1/result.json) 已确认：正常 300000 预算、pruning 和 incumbent-before-explore 流程结束为 NO_FEASIBLE，原聚合按 4754010×85=404090850 字节、范围首分支按 3791337×85=322263645 字节在 lower bound 被 MEMORY 拒绝，限制为十进制 256000000 字节。复制 Memo 表达式并使用原生 AggregateObject/TupleDataLayout 得到对应 CBO nullable 布局行宽 24 字节，其中 count 状态 8 字节；24 只描述原生元组，不包含 hash slots、块取整、arena 或 child 共存，不能直接替代完整内存估算。

同一只读数据的原生 profile 对照：默认范围拆分 256MB、禁范围拆分 256MB 均成功，峰值 buffer 分别 126883840/137631744 字节、无 spill；禁范围拆分 64MB 且实际消费两组键和 count 状态的查询也成功，返回 `5000000,12499997500000,22500000,5000000`，峰值 buffer 63985664 字节、累计 spill 121634816 字节。该固定状态无需导出，TryCreateSpillPlan 返回空不表示原生行不能溢写。buffer 峰值不是 RSS；64MB 查询同时改变输出消费范围，不能用作只改变内存的性能比较。首次 profiling_mode 弃用警告保留，后续三次 profile 已去除该设置，日志无警告。

新增正式慢测 `test/optimizer/cbo/aggregate_memory.test_slow`，包含 checkpoint/restart 后的 256MB 分组数量、256MB 键/状态校验和及 64MB 校验和。当前正式 RED 停在首个 256MB 查询（第 40 行），后两条尚未运行到；不能借原生单独诊断说它们在 CBO 下通过。本阶段未改产品代码，新增测试之外的产品源码与五运行文件仍匹配下述 338 纪元；当前源码的完整队列未重跑，P0/P3 资源门仍失败。下一步共享原生布局、hash 容量、最小保留内存与 spill 能力，并处理 child 内存生命周期。

2026-12-07 前置增量为 [union_rows_v1](artifacts/p1/union_rows_v1/result.json)：UNION ALL 的输入 2000 / 所选 child100 有效 RED 已转 GREEN。输入取各所选 child 的 global/local/unknown，输出有限饱和求和、unknown 合并并冻结同一基数提示；投影/ORDER/排序补偿回归保持通过。逻辑统计、NDV、最大行数证明、来源/求值规则、系数和资源门保持不变。

补充检查包括每个零/正常预算下的零、小数、单侧 unknown、有限溢出/提示上限，以及负值/Inf/NaN、空/缺失/null child 的类型与消息匹配拒绝。Memo 版本及代表行数不变。这些为接口元数据控制，不冒充巨大数据或真实未知统计 SQL 执行。另有四次固定 prepared 执行检查全部 2000 行的类型、NULL、重复次数及同一物理根身份。首次测试异常断言不符合框架的新规则，其编译失败与修正保留，不作为产品 RED。

| 范围（前置 union_rows_v1 纪元） | 当时封存结果 |
| --- | --- |
| 完整 `[cbo]` 组 | **338 通过** |
| 23 份 Window 慢测选择，默认 / CBO-enabled | 各 20 通过、3 tpch 缺依赖跳过 |
| 常规 Window 默认 / CBO-enabled | 各 102 通过、1 tpch 缺依赖跳过 |
| 禁优化配置 Window | 100 通过（另有既有配置过滤） |
| warnings / disabled 定向集 | 各 14 通过 |
| deferred 定向 SQL | 1 通过 |
| native_enabled 定向集 | **56 通过、3 失败** |
| 最近历史完整默认选择（当前行数成本增量前） | **10383 通过、0 失败、229 跳过（19 部分）**，2871 秒、无重试 |

十项队列、两项定向与修正后新编译探针的源码/五个明确引擎及测试运行文件逐字节一致，各自的驱动与 affinity 前后一致；探针另绑定自己的可执行文件、源码、setup/query，共九项输入。编译探针还记录源码 manifest 与引擎库前后一致。58 项归档 SHA 和两份当前产品/测试源码已复核。只声明这五/九项身份范围，不借用旧纪元的 32 项运行文件范围。

当前三处 native 失败为 `partitioned_execution_coverage.test:44`、`setop_all_aggregate.test:90`、`compression_expression_collation.test:69`，正文与 selected_rows_v1 逐字相同；这些文件后续未执行到的语句仍未关闭。原 Window:38、streaming Window:64 和 over_grouping 慢测阶段性缺口已有后续通过证据，不能再列为当前失败。不得以删除断言、强选旧形状或放宽合法性替代执行与成本证据。

前置记录保留：[所选投影/排序行数](artifacts/p1/selected_rows_v1/result.json)、[Window/逗号连接无计划修正](artifacts/p0/cross_filter_window_rows_v1/result.json)。直接 Window 的原生模式/固定配方、结构 UCC/source/分区能力、函数统计、ROW_NUMBER 和范围候选均已接入增量，但完整资源/性能与其他族/规则交互尚未闭合。旧“Window 尚未接入”和 CBO 293/294/337 计数是对应历史纪元。

[历史完整默认选择](artifacts/p0/current_default_after_window_v1/result.json) 先于当前两次 CBO 行数产品增量；其后曾单独集成并验证三个打包脚本/测试文件，见 [打包载体生产复验](artifacts/s6/binary_carrier_production_v2/result.json)。不能将这些历史完整默认结果说成当前源码重新运行通过。当前 CBO-enabled SQL 的通过也不证明每条语句使用新路径，`debug_enable_cbo` 仍默认关闭。

完整 allunit-star/慢测、断言、全 configs/vector、编译器/平台、资源与错误清理、全部关系族/DAG/规则/入口仍开放，见 [S5 矩阵](s5_coverage_matrix.md) 和 [执行计划](../s5_s6_execution_plan.md)。成本模型价格和当前 C++17 依赖子集分别见 [性能记录](s6_performance.md)、[依赖审计](s6_dependency_audit.md)，不替代本页未通过的产品门。

## 历史验证纪元

以下保留各阶段当时的范围、失败与后续修正，不能将历史通过数或“当前/正在运行”的当时措辞当作当前源码结果。当前状态以本文开头及其封存证据为准。

2026-12-06 历史中断纪元：`bag_window_sort_layout_v1` 完整验证已被保护监控中断，默认测试仅部分执行，且在中断前记录共享事务 `Concurrent writes on a shared transaction` 的提交失败；原始 summary 的 running 状态是中断残留，见 [中断记录](artifacts/s5/bag_window_sort_layout_v1_interruption.json)。它没有最终源码/运行产物身份核对，不能当作完成的验证。已通过确定性原生 API 调度取得同一错误的 RED，当时实际删除版本清理与旧版本引用冲突守卫增量正在构建；后续修正及终态见本节末尾 shared_replace_drop_v2 记录。

2026-12-06 新增 bag SORT 布局工作单位增量已完成全目标构建、新测试 RED→GREEN 和全部 294 项 CBO；原生 CBO 为 56 通过、3 份文件失败，setop 文件失败推进到第 90 行。下面的 `bag_window_materialization_v1` 默认 10336 / CBO 293 结果属于该增量之前，当前增量的完整默认路径与输入身份封存仍待验证。

2026-12-06：最近完整默认配置回归已覆盖 bag 分组物化修正；完整 CBO/产品覆盖仍未通过。这里区分测试集结果、源码/运行身份和能力覆盖，不能以默认入口的成功替代新路径的完整验收。

## 历史 bag_window_materialization_v1 绑定复验

[bag_window_materialization_v1 记录](artifacts/s5/bag_window_materialization_v1_verification.json) 已终态：

| 范围 | 结果 |
| --- | --- |
| 格式与 diff 检查 | 退出 0；修改的 API 缓冲测试另行核对 clang-format 输出一致 |
| 完整 `[cbo]` 测试组 | 293 通过、0 跳过 |
| warnings_as_errors 定向组 | 14 通过、0 跳过 |
| disabled_optimizer 定向组 | 14 通过、0 跳过 |
| native_enabled 定向组 | 56 通过、3 失败、0 跳过 |
| 默认配置测试集 | **10336 通过、0 失败、229 跳过（19 部分跳过）**，768 秒，无重试 |

源码 19257 项、32 个运行产物、二进制、驱动、配置、收集器及 affinity 前后不变。记录总体 `status=failed` 是因为 native_enabled 的三项失败仍存在，不将其改成总体通过。HEAD 之外的本地修改由完整源码 manifest 标识。

上轮默认配置的格式化缓冲失败已关闭：原用例在 `Fetch()` 内执行 producer、发生阻塞并消费/唤醒，外部瞬时采样可能漏掉阻塞。测试改为消费前有界驱动并确认阻塞，覆盖 1/4 线程；保留行序、单元数、待交付上界等断言。[RED/GREEN 与连续 20 次定向运行](artifacts/p0/format_park_v1/result.json) 和本次完整默认回归共同构成证据；产品缓冲实现未改变。

## 该历史纪元的失败与覆盖

[native_enabled 原始日志](artifacts/s5/format_park_v1_native_enabled.log) 的三项失败仍为计划形态断言：

- `test/optimizer/partitioned_execution_coverage.test:44`：聚合分区/UNION 形态。
- `test/optimizer/setop_all_aggregate.test:64`：嵌套列的 bag 聚合改写形态；原双列断言已通过。
- `test/sql/setops/compression_expression_collation.test:69`：ORDER 的压缩/解压形态。

它们不能通过强选旧策略、放宽算法合法性或删除断言来关闭。bag 初始四组稳定误排名已用原生物化布局修正，并通过同协议重放；额外留出和这些形态断言仍待关闭，见 [性能记录](s6_performance.md)。

该历史纪元默认入口仍关闭 CBO，普通 Window 当时尚未进入完整 Memo 快照和固定物理候选。当前已接入直接 Window，最新范围见本文开头；默认窗口 SQL 通过仍不等于所有语句实际使用 CBO。CTE/delim/递归 DAG、特殊 join、完整 aggregate lowering、规则清单、扩展及所有规划入口仍按 [S5 矩阵](s5_coverage_matrix.md) 和 [执行计划](../s5_s6_execution_plan.md) 保持开放。

## 产品门仍缺的证据

尚未完成完整 `make allunit` 范围（含慢测）、断言构建、完整 configs/vector、编译器/平台矩阵、spill/低内存/取消与错误清理、扩展/入口/副作用执行次数，以及所有 S5 缺口关闭后的整体复验。warnings/disabled 的上述 14 项仅为定向集，不代表全配置集通过。性能与许可/依赖门分别见 [性能记录](s6_performance.md)、[依赖审计](s6_dependency_audit.md)。P0–P4 整体继续执行，默认切换不在当前已完成范围。

此后 bag 分组物化增量已全目标构建通过、CBO **293 项通过**，16 组执行排名重放正确且前后身份一致；native_enabled 仍有三个失败文件，集合操作文件已由第 43 行推进至第 64 行的嵌套列断言。该源码新增了两个 C++ 测试，现已完成上表的 10336 项默认回归及全输入身份核对；此前 format_park_v1 的 10334 项记录仍保留为历史证据。


### P0 删除版本修正的首批验证边界

全目标构建通过后，首批 [shared_replace_drop_v1](artifacts/s5/shared_replace_drop_v1_verification.json) 以 failed 结束：新增组 2 通过/1 失败，实际删除版本与 WAL 回放、外部事务 DROP 冲突保护均通过。另一用例直接调用 CatalogSet 前没有通过 SQL 写入登记修改，fresh 分支仍只读；此为测试前置条件缺失，未放宽产品只读检查或原版本断言。该批所有输入身份核对通过，后续门禁未运行，不能推断完整默认回归结果。

仅补充 Share 后的 SQL INSERT 前置条件，[增量全目标构建](artifacts/p0/shared_replace_drop_v2/green_build_result.json) 退出 0。当时新批 `shared_replace_drop_v2` 正在依次运行新增 P0、晚绑定删除、事务、catalog/alter/外键、原并发用例、CBO、配置及完整默认回归；终态和身份核对尚待完成。


当前 `shared_replace_drop_v2` 的三个 native 失败已按 [实际计划诊断记录](artifacts/p1/native_shape_failure_triage_v1.json) 拆分：集合操作第 90 行的两侧扫描均已包含 `i = 7`，不是过滤未到达输入；两个输入的估计行数各为 2，当前为 Window＋ANTI JOIN。分区聚合第 44 行仍为单个聚合/扫描，估计输出 4,754,010、输入 5,000,000；压缩第 69 行为估计 5 行的 ORDER＋扫描。须分别核对候选是否存在、统计及原生工作量/执行排名，不能将这些计划文本不匹配统一解释为语义错误，也不以强选旧形态关闭。完整默认回归和本批最终身份核对仍在运行。


### 历史 shared_replace_drop_v2 修正源码完整复验已封存

[shared_replace_drop_v2 完整记录](artifacts/s5/shared_replace_drop_v2_verification.json) 已终态：默认 **10341 通过、0 失败、229 跳过（19 部分）**，CBO **294 通过**，warnings/disabled 各 14 通过。新增删除版本组 3 项、晚绑定删除 1 项、事务 104 项、catalog/alter/外键 372 项通过（另 1 项 require quack 跳过、1 项部分跳过），原共享事务并发用例三次均通过，均未重试。

源码 19258 项、运行产物 32 项、验证驱动、收集器、配置、二进制及 affinity 全部前后一致，所有计划检查均执行。[P0 证据引用](artifacts/p0/shared_replace_drop_v2/verification_reference.json) 关闭实际删除版本竞态在上述范围内的回归；不替代慢测、全部产品/平台或直接窗口覆盖。总体状态仍为 failed，因 native_enabled 为 56 通过/3 个已知形态失败（分区 44、集合操作 90、压缩 69），不将其改为总体通过。当前源码的正式排名重放与依赖刷新继续串行执行。


2026-12-07 [内置融合采样worker成本RED→GREEN](artifacts/p1/sample_scan_workers_v1/result.json)已封存30项材料：实际双worker/cap2对所选成本threads1构成有效RED；修正一处融合百分比成本并行条件后，48次固定根原生/CBO执行、完整CBO391及采样默认17+1/CBO17+1/warnings16+1通过，native56/3既有失败正文与390完全相同。源码、声明运行输入、驱动和affinity的批内身份均一致。详细覆盖与限制见[采样执行计划](../sample_execution_plan.md)。当前产品有实际代码变化，旧完整star、默认和依赖v12不能当作当前源码验证；10,669项默认完整快测正在运行，结果尚未证明。全P0–P4/工作包1–10保持开放。


2026-12-07 当前产品的依赖子集已刷新为[v13](artifacts/s6/dependency_audit_v13/result.json)，封存28项材料：87文件/14个C++17单元/1544仓库依赖/339系统依赖，相对v12仅本轮physical_candidate.cpp成本条件变化，ELF五项NEEDED不变。只读取现有编译依赖/源码/ELF和载体，不编译或链接；来源、完整链接/发布载体及平台门仍开放，不替代尚在运行的新产品默认完整快测。


2026-12-07 原始小夹具候选对照已[封存](artifacts/s6/native_small_ranking_v1/result.json)63项材料：7组正向预检42次固定执行、3个负向控制，原始三组正式504个计时/558次固定执行，共600次成功固定CBO执行。基础/改写/公开auto分别实际构造，每次核对根身份及完整结果，9项两两ABBA差异均未越冻结噪声门；源码/18项声明输入/驱动/affinity前后相同。只新增独立探针/验收材料；不据此调整系数、断言或声称收益/无退化/全局排名正确。三个既有native形态失败与完整P0–P4保持开放，细节见性能记录。
