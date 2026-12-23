# A5.4：INNER Join 外部统计切片

范围：在 Projection/Filter 外部统计服务之上接通 INNER Join 的选定孩子与外部条件。Task 6 / A5.4 仍进行中；其他 Join 语义、实际相关固定执行、CTE 和重扫/物化不以本切片关闭。

## 流程与原生服务

1. 将节点副本的条件分成本地条件和包含外部引用的条件；不改变 Memo、物理孩子位置或原始输出坐标。
2. 本地条件交给既有原生 Join 服务；全部条件均为外部条件时，先用原生 CrossProduct 服务取得两个选定孩子的局部组合统计。这里延用原生估计器，不另建 Join 选择率模型。
3. 保留完整局部查找布局，包括已被 Join 输出 projection map 隐藏、但谓词仍需要的列。单次调用的外部域通过既有 scope 校验与临时绑定接入。
4. 随后复用原生参数过滤服务处理外部条件，最后仅冻结原始输出列。范围/NULL、NDV、列表缩放与语义上界沿用既有原生服务；不乘外层总体行数。

Join 可能重复输入行，因此组合统计不继承孩子唯一性/unique keys；真实域上界仍保留。只读元数据沿原生缩放策略复制，源快照保持不变。普通无外部引用的 Join 仍走原有派生路径。

流程对应已冻结的 `CJoinStatsProcessor::DeriveJoinStats` 中“本地连接条件 → 外部引用条件”次序，以及 `DeriveStatsWithOuterRefs` 的单次调用统计语义。当前 DuckDB 原生本地 Join 估计仍包含保守启发式；本切片没有把它宣称为完整分布模型或成本校准。

## 验证与边界

初始用例出现 1 项测试、4 处预期行为失败，原因均为缺少 COMPARISON_JOIN 外部统计服务。最终定向 **3 项**、相邻 **112 项通过，0 跳过**（计数重叠，16 秒）；验证期间相关 104 份源码、7 份运行文件、11 份参考身份一致，原有 43 份工作文件保留。原生 helper 源码未变，核对指纹后复用前一切片的 113 项原生统计证据，没有机械重跑完整 CBO 门。验证结果见[切片证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_join_statistics_v1/result.json)。

- 定向夹具：左侧 12 行/NDV4，右侧 5 行/NDV5。无本地条件时，参数等值作用于左/右列分别估计 15/12 行；有本地等值连接时，既有原生本地 Join 估计为 12 行，随后参数过滤估计 3 行。域外参数得到语义空集和上界 0。
- 覆盖参数落在左右孩子、比较方向互换、输出隐藏谓词列、缺少作用域拒绝及源元数据/Memo 不变。Engine 夹具检查 current 0/baseline 1 的完整快照对与输入身份；它是框架统计传播证据，不是相关 SQL 执行证据。
- LEFT/RIGHT/FULL、SEMI/ANTI 及其右侧形式、MARK/SINGLE 的自身外部条件继续明确拒绝，防止误套用 INNER 的过滤语义。这些能力仍属于后续实现范围。

原生相关物理入口仍保持能力检查；实际执行/rebind、CTE producer/consumer 回推和重优化/等待，以及重扫/物化构造、成本、owner、副作用、未知统计、资源拒绝、取消/关闭仍待完成。A6 全产品门与性能验收尚未完成。

## 后续能力更新

[SEMI/ANTI 及其右侧形式](gporca_alignment_a5_4_outer_semi_statistics.md)现已接通完整原生 Join 统计与保留侧参数域，替代上文历史切片中这四种类型的拒绝边界；LEFT/RIGHT/FULL、MARK/SINGLE 仍拒绝自身外部条件。CTE 等后续范围按[最新 Task 6](gporca_alignment_a5_a6_plan.md)记录，不重复实施历史段落中已完成的项目。

后续状态：[Outer/MARK/SINGLE 外部统计](gporca_alignment_a5_4_outer_preserved_statistics.md)已接通普通形态，替代本文历史切片中这五种类型的拒绝边界；特殊形态与 SQL 准入保护仍保留。剩余范围以[最新 Task 6](gporca_alignment_a5_a6_plan.md)为准。
