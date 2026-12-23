# S0：DuckDB 原生物理能力清单

本清单依据当前工作区源码做静态审计，服务于 [design.md](../design.md) 的原生 logical → `PhysicalPlan` 边界及 [implementation_plan.md](../history/implementation_plan.md) 的 S0/S4/S5。GPORCA 只提供 Memo、任务调度和上下文搜索机制参考；算子、Catalog、函数绑定、统计、合法性和最终构造均以 DuckDB 为准。未使用 yihudb 的 translator 或外围执行假设。

**证据状态：源码已审计；新 CBO implementation 尚未实现。本清单不提供运行通过结论；S0 实际构建、定向测试与测量范围见 [S0 验收](../acceptance/s0_baseline.md)。** 下文的“现有”表示代码路径存在，不表示所有类型/设置组合已验证。“迁移阶段”是工作归属，不是完成状态。

> 2026-12-05 主线增量：当前为 **68 分派/55 个 plan 文件**，新增 `LOGICAL_TOP_KEY_FILTER` / `plan_top_key_filter.cpp`。下文 67/54 是原 S0 基线，所有运行结论仍受各检查点源码身份约束。

## 1. 范围与可复核计数

入口为 [physical_plan_generator.cpp](../../../src/execution/physical_plan_generator.cpp) 的 `CreatePlanInternal`。静态枚举得到 **67 个 `LogicalOperatorType` case**：63 个进入原生构造或扩展回调，4 个是明确拒绝路径；`src/execution/physical_plan/` 下共有 **54 个 `plan_*.cpp`**，本清单全部分配到下面的算子族。63 不是独立物理算法数：多种逻辑类型共享重载，单个重载也会生成多节点子图。

可在仓库根目录执行下列只读 Python 核查；它不写文件、不启动数据库：

```python
from pathlib import Path
import re

source = Path("src/execution/physical_plan_generator.cpp").read_text(encoding="utf-8")
dispatch = source[source.index("CreatePlanInternal(LogicalOperator &op)"):]
cases = re.findall(r"case LogicalOperatorType::(\w+):", dispatch)
files = sorted(Path("src/execution/physical_plan").glob("plan_*.cpp"))
print("dispatch cases:", len(cases), "plan files:", len(files))
print("\n".join(cases))
for path in files:
    text = path.read_text(encoding="utf-8")
    print(path.name, sorted(set(re.findall(r"Make<(\w+)>", text))))
```

这只验证清单边界和构造名，不能替代分支条件审查、回调审计或执行测试。下文逻辑类型省略统一的 `LOGICAL_` 前缀，拒绝项保留完整名字以便检查 mandatory lowering。

## 2. 进入所有物理构造前必须保留的合同

来源：[生成器及生命周期](../../../src/include/duckdb/execution/physical_plan_generator.hpp)、[类型/绑定解析与包装](../../../src/execution/physical_plan_generator.cpp)、[PhysicalOperator](../../../src/include/duckdb/execution/physical_operator.hpp)。

| 原生行为 | 新 CBO / builder 的约束 |
| --- | --- |
| `ResolveAndPlan` 先 `ResolveOperatorTypes`，再 `ColumnBindingResolver`，再 `PlanInternal` | Memo 中保存语义列身份；胜者抽取时按实际子布局解析引用。不能在一个候选上消耗表达式/bind data 后复用到另一个候选。 |
| `PlanInternal` 估计基数、设置 root 和 root 的估计行数 | `BestPlan` 的估计、物理方向、输出布局必须一致；最终构造不重新运行算法选择。 |
| `PhysicalPlan::Make` 在同一 Arena 中构造，记录全部节点以执行析构 | 候选保存实现标识/稳定参数/child context；不可把已构造的执行对象当 Memo payload。辅助投影、CTE source 和动作子图同样归属该计划。 |
| `Plan` 对 root 调用 `Verify`；`PlanInternal` 按 `debug_verify_vector` 增加适用的 `PhysicalVerifyVector` | 新入口保留这两类校验；DICTIONARY_EXPRESSION/VARIANT_VECTOR/SHREDDED_VECTOR 分别有现有排除条件，不能一律包裹。 |
| `CreatePlan` 在消耗逻辑节点前调用 `ClassifyLogicalOperatorRepeatability`，将非 repeatable 结果加入集合 | 必须保留非确定表达式、动态过滤、采样、副作用及递归迭代复用边界。普通“可重扫”布尔值不足以代替此合同。 |
| 生成器持有 dependencies、CTE 表/交换/扫描、递归 planning info、delim index、递归深度 | 保留查询级原生构造 facade；这些不是可跨查询缓存的元数据，也不是独立 Catalog。 |

repeatability 的具体分类在 [logical_operator_repeatability.cpp](../../../src/planner/logical_operator_repeatability.cpp)：先检查 `HasSideEffects`，再按算子及表达式稳定性分类；GET 的动态过滤或非 repeatable sample 使其不可复用；LIMIT/TopN、delim、递归、位置连接及命令等保守归为不可复用。不能从算子名称推定重复执行等价。

### 2.1 属性词汇及执行事实

下列 required/derived 是新框架须登记的合同，**当前生成器没有统一的属性求解接口**。应把现有判据提取为只读能力查询，再由已选参数驱动构造。

| 属性 | 目前有证据的能力 | required / derived 的使用边界 |
| --- | --- | --- |
| 列、类型、collation、NULL/重复行语义 | 所有构造器依赖实际子 types、bound reference、projection map；集合与递归还规范化 collation | 每个 child request 写清所需列及位置映射；derived 写实际输出布局。估计 NULL 缺失不能变成非 NULL 语义。 |
| 排序与插入序 | `SourceOrder`/`OperatorOrder`、`OrderPreservationRecursive`、`PreserveInsertionOrder`；ORDER/TopN source 是 FIXED_ORDER，普通 join 和 hash/perfect aggregate 不提供顺序 | SQL key 的 ASC/DESC、NULLS FIRST/LAST 和 collation 单独建模。INSERTION_ORDER/FIXED_ORDER 枚举本身没有提供完整 SQL key。范围连接内部排序不自动满足父 ORDER BY。 |
| 批次/本地分区 | `UseBatchIndex` 要求多线程且 `AllSourcesSupportBatchIndex`；表函数可提供 `get_partition_info` | batch index 是有序并行执行协议，不是 SQL 排序键或多机 partition identity。`SINGLE_VALUE_PARTITIONS` 是原生表函数能力；仅按已证明的列映射透传。 |
| 阻塞、并行、内存与 spill | 各节点 `IsSink`/`IsSource`/`Parallel*` 及状态实现；hash join 有 external/repartition/probe-spill 路径 | 每实现分别登记，不从“sink/source”推定所有状态都可 spill，也不能将本地线程当 hosts。成本含并发存活状态、行宽和内存预算。 |
| 重扫、相关性、物化 | repeatability 分类、CTE 状态、delim、递归 working/recurring 集合 | 区分重新执行表达式、读取同一物化结果、读取当前递归快照；不能对 volatile、动作源或依赖迭代的扫描任意插入重用。 |
| 拓扑/分布 | 此清单只有单机物理执行能力；materialized CTE exchange 是本进程 pipeline exchange | H=1 时只注册本地能力。网络 Exchange、remote scan、distributed aggregation/enforcer 均未在此处验证，不输出给产品 Executor。 |

