# S5 逐项覆盖矩阵

这是实施台账，不是验收结论。完整特殊路径与合法性要求见 [物理能力清单](../reference/physical_capabilities.md) 和 [规则清单](../reference/rule_inventory.md)。


> 2026-12-05 合入 main 后，当前边界为 **68 分派、55 个 plan 文件、65 个顶层调用点（55 类型）、40 条表达式规则**。源码绑定静态复核（本地归档） 只证明命名和范围；所有未关闭条目继续开放。下面的 S0 59 项保留原编号，当前 65 项补充表见文末。

## 物理分派

2026-12-07 当前注册库存（本地归档）绑定389纪元源码：原生分派仍为68个case、55个plan_*.cpp；同目录另有固定builder，共56个CPP。候选工厂直接枚举17类逻辑算子、25种实现；EXPLAIN/PREPARE包装和COLUMN_DATA_SCAN载体单独处理，不可把工厂枚举数当作入口总数或验收关闭数。此为命名/注册核对，未直接枚举的分派仍需逐项检查mandatory lowering、包装和特殊路径，不能据此推定全部“不支持”或已通过。

当前共 68 个分派；S4 子集和本批基础实现均须继续验证全部能力。

| 分派 | S5 验收 |
| --- | --- |
| LOGICAL_GET | 未闭合：原生表/可复制 Parquet 基础准入已接入；已恢复直接扫描过滤/Hive 裁剪；其他下推与 opaque 扩展合同待闭合，见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_PROJECTION | 已有标量/向量固定实现及所选 child 行数定稿（本地归档），零预算/排序透传和固定值回归通过；完整表达式/资源/规则合同未闭合，见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_EMPTY_RESULT | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_FILTER | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_AGGREGATE_AND_GROUP_BY | 未闭合：已有 grouped/ungrouped/perfect/partitioned 基础候选；mandatory lowering、完整函数及资源/并行合同待补，见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_WINDOW | 已接入完整原生模式的固定 recipe/成本/选 child 定稿、结构 UCC/source/分区能力、局部函数统计、ROW_NUMBER 与范围候选；直接与嵌套 Window、零预算及全行值增量已验证。完整资源/性能校准及其他族/规则交互未闭合，见 [执行记录](s5_coverage_integration.md) 和 最新行数传递（本地归档）。 |
| LOGICAL_UNNEST | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_LIMIT | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_SAMPLE | 普通/扫描融合候选、原生配方/成本、源属性与所选输入已接入；低内存模式竞争（本地归档）修复同一batch-capable输入的ordered streaming保底，零/正常预算、固定执行/重绑定/副作用及取消有定向证据。受控源真实worker（本地归档）80次固定执行已验证；内置融合/各batch模式真实并行与取消竞态、未知/变宽资源、RSS/spill/性能、等价/分区输入与完整族验收仍按[采样计划](../reference/sample_execution_plan.md)开放 |
| LOGICAL_ORDER_BY | 已有固定排序、原生压缩替代与有序范围 UNION 候选/覆盖证明；已有原生范围权重估计与纯投影扫描下推增量；ORDER/排序补偿已按所选 child 定稿行数与配方提示；边界统计、排名与完整资源合同未闭合，见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_TOP_N | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_TOP_KEY_FILTER | 未闭合：原生合同核查（本地归档）记录同键TopN之下的完整组保证、计算键物化及条件动态扫描过滤；不能独立视为输入行集等价，limit也不是输出行数/组数硬上界。快照/候选/上下文合法性/动态状态生命周期与固定构造尚未接入，冻结回归期间不修改实现。 |
| LOGICAL_COPY_TO_FILE | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_DUMMY_SCAN | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_ANY_JOIN | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_ASOF_JOIN | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_DELIM_JOIN | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_COMPARISON_JOIN | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_CROSS_PRODUCT | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_POSITIONAL_JOIN | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_UNION | 已接入 ALL/distinct 固定配方、快照与成本；ALL 已验证所选 child 输入与输出饱和求和/提示（本地归档）、数值与固定执行控制。规则/属性及完整资源/平台验收未闭合，见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_EXCEPT | 已接入 ALL/distinct 原生固定配方、快照与成本；规则/属性及完整验收未闭合，见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_INTERSECT | 已接入 ALL/distinct 原生固定配方、快照与成本；规则/属性及完整验收未闭合，见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_INSERT | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_DELETE | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_CHUNK_GET | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_DELIM_GET | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_EXPRESSION_GET | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_UPDATE | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_MERGE_INTO | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_TRIGGER | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_CREATE_TABLE | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_CREATE_INDEX | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_CREATE_SECRET | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_EXPLAIN | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_DISTINCT | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_PREPARE | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_CREATE_VIEW | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_CREATE_SEQUENCE | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_CREATE_SCHEMA | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_CREATE_MACRO | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_CREATE_TYPE | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_CREATE_TRIGGER | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_PRAGMA | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_VACUUM | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_TRANSACTION | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_ALTER | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_DROP | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_LOAD | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_ATTACH | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_DETACH | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_CONNECT | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_DISCONNECT | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_EXTERNAL_RESOURCE | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_RECURSIVE_CTE | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_MATERIALIZED_CTE | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_CTE_REF | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_EXPORT | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_SET | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_RESET | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_PIVOT | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_COPY_DATABASE | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_SECURE_VIEW | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_UPDATE_EXTENSIONS | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_EXTENSION_OPERATOR | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_JOIN | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_DEPENDENT_JOIN | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_INVALID | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |

