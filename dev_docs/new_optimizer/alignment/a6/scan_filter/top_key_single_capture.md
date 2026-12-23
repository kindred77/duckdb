# TopKey 候选只执行一次原生改写

GPORCA 的 `CEngine::InsertXformResult` 读取规则产生的结果，并携带变换与来源表达式身份交给 Memo。DuckDB 的 TopKey 此前复制同一绑定两次，分别调用 `GroupByTopKey::TryRewriteRoot` 并捕获两份候选，再在插入前比较它们。测量用例在同一个候选的准备阶段观察到聚合参数绑定数据复制 4 次、消耗 66 个生成工作单位。

现在由 TopKey 工厂捕获并封存一次原生改写。Memo 插入时核对 Memo、源表达式、目标组和输入组的实例，以及输出映射和剪枝器身份。一般规则仍可构建候选；封存的 TopKey 候选拒绝追加表达式、修改分区估计及公开原始根快照。公共提交路径只借用根的输出绑定。片段仍逐节点核对输入边界，Memo 仍根据整个候选图检查可达性并执行可取消的逐节点插入。

测试覆盖已封存候选的变更拒绝、错误目标与映射、其他 Memo、局部停止和中断，同一输入因等价归并形成别名后仍可插入。另一条回归把临时 TopN 来源回滚，再以不同 LIMIT 复用相同的 GroupId 与 GroupExpressionId，验证旧候选被拒绝且 Memo 保持完整。

单份候选对同一聚合参数绑定数据复制 2 次，生成工作低于 50。TopKey 原生入口与固定根执行、Memo 及相邻规则共 141 项通过，0 跳过。

Q16 完整搜索的九项对照一致。可选工作前后均为 366651。必需工作前后均为 279241。 原 300000 门在两种剪枝模式下仍耗尽，完整适配与验收范围继续开放。[运行结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_top_key_single_capture_v1/result.json)