原生顺序/批次决策见 [plan_insert.cpp](../../../src/execution/physical_plan/plan_insert.cpp)：`FIXED_ORDER` 总保留，`NO_ORDER` 不保留，`INSERTION_ORDER` 取 `preserve_insertion_order`；CTE 的顺序递归跳过 materialization child。`UseBatchIndex` 在线程数为 1 时返回 false，这个“无收益”门与 source 不支持 batch index 的能力门须分别记录。

### 2.2 每类实现的 child request 与执行形态

这是从构造/执行接口提取的最小要求，后续需写入统一属性接口，并经测试确认；不额外声称重扫或 spill。

| 实现族 | child required / derived | 已观察到的执行能力及资源项 |
| --- | --- | --- |
| Scan / table-in-out | source 无 child；table-in-out child 满足 input types、列映射和 projected input | 原生函数决定并行、源序、partition/batch 能力；bind/init 与每次执行资源不可混入 Memo |
| Filter / Projection / Unnest / Pivot / SecureView | 读取表达式所需列和类型；顺序/分区若可透传须重映射；Unnest/Pivot 不继承输入唯一性 | 保留表达式稳定性、屏障与实际输出 cardinality；不能仅以父 required columns 裁剪全部 child |
| Hash / NestedLoop / Blockwise / CrossProduct | 左右条件/输出所需列；当前构造不要求孩子预排序 | RHS build/materialization 与 probe 流不同；hash、NLJ、blockwise 不能共用一个状态宽度/内存模型；hash 的 external 路径见 [physical_hash_join.cpp](../../../src/execution/operator/join/physical_hash_join.cpp) |
| IEJoin / PiecewiseMerge / AsOfJoin | 比较键、payload、原生 join 类型；不从 plan_ 入口要求 children 已按 key 排序 | 范围/ASOF 实现内部组织排序/物化；内部顺序不登记为父可用 SQL order；按各自真实状态估价 |
| Hash / Perfect / Ungrouped aggregate | group、aggregate children、filter 与 sorted-aggregate 绑定所需列；不要求通用 child presort | grouped 可能有预投影；hash source/sink 并行，perfect sink 并行但不能据此宣称 source 并行；function combine/destructor 决定状态行为 |
| Partitioned aggregate/window/ASOF | 精确的 SINGLE_VALUE_PARTITIONS 列身份及允许透传路径 | 原生表函数分区能力不满足时不能用无运行时的“分区 enforcer”代替 |
| Order / TopN / Limit | Order/TopN 输入可无序，自己建立指定 key 次序；保序 LIMIT 的 child/source 必须提供适用顺序和 batch 协议 | ORDER/TopN 阻塞 sink/source；LIMIT 区分 materializing batch/percentage 与早停 streaming；估价含 limit+offset 及每线程暂存 |
| Window | blocking 实现自己处理窗口键；streaming/分区实现要求各自能力门；输出恢复映射 | source 数、frame、窗口函数 callbacks、共享排序组及 column append 都影响计划；不能只按 window 表达式数计价 |
| CTE / delim / recursive / merge action | 有 scope 的 producer/consumer 引用、迭代快照、动作输入及完成合同 | 是共享执行图或分阶段执行，不是任意 child Tree；状态与 consumer 注册只在最终构造发生 |
| DML / COPY / fixed commands | 原生 row-id/constraints/returning/defaults，以及具体 sink 的保序/batch 要求 | Catalog/函数回调声明能力；固定命令有副作用，不能执行以探测成本；输入优化仍使用同一框架 |

各类实际 `Parallel*`/`SourceOrder` 声明见 [join](../../../src/include/duckdb/execution/operator/join/)、[aggregate](../../../src/include/duckdb/execution/operator/aggregate/)、[order](../../../src/include/duckdb/execution/operator/order/) 和 [helper](../../../src/include/duckdb/execution/operator/helper/) 头文件。未逐实现核实的 spill、可重放、稳定排序及全局分布字段保持 unknown/unsupported，不通过缺省值推定能力。

## 3. 查询算子：所有分派的归属

表中“固定”允许删除恒等节点或插入语义必需辅助节点，不意味着可以绕开 CBO 主边界。S4 仅接有限闭环；其余 S5 全覆盖前仍是未迁移。