## 合并前顶层规则调用点（历史 59 项）

| S0 编号 | 调用点/开关 | S5 验收 |
| --- | --- | --- |
| 1 | ExpressionRewriter::VisitOperator；`EXPRESSION_REWRITER`，同块运行 ConstantOrNullSimplification | 待逐项迁入和验证 |
| 2 | CTEInlining::Optimize；`CTE_INLINING` | 待逐项迁入和验证 |
| 3 | SelfJoinAggregate::Optimize；`SELF_JOIN_AGGREGATE` | 待逐项迁入和验证 |
| 4 | JoinSimplification::Optimize，`BEFORE_FILTER_PUSHDOWN`；`JOIN_TO_SEMI_JOIN` | 待逐项迁入和验证 |
| 5 | ScalarAggregateMerger::Optimize；`SCALAR_AGGREGATE_MERGE` | 待逐项迁入和验证 |
| 6 | AggregateFunctionRewriter::Optimize；`AGGREGATE_FUNCTION_REWRITER` | 待逐项迁入和验证 |
| 7 | RemoveRedundantOrder::Optimize；`REDUNDANT_ORDER` | 待逐项迁入和验证 |
| 8 | FilterPullup::Rewrite；`FILTER_PULLUP` | 部分接入：有界关系过滤片段服务已接入并验证嵌套禁用策略；完整分派/多源剪枝证明待闭合 |
| 9 | FilterPushdown::Rewrite；`FILTER_PUSHDOWN` | 部分接入：直接扫描/Hive、有界 join/setop/CROSS_PRODUCT 过滤及原生连接提取通过；Window 慢测与所选行数 P0 修复见 证据（本地归档）；完整分派/运行态参数/多源剪枝合同仍开放 |
| 10 | MarkJoinSimplifier::Optimize；`MARK_JOIN_SIMPLIFIER` | 待逐项迁入和验证 |
| 11 | DuplicateEliminatedDomainOptimizer::Optimize；`DUPLICATE_ELIMINATED_DOMAIN` | 待逐项迁入和验证 |
| 12 | CTEFilterPusher::Optimize；`CTE_FILTER_PUSHER` | 待逐项迁入和验证 |
| 13 | RegexRangeFilter::Rewrite；`REGEX_RANGE` | 待逐项迁入和验证 |
| 14 | InClauseRewriter::Rewrite；`IN_CLAUSE` | 待逐项迁入和验证 |
| 15 | Deliminator::Optimize；`DELIMINATOR` | 待逐项迁入和验证 |
| 16 | GroupingSetsOptimizer::VisitOperator；`GROUPING_SETS` | 待逐项迁入和验证 |
| 17 | DisjunctiveJoinRewriter::Optimize；`DISJUNCTIVE_JOIN_REWRITER` | 待逐项迁入和验证 |
| 18 | CTEInlining::Optimize；`CTE_INLINING` | 待逐项迁入和验证 |
| 19 | EmptyResultPullup::Optimize；`EMPTY_RESULT_PULLUP` | 待逐项迁入和验证 |
| 20 | SetOperationAggregate::Optimize；`SET_OPERATION_AGGREGATE` | 已迁入仅依赖子组布局的 bag 聚合替代；原生合法性/固定执行已验证，完整排名与覆盖未闭合 |
| 21 | WindowSelfJoinOptimizer::Optimize；`WINDOW_SELF_JOIN` | 待逐项迁入和验证 |
| 22 | MarkJoinSimplifier::Optimize；`MARK_JOIN_SIMPLIFIER` | 待逐项迁入和验证 |
| 23 | ProjectionPullup::Optimize；`PROJECTION_PULLUP` | 待逐项迁入和验证 |
| 24 | WindowJoinPushdown::Optimize；`WINDOW_JOIN_PUSHDOWN` | 待逐项迁入和验证 |
| 25 | JoinSimplification::Optimize，`AFTER_FILTER_PUSHDOWN`；`OUTER_JOIN_SIMPLIFICATION` | 待逐项迁入和验证 |
| 26 | RemoveRedundantDistinct::VisitOperator；`REDUNDANT_DISTINCT` | 待逐项迁入和验证 |
| 27 | JoinElimination::Optimize；`JOIN_ELIMINATION` | 待逐项迁入和验证 |
| 28 | JoinOrderOptimizer::Optimize；`JOIN_ORDER` | 待逐项迁入和验证 |
| 29 | AggregateReuseOptimizer::VisitOperator；`AGGREGATE_REUSE` | 待逐项迁入和验证 |
| 30 | PartialAggregatePushdown::VisitOperator；`PARTIAL_AGGREGATE_PUSHDOWN` | 部分覆盖。CBO 单侧候选复用状态导出与合并，支持内连接同侧 FILTER 的顺序无关整数结果，见 `[cbo_filtered_state]` 和 `[cbo_native_rules]`。双侧 FILTER、外连接 FILTER 和完整原生替换未闭合 |
| 31 | AggregateFunctionRewriter::RewriteCaseToFilter；`CASE_TO_FILTER_AGGREGATE` | 待逐项迁入和验证 |
| 32 | RemoveRedundantOrderKeys::Optimize；`REDUNDANT_ORDER_KEYS` | 待逐项迁入和验证 |
| 33 | UnnestRewriter::Optimize；`UNNEST_REWRITER` | 待逐项迁入和验证 |
| 34 | RemoveUnusedColumns::VisitOperator；`UNUSED_COLUMNS` | 待逐项迁入和验证 |
| 35 | JoinElimination::Optimize；`JOIN_ELIMINATION` | 待逐项迁入和验证 |
| 36 | RemoveUnusedColumns::VisitOperator；`UNUSED_COLUMNS` | 待逐项迁入和验证 |
| 37 | RemoveDuplicateGroups::VisitOperator；`DUPLICATE_GROUPS` | 待逐项迁入和验证 |
| 38 | CommonSubExpressionOptimizer::VisitOperator；`COMMON_SUBEXPRESSIONS` | 待逐项迁入和验证 |
| 39 | ColumnLifetimeAnalyzer::VisitOperator；`COLUMN_LIFETIME` | 待逐项迁入和验证 |
| 40 | BuildProbeSideOptimizer::VisitOperator；`BUILD_SIDE_PROBE_SIDE` | 待逐项迁入和验证 |
| 41 | CommonSubplanOptimizer::Optimize；`COMMON_SUBPLAN` | 待逐项迁入和验证 |
| 42 | LimitPushdown::Optimize；`LIMIT_PUSHDOWN` | 待逐项迁入和验证 |
| 43 | RowGroupPruner::Optimize；`ROW_GROUP_PRUNER` | 待逐项迁入和验证 |
| 44 | SamplingPushdown::Optimize；`SAMPLING_PUSHDOWN` | 待逐项迁入和验证 |
| 45 | TopN::Optimize；`TOP_N` | 待逐项迁入和验证 |
| 46 | LateMaterialization::Optimize；`LATE_MATERIALIZATION` | 待逐项迁入和验证 |
| 47 | StatisticsPropagator::PropagateStatistics；`STATISTICS_PROPAGATION` | 已复用冻结 native 元数据及 ORDER/aggregate/join 压缩构造；完整传播、压缩排名与全部类型合同待闭合 |
| 48 | ProjectionPlacementOptimizer::Optimize；`PROJECTION_PLACEMENT` | 待逐项迁入和验证 |
| 49 | WindowFusion::Optimize；`WINDOW_FUSION` | 待逐项迁入和验证 |
| 50 | TopNWindowElimination::Optimize；`TOP_N_WINDOW_ELIMINATION` | 待逐项迁入和验证 |
| 51 | CommonAggregateOptimizer::VisitOperator；`COMMON_AGGREGATE` | 待逐项迁入和验证 |
| 52 | RemoveUnusedColumns::VisitOperator；`UNUSED_COLUMNS` | 待逐项迁入和验证 |
| 53 | ColumnLifetimeAnalyzer::VisitOperator；`COLUMN_LIFETIME` | 待逐项迁入和验证 |
| 54 | ExpressionHeuristics::Rewrite；`REORDER_FILTER` | 待逐项迁入和验证 |
| 55 | PartitionedExecution::Optimize；`PARTITIONED_EXECUTION` | ORDER/聚合/Window 已有原生范围候选与私有完整覆盖合同；Window 24 次固定执行及 36 组规则控制通过，见 window_range_v1（本地归档）；聚合形状:44、完整组合/资源/性能门仍开放 |
| 56 | JoinFilterPushdownOptimizer::Optimize；`JOIN_FILTER_PUSHDOWN` | 待逐项迁入和验证 |
| 57 | RowNumberRewriter::Optimize；`ROW_NUMBER_REWRITER` | 原生 Window→GET 规则、私有虚拟列来源证明/重放、预算/禁用/布局/事务测试已验证，见 row_number_v1（本地归档）；三列循环置换修正（本地归档） 补齐候选→目标映射方向；全入口/资源门仍开放 |
| 58 | TypePushdown::Optimize；`TYPE_PUSHDOWN` | 待逐项迁入和验证 |
| 59 | ScalarFnPushdown::Optimize；`SCALAR_FN_PUSHDOWN` | 待逐项迁入和验证 |

