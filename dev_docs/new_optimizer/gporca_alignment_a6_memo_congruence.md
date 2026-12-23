# Memo 合并后的活动表达式去重

本切片已验证。范围是 Memo 同余重建与活动成员不变量，不关闭 Task 8–10、A5 或 A6。见[验收证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_memo_congruence_v1/result.json)。

## 问题与参考

子组合并后，原来不同的父表达式可能成为相同表达式。现有 RebuildExpressionIndex 只处理所属组不同的同余表达式；组已经相同的重复成员仍参与绑定、变换和实现枚举。

对照本地 GPORCA 的 CMemo::FRehash 与 CGroup::MoveDuplicateGExpr：重建索引时将重复表达式移出活动列表，原对象保留。实际读取文件的 SHA-256 见[参考身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_memo_congruence_v1/reference.json)，不将本地参考指纹当成上游版本证明。本切片未搬入 ORCA/GPOS 依赖。

## 实现边界

- 使用现有完整表达式相等性及原始到 canonical 输出槽映射，哈希仅用于定位比较桶。不同输出映射继续保留。
- 从组的活动成员中移除重复项，保留不可变快照、原 ID、来源和显式导出能力；保留 canonical 代表表达式，包含其 ID 晚于其他成员的情况。
- 后续索引重建不重新激活已移出的 ID。沿用既有成员列表/索引的事务回滚，不新增第二套搜索路径或重复对象接口。
- 不改成本系数、产品预算、规则集合或执行算法。

## 验证

- 实际 RED：两种合并顺序均为 2 个活动成员，期望 1 个；原 ID/绑定检查通过。
- 四种合并/输出换序组合验证唯一活动成员、代表表达式与不同槽映射；两个导出组共 8 次关闭优化执行，列数和完整行值正确。
- 独立构建 13 步成功；18 项 Memo/别名/Binding/局部闭包/Q16 控制通过，0 跳过。Q16 保留原 300000 工作预算、两种剪枝及固定根重放检查。
- 六份公共 SQL 在默认及 warnings、serializer、disabled、projection、bindings 五种配置下各 6 项通过。
- 完整 CBO：**ran tests: 725 passed, 0 skipped in 196s**。
- 原 DISTINCT/AVG 的实际结果见证据，原计划断言不改；失败文件后续语句不冒称已验证。
- 20535 个源码输入与 10 个明确运行文件在验收批内匹配，原有 290 项工作指纹保持。完整默认路径、资源/并行/恢复、实测成本、干净提交树及最终独立 review 仍按原计划完成。

## 后续

待完成的映射 Filter 下推等五个文件与本切片分开保存，发布本切片后恢复继续处理。其严格预算回归未由本页关闭。全族/规则/入口迁移、既有 DISTINCT/AVG 计划门和 Tasks 9–10 保持开放。

## 远程集成

功能提交 f5d3bfa5285 已与远程 dad724e375b 正常合并，无冲突。四项源码差异仅为未进入当前构建图的 RocksDB 实现/测试与未调用的 CI 脚本；两个拥有源码、10 项运行文件及其修改身份保持。725 项完整 CBO 属于功能验收纪元，不将未运行的 RocksDB 门计为通过。见[集成身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_memo_congruence_v1/integration.json)。