| 逻辑类型 | 原生实现与选择入口 | 合法性、统计/设置与构造要点 | 属性与迁移归属 |
| --- | --- | --- | --- |
| GET | [plan_get.cpp](../../../src/execution/physical_plan/plan_get.cpp)：`PhysicalTableScan`；有 table child 时 `PhysicalTableInOutFunction`；必要 cast/filter/projection | 表函数 flags、bind data、column IDs/projection IDs、virtual columns、filters、dynamic filters、依赖回调；见 §4 | 输出布局/源顺序/分区/batch index 均来自具体函数；普通 scan S4，表函数完整覆盖 S5 |
| PROJECTION | [plan_projection.cpp](../../../src/execution/physical_plan/plan_projection.cpp)：`PhysicalProjection` 或 child | 只有列数相同、逐位置 bound ref、包含 collation 的类型相同才删除；不可投递 window/aggregate 表达式 | 列映射及稳定性；一般顺序沿 child，SQL keys 必须映射；S4 |
| FILTER | [plan_filter.cpp](../../../src/execution/physical_plan/plan_filter.cpp)：非空谓词建 `PhysicalFilter`，空谓词沿 child；projection map 另建投影 | 输出投影和谓词读取列不同，不能提前裁掉谓词列 | 过滤不创造顺序/分区；保持映射与表达式求值语义；S4 |
| EMPTY_RESULT | [plan_empty_result.cpp](../../../src/execution/physical_plan/plan_empty_result.cpp)：`PhysicalEmptyResult` | 零 child、保留类型；空结果替换的副作用合法性由上游保证 | 固定零行实现；S4 可作为保底叶子，全面语义 S5 |
| DUMMY_SCAN | [plan_dummy_scan.cpp](../../../src/execution/physical_plan/plan_dummy_scan.cpp)：`PhysicalDummyScan` | 零 child；单行 dummy 语义 | 固定；S4 |
| CHUNK_GET | [plan_column_data_get.cpp](../../../src/execution/physical_plan/plan_column_data_get.cpp)：`PhysicalColumnDataScan` | 必须持有 collection，传 column IDs，移动 collection 所有权 | 固定已物化数据；S5 |
| EXPRESSION_GET | [plan_expression_get.cpp](../../../src/execution/physical_plan/plan_expression_get.cpp)：`PhysicalExpressionScan`；`IsFoldable` 时在规划期求值为 column collection scan | 只有现有 foldable 门通过才提前求值；含子查询/参数等不可一律折叠，诊断不得为每候选重复执行表达式 | 固定/常量物化候选须分离求值时机；S5 |
| AGGREGATE_AND_GROUP_BY | [plan_aggregate.cpp](../../../src/execution/physical_plan/plan_aggregate.cpp)：Ungrouped / Partitioned / PerfectHash / HashAggregate，预投影与 sorted-aggregate 绑定 | 函数 callbacks、grouping sets/functions、DISTINCT、min/max 与 NULL stats；详见 §6 | 一类已有聚合变换及可行实现 S4；全部函数/分组组合 S5 |
| DISTINCT | [plan_distinct.cpp](../../../src/execution/physical_plan/plan_distinct.cpp)：HashAggregate + 必要 FIRST/ordered aggregate/恢复投影 | DISTINCT targets 成组；非 group 输出用 FIRST；`enable_optimizer` 控制 `OrderedAggregateOptimizer::Apply`；再调用 `ExtractAggregateExpressions` | 不保证有序输出；DISTINCT ON 取值与排序绑定不可丢失；S5；LIMIT 组合见 §7 |
| WINDOW | [plan_window.cpp](../../../src/execution/physical_plan/plan_window.cpp)：Window / StreamingWindow / 分区 Window / scalar-window 投影 | frame/UCC 分析、函数 can-stream/bounds callback、源数、partition info、enable_optimizer、volatile 去重门；详见 §7 | 内部 window order 不自动等于结果 ORDER BY；S5 |
| UNNEST | [plan_unnest.cpp](../../../src/execution/physical_plan/plan_unnest.cpp)：`PhysicalUnnest` | 一个 child，移动 unnest expressions；嵌套类型/空与 NULL 语义属于原生执行 | 固定，不能宣称保留展开前唯一性或行数；S5 |
| ORDER_BY | [plan_order.cpp](../../../src/execution/physical_plan/plan_order.cpp)：`PhysicalOrder`；orders 为空沿 child | key 顺序、NULL 方向、类型/collation 和 projection map | 真正排序实现/enforcer；有并行 sink/source，输出 FIXED_ORDER；S4 |
| TOP_N | [plan_top_n.cpp](../../../src/execution/physical_plan/plan_top_n.cpp)：`PhysicalTopN` | 已有 logical TopN 的 orders/limit/offset/dynamic_filter 原样转入；此处不比较 ORDER+LIMIT | TopN 与排序+LIMIT 的竞争须在逻辑/implementation 中显式建模；输出 FIXED_ORDER；完整TopN竞争S5（S4提供ORDER+LIMIT闭环） |
| LIMIT | [plan_limit.cpp](../../../src/execution/physical_plan/plan_limit.cpp)：LimitPercent / batch Limit / parallel或serial StreamingLimit；可能 LimitedDistinct | constant/expression/percentage、保序、batch index、阈值、offset 警告；详见 §7 | 早停与顺序依赖，不能把所有 LIMIT 当可任意并行；S4 基本形式，完整 S5 |
| SAMPLE | [plan_sample.cpp](../../../src/execution/physical_plan/plan_sample.cpp)：ReservoirSample / StreamingSample；SYSTEM 行数还加 Limit/StreamingLimit | method、percentage、seed、child rows，非指定 seed 从 RandomEngine 取一次；详见 §7 | 原生随机/重复执行合同，估计行数参与 SYSTEM rate，不能当纯成本字段；S5 |
| ANY_JOIN | [plan_any_join.cpp](../../../src/execution/physical_plan/plan_any_join.cpp)：BlockwiseNLJoin + 必要恢复投影 | 两 child/condition；blockwise 构造断言排除 MARK/SINGLE，不能作为所有连接类型通用兜底 | 完整谓词、全 child layout；S5 |
| COMPARISON_JOIN | [plan_comparison_join.cpp](../../../src/execution/physical_plan/plan_comparison_join.cpp)：RecursiveCTEKeyJoin / CrossProduct / HashJoin / IEJoin / PiecewiseMergeJoin / NestedLoopJoin / BlockwiseNLJoin | 比较类型、join type、投影、递归上下文、阈值；详见 §5 | 合法 inner comparison 子集 S4；完整 join 族及特殊实现 S5 |
| ASOF_JOIN | [plan_asof_join.cpp](../../../src/execution/physical_plan/plan_asof_join.cpp)：AsOfJoin / loop+window+aggregate+projection / debug window+IEJoin | 一个范围主条件与等值分区条件；arbitrary predicate 和支持矩阵；详见 §5 | 多节点实现及 input mapping 属候选；S5 |
| DELIM_JOIN | [plan_delim_join.cpp](../../../src/execution/physical_plan/plan_delim_join.cpp)：底层 comparison join + HashAggregate + Left/RightDelimJoin | 收集 delim side scans，分配 delim index；无 scans 沿底层 join；有 scans 按 `delim_flipped` 选择包装 | 去相关构造上下文；不是可自由交换的普通 join；S5 |
| DELIM_GET | [plan_delim_get.cpp](../../../src/execution/physical_plan/plan_delim_get.cpp)：`PhysicalColumnDataScan(DELIM_SCAN)` | 先创建无 owned collection 的占位 scan，delim join 后关联 | 固定相关数据源，须配对上下文；S5 |
| CROSS_PRODUCT | [plan_cross_product.cpp](../../../src/execution/physical_plan/plan_cross_product.cpp)：`PhysicalCrossProduct` | 两 child，构造器本身不做重排/方向搜索 | 与父投影/输入方向合并计价；不提供 SQL 排序；S4/S5 |
| POSITIONAL_JOIN | [plan_positional_join.cpp](../../../src/execution/physical_plan/plan_positional_join.cpp)：PositionalScan 或 PositionalJoin | 两边根均为 TABLE_SCAN/POSITIONAL_SCAN 才直接组合 scan，否则用通用位置 join | 输入位置是语义，不能套关系 join 交换/结合；S5 |
| UNION | [plan_set_operation.cpp](../../../src/execution/physical_plan/plan_set_operation.cpp)：PhysicalUnion；非 ALL 再 HashAggregate | 检查所有 child 物理 types 一致；`allow_out_of_order` 属原生参数 | 多 child、bag/distinct、输入次序；S5 |
| EXCEPT、INTERSECT | 同上：HashJoin(ANTI/SEMI)；ALL 时两边 Window(row_number)+附加比较+投影；非 ALL 再 HashAggregate | 比较用 NOT DISTINCT FROM；collation 由 comparison types/两 child 推导，末尾 correlated columns 按原始语义比较 | NULL、重复行数、辅助列恢复不可省略；S5 |
| MATERIALIZED_CTE | [plan_cte.cpp](../../../src/execution/physical_plan/plan_cte.cpp)：PhysicalCTE，含 collection 和可选 PipelineBroadcastExchange | 按递归深度/子树递归、副作用、保序/batch index 选构造参数；详见 §8 | CTE body 与 consumer DAG、完成语义；S5 |
| RECURSIVE_CTE、CTE_REF | [plan_recursive_cte.cpp](../../../src/execution/physical_plan/plan_recursive_cte.cpp)：RecursiveCTE、ColumnDataScan、RecursiveCTEStateScan、CTEConsumerSource | 递归 modes、USING KEY 聚合/collation、注册/回填上下文；详见 §8 | 工作集/累积集/冻结状态视图不同；S5 |
| PIVOT | [plan_pivot.cpp](../../../src/execution/physical_plan/plan_pivot.cpp)：`PhysicalPivot` | 一个 child，bound pivot/type payload 被移动 | 固定实现，不引入 ORCA pivot 语义；S5 |
| SECURE_VIEW | [plan_secure_view.cpp](../../../src/execution/physical_plan/plan_secure_view.cpp)：`PhysicalSecureView` | 保留 view name、pushed filters 及 child；原生安全屏障的合法性不能由成本决定 | 固定屏障实现；S5，统计/规则侧同样保留屏障 |

## 4. GET 与访问路径：构造选择和运行时选择分开

