# A5.4：CTE 计划提取的身份与列布局

状态：本切片已验证；Task 6 / A5.4 及 A5/A6 整体仍未完成。

## 实现与边界

最终提取为每个物化 CTE producer 分配新 ID，并仅在其 consumer 子树内登记词法映射。
嵌套 producer 可以读取可见祖先，不能读取自身；脱离 producer 的独立 consumer 提取明确拒绝。
每个 consumer 的输出别名也分配新绑定，复用既有表达式与父节点列映射。
两次提取不共享原始或彼此的 producer/consumer 身份，不修改 Memo 快照。
这些变更限于 mandatory 最终提取，optional 规则片段的身份策略不变。

consumer 列顺序依赖其 producer 的原始布局。选中的等价 producer 若置换了输出槽，
提取器通过已有布局投影恢复原顺序，并沿用 `on_layout` 通知固定配方消费者。
复制出的 `CTEFilterDependency` 因别名已变化而清除；Memo 中原始保证字段保留。
没有引入另一套逻辑/物理优化器，也未改变原生 CTE 工作表及执行 owner。

## 验证

[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_extraction_v1/result.json)与
[身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_extraction_v1/identity.json)。

- 身份负回归复现沿用原始 ID 和跨提取重复身份，达到 Catch 100 处失败限制；实现后通过。
- 列布局负回归复现两处失败：类型顺序错误及原生固定构造拒绝。恢复 producer 布局后通过。
- 两种固定 Join 内核，每种两次独立准备；每个 Memo 提取两次并核对身份互斥，第二份构造后各重复执行三次。
  每次比较独立 VALUES oracle 的全部五行三列，包含重复键及 NULL，结果收集器确认固定根未被替换。
- 嵌套两个 producer、三个 consumer，含内层 producer 读取祖先；验证原始 ID/保证字段及 Memo 版本不变。
- 异型两列 producer 置换后恢复 INTEGER/VARCHAR，并通过原生固定构造；独立 consumer 提取拒绝。
- 最终定向 2 项、相邻 85 项通过，0 跳过、8 秒，计数重叠。相邻范围覆盖 Memo、片段/提取、原生规则、固定构造、选择、客户端及 CTE 统计。
- 冻结 125 源码、7 运行文件和 13 份既有参考在验证前后相同；原有 43 份工作文件保留，范围格式及 diff 检查通过。
  参考沿用前一切片的实际读取快照，不宣称完整依赖闭包或统一上游版本。
- 两次测试头路径编译错误已纠正，不作为功能 RED。未机械重跑完整 CBO、默认/配置或性能门。

## 后续

本切片证明最终逻辑提取及固定构造合同，不证明完整 CTE 搜索。
下一步接通原生工厂、producer 先选定后传给 consumer 的实际 child inputs，以及选定计划的完整搜索链路。
要求回推、producer 重优化、Job 等待/恢复、重扫物化属性/成本/资源及取消/关闭仍须继续实现。
相关其他形态、递归/特殊入口、阶段策略、全族迁移及 A6 产品和成本验收范围不缩减。
