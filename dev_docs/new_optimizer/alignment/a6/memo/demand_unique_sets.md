# Memo 按需派生子组唯一键

原先读取冻结表达式的结构唯一键会先遍历所有子组。对有主键的表执行 `SELECT k, count(*) FROM uq_demand GROUP BY k` 时，聚合从分组列就能建立键，但冷读取仍调用了一次扫描表目录。回归同时用 `SELECT k FROM uq_demand` 验证投影确实依赖扫描键。

GPORCA 的 `CLogicalGbAgg::DeriveKeyCollection` 直接使用全局聚合的分组列，投影通过 `CLogicalProject::DeriveKeyCollection` 请求子键，`CExpressionHandle::DeriveKeyCollection(child_index)` 从子表达式或 Memo 性质取键。DuckDB 中，本地算子读取冻结布局，在需要透传或映射键时才请求子组证明。Memo 在这个请求边界处理递归、别名坐标映射和缓存版本。本地推导继续检查所请求的子键是否属于孩子布局，并保留输出中可见的键。

21 步单并发构建通过。回归中，分组聚合的扫描目录读取从 1 次降到 0 次，投影保持 1 次，两条路径均取得预期输出键。32 项 CBO 定向检查及 116 项关系统计和 `LIMITED_DISTINCT` 相邻检查通过。冻结的 805 项 CBO 用例分九批执行，804 通过、1 个原预算失败、0 跳过。

完整搜索的九项诊断对照一致，成本 DAG 差异为零，可选工作 476455、必需工作 305203。两种剪枝模式仍耗尽原 Q16 300000 预算，DISTINCT 第 431 行和 AVG 第 38 行仍失败，失败后的语句未计入覆盖。最终验证前后核对了 20547 项源码、10 项运行输入、19 份参考和原有 290 项内容。此处记录当前工作区的验证，独立提交树验收及第 1–6 项仍开放。[验收记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_demand_unique_sets_v1/result.json)