`plan_get.cpp` 中没有独立“顺序扫描 vs 索引扫描”的成本枚举。普通 GET 构造 `PhysicalTableScan`，扫描由表函数实现；本地表的 [table_scan.cpp](../../../src/function/table/table_scan.cpp) 在 **`TableScanInitGlobal`** 决定是否用 ART。其门为：存在 filters；没有指定 partitions；没有 scan sample；当前仅一个 filter；存在能绑定、类型匹配的 ART，并且 `TryScanIndex` 在 `max(index_scan_max_count, total_rows * index_scan_percentage)` 的 row-id 上限内成功。否则仍用原生顺序表扫描。阈值是访问路径收益/开销策略，sample 与 partition 不兼容则是现有能力门。

因此 S4 可以先注册“原生自适应表扫描”候选并将内部选择列为执行策略；不能把它解释成 CBO 已选定并锁定 ART。若以后将 ART/seq 作为独立竞争候选，必须增加可固定路径的原生合同和执行断言，避免最终实例化或初始化阶段再次重选。索引元数据及 row-id/vacuum 锁仍来自当前 DuckDB Catalog/事务；不建立第二份 MD。

GET 还有以下构造义务：

- table-in-out child 通过 `ResolveAndPlan` 重新解析类型/引用；按 `input_table_types` 插入必要 cast，保留 `projected_input`、TABLE 参数标记和 ordinality 输出位置。新构造服务须审计该嵌套入口的 Arena/root 归属，不能直接把它当普通 child 的 `CreatePlan`。
- 普通表函数 dependency callback 写入 `LogicalDependencyList`。无 child 时禁止 `projected_input`；不支持 projection pushdown 的函数输出全 base columns，再按需投影，virtual column 要求 projection pushdown。
- `supports_pushdown_type` 拒绝的 filter 重新构造成 scan 上的 `PhysicalFilter`；若 filter 需额外列，暂增 scan projection，再在上层裁掉。映射分别处理全列、column IDs 和 projection IDs 三种布局。保留 multi-column filters 的原生复制。
- 表函数 bind data 不保证可序列化/可任意 Copy；读取 partition、统计与构造消费须分离。不得为收集“精确成本”运行表函数。

## 5. Join 实现适用性与策略门

### 5.1 普通 comparison join

以下为 `PlanComparisonJoin` 的现有优先序，并非统一最小成本排序。所有候选都必须保留 residual predicates、NULL 语义、join type、mark types、filter pushdown 和实际输出映射。

| 实现 | 现有必要条件/能力门 | 现有策略门及新框架处理 |
| --- | --- | --- |
| RecursiveCTEKeyJoin | INNER，恰有一侧是直接 RecursiveCTEStateScan；非空条件且不多于 key 数；全部是 `=` 或 NOT DISTINCT FROM；每条件匹配规范化的 state key 与 probe reference，同类型、key 不重复、key 非 nested；完整或部分 key | 在普通 hash 分支前选中；部分 key 注册索引 spec，collation normalizer 与 hash key types 必须一致。不是适用于任意递归子树的 index join。S5 独立候选及冻结状态合同。 |
| CrossProduct | conditions 为空 | 当前直接构造；新实现仍须由上游证明该 logical/join type 的空条件语义合法，不能以此发明 outer cross 规则。 |
| HashJoin | `HasEquality`，即原生 equality 判据成立；其余 residual 可随 join 保存 | 默认遇 equality 即选 hash；只有 `prefer_range_joins && can_iejoin` 跳过。CBO 可对共同合法实现计价，不能把“默认优先”当 hash 唯一合法性。 |
| IEJoin | 至少两个范围条件；`recursive_cte_tables.empty()`；RIGHT_SEMI/RIGHT_ANTI 关闭 | 小于 `nested_loop_join_threshold` 任一边时关；可 merge 且任一边小于 `merge_join_threshold` 时关。递归上下文禁用是当前执行能力限制；基数阈值是经验策略，不是 SQL 语义。 |
| PiecewiseMergeJoin | 至少一个范围条件；SEMI/ANTI/MARK/RIGHT_SEMI/RIGHT_ANTI 要求 conditions 总数为 1 | 小输入阈值关闭；全 child layout，需恢复 pruning projection。**这是范围连接，不是通用的有序等值 merge join，也没有在此利用任意父 required order 的合同。** |
| NestedLoopJoin | `PhysicalNestedLoopJoin::IsSupported`；MARK 返回 true；RIGHT_SEMI 仅单个 comparison；一般路径排除 STRUCT/LIST/ARRAY comparison；至少一个 comparison；SEMI/ANTI 仅一个 comparison | 当前前面算法未选中才用；IsSupported 是原生能力谓词，不能扩展为所有类型/任意条件可用。仅 MARK 原生应用左 projection map，其他需恢复投影。 |
| BlockwiseNLJoin | 前面算法不适用后，条件合成一个表达式，右引用加左侧宽度；原生构造断言不支持 MARK/SINGLE | 全 child layout；可支持任意表达式不等于可支持任意 join type。不能注册为所有查询的无条件可行 incumbent。 |

`HasEquality`/比较分类沿用 [logical_comparison_join.cpp](../../../src/planner/operator/logical_comparison_join.cpp) 和原生条件模型，不另造 ORCA 类型表。build/probe 方向由所选原生树及布局决定；新搜索若交换输入，必须连同 join type、比较方向、mark 与 projection maps 一起变换并重估，不能在最终工厂默默翻转。

还必须与执行实现相交验证，不能只复制 planner 的 `can_*` 变量：[IEJoin](../../../src/execution/operator/join/physical_iejoin.cpp) 构造前两个排序条件只接受四种范围比较，执行 switch 接受 INNER/LEFT/RIGHT/OUTER/SEMI/ANTI/MARK；[PWMJ](../../../src/execution/operator/join/physical_piecewise_merge_join.cpp) 不接受等值作为 merge 比较，允许范围以及适用的尾部 `<>`/DISTINCT FROM，执行 switch 另支持 RIGHT_SEMI。当前 planner 对 RIGHT_ANTI 没有彻底关闭 PWMJ，但该执行 switch 未列 RIGHT_ANTI；此处只记录静态不一致，尚未运行复现或证明上游排除了该输入，**不登记 RIGHT_ANTI+PWMJ 为已验证能力**。S5 需给出原生 lowering/能力门或明确错误的证据。IEJoin 的 `BuildPipelines` 还明确拒绝递归 CTE，与 planner 的保守禁用分开登记。

`ExtractPrunedJoinProjection`/`RestorePrunedJoinProjection` 会暂扩全布局、清理 identity map、在上层增加恢复投影，最后恢复逻辑 types。成本须覆盖临时宽度、行存 payload 和恢复投影；最终逻辑诊断不能残留实现辅助类型。IEJoin 自行应用双侧 projection maps；NLJ/PWMJ/blockwise 的能力不同，不能共用一个“supports projection”布尔值。

### 5.2 ASOF 与 delim

ASOF 的 [ValidateAsOfConditions](../../../src/execution/physical_plan/plan_asof_join.cpp) 识别等值/NOT DISTINCT 分区键和一个 `<`/`<=`/`>`/`>=` 范围条件；有 arbitrary predicate 的 SEMI/ANTI/MARK 先走普通 comparison join。其余有 predicate 的情形必须使用可支持的 loop 组合，失败明确抛不支持，不能丢 predicate 后用 sorted AsOfJoin。

