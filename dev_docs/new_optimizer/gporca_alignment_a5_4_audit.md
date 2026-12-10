# A5.4 逐项合同审计

状态：**Task 6 / A5.4 已按原始合同验收**。依据为[主清单 A5.4](gporca_alignment.md)、[Task 6 原始合同](gporca_alignment_a5_a6_plan.md)；以下将真实实现、已有行为证据、能力限制与未完成项分开。完整 A5/A6 仍须 Task 8–10，不能以本表或测试总数替代验收。

## 逐项对应

| 原始要求 | 实际实现及已有证据 | 本次审计结论 |
| --- | --- | --- |
| current/baseline 实际相关派生，深度/绑定/参数/发生身份 | `CostContext::DeriveStatistics` 从各自 outer/current/baseline 帧与固定孩子派生；请求验证查询/Memo/阶段、原始槽及类型。Projection、Filter、Aggregate、十种普通 Join 采用 DuckDB 统计服务。见[外部统计能力表](gporca_alignment_a5_4_outer_statistics.md)、[Aggregate](gporca_alignment_a5_4_outer_aggregate_statistics.md)、[保留侧 Join](gporca_alignment_a5_4_outer_preserved_statistics.md)。 | 服务与身份已有回归；canonical 只作参考锚点，不替代必要输入。服务可用不代表 raw depth 已有原生执行能力。 |
| producer/consumer 的请求和统计传播 | `ValidateStatisticsInputs` 验证 producer 的完整统计对、选定物理上下文和阶段/provider 版本；CTE 消费者即使没有关系孩子也强制重新派生。[统计](gporca_alignment_a5_4_cte_statistics.md)、[物理上下文](gporca_alignment_a5_4_cte_properties.md)、[提取](gporca_alignment_a5_4_cte_extraction.md)覆盖人口/布局置换与错误拒绝。 | 不能将相同行数的不同 producer 或 current/baseline 混用。 |
| 不同 consumer 要求回推、producer 重优化、依赖等待/恢复 | `ExpressionOptimizationJob` 在完整定价后取得 producer 要求，以同一 scheduler 创建 OPTIMIZE_CTE 子 Job，去重并抑制递归回推，父 Job 添加依赖后等待；query 在新 producer 帧下重新选择。见[重优化](gporca_alignment_a5_4_cte_reoptimization.md)、[独立 consumer 属性](gporca_alignment_a5_4_cte_independent_properties.md)。 | 实际 Job、请求与固定执行均已有证据，不是回调或 mock 搜索。互不兼容的排序由独立 consumer Sort 补齐。 |
| 原生物化属性、固定构造与内存 owner | 配方/提取保存 `NativeCTEParameters`，原生构造校验冻结线程、保序、schema、策略和源声明；working table/exchange/consumer 保持原生 owner。`PhysicalCTE` 的 Reset 在选择分支前清空旧人口，支持同图重新执行。见[参数交接](gporca_alignment_a5_4_cte_parameters.md)、[模式资源](gporca_alignment_a5_4_cte_runtime_memory.md)、[空人口](gporca_alignment_a5_4_cte_empty_population.md)。 | 已复用原生内部物化；不复制 ORCA 节点布局。模式随原生预算变化，不伪造规划时确定的最终模式。 |
| 物化及相关状态成本/资源准入 | CTE producer 成本只计一次，必需与条件峰值分开，不能将全部人口强加于可流式路径；严格已知请求拒绝估计。相关量词 MARK 的原生 COUNT 分组状态消费选定右孩子，计入原生布局/容量估计且不给 spill credit。见[CTE 准入](gporca_alignment_a5_4_cte_admission.md)、[量词 MARK](gporca_alignment_a5_4_quantified_mark.md)。 | 功能性定价和资源拒绝有行为证据，精确内存峰值、spill/RSS 与性能排名仍须 A6 测量。 |
| 真实完整执行、副作用、重复执行与未知统计 | CTE 共享/嵌套、三模式、独立排序、未知源、空→非空→空及参数/目录重绑定已验证。[默认相关 SQL](gporca_alignment_a5_4_correlated_client.md)和[量词 MARK](gporca_alignment_a5_4_quantified_mark.md)经完整 Planner、真实搜索及正常客户端预备图执行完整 oracle。 | 独立选定图的固定执行不以重规划或强选算法替代；公共 SQL PREPARE 则保留原生重绑定，不以地址复用证明固定图。见[入口证据校正](gporca_alignment_a5_mandatory_entry.md)。规划不执行 producer，序列副作用按真实执行次数核对。 |
| 资源拒绝、取消、关闭及恢复 | 真实 OOM 后提高额度同图恢复；执行中异常/中断、单线程 Close、外部线程 Interrupt 等待中 producer 后恢复均已验证，源 active 归零，销毁图后 buffer 回基线。见[生命周期](gporca_alignment_a5_4_cte_lifecycle.md)、[外部中断](gporca_alignment_a5_4_cte_external_interrupt.md)、[模式资源](gporca_alignment_a5_4_cte_runtime_memory.md)。 | 不宣称任意阻塞 I/O 或并发 Fetch/Close 已受支持；完整产品并行与错误恢复组合仍须 A6。 |

