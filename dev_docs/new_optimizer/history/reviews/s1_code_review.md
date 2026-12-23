# S1 整体代码审查

- 基础：`5d5214a88542edb39e3221dfb77829907ef682fc`；审查工作区新增源码与测试，未把历史草稿当作实现。
- 方法：按 executing-plans/requesting-code-review，由独立上下文只读审查一次整体实现；同一审查者随后只复核原三项修正。审查者未改文件、未构建或重跑测试。
- 结论：初审发现三项 Important；修正和具体回归经定向复核，三项均可关闭，无剩余原审查阻塞。

## 发现与修正

1. **非代表组与同余表达式的列坐标。** 初稿公开 Merge 使用 canonical 当前坐标，但内部重建索引还将非代表表达式的布局当作所属组代表布局。P/Q 为同一 table index、相同常量输出、不同 dummy 输入，X 与 Q 具有非恒等映射时，合并 dummy 输入触发 P/Q 同余会错配。修正后公开映射统一为调用方参数组的原始逻辑 slot，内部通过 OutputSlots 转换；BuildExpression 分离各表达式实际输出布局，同余闭包先对齐表达式 slots 再合并组。参数别名链、重复合并及 P/Q/X 案例均有回归。
2. **表入表出 GET 透传列。** projected_input 是子列位置，原实现只复制而未随子组布局重映射。S1 收紧 traits，捕获前明确拒绝含 children/projected_input/input_table_types 的 GET，留待对应原生能力接入阶段支持。
3. **空 occurrence 共享 DAG 的遍历。** 原计量只约束 token 数，纯共享子图仍可能指数遍历。修正为 canonical 组摘要缓存，并以溢出前检查的 expanded_nodes 累加约束重复边的展开量；纯 SEMI join 共享 DAG 也会提前在 occurrence 阶段拒绝。

四个新增失败断言在 `build/s1_review_red.log` 实际观察，修正后 `build/s1_review_green.log` 为 25 用例、487 断言通过。最终日志归档与源码身份以 S1 验收报告为准。

## 未判定范围

生产 optimizer 尚未接入；本次不判定 secure view/DML CTE lowering、未绑定参数延迟物理化、Catalog/统计变化下 rebind、搜索预算耗尽时 incumbent，以及 EXPLAIN/扩展/嵌套规划全链路。这些按既有阶段矩阵保留至 S2–S5，不以 S1 小闭环声称通过。