loop 候选把 probe 加 streaming row_number 合成唯一 key，反转 NLJ，再用 FIRST 和 `arg_min_null`/`arg_max_null` 聚合选最佳匹配，最后投影恢复输出。合法性包括反转后 join type、NLJ 能力、所需内建 aggregate 能查到/能绑定且参数仍是 references；cast/collation 引入非 ref 时不能强行构造。`asof_loop_join_threshold`（且左基数确已估计）是小 probe 的策略门；predicate 要求是能力门。

普通 `PhysicalAsOfJoin` 可利用双侧 `HasSingleValuePartitions`；一侧失败就清空两侧信息。它输出完整左布局，pruning map 通过外部投影恢复。`debug_asof_iejoin` 的另一实现是右侧 LEAD window 生成区间终点 + IEJoin；依赖该类型的正负 infinity，属于 debug 实现，不能直接升级为所有类型的产品候选。

[PhysicalAsOfJoin](../../../src/execution/operator/join/physical_asof_join.cpp) 的执行 switch 支持 INNER/LEFT/RIGHT/OUTER/SEMI/ANTI/MARK，`BuildPipelines` 明确拒绝递归 CTE。该上下文限制不能由较低成本或已有 `PlanAsOfJoin` 构造入口绕过；递归内若尝试其他 ASOF 组合实现，也必须单独证明其能力和语义。

delim 先生成底层 comparison join，再按翻转方向收集/编号 DELIM_SCAN；重复消除数据通过 HashAggregate 提供给 Left/RightDelimJoin。关联列必须是 bound refs。扫描、distinct、底层 join 和 wrapper 的数据/生命周期是一组原生构造约束，不可各自选择后失配；projection wrapper 与 delim side 收集也须联测。

## 6. 聚合能力与统计门

`ExtractAggregateExpressions` 先绑定 sorted aggregates，再将 group/aggregate children 以及适用 filters 转成预投影引用。可共享的非 DISTINCT 参数和 filters 用 expression map 复用，但 volatile 不去重；DISTINCT 参数保留专属列。Ungrouped 的非 volatile filter 可留在聚合器内，只投影所读列。这些会改变行宽、求值次数和成本，必须进入候选描述/最终化合同。

| 实现 | 原生适用性 | 统计、策略及属性 |
| --- | --- | --- |
| UngroupedAggregate | groups 为空且 grouping sets 至多一个 | 独立无组实现；不能把 NULL/空输入的聚合结果改成无输出。函数状态与 DISTINCT 保留；不因缺 cluster-update callback 改成虚构路径。 |
| PartitionedAggregate | 所有 aggregate 有 cluster-update callback；无 DISTINCT；grouping sets 至多一个且无 grouping functions；`HasSingleValuePartitions` 成功 | groups 必须 bound refs；只穿过 FILTER/直接 ref PROJECTION 到 TABLE_SCAN，映射到 base columns，表函数 `get_partition_info` 返回 SINGLE_VALUE_PARTITIONS。不是按 GROUP BY 任意 repartition 的执行器；不能通过虚拟 Exchange“补齐”这个能力。 |
| PerfectHashAggregate | 整数内部类型 INT/UINT 8/16/32/64；无 DISTINCT，所有 aggregate 有 combine 和 get-state-type callback，且无 state destructor；grouping sets 至多一个且无 grouping functions | group min/max 必须存在且有效；8/16 位缺统计可构造类型全范围。差值可转 uint64 且小于 INT32_MAX，range+2 为 NULL/索引空间，合计 bits 不超过 `perfect_ht_threshold`。通常还要求固定状态布局、无状态 export/import；单参数 min/max/approx_count_distinct 的非 LIST 布局有原生专用例外，sorted aggregate 缓冲不属于此例外。类型/编码/状态边界是能力约束，bits 阈值兼有空间/收益策略，不能在未改变执行实现前任意放宽。 |
| HashAggregate | 一般分组保底，保留 grouping sets/functions、DISTINCT 等原生参数 | group stats 决定 `TupleDataValidityType`，缺统计保守允许 NULL；有并行 sink/source 且 SourceOrder=NO_ORDER。其 radix/临时内存实现由原生执行层负责，不能把 hash/perfect/partitioned 都声称为同一 spill 能力。 |

现有顺序是 ungrouped → partitioned → perfect → hash，**不是四者对所有输入同时合法**。新 CBO 从共同合法范围生成候选，不删除一般合法保底；`perfect_ht_threshold`、表分区信息及统计版本进入 planning context，缺统计不阻止一般 hash 规划。DISTINCT 的 HashAggregate、集合去重和 delim distinct 各由各自原生入口构造，不能漏记为普通 AGGREGATE 重载已覆盖。

## 7. 排序、LIMIT、window 与采样的组合实现

| 入口 | 必须保留的分支 | 必须区分的策略/语义 |
| --- | --- | --- |
| LIMIT | percentage 用 `PhysicalLimitPercent`；无需保序用 parallel StreamingLimit；保序且 batch/source 和 `UseBatchLimit` 均通过用 batch Limit；否则 serial StreamingLimit | `UseBatchLimit` 排除直接无 filter table scan（可穿投影），要求 constant limit、非 expression offset、limit+offset ≤ 10000；`DUCKDB_ALTERNATIVE_VERIFY` 有强制分支。10000 和避免多扫是经验收益门，batch 能力/保序是执行条件。非零/表达式 OFFSET 且无保序时现有路径发 warning，迁移不得随意新增/丢失警告语义。 |
| LIMIT + DISTINCT/GROUP BY | constant limit、constant/unset offset 且安全求和，total ≤ 100000；直接 hash/perfect aggregate 或隔一个 projection，可换 LimitedDistinct，上层 LIMIT 保留 | hash 只能非空 groups、一个 grouping set、无 grouping functions/aggregates；perfect 同样无 aggregates，若编码组上界 ≤ total 则不替换。100000/“不能早停便无收益”是策略门；普通聚合、有 grouping sets 不能误写成 early DISTINCT。LimitedDistinct 并行 sink、串行 source、NO_ORDER。 |
| WINDOW | 退化 frame → scalar-window；可 streaming → StreamingWindow；单值分区 → partitioned Window；其余 blocking Window；最终投影恢复列次序 | 退化分析使用 frame 边界、可折叠界值、EXCLUDE TIES、UCC/partition/order 和函数 bounds callback；当前不由 enable_optimizer 总开关包住。stream 要 enable_optimizer 且单 source，并通过 `IsStreamingFunction`：无 partition/order/arg-order、NO_OTHER exclude；running aggregate 不能有 state destructor，或函数 can-stream callback 成功。 |
| WINDOW 共享 | 同 partition 和兼容 order prefix 的表达式放一组；保留较长 prefix；volatile 不 CSE；若有 streaming，partitioned 退回 blocking；否则只保留最宽且相同 partition columns 的特殊组 | 这是现有组合/排序策略，不能把“当前优先 streaming”当所有替代方案语义不合法。`partition_limit`、标量窗口绑定、输出重排均属实现参数。完整窗口支持不是一个简单 enum。 |
| SAMPLE | reservoir → ReservoirSample；Bernoulli percentage → StreamingSample（discrete 抛 ParserException）；SYSTEM → StreamingSample，行数形式另加 limit | SYSTEM 行数 rate 为 rows / child estimated cardinality，估计为 0 时用 1；估计必须在 child 被消耗前读取。行数 cap 保留；保序且 batch 可用才用 PhysicalLimit，否则 StreamingLimit。源不支持 batch index 时不能强制 batch limit。 |

