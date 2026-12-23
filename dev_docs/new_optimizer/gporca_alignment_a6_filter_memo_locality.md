# Task 8 / A6：Memo 输入性质与局部过滤变换

> 后续：[范围分区绑定修复](gporca_alignment_a6_partition_binding.md)已通过原 Q16 严格预算门，完整 CBO 为725通过、0失败。本文Q16失败是历史切片纪元；原 DISTINCT 第431行与 AVG 第38行成本门仍开放。

> 后续：[投影省略定价修复](gporca_alignment_a6_projection_omission_cost.md)已恢复过滤 DISTINCT 计划门，当前原CBO DISTINCT为22通过/1失败。下文21/2及投影误计价是本过滤切片的历史诊断与验证纪元；原第431行、AVG及Q16继续开放。

状态：**已形成可评审的实现检查点，完整 A5/A6 未完成**。基线 `42cef4d0796`；[结果与身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_filter_memo_locality_v1/result.json)、[原始证据](acceptance/artifacts/alignment/a6_filter_memo_locality_v1/README.md)。最终验证为 `validation_v3`；先前 `validation_v2` 的六个失败完整保留，不能混用源码身份或数字。

## 原生流程与性质依赖

`native_relation_filter_pushdown` 改为根和直接孩子的局部匹配；保留原生过滤所需的线性 Filter/Scan 链，独立 Projection/Aggregate/Join/Set 子树作为原 Memo 组交给子 Job。原生产整区域入口已替换，完整 FilterRegion 仅保留为节点分类和测试闭包参考。

`NativeFilterProperties` 为查询内原生适配服务：逐个逻辑表达式复制一个节点与不透明孩子，复用同一 `FilterPushdown::CollectGuaranteedFilters`，不复制完整代表树或实现第二套 SQL 推导。依赖键包含被读取逻辑图、原始/canonical 组及输出槽映射；物理替代不充当逻辑事实。缓存按 Memo 版本失效，异常和正常局部停止均不缓存半份结论、不发布部分谓词。

保证谓词与完整纯谓词蕴含复用原生 FilterCombiner；optional pruning hint 只查询同一提示的可用性，不能作为行条件。相同基础类型但不同 collation 的单列保证返回未知，不能强制改类型。Pullup 所需可靠约束在片段中临时显式化，Pushdown 仍走原生服务；结束后移除已蕴含约束并恢复准确的不透明组边界。原生 256 步推导、复制/异常/volatile 屏障与原工作预算保持。

## 有限等价归并与驻留身份

原始嵌套冗余 WHERE 会把外层 Filter 化简到已存在的孩子。对照当前本地 GPORCA 的 duplicate group、ContainsCircularDependencies、有限绑定/统计/实现流程，Memo 允许这种直接等价归并：保留有限代表，逻辑自依赖表达式仍有稳定身份和索引，但不参与活跃绑定/实现，也不能显式物化为树。物理 enforcer 的同组子请求保留。多组间接环继续拒绝，未据此声称完整递归绑定能力。

已有有限代表不会仅因其他替代具有祖先边而被换掉；候选重新发现较早驻留的组时，复用其 canonical 身份并校验/反转原始输出双射。这修复了新目标把旧组吞并后，预算停止时种子方案成本从 70.5635 上升到 76.5635 的回归；修复后选中与 incumbent 均为 70.5635。求值发生身份、相关作用域、类型/列双射及失败回滚检查保持。

## 原生计算投影拆分固定点

完整回归暴露了 PRESERVE_COMPUTED 模式重复拆分的问题：普通与保留可抛错计算的两种形态连续重写均从 3 个投影增长到 4、5 个。原 SplitProjection 仅在全部输出被过滤引用时停止，未引用的纯列也会导致新的透传外层。

现仅在拆分确实将未引用的计算移到过滤之后时建立新层；剩余输出只有纯列引用时保留已有投影。未引用的可抛错/volatile 计算仍受原屏障保护。探针分别稳定在 2、3 个投影；C++ 测试三轮重写及六次完整类型/结果执行通过，包含 NULL 和被过滤掉的非法字符串。原 HAVING 的 1287 组/任务上限失败已消除；这是有界进展修复，不是成本系数或算法选择调整。

