# DuckDB 新优化器

**看当前工作，读[主清单的执行顺序与关闭条件](gporca_alignment.md#当前剩余事项的统一执行顺序)。写新方案，放到 [plans/](plans/README.md)。**

新 CBO 从 DuckDB 已绑定逻辑计划出发，在 Memo 内比较实现、属性和成本，沿选中的子计划抽取 CBO 物理计划，目标是由 Translator 将它机械映射为 DuckDB 原生 `PhysicalPlan`。框架职责和流程参考 GPORCA，SQL 语义与执行能力沿用 DuckDB。

## 实施方案

| 要做的事 | 入口 |
| --- | --- |
| 最新待办 · R6–R9 调用流程精简与旧实现同步清理 | [改造方案](plans/cbo_pipeline_simplification.md) |
| 查物理算子、Translator 与 SelfEvol 自动扩展的改造边界 | [五阶段进度](gporca_alignment.md#物理算子架构改造) · [GPORCA 重建方案](plans/physical_rebuild.md) |
| 查框架迁移、算子覆盖和完整验收的任务拆分 | [A5/A6 实施方案](plans/a5_a6.md) |
| 查公共表达式、共享输入和子计划的验收要求 | [A5.6 共享方案](plans/a5_6_expression_sharing.md) |
| 查早期方案延续到现在的产品要求 | [S5/S6 产品门](plans/s5_s6.md) · [覆盖矩阵](acceptance/s5_coverage_matrix.md) |

[gporca_alignment.md](gporca_alignment.md) 是本专项唯一的进度与优先级入口。方案中的任务编号、历史记录中的“下一步”和各版本的测试通过数都按原范围解读。

## 设计与依据

| 主题 | 从这里开始 |
| --- | --- |
| 架构与边界 | [总体设计](design.md) · [框架目标合同](alignment/a0_a4/a0.md) · [胜者抽取与构造](../cbo_remove_recipes/architecture.md) |
| 接口与能力 | [接口及生命周期](reference/interface_contracts.md) · [规则清单](reference/rule_inventory.md) · [物理能力](reference/physical_capabilities.md) |
| 源码对照 | [机制映射](reference/migration_map.md) · [命名约定](reference/naming_conventions.md) · [SAMPLE](reference/sample_execution_plan.md) · [TopKeyFilter](reference/top_key_filter_execution_plan.md) |
| 开发与验证 | [工程规范](../agents/AGENTS.md) · [本机并发与温控](hardware_safety.md) · [基线协议](baseline/protocol.md) · [工具与归档](../README.md) |

## 查证据和历史

- **按工作包或主题查**　[对齐资料索引](alignment/README.md)收录 A0–A7 阶段清单、#1–#11 的未决项、各族分析和历次集成记录。
- **按早期阶段查**　[验收目录](acceptance/README.md)串联 S0–S6 的基线、覆盖、性能、审计和验证记录。
- **查方案演变**　[历史方案与交接](history/README.md)保留旧阶段安排、早期评审和合并背景。