`HasSingleValuePartitions` 同时服务 aggregate/window/ASOF，映射逻辑必须共享并保持完整，尤其不支持 projection pushdown 的表函数使用 base-column 空间；不得再复制三套列号推断。`PhysicalOrder` 和 `PhysicalTopN` 的头文件声明 parallel sink/source、FIXED_ORDER，`SupportsPartitioning` 拒绝 required partition columns。此处的 partition 支持不是多机分布声明。

## 8. CTE/递归构造上下文

| 构造对象 | 原生状态与顺序 | 新框架约束 |
| --- | --- | --- |
| Materialized CTE | 先创建 working collection 并注册 ID，再规划 body；派生 body order/batch index；仅在非递归深度、body/consumer 子树均无 recursive CTE 时创建本地 broadcast exchange，再规划 consumer | exchange 完成模式：body 有副作用则 RUN_TO_COMPLETION，否则 STOP_WHEN_UNCONSUMED。不能让 LIMIT 提前停止有副作用 body；不能把本地 streaming exchange 当网络 broadcast。 |
| CTE_REF(materialized) | 注册 scan 于 materialized_ctes，引用 collection/source_order；存在 exchange 则 RegisterConsumer 并建 CTEConsumerSource | pipeline 构建仍可能转换为物化 scan；物理候选需描述此原生执行策略，不能断言构造时已固定永远 streaming。 |
| RecursiveCTE | seed 先于 recursive child；working table、recurring table、递归深度、non_repeatable 集合；UNION/UNION_ALL 以及 KEY_UNION/KEY_UNION_ALL 分开 | consumer 必须见到对应递归 ID；错误缺失明确报错。不能以普通 Union+scan 替代迭代语义。 |
| USING KEY | key/payload indices、payload aggregates、comparison/distinct-from、collation normalizers、representative aggregates、hash key types、internal types、keyed properties | key 比较和输出代表值不同；collation 必须同时用于 state 与 probe。非 UNION_ALL 的 payload 变化比较不能丢失；状态内存/重复使用不能仅按行数估计。 |
| Recurring state reference | USING KEY 时建 RecursiveCTEStateScan，先填 planning info，递归节点构造后回填其 recursive_cte 引用；汇总 partial-key index specs | complete/partial key join 使用冻结状态，身份包含 CTE scope/迭代视图；不能跨 query/CTE 合并。其他递归引用用 ColumnDataScan 对应 working/recurring collection。 |

这些节点构成带共享引用的执行图。最终 builder 保留原生注册顺序和回填，不能对每个 Group 独立实例化一个 collection，亦不能让 cost exploration 创建/注册运行时 exchange consumer。

## 9. DML、DDL、命令和扩展：剩余 33 个分派

本节覆盖的命令不参加普通关系等价交换；其输入查询可以通过统一服务优化，顶层注册固定或 Catalog 提供的原生 implementation。所有迁移归属 S5，状态均为未迁移/未执行验证。表中“依赖”指现有代码显式收集，不宣称已审计所有扩展内部行为。

