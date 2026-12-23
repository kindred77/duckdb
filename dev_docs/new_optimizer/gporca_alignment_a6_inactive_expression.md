# 等待中的探索 Job 与活动表达式生命周期

本切片仅关闭退出活动成员后的旧探索 Job 恢复问题。完整 Task 8–10、A5/A6 继续开放。见[验收证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_inactive_expression_v1/result.json)。

## 问题与实现

探索 Job 等待孩子时，子组合并可能使父表达式成为重复成员并退出活动列表。原 Job 在 Memo 版本改变后重置阶段，仍对旧 ID 调用规则。现有变换 Job 已丢弃旧版本，但无法阻止探索 Job 重新为已退出成员创建变换任务。

在探索 Job 因版本改变而恢复前，重新检查原 ID 是否仍在所属组的活动逻辑成员中；不在则正常结束。保留不可变 ID、快照与显式抽取能力，不修改预算、规则集合、成本系数或合法候选域。活动成员查询沿用 Memo 对重复成员和环的既有过滤。

本地参考 CJobGroupExploration::FScheduleGroupExpressions 遍历活动成员并排除环；本切片补的是 DuckDB 已排队 Job 的恢复边界，并非声称参考实现有相同版本判断。实际读取文件的[指纹](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_inactive_expression_v1/reference.json)不代表上游版本证明。

## 验证与边界

- 实际 RED：两种子组合并顺序均记录 1 次对退出成员的规则回调，期望 0。该轮仍有待完成过滤准备修改，但本用例的自定义规则不调用原生过滤准备；独立最终验收已移开这些修改。修复后搜索完成、产生候选、子组归并且活动父成员唯一。
- 独立构建通过；定向规则、Memo、别名、Binding、过滤局部闭包及原 Q16 控制：**ran tests: 54 passed, 0 skipped in 6s**。
- 六份公共 SQL 默认及 warnings、serializer、disabled、projection、bindings 五种配置通过。
- 完整 CBO：**ran tests: 726 passed, 0 skipped in 214s**。
- 20535 项源码、10 项明确运行输入在验收批内稳定，原有 290 项工作指纹保持。
- 原 DISTINCT/AVG 计划断言保持，实际失败结果见证据；失败后的语句尚未完整验证。

待完成的映射 Filter 下推五文件单独保存，发布后恢复。本次独立通过不能关闭该组合的原预算回归；完整族、规则、入口、语义/资源/恢复、成本实测和干净提交树验收继续按主计划执行。
