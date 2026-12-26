# 新优化器实施方案

[专项首页](../README.md) · [主清单与执行顺序](../gporca_alignment.md#当前剩余事项的统一执行顺序)

| 方案 | 用途 | 与主清单的关系 |
| --- | --- | --- |
| [最新待办 · R6–R9 CBO 调用流程精简](cbo_pipeline_simplification.md) | 输入准入、物理计划、表达式共享、搜索策略与旧实现同步清理 | R6 起按切片登记，R8 复用 A5.6 |
| [探索与实现规则统一重构](implementation_rule_dispatch.md) | GPORCA 规则执行与 SelfEvol 动态扩展 | [P0–P5](../gporca_alignment.md#物理算子架构改造) |
| [物理优化体系重建](physical_rebuild.md) | 按 GPORCA 重建、机械翻译、SelfEvol 多输入扩展 | [当前五阶段进度](../gporca_alignment.md#物理算子架构改造) · [上一轮方案](physical_operators.md) · [历史证据](physical_operator_contract.md) |
| [A5/A6](a5_a6.md) | 框架迁移、全族覆盖、语义与资源验收、成本校准 | Task 8–10 对照主清单的工作包 |
| [A5.6 表达式与子计划共享](a5_6_expression_sharing.md) | E1–E8 的设计、验证方法与退出条件 | 属于 A5 Task 8，整体复验归 A6 |
| [S5/S6 产品门](s5_s6.md) | 早期产品目标及持续有效的验收要求 | 保留 P0–P4，P5 默认切换另行安排 |

## 新方案怎么放

1. 在本目录用主题命名 Markdown 文件，例如 `physical_operators.md`。同一主题从讨论稿到实施沿用同一入口，在上表登记。
2. 写清目标、现有机制与缺口、设计边界、实施顺序、验证及退出条件。标明哪些已经确定，哪些仍待讨论。
3. 确认排期后，在[主清单](../gporca_alignment.md)记录优先级、依赖和当前阶段。方案保留具体步骤，专题证据从对应步骤链接到[对齐资料](../alignment/README.md)或[验收记录](../acceptance/README.md)。

历史方案见 [history/](../history/README.md)。原始测量和构建产物按[开发文档约定](../../README.md)保存在仓库外或已忽略的构建目录。