| 逻辑类型 | 原生入口/实现 | 能力、属性与上下文义务 |
| --- | --- | --- |
| INSERT | [plan_insert.cpp](../../../src/execution/physical_plan/plan_insert.cpp)：`Catalog::PlanInsert`；DuckCatalog 用 BatchInsert / Insert | 表 dependency；RETURNING 禁 batch/parallel streaming；非 THROW conflict 禁 batch，UPDATE conflict 禁 parallel；需要保序且可 batch 才 BatchInsert，否则按线程/保序设置 Insert。旧 column_index_map 有 defaults 投影兼容支路；约束、on-conflict、row types 均保留。 |
| DELETE | [plan_delete.cpp](../../../src/execution/physical_plan/plan_delete.cpp)：`Catalog::PlanDelete`；DuckCatalog PhysicalDelete | 收集表 dependency；回调可能自行 CreatePlan child；row-id bound ref、RETURNING storage→chunk 映射、constraints 不能只照抄列号。 |
| UPDATE | [plan_update.cpp](../../../src/execution/physical_plan/plan_update.cpp)：`Catalog::PlanUpdate`；DuckCatalog PhysicalUpdate | 表 dependency；列/default/constraints、update-is-delete-and-insert、capture_old_rows/old_row_columns 保留，尤其 trigger lowering 所需旧值。 |
| MERGE_INTO | [plan_merge_into.cpp](../../../src/execution/physical_plan/plan_merge_into.cpp)：`Catalog::PlanMergeInto`；PhysicalMergeInto + action sources + 投影及 Insert/Update/Delete | 先估计后规划 child；表 dependency；保留 action 顺序/条件/ERROR/DO_NOTHING、row IDs、source marker。DuckCatalog 多 append 动作串行、RETURNING 禁 parallel；通用 Catalog 用标准 DML 回调重建动作且不支持 RETURNING。动作子图不能当普通独立 relation。 |
| CREATE_TABLE | [plan_create_table.cpp](../../../src/execution/physical_plan/plan_create_table.cpp)：PhysicalCreateTable 或 Catalog PlanCreateTableAs → BatchInsert/Insert | 在绑定的 schema 当前事务查 existing entry；不存在/REPLACE 且有 child 才规划 CTAS child；不能因重新按名字解析落到同名 sibling schema。CTAS 的 batch/保序/线程分支同原生要求。 |
| CREATE_INDEX | [plan_create_index.cpp](../../../src/execution/physical_plan/plan_create_index.cpp)：index create_plan 回调或 Projection→Filter?→Order?→PhysicalCreateIndex | 已存在 IGNORE 返 DummyScan，否则错误；仅 DuckDB tables；key consistent 且无需 rebind；index type 必须存在；表 dependency。generic build_bind/build_sort 决定排序；除 ALTER ADD PRIMARY KEY 外过滤 NULL；主键必须保留 NULL 才能拒绝。排序/row-id 投影不可视为通用 CBO 选择。 |
| COPY_TO_FILE | [plan_copy_to_file.cpp](../../../src/execution/physical_plan/plan_copy_to_file.cpp)：BatchCopyToFile / CopyToFile | 函数 execution_mode 回调接保序/batch 能力；per-thread/partition/order-columns 组合不支持显式 PRESERVE_ORDER，禁 batch；rotation/file-size 分支保留 ordered source，tmp-file/函数能力可禁 batch。路径展开/tmp-file、overwrite、partition 与 filename 参数全部保留。 |
| EXPLAIN | [plan_explain.cpp](../../../src/execution/physical_plan/plan_explain.cpp)：ExplainAnalyze 或格式化结果 ColumnDataScan | ANALYZE 才执行 child；普通 EXPLAIN 在物理消耗前捕获适用 logical_opt，再渲染 physical，受 renderer single-plan/explain_output 控制。搜索不得通过执行候选获取诊断。 |
| PREPARE | [plan_prepare.cpp](../../../src/execution/physical_plan/plan_prepare.cpp)：PhysicalPrepare；条件性 inner planner.PlanInternal | 仅 bound_all_parameters 且非 always_require_rebind 且有 child 才生成内部 PhysicalPlan。独立计划归属和准备语义保留；新策略必须覆盖此入口，不能只改顶层 API prepare。 |
| CREATE_VIEW、CREATE_SEQUENCE、CREATE_SCHEMA、CREATE_MACRO、CREATE_TYPE、CREATE_TRIGGER | [plan_create.cpp](../../../src/execution/physical_plan/plan_create.cpp)：CreateView / CreateSequence / CreateSchema / CreateFunction / CreateType / CreateTrigger | 各自原生 info 所有权；CREATE_TYPE 可有一个查询 child，其他固定构造。CREATE_TRIGGER 是 DDL，区别于被要求提前 rewrite 的 LOGICAL_TRIGGER。 |
| CREATE_SECRET | [plan_create_secret.cpp](../../../src/execution/physical_plan/plan_create_secret.cpp)：PhysicalCreateSecret | 保留 secret input 与原生权限/执行语义，不把敏感参数复制到成本说明/诊断日志。 |
| PRAGMA | [plan_pragma.cpp](../../../src/execution/physical_plan/plan_pragma.cpp)：PhysicalPragma | 原生 info，固定命令与副作用；不能 speculative execute。 |
| VACUUM | [plan_vacuum.cpp](../../../src/execution/physical_plan/plan_vacuum.cpp)：PhysicalVacuum，可带 child | info、table、column map 与可选分析输入；不可作为普通不变函数重排。 |
| TRANSACTION | [plan_transaction.cpp](../../../src/execution/physical_plan/plan_transaction.cpp)：PhysicalTransaction | 保留原生事务边界/顺序，固定命令。 |
| ALTER | [plan_alter.cpp](../../../src/execution/physical_plan/plan_alter.cpp)：PhysicalAlter | 原生 alter info；副作用与重新绑定/失效仍由原生路径负责。 |
| DROP | [plan_drop.cpp](../../../src/execution/physical_plan/plan_drop.cpp)：PhysicalDrop | 原生 drop info；不提前执行或剔除。 |
| LOAD | [plan_load.cpp](../../../src/execution/physical_plan/plan_load.cpp)：PhysicalLoad | 原生 load info；扩展加载行为固定。 |
| ATTACH | [plan_attach.cpp](../../../src/execution/physical_plan/plan_attach.cpp)：PhysicalAttach | 原生 attach info。 |
| DETACH | [plan_detach.cpp](../../../src/execution/physical_plan/plan_detach.cpp)：PhysicalDetach | 原生 detach info。 |
| CONNECT | [plan_connect.cpp](../../../src/execution/physical_plan/plan_connect.cpp)：PhysicalConnect | 原生 connect info；不能等同数据库扫描。 |
| DISCONNECT | [plan_disconnect.cpp](../../../src/execution/physical_plan/plan_disconnect.cpp)：PhysicalDisconnect | 原生 disconnect info。 |
| EXTERNAL_RESOURCE | [plan_external_resource.cpp](../../../src/execution/physical_plan/plan_external_resource.cpp)：PhysicalExternalResource | 移动原生 data，固定执行命令；外部能力由实现声明。 |
| EXPORT | [plan_export.cpp](../../../src/execution/physical_plan/plan_export.cpp)：PhysicalExport，可带 copy child | 保留 function/copy info/exported tables 及底层 copy 子图。 |
| SET | [plan_set.cpp](../../../src/execution/physical_plan/plan_set.cpp)：无 child PhysicalSet；有 child PhysicalSetVariable | 配置 setting 与查询生成的 variable 是两个原生支路；name/value/scope 与 child 生命周期保留。 |
| RESET | [plan_reset.cpp](../../../src/execution/physical_plan/plan_reset.cpp)：PhysicalReset | 保留 name/scope，固定设置副作用。 |
| COPY_DATABASE | [plan_copy_database.cpp](../../../src/execution/physical_plan/plan_copy_database.cpp)：PhysicalCopyDatabase | 原生 types/info，固定命令。 |
| UPDATE_EXTENSIONS | [plan_update_extensions.cpp](../../../src/execution/physical_plan/plan_update_extensions.cpp)：PhysicalUpdateExtensions | 原生 info，固定扩展管理命令。 |
| EXTENSION_OPERATOR | [CreatePlanInternal](../../../src/execution/physical_plan_generator.cpp)：`LogicalExtensionOperator::CreatePlan(context, *this)` | 没有内建 plan_ 文件。自定义节点先作为原生固定候选；保留 PhysicalPlanGenerator facade/Make/Arena/dependencies；无声明的排序、分布、重扫、spill 能力不能推测为真。 |

计数说明：本节 28 行中 CREATE_* 家族合并 6 个类型，共 **33 个**逻辑 case；§3 查询表覆盖 **30 个** case，共 63。分派数量由显式逻辑名核对；不要按 Markdown 行数推算算法数量。

### 9.1 明确拒绝的 4 个分派

| 类型 | 当前行为 | 新框架归属 |
| --- | --- | --- |
| LOGICAL_TRIGGER | InternalException：必须在 physical planning 前 rewrite | FULL planner 的 mandatory lowering，S0 接口/S2/最终 S5 联测；不注册“触发器执行”物理兜底。 |
| LOGICAL_JOIN | NotImplementedException | 抽象/未实现逻辑节点，不是可执行输入；注册边界验证拒绝。 |
| LOGICAL_DEPENDENT_JOIN | NotImplementedException | 去相关化应在新入口前完成；不能直接声称原生物理支持 dependent join。 |
| LOGICAL_INVALID | NotImplementedException | 无效节点；内部错误/非法输入显式暴露，不用旧 optimizer 静默重试。 |

## 10. 既有测试锚点与迁移验证门

以下文件已定位（若列为已读则已核对测试内容），**全部未在本轮执行**。目录锚点表示族回归入口，不能等同每个新候选已有充分测试；实施时须先确认 runner 实际发现用例，再记录 case 数和输出。

