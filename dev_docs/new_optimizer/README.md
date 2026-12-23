# DuckDB 新优化器专项

2026-12-08 方向更新：后续优先对齐原 GPORCA 核心框架语义和流程，保留 DuckDB 原生语义与执行能力。当前优先级、改动边界和验收条件统一见 [GPORCA 框架对齐清单](gporca_alignment.md)。本次仅更新文档，代码迁移尚未实施；以下阶段状态和测试数字保留为历史源码纪元记录，不代表新框架验收通过。

S5/S6 的早期结果只覆盖对应版本，默认入口切换仍需独立验收。

## 阅读入口

| 文档 | 用途 |
| --- | --- |
| [本机并发与温控](hardware_safety.md) | 当前 i9-10850K/SSD/Linux 现场的负载上限、温度检查及降温纪律 |
| [设计方案](design.md) | 目标、约束、源码依据、架构、关键合同及风险 |
| [实施方案](implementation_plan.md) | 大阶段、工作包、交付物、依赖、验收和切换条件 |
| [S0 执行记录](acceptance/s0_progress.md) | 本阶段进展、环境事实及未决项 |
| [接口合同](interface_contracts.md) | 新入口、Memo/规则/属性/成本及生命周期合同 |
| [规则清单](rule_inventory.md) | 现有 pass、表达式规则、开关和迁移分类 |
| [物理能力清单](physical_capabilities.md) | 全部分派、原生实现门、构造上下文和验证范围 |
| [机制迁移映射](migration_map.md) | GPORCA/GPOS 机制来源、C++17 原生替代及来源指纹 |
| [S0 基线与验收](acceptance/s0_baseline.md) | 构建、运行证据、退出条件和未验证项 |
| [基线协议](baseline/protocol.md) | 固定语料、指标定义、噪声与比较门限、重放命令 |
| [静态复核](reviews/s0_static_review.md)、[运行复核](reviews/s0_runtime_review.md) | 独立审查结果及已修正问题 |
| [证据索引](acceptance/artifacts/s0/README.md) | 原始计划、profile、测试与构建身份、失败记录 |
| [S1 验收](acceptance/s1_memo.md)、[执行记录](acceptance/s1_progress.md) | 原生 Memo、公开合同、往返与回归证据 |
| [S2 验收](acceptance/s2_rules_search.md)、[S3 验收](acceptance/s3_properties_cost.md)、[S4 验收](acceptance/s4_native_physical.md) | 规则、上下文搜索及原生执行闭环证据 |
| [S5/S6 执行计划](s5_s6_execution_plan.md)、[S5 覆盖记录](acceptance/s5_coverage_integration.md) | 后续完整覆盖、校准、入口切换与实际进展 |
| [TopKeyFilter 接入边界](top_key_filter_execution_plan.md) | 配对语义、动态边界隔离、固定构造和规则/资源验证 |
| [S6 正确性](acceptance/s6_correctness.md)、[性能记录](acceptance/s6_performance.md)、[依赖审计](acceptance/s6_dependency_audit.md) | 历史快测、集合操作排名、编译依赖与验收限制 |

## 已确认的方向

新 CBO 输入 DuckDB 已绑定逻辑计划，直接输出 DuckDB 原生 `PhysicalPlan`，统一承接现有 optimizer 与物理计划生成器的规划职责。

GPORCA 仅提供 Memo、匹配与变换调度、搜索、implementation、属性及成本框架机制。Catalog、类型、函数、表达式、逻辑与物理算子、基础统计来源和首批优化规则全部使用 DuckDB。迁入代码采用 C++17、DuckDB 风格和基础设施，逐步解除 GPOS 依赖。

本专项先完成单机原生 CBO 和分布式优化所需的可扩展合同；跨机器执行运行时属于后续工程，不以规划器属性测试冒充真实分布式验收。

## 阶段入口

| 阶段 | 核心交付 | 状态 |
| --- | --- | --- |
| S0 | 源码基线、规则与能力清单、接口和验收基线 | 已完成，见综合验收 |
| S1 | DuckDB 原生 Memo、身份与所有权合同 | 已完成验收；本机广泛回归通过 |
| S2 | 原生规则适配、候选提交与有界任务调度 | 已完成验收 |
| S3 | 属性、统计、成本及上下文搜索 | 已完成验收 |
| S4 | Implementation 到原生物理计划的可执行闭环 | 已完成有限范围验收；开发开关默认关闭 |
| S5 | 规则/算子覆盖与全部规划入口接入 | 实施中；推进 TopN、聚合、普通 Join、UNNEST、扫描过滤及集合操作固定配方 |
| S6 | 成本校准、产品验收、默认切换与依赖清理 | 局部排名校准进行中，完整验收未完成 |
| S7 | 分布式规划合同验收及后续运行时工作边界 | 未启动 |

## 文档维护

架构约束见 [设计方案](design.md)，命名和 GPORCA 语义对照见 [命名约定](naming_conventions.md)。工具位置及历史记录查阅方式见 [开发文档](../README.md)。
