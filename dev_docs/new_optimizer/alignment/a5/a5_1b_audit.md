# A5.1b：Aggregate / SetOp 验收核对

状态：Task 2 完成；A5.1 整体和 A5/A6 仍未完成。生产实现的最后改动为 `6bb4ae582d1`，后续补充验收测试。最终稳定核心检查为完整 `[cbo]` **520/520、0 跳过**，见 [闭合记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_task2_closure_v1/result.json)及[身份记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_task2_closure_v1/identity.json)。

| 要求 | 当前实现及实际证据 | 结论 |
|---|---|---|
| 固定子选择后重算完整输入、输出、groups、布局及比较工作 | `FinalizePlanCost` 消费 current/baseline 对，四种聚合与六种 SetOp 均进入原生准备服务；分别观察到小数行数成本冻结的 RED，再修复。[聚合](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_aggregate_cost_v1/result.json)、[集合操作](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_setop_cost_v1/result.json)。 | 完成 |
| 函数元数据、perfect 范围和 hash 内存描述随选定子变化 | `FunctionInputStatistics` 映射选定快照至原始列坐标；同一个 `PrepareAggregateCost` 重建原生绑定及布局。相同行数、不同范围/NULL 事实不复用旧聚合程序；代表统计不能提前删除可由选定统计满足的候选。[资格回归](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_aggregate_eligibility_v1/result.json)。 | 完成 |
| 相同属性/资源下与受控空间穷举对照 | hash/perfect × 三种子统计；六种 SetOp 各在 3×3 子统计中核对成本、输入/分组及 bag Window 行数。零/可选预算、开关剪枝均覆盖，SetOp 共 216 次定价对照。夹具直接操作原生入口，未把任意零预算搜索称为全局最优。[受控空间](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_selected_space_v1/result.json)。 | 完成 |
| grouped/ungrouped/perfect/partitioned、DISTINCT/ALL、未知统计 | 固定图覆盖普通/无分组、DISTINCT、有序聚合、perfect 与原生分区源/列别名。聚合未知统计保留 nullable count 参数；SetOp 24 组合保留未知 current/baseline/物化标志。有状态实现严格内存模式拒绝，无状态 UNION ALL 可合法接纳。[聚合边界](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_resource_contracts_v1/result.json)、[最终检查](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_task2_closure_v1/result.json)。 | 完成 |
| NULL、字符串、嵌套类型与固定执行 | 小数估计聚合及 SetOp 的固定图各十二组合，含 NULL、VARCHAR、LIST 键和重复值；相同物理根重复执行、完整结果与原生 SQL 或明确字面值比较。完整 `[cbo]` 还覆盖配方抽取和生命周期。 | 完成 |
| 硬资源拒绝、spill、取消/错误恢复 | 已有小内存 SQL 门验证准入/拒绝；256MB/64MB 压力用例验证完整结果。另在持久源、64MB、单线程下，选定的 500 万组 hash 图在 Memo/Binder 销毁后执行两次，每次真实查询 spill 计数大于零。第二个选定 SUM/AVG 元数据回调中异常/取消，父成本、seed、winner 均未发布；失败引擎拒绝重用，同连接新 CBO 查询恢复。[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_1_resource_contracts_v1/result.json)。 | 完成 |
| 旧路径退出及集成回归 | 不再使用 UNION ALL 仅读取 `child.cost` 的旧通路；聚合实际定价必经选定输入准备，不把代表组暂存程序直接发布为可执行成本记录。稳定完整 `[cbo]` 520/520；源码、运行文件及原有工作区指纹核对通过。 | 完成 |

验收界限：这些结果证明 Task 2 对已接纳聚合/集合操作的迁移合同。它们不证明整个 A5.1、完整产品入口覆盖、默认路径/所有配置、平台或性能校准完成。原始点估计、原生成本下限/饱和和语义硬上界保持独立；受控统计的 1KB 优化器限额不等于数据库实际 RSS 限额。所有历史夹具修正及其真实 RED 范围均保存在对应结果记录中。

下一步为 Task 3：审计 Window、Sample、TopKey、UNNEST 的固定统计/配方及列表来源，并覆盖全部已接纳实现和特殊入口。后续 A5.2–A5.5、全族迁移和 A6 完整产品/校准门仍按主计划推进。
