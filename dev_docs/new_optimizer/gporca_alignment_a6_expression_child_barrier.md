# 初始表达式探索复用已完成的孩子闭包

GPORCA 的 `CJobGroupExpressionExploration::EevtExploreChildren` 完成孩子探索后，`EevtExploreSelf` 才调度当前表达式的规则。DuckDB 的初始表达式 Job 也把孩子闭包和规则应用作为两个阶段。表达式身份保持有效、当前孩子均已完成探索时，即使本组新增成员，也可以继续派发当前规则。变换 Job 的所有者及作用域证明从规则调度时取得，排队后的绑定、统计和全局依赖仍按现有规则校验。孩子失效或有局部限额时，重新走孩子依赖调度。

交错测试在孩子 Job 完成后增加等价成员，分别改变所属组和孩子组。只改变所属组时，原表达式 Job 的执行次数由 4 降到 3，孩子只探索一次，新增的所属组成员仍应用规则。孩子实际改变时，原表达式仍等待第二次孩子探索，规则看到新增孩子绑定。局部规则和全局规则均覆盖，45 项定向和相邻检查通过，0 跳过。

Q16 完整搜索的九项候选图及成本对照一致，可选工作 361101→360437，必需工作 277455→277393。两种剪枝模式仍耗尽原 300000 产品预算。[运行结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_expression_child_barrier_v1/result.json)
