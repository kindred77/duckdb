# Expression 探索跨无关修订收尾

回归在局部变换排队后插入无关逻辑计划。变换在当前修订下成功执行，原 Expression 任务仍因修订变化结束，将收尾交给 Group。同一个孩子随后被创建了两次 Group 探索任务。

GPORCA 的 `CJobGroupExpressionExploration` 等待孩子及变换任务完成，在 `EevtFinalize` 发布 Expression 的探索状态。DuckDB 的初始任务在修订变化后核对源组性质、孩子探索状态及每条匹配规则的完成记录。这些证据仍有效时，由原任务发布完成。全局依赖、额度限制或缺失的规则证明继续由 Group 重验，阶段和回滚沿用现有任务身份及会话边界。

11 步单并发构建和 68 项定向检查通过。局部规则走原变换任务，孩子探索任务从 2 次降至 1 次。全局规则、孩子实际变化、缺少当前统计证明及规则限额的对照仍保留 2 次孩子探索任务。

Q16 完整搜索的九项诊断对照一致，成本 DAG 差异为零，选中计划与成本保持。可选工作从 473070 增至 473071，差异为 1 个上下文检查单位。必需工作保持 305203。两种剪枝模式仍耗尽原 300000 预算。

按准确测试名分九批执行了 809 项 CBO 用例，808 项通过、1 个原预算用例失败、0 项跳过。

原 DISTINCT 与 AVG 验收分别在第 431 行和第 38 行失败，失败之后的语句未计入覆盖。第 1–6 项整体验收继续开放。[验收记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_inflight_expression_closure_v1/result.json)