## 验证范围

| 检查 | 当前结果 |
| --- | --- |
| 定向归并、过滤、HAVING、阶段成本与恢复 | 27 通过，0 跳过 |
| 独立翻译单元 | 5 通过 |
| 原生过滤 / 相邻控制 | 27 / 53 通过，各 0 跳过 |
| 五份公共 CBO SQL：默认及五配置 | 每组 5 通过，0 跳过 |
| 完整 CBO | **721 通过 / 1 个已知 Q16 失败 / 0 跳过，186 秒** |
| 相关原生 SQL：默认及 serializer | 每组 9 通过，0 跳过 |
| 原 DISTINCT / AVG：原生默认 | 23 / 1 通过，0 跳过 |
| 原 DISTINCT / AVG：手动 CBO 配置 | **21 通过 / 2 失败；0 通过 / 1 失败** |

七种小空间在局部规则收敛后，再运行原完整区域原生变换，不新增 Memo 状态。新增实际定价候选在销毁 Memo/优化对象后，同一物理图重放两次，完整 INTEGER 包为 `8,8,9`。五项底层归并用例核对有限身份、两种归并方向、非恒等槽映射、原始布局、同余重新索引及错误映射回滚；这些与上表计数重叠，不是额外累计通过数。

20533 个源码/输入、10 个实际运行/runner 输入的身份稳定，原有 43 项工作哈希保留。证据绑定含已有未提交工作的工作区；不能代替完整提交树独立构建/测试。19 个相关源文件通过官方格式检查，明确跳过未安装的 typos。

## 未关闭的计划与成本门

CBO 的 `distinct_ungrouped_filter_plan.test:13` 从此前通过回退为失败：原 DISTINCT 总计由 22/1 变为 **21/2**。这是新增未完成项，未移除或放宽原断言。

[当前 ABI 诊断](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_filter_memo_locality_v1/validation_v3/filtered_distinct_ranking_gap.json)显示搜索完整结束（28910 工作），四个实际定价根均存在、逻辑导出均得到 BIGINT 2。新推下过滤的原 COUNT DISTINCT 成本约 35.0176，显式去重加 COUNT STAR 约 35.0254。四套固定原生配方均成功构造且实际物理投影数都为 1，但显式去重多出的两层恒等逻辑投影仍各被计价 2。应修通用原生投影省略与定价的一致性，再复验计划门；不能强选算法或调整系数来迎合正则。当前只有逻辑导出和固定配方构造证据，不冒充新增物理执行计时/峰值测量。

原 `distinct_aggregate_rewrite.test:431`、AVG 第 38 行及 Q16 完整搜索仍失败；失败文件后续语句未据此宣称验证。当前代码检查点不关闭这些门。

## 后续顺序

先修原生恒等投影省略与实际定价的一致性，保留真正的重排、常量和计算成本；再继续 Q16 性质/候选/上下文工作及 DISTINCT/AVG 实测校准。原 300000 产品预算、规则集合和严格断言保持。

Task 8 全函数/类型/策略与算子族、raw Delim/LATERAL、其余 Join、递归/共享/动作/扩展入口、全部规则与旧代码退出继续开放。Task 9 完整语义/配置/并行/资源/取消/重绑定/恢复，Task 10 固定候选执行/留出/峰值校准、完整提交树独立验证和最终独立 review 也继续开放。

## 远端集成

实现提交 `e2b610e0f7d` 后，正常合并远端 `c559e29e2bc` 至 `9a4732af2335`，无冲突。17 个源码输入差异含公共文件系统磁盘空间查询及未启用的 RocksDB 源码/脚本；19 项专项源文件与原有 43 项工作保持。公共文件系统位于当前构建图，已串行重建 9 个目标；新纪元20534源码/10运行输入稳定。集成检查为 ran tests: 27 passed, 0 skipped in 7s；文件系统 ran tests: 72 passed, 0 skipped in 10s；公共SQL ran tests: 5 passed, 0 skipped in 1s。完整721/1仍是合并前的独立源码纪元，没有冒充合并后全量结果。详见[集成记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_filter_memo_locality_v1/integration.json)。
