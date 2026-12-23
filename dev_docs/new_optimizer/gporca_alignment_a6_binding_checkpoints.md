# 绑定完成依赖与原生过滤候选准备

本切片关闭过滤准备组合中的重复匹配、局部暂停丢绑定及已成立 JOIN 条件残留问题。完整 Task 8–10、A5/A6 继续开放。见[验收证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_binding_checkpoints_v1/result.json)。此前[原型诊断](gporca_alignment_a6_binding_repeat_diagnosis.md)的工作量数字保留其历史身份。

## 框架与原生职责

NativeRuleSearch 在完整规则应用后记录实际读取的原始组、活动成员顺序与性质输入；匹配失败的分支也纳入依赖。依赖包含别名槽及完整等价逻辑图，使用查询内精确比较的身份复用。性质仍由 NativeFilterProperties 和原生服务推导，不引入另一套谓词算法。记录先于候选插入取快照、全部成功后发布；局部数值或时间额度、截断、取消及错误均不发布整次应用的完成记录，阶段重置清除应用检查点。

NativeBindingCursor 在 STOP_SEARCH 后保留孩子的遍历进度与尚未发布的完整绑定，避免跳过 Cartesian 组合。读观察回调前后检查 Memo 版本及表达式数量，拒绝回调修改后的过期绑定。

Memo 对不抛错、非 volatile、无屏障的 Filter 合取使用完整表达式等价和重复计数判断身份，保留原始表达式顺序与重复次数；其他表达式继续有序比较。规范组的恒等槽依赖使用标记，真实别名仍记录完整映射。

原生映射 Filter 将安全的自身谓词交给普通孩子 Filter 下推，继续由原生逻辑重写列映射；仅实际输出绑定相同时移除空布局包装，危险求值边界保持。

INNER JOIN 的完整 ON 条件可作为输出行保证性质，外连接不作此推断，NULL 安全比较不会变成普通等式。过滤规则显式声明原始根孩子的性质依赖，在复制出的片段改写前使用原始坐标消除已成立条件；该读取同时进入逐绑定和整次应用的完成键。此前残留跨列等式在同批候选合并后形成间接环，正式修复在候选准备处处理，Memo 环保护保持。

## 验证与边界

- 实际 RED 覆盖热匹配、宽恒等布局、纯合取身份、观察回调修改、十八组合暂停恢复，以及 JOIN 性质/输入事实失效。此前完整 CBO 的两项阶段回归作为失败证据保留，未修改原断言。
- 原 Q16 的300000预算、全部规则及两种剪枝下完成，固定物理根重复执行校验完整类型与元组；未增加预算或缩减合法候选域。
- 最终定向与相邻控制：**ran tests: 74 passed, 0 skipped in 13s**。
- 六份公共 SQL 默认及 warnings、serializer、disabled、projection、bindings 五配置通过。
- 原生过滤下推影响面：**ran tests: 76 passed, 1 skipped in 21s**，条件跳过为缺少 tpcds 扩展的1项，继续保留未完成边界。
- 当前完整 CBO：**ran tests: 738 passed, 0 skipped in 186s**。
- 20535项源码、10项运行输入在最终批内稳定；原有290项工作保持。
- 原 DISTINCT/AVG 的剩余计划门及失败后的语句继续待办；全族、规则、入口、完整框架/产品/资源验收、固定候选成本校准、完整提交树构建和最终 review 均未由本切片关闭。