| 能力族 | 既有测试/源码证据 | 新路径必须补齐的断言与阶段 |
| --- | --- | --- |
| 核心 scan/filter/projection 与函数输入 | [table_in_out_named_args](../../../test/extension/test_table_in_out_named_args.test)、[table_in_out_unique_keys](../../../test/optimizer/table_in_out_unique_keys.test)、[index scan coverage](../../../test/sql/index/art/scan/test_art_scan_coverage.test) | S4 正确列布局/投影与 NULL；S5 no-pushdown、virtual/ordinality、unsupported filter types、不可 Copy bind data、nested planning 和依赖/事务失效 |
| Join/投影/范围与 nested 类型 | [nested_loop_merge_join_projection_maps](../../../test/sql/join/nested_loop_merge_join_projection_maps.test)（已读）、[IEJoin](../../../test/sql/join/iejoin/test_iejoin.test)、[IEJoin residual/payload](../../../test/sql/join/iejoin/iejoin_outer_tail_predicate.test) | S4 至少两个共同合法 inner 实现，实际节点/方向/child 属性与 BestPlan 相符；S5 outer/semi/anti/mark/right 系列、arbitrary/residual、NULL/nested 与阈值两侧 |
| ASOF | [ASOF join](../../../test/sql/join/asof/test_asof_join.test)、[collation loop](../../../test/sql/join/asof/test_asof_join_collation_loop_join.test)、[optimizer disabled predicate](../../../test/sql/join/asof/test_asof_arbitrary_condition_optimizer_disabled.test) | S5 每种实现结果/投影、重复 probe、NULL/边界、predicate 强制路径、不支持时报错、debug infinity 类型门 |
| Delim/相关语义 | [deliminator_nullability](../../../test/optimizer/deliminator_nullability.test)、[lateral ASOF](../../../test/sql/subquery/lateral/lateral_asof_join.test) | S5 nested scopes、flipped delim、scan 编号/连接、projection wrapper、缺失上下文错误及去相关入口 |
| 聚合/分区/perfect | [perfect_ht](../../../test/optimizer/perfect_ht.test)、[max values](../../../test/sql/aggregate/group/perfect_hash_max_values.test)、[partitioned_execution_coverage](../../../test/optimizer/partitioned_execution_coverage.test)（已读） | S4 有/无聚合变换联合定价；S5 未知/坏 min/max、NULL/nested/string、callbacks、DISTINCT、grouping sets；partitioned execution 逻辑改写测试不能独自证明 PartitionedAggregate 每条物理能力 |
| LimitedDistinct/LIMIT | [distinct_limit](../../../test/sql/aggregate/distinct/distinct_limit.test)（已读）、[preserve insertion order](../../../test/sql/limit/test_preserve_insertion_order.test) | S4 基本 LIMIT；S5 offset/溢出/0/percentage/expression、projection 包裹、无 aggregate/ROLLUP 对照、并行及 warning-as-error |
| Window | [streaming window](../../../test/sql/window/test_streaming_window.test)、[degenerate frames](../../../test/sql/window/test_window_degenerate_frames.test)（已读） | S5 scalar/stream/partition/blocking 对拍、UCC/NULL、frame exclude、volatile 不共享、output reorder、不同 order prefix |
| Sampling | [system rows](../../../test/sql/sample/test_system_rows.test)（已读）、[system rows pushdown](../../../test/sql/sample/test_system_rows_pushdown.test)、[sample index exclusion](../../../test/sql/sample/system_sample_index_scan.test) | S5 seed 的评估次数、repeatability、缺统计/空输入、非 batch source、优化开/关一致语义；随机样本按已定义性质验证 |
| CTE 与共享状态 | [materialized order](../../../test/sql/cte/materialized/materialized_cte_order_preservation.test)、[streaming over materialization](../../../test/sql/cte/materialized/cte_streaming_over_materialization.test)（已读）、[DML CTE](../../../test/sql/cte/materialized/dml_materialized_cte.test) | S5 多 consumer、早停与完成模式、递归嵌套禁 exchange、顺序/batch、pipeline 转物化、低内存/取消/清理 |
| USING KEY /迭代复用 | [recursive key probe](../../../test/sql/cte/recursive_cte_key_probe.test)（已读）、[iteration state reuse](../../../test/sql/cte/recursive_cte_iteration_state_reuse.test)、[key aggregation](../../../test/sql/cte/recursive_cte_key_aggregation.test) | S5 complete/partial key、左右 state、collation representative、payload finalization、non-repeatable 迭代禁复用、CTE 作用域/引用寿命 |
| Set operation/位置/安全视图 | [setops](../../../test/sql/setops/)、[positional join](../../../test/sql/join/positional/test_positional_join.test)、[secure view](../../../test/sql/catalog/view/secure_view.test) | S5 ALL multiplicity/NULL/collation/correlated columns，临时 row_number 不泄漏；位置输入不可重排；安全视图屏障/统计与诊断 |
| DML/DDL/COPY/固定命令 | [merge_into](../../../test/sql/merge/)、[upsert returning](../../../test/sql/upsert/upsert_returning.test)、[index tests](../../../test/sql/index/)、[rotation preserve order](../../../test/sql/copy/file_rotation_preserve_order.test)（已读） | S5 Catalog 自定义回调/动作图、RETURNING/constraints/触发器旧值、CTAS schema、NULL index keys、batch 与旋转文件顺序；副作用只执行一次 |
| Prepared/EXPLAIN/扩展/所有权 | [prepared dependency](../../../test/sql/catalog/dependencies/test_prepared_dependency.test)、[SQL export CTE limit](../../../test/sql_export/sql_export_plan_cte_limit.cpp) | S5 SQL PREPARE 独立子入口、rebind、未绑定参数不提前物理化、hook 改写实际进入执行、EXPLAIN 普通/ANALYZE/各格式；白盒验证 Arena/destructor/consumer 引用清理 |

对未列举单独文件的固定命令，S5 按 SQL statement family 选择现有回归并登记在入口覆盖矩阵；现在不能声称已有一对一迁移验证。新测试不新增 `PRAGMA enable_verification`，不在 SQL 内循环开关 optimizer；用既有 disable_optimizer/warnings_as_errors configs，慢用例用 `.test_slow`。本轮只做文档静态检查，不执行这些测试。

## 11. S4/S5 关闭清单和主要风险

| 门 | 必须产生的证据 | 当前状态 |
| --- | --- | --- |
| S4 可执行闭环 | scan/filter/projection + 合法 inner join + 已有聚合变换 + order/limit；共同合法候选保留原方案，有明确 incumbent；最终构造与 BestPlan 的算法/方向/映射/子属性逐项一致 | 未实现/未运行 |
| S5 全覆盖 | 67 个分派分别有原生实现或 mandatory 拒绝归属；54 个 plan_ 文件的所有特殊路径/回调分支闭合；产品已有能力无未解决缺口 | 本清单仅完成静态归属 |
| 属性/资源/统计 | SQL key 与插入序区分；projection/partition mapping；未知统计；并行、状态内存、spill 和重复执行能力有逐实现测试；基数门和语义门分离 | 待 S3–S5 验证 |
| 构造上下文 | 单一原生 Catalog/PhysicalPlan/Arena；依赖、CTE/递归/delim、Catalog/extension callbacks 和嵌套子入口保持一致；不为搜索创建运行态对象 | 待 S4/S5 验证 |
| 默认切换 | 所有缺口关闭，定向及产品矩阵通过，性能门使用预先冻结基线，Windows/Linux 及 C++17 结果有真实身份与日志 | 尚无通过证据，阻止 S6 默认切换 |

高风险首先是“搜索声称的实现”与“原生实际构造/初始化策略”不一致：GET 的 ART 决策、CTE exchange 的 pipeline 退化、LIMIT 的构造后 aggregate 改写和 Catalog 回调都需明确策略归属。其次是列布局/投影与多节点实现被当成零成本，造成错误引用或坏计划；递归 frozen state、collation 和 non-repeatable 复用则有直接正确性风险。最后，不能把经验行数阈值当 SQL 合法性，也不能为了扩大搜索而删除仍受执行实现约束的门。所有未执行验证都保持未验证状态。

## 12. main 新增 TopKeyFilter 的上下文合同

`plan_top_key_filter.cpp` 构造原生 `PhysicalTopKeyFilter`，携带完整 orders、limit 和 dynamic_filter。逻辑合同保证最小 limit 个不同 key tuple 的输入行不会被删除，但其他组可能只剩部分行；输出不是恰好 limit 个组，也不是普通 FILTER 的行集等价替代。复制或移动它时必须保留上方同键 TopN 和聚合，不能将输出组视为完整关系供任意父节点使用。

动态状态的所有权和重建边界见 [TopKeyFilter](top_key_filter_execution_plan.md)。采样源能力见 [SAMPLE](sample_execution_plan.md)。这两个逻辑族均需按[覆盖矩阵](../acceptance/s5_coverage_matrix.md)单独验收。
