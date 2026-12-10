# A5.4 逐项合同审计

状态：**审计进行中，尚未关闭 Task 6**。依据为[主清单 A5.4](gporca_alignment.md)、[Task 6 原始合同](gporca_alignment_a5_a6_plan.md)；以下将真实实现、已有行为证据、能力限制与未完成项分开。完整 A5/A6 仍须 Task 8–10，不能以本表或测试总数替代验收。

## 逐项对应

| 原始要求 | 实际实现及已有证据 | 本次审计结论 |
| --- | --- | --- |
| current/baseline 实际相关派生，深度/绑定/参数/发生身份 | `CostContext::DeriveStatistics` 从各自 outer/current/baseline 帧与固定孩子派生；请求验证查询/Memo/阶段、原始槽及类型。Projection、Filter、Aggregate、十种普通 Join 采用 DuckDB 统计服务。见[外部统计能力表](gporca_alignment_a5_4_outer_statistics.md)、[Aggregate](gporca_alignment_a5_4_outer_aggregate_statistics.md)、[保留侧 Join](gporca_alignment_a5_4_outer_preserved_statistics.md)。 | 服务与身份已有回归；canonical 只作参考锚点，不替代必要输入。服务可用不代表 raw depth 已有原生执行能力。 |
| producer/consumer 的请求和统计传播 | `ValidateStatisticsInputs` 验证 producer 的完整统计对、选定物理上下文和阶段/provider 版本；CTE 消费者即使没有关系孩子也强制重新派生。[统计](gporca_alignment_a5_4_cte_statistics.md)、[物理上下文](gporca_alignment_a5_4_cte_properties.md)、[提取](gporca_alignment_a5_4_cte_extraction.md)覆盖人口/布局置换与错误拒绝。 | 不能将相同行数的不同 producer 或 current/baseline 混用。 |
| 不同 consumer 要求回推、producer 重优化、依赖等待/恢复 | `ExpressionOptimizationJob` 在完整定价后取得 producer 要求，以同一 scheduler 创建 OPTIMIZE_CTE 子 Job，去重并抑制递归回推，父 Job 添加依赖后等待；query 在新 producer 帧下重新选择。见[重优化](gporca_alignment_a5_4_cte_reoptimization.md)、[独立 consumer 属性](gporca_alignment_a5_4_cte_independent_properties.md)。 | 实际 Job、请求与固定执行均已有证据，不是回调或 mock 搜索。互不兼容的排序由独立 consumer Sort 补齐。 |
| 原生物化属性、固定构造与内存 owner | 配方/提取保存 `NativeCTEParameters`，原生构造校验冻结线程、保序、schema、策略和源声明；working table/exchange/consumer 保持原生 owner。`PhysicalCTE` 的 Reset 在选择分支前清空旧人口，支持同图重新执行。见[参数交接](gporca_alignment_a5_4_cte_parameters.md)、[模式资源](gporca_alignment_a5_4_cte_runtime_memory.md)、[空人口](gporca_alignment_a5_4_cte_empty_population.md)。 | 已复用原生内部物化；不复制 ORCA 节点布局。模式随原生预算变化，不伪造规划时确定的最终模式。 |
| 物化及相关状态成本/资源准入 | CTE producer 成本只计一次，必需与条件峰值分开，不能将全部人口强加于可流式路径；严格已知请求拒绝估计。相关量词 MARK 的原生 COUNT 分组状态消费选定右孩子，计入原生布局/容量估计且不给 spill credit。见[CTE 准入](gporca_alignment_a5_4_cte_admission.md)、[量词 MARK](gporca_alignment_a5_4_quantified_mark.md)。 | 功能性定价和资源拒绝有行为证据，精确内存峰值、spill/RSS 与性能排名仍须 A6 测量。 |
| 真实完整执行、副作用、重复执行与未知统计 | CTE 共享/嵌套、三模式、独立排序、未知源、空→非空→空及参数/目录重绑定已验证。[默认相关 SQL](gporca_alignment_a5_4_correlated_client.md)和[量词 MARK](gporca_alignment_a5_4_quantified_mark.md)经完整 Planner、真实搜索及正常客户端预备图执行完整 oracle。 | 固定执行不以重规划或强选算法替代；规划不执行 producer，序列副作用按真实执行次数核对。 |
| 资源拒绝、取消、关闭及恢复 | 真实 OOM 后提高额度同图恢复；执行中异常/中断、单线程 Close、外部线程 Interrupt 等待中 producer 后恢复均已验证，源 active 归零，销毁图后 buffer 回基线。见[生命周期](gporca_alignment_a5_4_cte_lifecycle.md)、[外部中断](gporca_alignment_a5_4_cte_external_interrupt.md)、[模式资源](gporca_alignment_a5_4_cte_runtime_memory.md)。 | 不宣称任意阻塞 I/O 或并发 Fetch/Close 已受支持；完整产品并行与错误恢复组合仍须 A6。 |

## 重扫边界与退出项

`NativePhysicalCandidateProvider::SupportsRequest` 拒绝分布式、rescan、replay 和 mark_restore。原生 `PhysicalColumnDataScan` 为各 consumer/执行创建独立扫描状态，CTE 负责内部物化依赖；这些事实不等于可以在任意执行位置 rewind 当前流水线。多次 Execute 同一预备图也不能当作同查询内 replay 的证明。没有原生执行协议和调用方时不得添加虚假派生标志。

当前生产 enforcer 路径为 `NativePhysicalCandidateProvider::GetEnforcers` → 固定 Sort。[旧接口退出](gporca_alignment_a5_4_enforcer_exit.md)已删除抽象函数、enum 和能力/结果结构，全部 C++/hpp 无剩余引用。纯属性匹配保留，四个旧模拟测试移除，真实内存表和分区源的 native Sort 构造、能力替换与非法请求控制通过。没有添加虚假 MATERIALIZE 能力。

## 关闭前仍需完成

已完成当前集成与退出门：407 目标重建、定向 7、相邻 23、完整 CBO 621/621、0 跳过，以及原生 spool 1 项均通过；200 源码/7 运行/26 参考前后一致，见[退出结果](acceptance/artifacts/alignment/a5_4_enforcer_exit_v1/result.json)。旧 624 与当前 621 的差异是旧模拟测试退出和真实测试替换，不是以减少范围消除失败。

剩余具体审计点：`CTEProducerRequest` 在 query 没有 SQL order 时直接返回，当前重优化只映射 SQL 排序；`SourceRequestRouting::CTE_QUERY` 将源能力要求传给 query 孩子，尚未证明同一 producer 下不同原生 source order/batch 能力及成本备选能满足 consumer/根请求。已有独立 consumer 测试检查的是固定 producer 的能力，不足以排除此流程缺口。下一步以真实原生聚合实现备选、零/正常预算检验完整搜索与固定构造，若失败按实际 RED 修复；现阶段只记录未证明项，不宣称已复现行为缺陷。

原 Task 6 四类合同仍为关闭依据，上表已有证据继续保留；不能把这一 producer 要求传播问题转移到 Task 8/A6 来关闭本项。Task 8 原有全族/规则/入口范围（包括递归、非默认 Delim、特殊表函数与扩展）不缩减。完整产品的资源/并行/取消/配置矩阵、RSS/外存与成本留出校准继续按 A6 原门推进。

本审计尚未作出 Task 6 完成结论。A5.5 已验收，不重开；A5/A6 完成仍需其余全部要求和最终整分支审查。
