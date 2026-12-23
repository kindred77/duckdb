# S5/S6 执行计划

> 2026-12-08 顺序调整：后续先执行 [GPORCA 框架对齐清单](gporca_alignment.md) A0–A4，再分批迁移能力并完成下述产品门。原 P0–P4 待办和证据保留，不因新方向而关闭；本文“沿用原生 Memo/搜索”的描述属于旧架构记录。当前仅更新文档，不恢复暂停的代码实施，默认切换仍在本轮范围之外。

> **For agentic workers:** Use superpowers:executing-plans to implement this plan task-by-task.

**Goal:** 完成 S5 全覆盖、统一入口及 S6 校准、产品验收、默认切换和旧决策流程清理。

当前持续目标为用户授权的 **P0–P4**，覆盖本计划工作包 1–10 的相关实现与验收。工作包 11 的默认切换/旧流程清理属于 P5，保留后续计划，不纳入当前完成声明；`debug_enable_cbo` 继续默认关闭。

**Architecture:** 沿用原生 Memo、规则调度、属性/成本搜索及固定物理构造。每族先提供可执行保底，再登记合法候选；能力缺口必须关闭，不能靠旧 optimizer 隐藏回退宣布完成。

**Tech Stack:** DuckDB C++17、原生执行器、sqllogictest、Catch、现有 profiler/构建工具。

**Spec:** [design.md](design.md)、[implementation_plan.md](implementation_plan.md) §8–9、[interface_contracts.md](interface_contracts.md)、[physical_capabilities.md](physical_capabilities.md)、[rule_inventory.md](rule_inventory.md)、[baseline/protocol.md](baseline/protocol.md)。

## 全局约束

- 本机负载必须遵守 [并发与温控要求](hardware_safety.md)：编译最多 `-j4`、链接最多 2、重型测试默认 2 workers；每批先检查 CPU package/core 温度，约 90°C 时不追加重负载，持续高温须中断降温。

- 保留完整 S5/S6 范围；命名调整已完成，不重做。
- GPORCA 机制参考树为 `/home/kindred/mywork/projects/cpp/yihudb/optimizer`；产品无 ORCA/GPOS/DXL 或第二套 Catalog。
- 沿用当前专项分支和现有 reldebug 构建；不迁移工作目录、不覆盖本地测量程序。
- 每个行为变更先观察失败测试，再实现并复验；每个阶段记录真实命令、结果和源码身份。
- 默认关闭状态持续到覆盖、正确性、冻结性能门和目标平台门全部通过。
- 不修改原始日志内容以消除日志自身的尾随空白；产品代码、测试和人工文档须通过格式检查。

## Review Focus

- OFFSET/limit 溢出、NULL、collation、并列键、隐藏排序列和投影裁剪保持原生结果语义。
- volatile/可抛错表达式、DML 和诊断入口不得重复执行副作用。
- 不可复制 bind data、动态过滤及扩展 opaque 状态不得跨候选共享可变运行态。
- CTE/delim/递归的 consumer、作用域和 Arena 生命周期保持正确。
- 零预算、低内存、取消、参数或 Catalog 变化仍得到合法保底或原生诊断。

## 工作包与验证

- [ ] 1. TopN 竞争：在 `native_operator_view.cpp` / `memo.cpp` 加入完整 TopN 快照和身份；`native_topn_rules.cpp` 登记 LIMIT/ORDER → TopN 等价候选；`physical_candidate.cpp` / `cost_model.cpp` 描述顺序和 limit+offset 状态；固定 builder 构造原生 TopN。测试在 `cbo_optimizer.cpp` 和 `test/optimizer/cbo/topn.test` 验证 full/zero budget、disabled rule、执行结果、排序边界及显式 TopN 输入。先观察现有实现无法选择 TopN 的失败，再实现。运行 `[cbo]`、warnings_as_errors 和 TopN 原生回归。
- [ ] 2. 聚合/去重：完整函数 lowering、DISTINCT/grouping sets/perfect/partitioned 候选及成本，测试 NULL/嵌套类型/未知统计/有序聚合和状态清理。
- [ ] 3. Join：outer/semi/anti/mark、范围/ASOF/any/positional、build/probe 与动态过滤；仅在原生合法性门允许时登记。测试类型矩阵、NULL、投影和特殊上下文。
- [ ] 4. 固定关系族：UNNEST、表达式/物化扫描、window、集合操作、sample、表函数；逐族补齐快照/属性/统计/成本/构造及 SQL 差分。
- [ ] 5. CTE/delim/递归：共享状态与 DAG、mandatory 聚合展开、作用域、取消/失败清理、低内存及副作用执行次数。
- [ ] 6. 规则清单闭合：逐项迁入已有规范化、探索与 finalize 规则，列裁剪/生命周期/投影/动态过滤/物化改变成本时参与搜索或重估。
- [ ] 7. 全入口：统一 Planner/API/SQL PREPARE/EXECUTE/rebind、BIND_ONLY、EXPLAIN/逻辑检查/export/profiler（main 已移除 ExtractPlan 公共 API，保留测试内逻辑检查入口）；扩展 pre/post hook、Catalog 回调、嵌套规划及未知扩展固定合同；DML/DDL/事务命令。交付 planning_entrypoints.test、prepared_rebind.test、side_effects.test 和必要 API/extension 测试。
- [ ] 8. S5 关闭：逐项审计 S0 规则和 68 分派/55 plan 文件内特殊路径；所有缺口有实际验证，生成 acceptance/s5_coverage_integration.md。全量和相关配置通过。
- [ ] 9. S6 测量：同数据/机器/线程/内存 ABBA；冻结产品负载和噪声门，再采规划、执行、RSS、I/O、实际行数和 spill。指定候选/小空间穷举检验排名损失；修正估计或模型，不逐 SQL 特判。
- [ ] 10. S6 产品门：运行 make allunit、断言构建、test_configs、test_vector、目标编译器/平台及 C++17/依赖/许可审计；交付 s6_correctness.md、s6_performance.md、s6_dependency_audit.md。缺证据不判通过。
- [ ] 11. 默认切换与清理：通过全部冻结门后切换；验证原生保守搜索/固定实现止损，再同时删除旧决策流程与对应选择开关。完成独立整体验收及最终覆盖矩阵。

## 执行入口

以 [GPORCA 对齐清单](gporca_alignment.md) 确定执行顺序。历史覆盖见 [S5 矩阵](acceptance/s5_coverage_matrix.md)，验收范围见 [正确性](acceptance/s6_correctness.md)、[性能](acceptance/s6_performance.md)和[依赖](acceptance/s6_dependency_audit.md)。
