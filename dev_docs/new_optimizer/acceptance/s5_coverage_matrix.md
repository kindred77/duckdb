# S5 逐项覆盖矩阵

这是实施台账，不是验收结论。完整特殊路径与合法性要求见 [物理能力清单](../physical_capabilities.md) 和 [规则清单](../rule_inventory.md)。

## 物理分派

当前共 67 个分派；S4 子集和本批基础实现均须继续验证全部能力。

| 分派 | S5 验收 |
| --- | --- |
| LOGICAL_GET | 未闭合：原生表/可复制 Parquet 基础准入已接入；已恢复直接扫描过滤/Hive 裁剪；其他下推与 opaque 扩展合同待闭合，见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_PROJECTION | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_EMPTY_RESULT | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_FILTER | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_AGGREGATE_AND_GROUP_BY | 未闭合：已有 grouped/ungrouped/perfect/partitioned 基础候选；mandatory lowering、完整函数及资源/并行合同待补，见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_WINDOW | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_UNNEST | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_LIMIT | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_SAMPLE | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_ORDER_BY | 已有固定排序、原生压缩替代与有序范围 UNION 候选/覆盖证明；已有原生范围权重估计与纯投影扫描下推增量；边界统计、排名与完整资源合同未闭合，见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_TOP_N | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_COPY_TO_FILE | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_DUMMY_SCAN | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_ANY_JOIN | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_ASOF_JOIN | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_DELIM_JOIN | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_COMPARISON_JOIN | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_CROSS_PRODUCT | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_POSITIONAL_JOIN | 未闭合，具体进展见 [执行记录](s5_coverage_integration.md) |
| LOGICAL_UNION | 已接入 ALL/distinct 原生固定配方、快照与成本；规则/属性及完整验收未闭合，见 [执行记录](s5_coverage_integration.md) |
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

## 顶层规则调用点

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
| 9 | FilterPushdown::Rewrite；`FILTER_PUSHDOWN` | 部分接入：直接 FILTER→GET、Hive 裁剪、有界 join/setop 过滤传递和错误屏障回归已通过；完整分派/运行态参数/多源剪枝合同待闭合，见执行记录 |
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
| 30 | PartialAggregatePushdown::VisitOperator；`PARTIAL_AGGREGATE_PUSHDOWN` | 待逐项迁入和验证 |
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
| 55 | PartitionedExecution::Optimize；`PARTITIONED_EXECUTION` | ORDER 范围候选已复用原生边界服务，带完整范围/NULL/顺序证明及固定执行；聚合/window 与组合迁入、分区行数和扫描下推尚未关闭；规划 RED 已推进到聚合断言 |
| 56 | JoinFilterPushdownOptimizer::Optimize；`JOIN_FILTER_PUSHDOWN` | 待逐项迁入和验证 |
| 57 | RowNumberRewriter::Optimize；`ROW_NUMBER_REWRITER` | 待逐项迁入和验证 |
| 58 | TypePushdown::Optimize；`TYPE_PUSHDOWN` | 待逐项迁入和验证 |
| 59 | ScalarFnPushdown::Optimize；`SCALAR_FN_PUSHDOWN` | 待逐项迁入和验证 |

## 其余必需维度

- 54 个 plan_ 文件内部特殊实现、回调、布局与副作用路径。
- 39 个表达式规则及顶层未包裹步骤；规范化继承不代表全部条件已验证。
- 各实现的类型/NULL/collation/参数/低内存/spill/并行/取消矩阵。
- API、SQL、扩展、Catalog 和嵌套规划入口，以及配置和目标平台。
