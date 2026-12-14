# A5.6 重复与等价表达式、公共子计划共享实施方案

2026-12-14 提案已纳入 A5 Task 8，E1、E2 实施中，E3–E8 待实施。优先级只看[主清单](gporca_alignment.md#当前剩余事项的统一执行顺序)，与[Task 8](gporca_alignment_a5_a6_plan.md#task-8--a5根因修复全族规则入口迁移与退出)共用进度。实施按 `superpowers:executing-plans` 在当前分支逐项执行，每项单独验证、提交、推送。

**目标**　在一个绑定语句内，减少可证明多余的向量计算、扫描和聚合。A5 拥有识别、候选、定价、固定构造、执行、测量和旧代码退出。A6 消费这些证据做全局验收。默认切换、跨语句结果缓存、任意代数恒等证明和新建分布式执行器不在这里实施。

**架构**　C++17、DuckDB 绑定表达式、现有 Memo / Job / CostContext、选中物理树、原生 DataChunk / Vector。先读性质并证明合法，再比较原方案与共享方案。只有选中方案生成运行时状态。遵守[原生抽取合同](../cbo_remove_recipes/r6_acceptance.md)、[工程规范](../agents/AGENTS.md)和[本机构建纪律](../agents/build-and-sites.md)及 Task 8 的单并发、双核与温控约束。不恢复 Recipes 寻址、整树二次优化或在执行器重新选型。

## 起点与复用

在 `61b04a6e729` 工作区用同一二进制、单线程、内存表切换 `debug_enable_cbo=false/true` 的 EXPLAIN 观察如下。实施时用对应提交重建基线，证明实际走 CBO。计划差异只能定位问题，不能替代调用计数和性能结论。

| 输入 | DuckDB 原生 | 当前 CBO | 检查位置 |
| --- | --- | --- | --- |
| `lower(s), length(lower(s))` | 提取 lower | 保留两份 | E2 |
| `sum(a*b), max(a*b+1)` | 复用乘积列 | 两份乘法 | E2 |
| `sum(a*b), max(a*b), sum(a*b)` | 一份输入，两个聚合 | 同左 | E3 防重复扣费 |
| `a+b, b+a, a+0`，INTEGER | 前两项独立，末项简化为 a | 同左 | E5 |
| 两个相同 GROUP BY 接 UNION ALL | 一份生产者、两次读取 | 两次扫描聚合 | E4 |

- 对照本地 GPORCA `af834b118` 的 `CExpressionPreprocessor`、`CExpressionUtils::PexprDedupChildren`、`CExpressionFactorizer`、`CGroupExpression::Matches` 和 `CMemo`。沿用规范化、约束推导、按输入顺序敏感性匹配、标量性质共享的职责。DuckDB 保留绑定树和向量执行，Memo 命中本身不抵扣执行工作。实施时复核实际参考版本及差异。
- 复用 [DuckDB CSE](../../src/optimizer/cse_optimizer.cpp)、[子计划查找](../../src/optimizer/common_subplan_optimizer.cpp)、[聚合槽](../../src/include/duckdb/execution/aggregate_plan.hpp)、[窗口去重](../../src/execution/physical_plan/plan_window.cpp)和 [Memo 布局](../../src/optimizer/cbo/memo.cpp)。[规则库存](rule_inventory.md) 38、41 缺 CBO 接入。原生 visitor 会直接改变树，须拆出只读分析和局部应用供两条路径消费。
- 参考 [Spark 条件分支分析](https://github.com/apache/spark/blob/master/sql/catalyst/src/main/scala/org/apache/spark/sql/catalyst/expressions/EquivalentExpressions.scala)和 [StarRocks 公共列与输出列分离](https://github.com/StarRocks/starrocks/blob/main/fe/fe-core/src/main/java/com/starrocks/sql/optimizer/operator/Projection.java)。仅借鉴语义和布局，来源及修改随切片登记。

## 共同合同与收敛

1. **相等、可共享、值得共享分开判断。** 用绑定后的 Hash 分桶，Equals 和类型、collation、函数 bind data、参数、列槽、相关深度及作用域复核。仅相同输入行集、选择向量和求值条件可共享。volatile、副作用、未证明安全的抛错、TRY/HAS_ERROR、短路、自由引用、NULL 扩展、相关和写入边界保守拒绝。保留列名、重复列、类型、顺序和错误行为。禁止按 SQL 字符串、哈希值或指针单独认等。
2. **限制搜索规模。** 以规范组、绑定布局、规则、阶段和实际依赖版本复用已有规则历史。每个原始求值域一次自底向上统计，自顶向下按消费次数选取，先扣除已共享父项消掉的子项引用。只提取剩余引用至少两次的非叶表达式，依赖按拓扑序分层。首批每域最多新增一个确定性组合，保留原方案。禁止从本次生成的辅助槽反向展开、反复提取或枚举所有子集。重复应用无新成员，合法依赖变化后可重算。
3. **有界进展。** 访问、比较、复制、生成与登记逐步消费已有 SearchBudget，沿用节点、深度、取消和内存限制。超限放弃未提交的可选候选，保证原始合法方案可用，取消及真实错误正常传播。归并、回滚、重绑后旧坐标与历史不得命中。零预算、局部耗尽、恢复和重入均测。已有完整搜索与原 300000 预算两种剪枝对照保留，禁提高预算、减计工作或删合法候选掩盖失败。
4. **物理一致。** 同一候选的实际计算、消费槽、类型和生命周期贯穿定价、资源准入、选中树和固定构造。生产一次、每次读取、重扫与额外内存分别计入。H=1 临时向量仅在本地批次和有效 owner 内复用。H>1 区分每分区重算、本地共享和跨 Exchange 传输、阻塞、复制及峰值，现阶段禁止越过未获证明的阶段边界，不宣称多机验收。

## 分步实施与退出条件

下列生产文件相对 `src/`，测试文件相对 `test/optimizer/` 或写全仓库路径。每步先用现有 Catch 或 SQL runner 得到目标行为的 RED，再改公共原语并验证 GREEN 和反例。新测试标签按 `[cbo_sharing_e1]` 至 `[cbo_sharing_e8]` 对应各步，SQL 放在 `test/optimizer/cbo/expression_sharing.test` 和 `common_subplan.test`。测试标签和文件是计划新增项。

首批用下列查询构造计划对照，测试时在独立内存库创建表。第一组输出比较多重集及类型。最后一组同时检查每组输出两次。另用零行、全 NULL、溢出、非法转换及各规则关闭的变体做反例。

```sql
CREATE TABLE t AS
SELECT i::VARCHAR AS s, (i%4)::INTEGER AS a, i::INTEGER AS b FROM range(100) r(i);
SELECT lower(s), length(lower(s)), a+b, b+a, a+0 FROM t;
SELECT sum(a*b), max(a*b+1), sum(a*b) FROM t;
SELECT sum(a*b), max(a*b), sum(a*b) FROM t;
SELECT a, sum(b) FROM t GROUP BY a
UNION ALL
SELECT a, sum(b) FROM t GROUP BY a;
```

在 `4d66dc0dc5a` 工作区用上述四条查询核对了示例。两种开关下各返回 110 行，多重集一致，最后一组 8 行且每组两次。这只确认输入与结果对照可用，E1–E8 仍待实施。

### E1　标量身份和求值安全

原生 CSE 已补齐 `COALESCE` 的短路边界。重复的后续参数只从仍需计算的行读取。旧版在本应返回 7 的行上提前转换了 `'bad'`，导致 SQL 报错。回归对照保留两组结果 `(7,7)`、`(12,13)`，并确认首个参数必须求值时仍传播转换错误。CBO 开关两侧的独立 SQL 对照结果一致。原生 CSE、探索闭包和晚到绑定共 22 项定向通过，零失败和跳过。E1 的身份、只读分析和预算验收继续开放。

原生 CSE 的身份匹配在原有表达式哈希和相等判断基础上校验各节点的完整类型。一般类型相等会忽略排序规则，旧版因此为带 `NOCASE` 与 `NFC` 的表达式分配同一计算槽。这也发生在外层返回类型相同、只有子树排序规则不同时。新用例验证这两类保留各自计算，同排序规则的对应查询仍共享一个槽。保留的聚合过滤条件也使用同一比较规则。计数遍历也改为读取只读算子和标量节点。Linux RelWithDebInfo 重建 8 个目标，执行 CSE、Memo 布局、规则和原生候选相关的 142 项定向测试，零失败和跳过。

冻结的投影及聚合现在可通过 `MemoExpressionHandle::AnalyzeCommonSubExpressions` 使用原生只读计数。结果按代表表达式的先序路径排序，拥有同一类的出现路径和输入列绑定，路径数就是引用次数。路径属于分析时的同一冻结算子，不能跨布局变更使用。分析先检查可见表达式深度，对树访问、哈希和比较计入生成预算。局部额度停止时丢弃尚未返回的结果，随后可用同一原始输入重试。分析会拒绝未验证的抛错、相关引用、参数、有副作用的表达式及隐藏的 lambda 函数体。回归验证了投影和聚合、预算停止后重试、只读性以及按深度拒绝。Linux RelWithDebInfo 重建 11 个目标，139 项定向及相邻测试通过，零失败和跳过。候选生成仍需按实际保留的父项扣减子项引用，并验证聚合过滤、列重绑和定价。

- [ ] 在 `test/optimizer/cbo_memo.cpp`、`cbo_rules.cpp` 验证同域绑定副本相等，换槽、同名异表、不同 bind data、collation、参数作用域、相关深度及哈希碰撞均不能误合并。对 `random()`、`nextval`、不被求值的错误分支、TRY、CASE、COALESCE、AND/OR、lambda、聚合 FILTER 分别验证求值次数或错误行为。
- [ ] 在 `optimizer/cse_optimizer.cpp` 及其头文件提取可复用的单算子分析，消费 `const LogicalOperator &`、输入布局和 checkpoint，返回按原表达式出现位置组织的等价类、依赖、可用域与引用次数。由 `optimizer/cbo/native_operator_view.cpp` 提供绑定与性质。保留原生 visitor，禁止缓存悬空表达式地址。以反例零错误共享、只读分析不改变输入、重复分析结果一致关闭。

### E2　同算子投影与聚合参数 CSE

投影及聚合的同算子共享规则已提供独立注册入口，产品搜索接入留到 E3。规则按外层表达式优先保留互不重叠的出现位置。若外层共享占用了某类的首次必求值位置，或该类剩余有效引用不足两处，就不为它另建计算槽。候选只复制当前算子，直接连接已有输入组，重绑上层表达式和按需透传的列，原组保留独立计算的表达式。新投影中的表达式均读取旧输入，可以在同一层求值。

同一冻结输入分别提取独立计划和共享计划，通过关闭优化器的正常执行入口执行。用 4,097 行测得普通投影和聚合参数的测试函数处理行数均为 8,194 → 4,097。嵌套重复为 16,388 → 8,194，候选只增加一个计算槽。三个对照保留列名、列类型、行数及全部返回值。关闭 `common_subexpressions` 时规则不登记候选，对原表达式和共享候选各重复应用也不增加候选。Linux RelWithDebInfo 重建 11 个目标，143 项定向及相邻回归通过，零失败和跳过。

非分组聚合按原生执行器的过滤槽身份识别重复 FILTER。分析验证每个重复 FILTER 与代表的完整类型和子节点顺序一致，证明失败时保留独立计划。候选将代表 FILTER 改写一次，再把同一表达式复制到原有共享用处。旧实现只改写第一个 FILTER，会把已有共享拆开，并在再次应用时登记另一个候选。

在 4,097 行的重复 FILTER 对照中，过滤掩码处理的行数保持 4,097，公共标量处理行数由 8,194 降至 4,097。普通聚合与 DISTINCT 聚合同时使用同一 FILTER 时也保留了原有掩码处理次数，且减少公共标量处理。空输入与全 NULL 的两套固定逻辑计划均返回预期 NULL，重应用没有新增候选。Linux RelWithDebInfo 定向和相邻测试 143 通过，零失败和跳过。

别名对照分别置换输入组的三个槽及输出组的四个槽，再从归并前的投影登记候选。独立和共享计划均按归并后的输出顺序返回相同类型和列值，覆盖同类型输入交换、异类型槽、NULL 及重复输出。再次应用共享规则不增加候选。

- [ ] 在 `test/optimizer/cbo_native_rules.cpp` 和上述 SQL 中复现前两例。用返回输入值的确定性测试函数替换 lower，按向量长度累加处理数，排除准备期调用。输入 4,097 个不同的非 NULL 平坦向量值时每个共享表达式处理 4,097 个值，原始独立方案处理 8,194 个。另测空输入、NULL、多批次、嵌套重复、别名换序及重复输出。
- [ ] 从 E1 结果在 `optimizer/cbo/native_rules.cpp` 注册局部规则，复用 `NativeCandidatePlan`、现有组和列重绑，生成分层 Projection 及上层引用，保留聚合 FILTER、DISTINCT、分组键和输出语义。按 `COMMON_SUBEXPRESSIONS` 开关控制。限同一 Projection 或 Aggregate 的合法求值域。能独立抽取并执行两种候选、父子重复无冗余辅助列、二次应用零新增后交 E3，未通过 E3 前不打开产品选择。

### E3　共享成本与实际计算一致

- 从同一 Memo 和固定扫描选择提取独立投影、计算投影加向量引用两种物理计划。对 4,097 行的 `sign(BIGINT)` 和长字符串 `lower(VARCHAR)` 验证两种计划逐行返回相同的类型和值。共享计算层的按行标量工作量为独立投影的一半。
- 混合投影的顶层列引用和定长常量现按批计价，计算表达式维持按行计价。候选预估与固定子选择后的定价使用同一个公式。在 4,097 行及一个透传列的对照中，独立投影的额外表达式工作量从 20,485 改为 16,391，计算投影从 12,291 改为 8,197，最上层三列引用合计 9 个单位。
- 固定执行在结果汇聚前按向量缓冲区身份统计两列计算结果。独立计划持有两份缓冲区，共享计划持有一份。两种函数的共享计划输出缓冲区峰值均为独立计划的一半，长字符串观测包含字符串堆。缓存的向量容量会按需分配，完整准入还需覆盖表达式内部临时向量、堆分配归属、并发及批次重叠。
- 同一对照扩展到 1 行时独立计划胜出，4,097 行时共享计划胜出。启用和禁用剪枝均选出同一表达式和总成本。此处验证输入规模和投影层级的取舍，宽结果及低内存下的排序仍由资源对照验收。
- 校准时从固定子选择的 `NativeStatisticsSnapshot` 读取输入，核对 `StringStats` 长度统计的来源和覆盖。长度估算供工作量比较，资源准入使用已证上界或运行时准入。沿用 `CostInput` 的内存重叠合同，以实际批次内的计算向量和堆所有权核对峰值。透传和重复引用按同一份数据所有权计量，同时保留各自的引用操作开销。
- `PipelineExecutor` 用 `BufferAllocator` 初始化原生投影输出缓存，缓存中的字符串向量按需用自身 allocator 创建堆。低内存对照先验证该分配路径的实际准入和释放，再覆盖替换缓冲区、暂存中间结果及多 worker。对 Unicode 转换单独核对输出扩张，输入字节估算只供工作量比较。
- 固定宽结果回放使用同一个扫描选择和 4,097 行各 1,034 字节的 ASCII 输入，关闭临时目录。结果汇聚处的两列向量分配峰值分别为 8,445,952 和 4,222,976 字节，分别对应独立计算和共享计算。以两者缓冲池观测峰值之间的 11,110,368 字节为执行上限，独立计算触发实际分配拒绝，共享计算完整返回。各次执行后缓冲池均回到 4,726,752 字节。直接执行器测试按客户端收尾语义清除中断，恢复预算后重放同一独立物理图。
- 投影计价将原生函数明确标注的等长 ASCII 实体结果接入 `CostDeferredMemory` 的条件部分。候选初估读取组统计，固定计价读取所选子计划的最大字符串长度，再按向量容量、arena 批次块增长和估算 worker 数计算。引用层沿用子选择的条件内存。紧预算对照用执行上限扣除已占用的缓冲池基线来表示计划可用空间，实际分配由 `BufferAllocator` 准入。其余字符串形态、路径替换及并发重叠仍需逐项复核。
- 单线程宽结果的条件内存与固定回放观察的输出缓冲区字节数相同。紧预算下，两种剪枝模式均选择共享计划，独立计划的估算越过可用预算并保留运行时准入资格。单行短串对照中，宽松预算选中 CPU 代价较低的独立计划，紧预算选中估算内存可容纳的共享计划。
- 原生 `ExpressionHeuristics` 已为过滤求值顺序和 `ProjectionPlacementOptimizer` 提供标量成本分类。后续复用其类型、运算和转换分类，以固定候选的批次数及实际字节量校准相对权重。过滤排序的未知函数权重服务于排序，CBO 的缺省工作量需用便宜和昂贵对照共同覆盖。
- 原生函数属性登记输入字节相关的工作，首批是 `lower` 和 `upper`。冻结投影只记录每次求值对应的直接输入列绑定。初估用组统计，固定计价按列映射读取已选孩子的 `StringStats`。长度取已知最短和最长的中点，只有最长时用最长，每 8 字节增加一个相对工作单位。长度未知以及输入为尚无长度证明的计算表达式时沿用标量节点计价。此项用于工作量比较，字符串堆和临时向量的资源准入另按所有权和生命周期验收。
- 单行对照固定 4 字节和 260 字节输入。为独立投影中的两次转换计入字节工作后，其额外工作量分别为 6 和 70。短串 `lower` 保留独立计划，长串 `lower` 和 `upper` 选择共享计划。4,097 行也按长短输入分别取价。全部对照比较实际结果和两种剪枝模式。
- 聚合沿用投影的字节工作量公式，从选定子计划按原始输入列坐标读取长度统计。原生 `AggregateExpressionSlots` 判定为已共享的参数及 FILTER，同步扣除重复标量节点和字节工作。无分组聚合的普通 FILTER 可共享，DISTINCT FILTER 在各自的去重输入中求值。分组聚合在投影槽复用相同 FILTER，DISTINCT 参数保留独立键位。
- 固定聚合用 65 行对照 4 字节和 260 字节输入，覆盖共享完整参数、普通与分组 FILTER、普通与 DISTINCT 的混合 FILTER、独立 DISTINCT 键、同一计算分别出现在参数和 FILTER。`lower` 的实际转换回调在一份和两份求值路径上分别处理 65 和 130 个值，长串比短串分别增加 2,080 和 4,160 个相对工作单位。全部对照核对了执行结果。

- [ ] 在 `test/optimizer/cbo_physical_candidates.cpp`、`cbo_physical_builder.cpp` 固定同一输入的独立和共享候选，验证计算、槽读取、投影、临时列峰值及工作量分项。完整聚合实参、FILTER 和 Window 已共享的部分只扣一次，DISTINCT 保留独立键要求。测轻量算术、昂贵字符串、宽结果、极小输入及低内存反例。
- [ ] 扩展 `optimizer/cbo/physical_candidate.cpp` 的 `ReusedAggregateExpressionWork` 及 `cost_model.cpp`，复用 `AggregateExpressionSlots` 和现有物理参数。与 Task 8 第 4 项共用计价。用固定候选重放证明昂贵重复计算可获益，便宜或超内存的共享可落选。原始路径、禁用和零预算均能独立执行，选择与合法成本排序一致，再接通正常 CBO 入口。

### E4　重复子计划与共享输入

**准入前置**　`Memo::MergeGroupRepresentatives` 比较求值出现身份。两个扫描变成一个生产者会改变出现次数，直接合并有被拒绝或误共享的风险。先在 `test/optimizer/cbo_memo.cpp` 证明普通合并仍拒绝少一次扫描。复用既有来源校验与候选原子登记流程，由规则提交原始出现到生产者及各消费位置的映射，Memo 按源、快照、参数、过滤、列映射、可重复性和消费者覆盖独立复核。禁止全局放松出现次数检查。缺少证明、重复消费位置、跨作用域、失效来源、伪造映射或无法证明同一可见数据时拒绝共享，原图与历史不变。

- [ ] 在 `test/optimizer/cbo_plan_selection.cpp`、`cbo_client.cpp` 对照 100 行、4 组、相同 GROUP BY 的 UNION ALL。强制固定两种合法候选，分别证明两次扫描聚合与一次生产两次读取，均返回 8 行且重复度一致。加入不同谓词、不同投影映射、不可复制绑定数据、DML CTE、相关作用域、递归、volatile 及已有显式 CTE 控制。
- [ ] 先完成 Task 8 第 3 项所需模式的成本、重扫、资源和构造合同。拆用 `optimizer/common_subplan_optimizer.cpp` 的规范化比较及最低公共祖先定位。由既有规则入口生成 `COMMON_SUBPLAN` 候选，首批限同一作用域、同一快照内对同一基表可重复的非相关聚合子树。每个原始公共祖先至多一份互不重叠组合，按节省的估算工作量降序、同成本按稳定出现顺序选择，禁止再次抽取生成的 producer/ref。消费者各自映射列，隔离生命周期。
- [ ] 比较独立、合法缓冲或物化模式，测消费者选择性不同、阻塞、提前停止、取消、重扫、内存不足与 spill。证明共享胜出和独立胜出各一例，低内存拒绝不丢原方案。登记与原生 41 项其余适用域的逐项差异，留在全族清单直到补齐或有经审定的语义排除。

### E5　有证明的等价规范化

- [ ] 在 `test/optimizer/cbo_rules.cpp` 按绑定函数和类型验证交换的正反例。先覆盖同型 INTEGER 纯列 `a+b` 与 `b+a`，配减法、隐式转换、重载、NULL、溢出、浮点重结合及 collation 控制。验证谓词公共因子和等值传递，禁止错误穿越外连接。
- [ ] 对照 GPORCA 输入顺序语义，复用 `optimizer/expression_rewriter.cpp`、`filter_combiner.cpp` 和 E1。仅在函数能力及类型证明下规范化匹配键，不全局改写 Equals，不生成双向交换规则。第二次规范化结果相同、负例保留原语义、正例实际共享才通过。

### E6　算子内临时槽

- [ ] 用 E2 的分层投影作对照，先测额外投影成本。仅对已证有代价的路径在 `execution/operator/projection/physical_projection.cpp` 和 `execution/physical_plan/native_physical_plan_builder.cpp` 复用原生 ExpressionExecutor，按依赖顺序算临时向量再算输出。比较两种布局的物理成本，构造时不改选。
- [ ] 在 `test/optimizer/cbo_physical_builder.cpp` 覆盖批次复用、字典/常量向量、字符串及嵌套值、并行局部状态、选择向量、取消与重置。证明槽不泄漏到下一批、输出 owner 有效、峰值准入一致。有收益才替换冗余路径。

### E7　跨算子计算位置

- [ ] 在 `test/optimizer/cbo_rules.cpp`、`cbo_cost_search.cpp` 先对相邻 Filter 与 Projection 重复的安全标量比较过滤前共享和过滤后重算，覆盖高低选择率、全过滤、异常和 NULL。复用 `ProjectionPlacementOptimizer` 的依赖与数据宽度分析，以及 `optimizer/cbo/native_filter_rules.cpp` 已有列生命周期和布局，按固定子选择计入临时列和行数。
- [ ] 首批只开放可证明输入行对应和求值域的相邻边。Join 放大、外连接补 NULL、Aggregate 换域、LIMIT、相关、Exchange 逐项作越界反例。Join 与 Aggregate 只在同一侧输入域另有实测收益及独立证明后扩展。错序或异常计数变化立即拒绝。

### E8　标量 Memo 深化

- [ ] 在 `test/optimizer/cbo_memo.cpp`、`cbo_search_engine.cpp` 度量重复标量匹配、性质派生、Memo 内存和规划 CPU。先用 E1 身份共享同域只读性质。若仍有独立标量替代搜索需求，在 `optimizer/cbo/memo.cpp` 比较独立 Scalar Group 与轻量表示。
- [ ] 小空间穷举比较候选、胜者与代价。归并、版本失效、回滚、阶段重试和取消无漏解或陈旧命中，搜索工作和峰值有界。无独立搜索收益时保留轻量表示并归档证据。

## 验收清单与停止规则

- [ ] **入口和语义**　每步在 `build/reldebug/test/unittest` 用 `--workers 1 --max-retries 0 --max-threads 2` 选对应标签、SQL 和相邻用例。覆盖 CBO 开/关、规则单独禁用、PREPARE/重绑、优化器禁用、验证投影及警告作为错误。复用 `test/sql/optimizer/cse_error_capture.test`、`cse_volatile_aggregate_filter.test`、`test/optimizer/common_subplan_projection_map.test` 和 `common_subplan_nonserializable.cpp`。核对真实入口、完整结果、列元数据、重复度、错误及副作用次数。禁用本规则仍保留原有独立聚合及窗口共享。
- [ ] **框架与资源**　固定抽取原始和共享候选，逐项核对成本输入、实际执行次数、结果、内存和取消后的释放。小空间对照按声明的候选域独立枚举，开关剪枝最优合法成本一致，重复饱和无新增、恢复后无缺项。失败后新查询可运行。候选被裁掉、落回其他入口、用例跳过和执行中断分别记录，均不能计通过。
- [ ] **性能与回退**　按[测量协议](baseline/protocol.md)冻结代码、程序、输入、设置、噪声和留出集。比较原始、共享固定图与真实选中图，分别记规划工作/CPU、函数处理数、扫描、临时列字节、峰值、spill 和端到端时间。正例有可重复的工作量或资源收益且无超噪声墙钟回退，或平衡 ABBA 有超噪声墙钟收益且资源增量可解释、硬限额满足。无重复、便宜表达式、高选择性、宽列和留出对照不得出现可归因超噪声回退。用 `disabled_optimizers` 中的 `common_subexpressions` 或 `common_subplan` 分别撤回新增候选，验证各自的原始路径，不改变默认 CBO 设置。
- [ ] **关闭**　E1–E5 每项交付上述限定域能力与证据。E6–E8 分别做有界对照，收益成立则实现并验收，严格同口径证伪可记录不采纳的范围和理由。噪声内无结论、仅一种原型失败、未修复回退或仍有已证收益缺口均保持开放。新增域要单列证据与边界，禁止无限扩大当前验收集。替代路径通过时同步删除废弃实现、接口及构建引用，逐项回填源码/运行身份、命令、通过/失败/跳过、实测和提交。以上全部结清才关闭 A5.6，原全族、A6、A7 的独立门照旧。
