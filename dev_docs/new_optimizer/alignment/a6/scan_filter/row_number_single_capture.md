# ROW_NUMBER 扫描候选只构造一次

GPORCA 的 `CEngine::InsertXformResult` 消费带来源的变换结果，将结果交给 Memo。DuckDB 的 ROW_NUMBER 已经由表扫描重写产生候选，但 Memo 插入时会再跑一次原生重写，重新分配扫描和投影，再逐字段与候选对照。

基线回归在第一个候选节点插入前观察到 13 次中断检查。原实现也接受了把源 BIGINT 列和 ROW_NUMBER 输出互换的映射，Memo 版本从 2 变为 5，表达式数量从 2 变为 4。SQL 类型相同无法证明输出语义相同。

工厂复用 TopKey 已有的封存边界，留下唯一的一份扫描和投影。Memo 核验窗口及扫描实例、组关系和候选结构，使用借用的槽映射逐列对照候选到目标的坐标。普通候选的扫描调用与布局校验继续生效，封存的 ROW_NUMBER 候选无法暴露可变表达式或追加节点。

回归验证同类型错序在发布前被拒绝、已回滚的窗口编号重用时旧候选被拒绝、归并后的有效别名仍能插入和执行。三循环通过生产规则映射，以完整输出值验证坐标方向；原生窗口的合法性边界、停止、中断、禁用和零工作量也有相邻测试覆盖。

首个节点插入前的中断检查由 13 次降至最多 6 次。ROW_NUMBER、TopKey、Memo 及原生规则共 146 项定向和相邻测试通过，0 跳过。

Q16 完整搜索的九项候选及成本对照一致。可选工作前后均为 366651，必需工作前后均为 279241。 原 300000 门在两种剪枝设置下仍耗尽。其余适配层迁移和原预算验收继续开放。[运行结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_row_number_single_capture_v1/result.json)