## 其余必需维度

- 54 个 plan_ 文件内部特殊实现、回调、布局与副作用路径。
- 39 个表达式规则及顶层未包裹步骤；规范化继承不代表全部条件已验证。
- 各实现的类型/NULL/collation/参数/低内存/spill/并行/取消矩阵。
- API、SQL、扩展、Catalog 和嵌套规划入口，以及配置和目标平台。

## main 合并后当前顶层调用点（65 项）

序号按当前 `RunBuiltInOptimizers` 中的文本调用顺序，包含条件分支；不是每个查询都运行 65 次。旧验收证据不自动继承到修改后的调用点。所有条目仍需逐调用核对前置条件、输入作用域、成本参与和执行结果。

| 当前序号 | OptimizerType | S5 验收 |
| --- | --- | --- |
| 1 | `EXPRESSION_REWRITER` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 2 | `CTE_INLINING` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 3 | `SELF_JOIN_AGGREGATE` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 4 | `JOIN_TO_SEMI_JOIN` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 5 | `SCALAR_AGGREGATE_MERGE` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 6 | `AGGREGATE_FUNCTION_REWRITER` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 7 | `REDUNDANT_ORDER` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 8 | `CONSTANT_PROPAGATION` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 9 | `FILTER_PULLUP` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 10 | `MARK_JOIN_SIMPLIFIER` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 11 | `FILTER_PUSHDOWN` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 12 | `MARK_JOIN_SIMPLIFIER` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 13 | `DUPLICATE_ELIMINATED_DOMAIN` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 14 | `FILTER_PUSHDOWN` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 15 | `CTE_FILTER_PUSHER` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 16 | `REGEX_RANGE` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 17 | `IN_CLAUSE` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 18 | `DELIMINATOR` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 19 | `GROUPING_SETS` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 20 | `FILTER_PUSHDOWN` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 21 | `CTE_FILTER_PUSHER` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 22 | `DISJUNCTIVE_JOIN_REWRITER` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 23 | `CTE_INLINING` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 24 | `EMPTY_RESULT_PULLUP` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 25 | `SET_OPERATION_AGGREGATE` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 26 | `WINDOW_SELF_JOIN` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 27 | `MARK_JOIN_SIMPLIFIER` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 28 | `PROJECTION_PULLUP` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 29 | `WINDOW_JOIN_PUSHDOWN` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 30 | `OUTER_JOIN_SIMPLIFICATION` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 31 | `REDUNDANT_DISTINCT` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 32 | `JOIN_ELIMINATION` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 33 | `JOIN_ORDER` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 34 | `AGGREGATE_REUSE` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 35 | `PARTIAL_AGGREGATE_PUSHDOWN` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 36 | `CASE_TO_FILTER_AGGREGATE` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 37 | `REDUNDANT_ORDER_KEYS` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 38 | `UNNEST_REWRITER` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 39 | `UNUSED_COLUMNS` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 40 | `JOIN_ELIMINATION` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 41 | `UNUSED_COLUMNS` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 42 | `DUPLICATE_GROUPS` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 43 | `COMMON_SUBEXPRESSIONS` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 44 | `COLUMN_LIFETIME` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 45 | `BUILD_SIDE_PROBE_SIDE` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 46 | `COMMON_SUBPLAN` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 47 | `LIMIT_PUSHDOWN` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 48 | `ROW_GROUP_PRUNER` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 49 | `SAMPLING_PUSHDOWN` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 50 | `TOP_N` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 51 | `LATE_MATERIALIZATION` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 52 | `STATISTICS_PROPAGATION` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 53 | `PROJECTION_PLACEMENT` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 54 | `TOP_N_WINDOW_ELIMINATION` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 55 | `WINDOW_FUSION` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 56 | `COMMON_AGGREGATE` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 57 | `UNUSED_COLUMNS` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 58 | `COLUMN_LIFETIME` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 59 | `REORDER_FILTER` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 60 | `PARTITIONED_EXECUTION` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 61 | `JOIN_FILTER_PUSHDOWN` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 62 | `ROW_NUMBER_REWRITER` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 63 | `TYPE_PUSHDOWN` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 64 | `SCALAR_FN_PUSHDOWN` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |
| 65 | `GROUP_BY_TOP_KEY` | 未闭合；原有类型参照历史合同，新增/重复位置需独立复核 |