## 重扫边界与退出项

`NativePhysicalCandidateProvider::SupportsRequest` 拒绝分布式、rescan、replay 和 mark_restore。原生 `PhysicalColumnDataScan` 为各 consumer/执行创建独立扫描状态，CTE 负责内部物化依赖；这些事实不等于可以在任意执行位置 rewind 当前流水线。多次 Execute 同一预备图也不能当作同查询内 replay 的证明。没有原生执行协议和调用方时不得添加虚假派生标志。

当前生产 enforcer 路径为 `NativePhysicalCandidateProvider::GetEnforcers` → 固定 Sort。[旧接口退出](gporca_alignment_a5_4_enforcer_exit.md)已删除抽象函数、enum 和能力/结果结构，全部 C++/hpp 无剩余引用。纯属性匹配保留，四个旧模拟测试移除，真实内存表和分区源的 native Sort 构造、能力替换与非法请求控制通过。没有添加虚假 MATERIALIZE 能力。

## 原始合同关闭核对

[源能力修复与当前结果](gporca_alignment_a5_4_cte_source_requirements.md)完成此前唯一未证明的 producer 备选竞争：真实 standalone 能力对照先复现零预算完整 CTE 无方案，有限原生请求备选修复后八组合、24 次同根完整执行通过。最新输出列接口一致构建通过；修正独立 COLUMN_LIFETIME 规则加入后的旧测试断言，最终完整 CBO 622/622、0 跳过。208 源码、7 运行、26 参考在最终门前后一致。

- [x] 实际相关 current/baseline、深度/绑定/参数/发生身份：上表统计服务与普通相关 SQL 入口证据；canonical 不替代选定输入。
- [x] producer/consumer 请求和统计、不同要求、重优化与等待/恢复：上表实际 Job、独立排序 consumer 及本次原生源能力备选；保持同一 Memo/查询预算和选定帧。
- [x] 原生重扫/物化属性、构造、成本及内存 owner：上表参数/模式/准入/空人口及原生内部物化证据；已有 spool 实际溢写、四 reader、两 epoch 与取消后有效 pins 的后端检查保留原纪元，不冒充本次 CBO 图 spill/RSS 测量。无原生协议的 rewind/rescan/replay/mark_restore/分布式要求明确拒绝。
- [x] 完整结果、副作用、重复执行、未知统计、资源拒绝、取消/关闭及逐切片交付：上表客户端、序列计数、未知/空人口、OOM 后同图恢复和外部中断证据，加当前完整门；切片验证后提交 push。

Task 6 至此关闭。Task 8 原有全族/规则/入口范围（包括递归、非默认 Delim、特殊表函数与扩展）不缩减；完整产品配置、资源/并行/取消/重绑定/恢复，以及 RSS/外存和成本留出校准继续按原 A6 门执行。Task 7 / A5.5 保持已验收，A5/A6 整体仍未完成。
