# GPORCA 对齐资料索引

[主清单与当前顺序](../gporca_alignment.md#当前剩余事项的统一执行顺序) · [实施方案](../plans/README.md) · [S0–S6 验收](../acceptance/README.md)

**按编号查**　[A0–A7 阶段要求](records/milestones.md)保留原验收项及勾选状态。[工作包 #1–#11](records/work_packages.md)列出优先级、Task 对应关系、证据与未决项。

## 按主题查

| 主题 | 目录和常用记录 |
| --- | --- |
| A0–A4 框架 | [目标合同](a0_a4/a0.md) · [适配决定](a0_a4/decisions.md) · [实施记录](a0_a4/execution.md) · [审计](a0_a4/a4_audit.md) · [复核](a0_a4/a4_review.md) |
| A5 实现与候选 | [算子族审计](a5/family_audit.md) · [入口](a5/mandatory_entry.md) · [固定统计与定价](a5/a5_1c_audit.md) · [规则调度](a5/a5_2_audit.md) · [子计划顺序](a5/a5_3_audit.md) |
| A5 特定机制 | [相关输入与 CTE](a5/cte_and_correlation/audit.md) · [阶段策略](a5/stages/audit.md) · [表达式共享](a5/sharing/) · [聚合候选](a5/aggregate/) |
| A6 搜索与恢复 | [搜索专题](a6/search/) · [探索生命周期](a6/search/exploration_lifecycle_audit.md) · [晚到绑定与恢复](a6/search/late_binding_barrier_resume.md) · [Q16 工作量](a6/search/q16_physical_work_attribution.md) |
| A6 属性与统计 | [Memo 与布局](a6/memo/) · [性质读取](a6/memo/memo_property_handle.md) · [统计依赖](a6/statistics/) |
| A6 交付与定价 | [共享输入](a6/cte/) · [CTE 准入](a6/cte/admission.md) · [聚合](a6/aggregate/) · [扫描和过滤](a6/scan_filter/) · [来源注册](a6/scan_filter/source_registry.md) |

## 阶段复盘与集成记录

原主清单中的长篇记录按内容和时间分段保存，结论只适用于文中标明的源码和验证范围。

| 要追溯的内容 | 记录 |
| --- | --- |
| 历次方向调整、产品验收差距 | [阶段复盘与产品门盘点](records/stage_reviews.md) |
| 早期成本、统计、预算与测量 | [原工作包补充证据](records/work_packages.md#已有切片证据与未决边界) · [早期切片](records/early_results.md) |
| 规划预警、Q04、分批复验、AVG 归因 | [规划与集成](records/planning_and_integration.md) |
| 规则迁移、配置、源码和构建清单 | [覆盖与独立构建](records/coverage_and_build.md) |
| Linux 验收、计划差异、受控搜索及资源复核 | [Linux 与成本](records/linux_and_costs.md) |
| 冻结版本、双分组交付、递归工作表 | [集成与交付](records/integration_and_delivery.md) |