直接 Window trait 基础阶段记录：快照复制、Memo 的窗口索引/分区上限身份与导出重绑已完成本轮基础 RED→GREEN；两项新测试及 CBO 296 项通过。物理能力、直接成本/属性/统计及完整语义/资源矩阵仍开放，不能用 trait 支持或 bag 内部 PhysicalWindow 代表直接 Window 的完整覆盖。证据见 Window trait（本地归档）。


Window 子计划 source 能力增量见 single_source_v1（本地归档）：4 项定向测试、16 组原生图各零/正常预算对照通过，完整 CBO 302、warnings/disabled 各 14 通过；native 仍为既有 56 通过/3 形状失败。只关闭 selected child 的单 source 证明缺口；完整 Window lowering、初始分类时机、UCC/分区、多组共享与成本等仍未闭合。

直接 Window 的下一基础已完成：共享原生 lowering（本地归档） 提供拥有表达式的配方描述、深复制和按固定模式构造，原生默认路径复用。CBO 305 项通过；常规 Window 102 通过/1 tpch 跳过，禁优化配置过滤既有 3 项后 100 通过。CBO 物理枚举、配方所有权/统计属性输入与成本挂接、23 份慢测和完整产品矩阵仍未关闭。

Window UCC 输入：原生 local/Memo 适配证据（本地归档） 已验证四项定向和 CBO 309 项；原生 UNARY 推导、child 透明边界、稳定列槽、Memo 失效与等价表达式证据保留均有测试。完整 Window 候选/多组分区事实/固定配方/成本尚待挂接，不能将该逻辑证明适配视为直接物理覆盖完成。


2026-12-07 内置融合采样worker成本证据（本地归档）封存30项材料。SAMPLE_SCAN实际worker子项新增48次固定执行与成本RED→GREEN证据；不关闭完整SAMPLE或其余算子族。 当前产品已变化，旧全量/依赖审计不外推；新默认完整快测进行中，未知资源/RSS/spill/并行取消/性能、S5/S6及P0–P4保持开放。


2026-12-07 当前产品默认完整快测已终态封存（本地归档）10项材料：10440通过/0失败/229跳过（19部分），2571秒，10669项选择与枚举一致。源码19269项/33运行输入/驱动/affinity批内不变，与391项CBO及worker GREEN同源；当前依赖子集v13另行通过。无新增排除/重试，未截断concurrentloop角色。只关闭当前默认fast reldebug执行子项；跳过项、当前star/断言/全配置/vector/平台、三个既有native形态失败、完整族/规则/入口/资源/性能和P0–P4仍开放。
