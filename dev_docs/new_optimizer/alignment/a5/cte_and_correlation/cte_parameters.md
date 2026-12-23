# A5.4：CTE 选定参数与原生构造交接

更新：2026-12-10。状态：本切片已验证；Task 6 / A5.4 及 A5/A6 整体仍未完成。

## 构造参数

CTE consumer 的源属性在优化期间来自选定 producer 和当前线程、保序策略。
此前提取结果未携带这些构造假设，提取后改变配置可能使最终原生构造与已定价属性不一致。

`NativeCTEParameters` 保存线程数、保序设置、声明布局中的 producer 类型、物化策略，
以及已知的 producer 源顺序和 batch-index 声明。
实际定价完成后生成不可变共享参数，经候选配方、最终选择提取传到原生构造器。
类型使用 CTE 声明的 producer 槽布局，与提取阶段恢复 producer 列顺序的既有投影配合。
相同行数不代表相同构造参数，携带参数的最终配方不复用仅按行数等信息索引的配方。

构造器要求每个 CTE 都携带参数，其他实现不能夹带 CTE 参数。
整图类型解析和 CTE 作用域预检后，核对配置、producer schema（含 collation）和物化策略；
这些检查发生在原生依赖回调之前。
沿用原生 CTE 工厂构造 producer/query 后，对已知源声明与实际 producer 再做核对。
未知声明保持未知；不能用无参数的旧构造路径绕过检查。

## 原生执行模式

构造参数不等于最终 fanout 模式。原生管线构造要看完整 consumer 图、sink/collector、
依赖环回退和全局算子内存预算，才能选择 streaming、materialized 或 hybrid。
`PipelineBuildState` 对部分 serialized fanout 使用 producer 行数和类型宽度估计物化大小，
在全图内存预算内选择物化或流式路径；这不能由 CTE 局部统计单独替代。

本切片保留原生模式选择和执行期状态重建。
最终模式对应的定价、资源准入、重扫/物化所有权仍属于后续 Task 6，不能将本切片视为这些合同已完成。

## 验证范围

[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_parameters_v1/result.json)与[身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_parameters_v1/identity.json)。

- 修正测试夹具后，初始行为测试复现两处失败：提取后改变线程或保序设置均未拒绝。
  同一源码上的三种模式对照已通过，确认没有靠修改原生模式来满足新的拒绝条件。
- 缺少参数、错误 producer 类型/列数、物化策略改变、其他实现夹带参数在依赖回调之前拒绝。
  已知源顺序及 batch-index 声明与实际 producer 不符时拒绝；nocase schema 正常构造，移除 collation 后拒绝。
- 最终定价配方与提取结果共享同一不可变参数；列类型复制逐列计入既有搜索预算。
- 三种实际模式各固定根执行三次，共九次，释放优化/绑定对象后继续执行；结果类型和全部元组与独立 oracle 一致。
  streaming 单 consumer 聚合返回一行，materialized 双排序 consumer 返回九行四列，hybrid 返回三行三列。
  每次核对实际模式及 working table 行数：streaming 为零，另两种为三。
- 最终定向 15 项通过、0 跳过；包含上述五项新增测试及已有 CTE 物理属性、重优化、固定构造和提取回归。
  相邻 218 项通过、0 跳过、29 秒（两组计数重叠）。
  131 源码、7 运行文件和 17 参考在验证前后相同，原有 43 份工作文件保留；范围格式与 diff 检查通过。
  参考沿用既有实际读取快照，不宣称统一上游版本或完整依赖闭包。
本切片不重复完整 CBO、默认/配置和性能门；Task 6 收尾及 A6 的完整门仍有效。

## 后续

补齐独立不同 consumer 要求及完整属性组合、模式相关成本/内存与资源拒绝、重扫/物化、
未知统计和实际取消/关闭；合同齐备后接通 CTE 主入口。
其他相关/递归/特殊入口、阶段实际策略、全族迁移和 A6 全部验收继续保留。
