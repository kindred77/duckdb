# DuckDB 原生 CBO 实施方案

> 2026-12-08 路线更新：先按 [GPORCA 框架对齐清单](../gporca_alignment.md) 的 A0–A7 推进核心调整，再承接本计划中的覆盖和产品验收。本文旧阶段划分及完成状态保留为历史，不证明新的框架职责和流程已经对齐；具体切片在实施前细化。本轮仅更新文档。

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 在 DuckDB 原生体系中构建直接输出 `PhysicalPlan` 的 CBO，复用现有规则及基础设施，迁入 GPORCA 通用机制并预留分布式优化合同。

**Architecture:** 合并现有 optimizer 与物理计划生成职责。Memo 和 implementation 保存原生语义的候选描述，属性/统计/成本搜索确定完整胜者，再由原生工厂构造执行节点。Catalog 和规则知识全部来自 DuckDB。

**Tech Stack:** C++17；DuckDB Allocator/Arena、容器、指针包装、异常、配置、profiler、SQLLogicTest 与现有 C++ 测试框架。

**Spec:** [design.md](../design.md)。执行者必须同时阅读该设计和本计划。

- 日期：2026-12-04
- 分支：`cbo_20261204`
- 状态：S0–S4 已验收；用户已继续授权推进 S5/S6，S5 实施中、S6 待执行，S7 未启动。见 [执行计划](../plans/s5_s6.md)、[S5 覆盖记录](../acceptance/s5_coverage_integration.md) 和 [S1–S4 历史](../acceptance/s1_s4_progress.md)。
- 计划粒度：按大阶段和可独立评审的工作包制定；每阶段开始前细化其测试、签名和提交切片，不预写全部实现代码。

## Global Constraints

- C1：Catalog、类型、函数、约束、排序规则、基础统计来源及执行能力全部以 DuckDB 为准。
- C2：表达式、逻辑算子和最终物理执行算子全部使用 DuckDB 原生体系。
- C3：首批规则来自 DuckDB 已落地实现，不引入 GPORCA 原有具体 xform。
- C4：GPORCA 仅提供 CBO 框架机制；不引入其 operator、Catalog/MD、DXL 或第二套表达式语义。
- C5：新 CBO 统一负责逻辑候选、物理实现、属性与成本决策，并直接产出原生物理计划。
- C6：迁入代码以 C++17 为基线，遵循 DuckDB 风格，优先复用 DuckDB 基础设施并逐步移除 GPOS。
- C7：预留分布式属性、拓扑和执行能力合同；没有运行时支持的候选不得进入可执行计划。
- C8：按用户授权阶段执行；S1–S4 已完成，当前继续完整推进 S5/S6；S7 不在本次授权范围。默认切换以全部既定验收门通过为前提。
- 文档统一保存在 `dev_docs/new_optimizer/`，不另建平行专项目录。
- 既有 `third_party/my_gporca/` 作为现场资料保留；不整体纳入新框架构建，不修改用户既有内容。
- 不修改存储格式、C API 和解析器语义；确有跨界需求先明确影响并更新设计。

## Review Focus

| 高风险条件 | 预期行为 | 验收归属 |
| --- | --- | --- |
| 自连接、相关引用和投影重编号 | 列身份不混淆，组等价及布局正确 | S1、S2、S4 |
| volatile、可抛错表达式、secure view、DML CTE | 保留已有语义屏障、可见性和必需 lowering | S2、S5 |
| 参数未绑定、重复 EXECUTE、Catalog/统计变化 | 延迟物理化、正确 rebind，无悬垂缓存 | S3、S5 |
| 未知统计、预算耗尽、取消或无法满足属性 | 有合法 incumbent 才返回；否则明确失败，不吞内部错误 | S2–S4 |
| EXPLAIN/ExtractPlan、扩展和嵌套规划 | 诊断不执行数据副作用，扩展顺序及独立上下文保留 | S4、S5 |

## 1. 交付边界和阶段依赖

```text
S0 基线与合同
  → S1 原生 Memo
  → S2 规则适配与有界调度
  → S3 属性/统计/成本搜索
  → S4 implementation 与原生物理计划闭环
  → S5 覆盖扩展与规划入口接入
  → S6 校准、产品验收、切换和清理

S0 起定义分布式合同；S3/S4 验证能力门控；S7 在单机体系稳定后集中验收前置合同。
```

S4 是第一个有限范围的可执行新 CBO，不等于产品替换完成。S6 是单机默认切换门。S7 交付分布式规划前置能力及后续运行时方案，不代表真实多机查询已实现。

未经上一阶段相应接口冻结，不并行开发依赖它的实现；接口稳定后，同阶段的原生规则族、实现族和独立测试可并行推进。每个工作包完成后进行代码评审与定向验证，再提交边界清楚的变更。每次迁入机制同步提供 DuckDB 原生基础设施替代、C++17 编译及依赖检查证据；不把 GPOS/ORCA 依赖问题积累到 S6 才处理。

## 2. 代码与文档落点提案

以下路径为实施提案，新增文件尚不存在。S0 核对命名和职责后冻结；不在本轮创建代码骨架。

| 位置 | 职责 |
| --- | --- |
| `src/include/duckdb/optimizer/cbo/`、`src/optimizer/cbo/` | 新框架入口和私有模块 |
| `cbo/memo.hpp/.cpp`、`native_operator_view.hpp/.cpp` | Group/Expression、身份、原生 payload 访问和映射 |
| `cbo/rule_registry.hpp/.cpp`、`native_rule_adapter.hpp/.cpp` | 规则分类、匹配入口、候选结果提交 |
| `cbo/search_scheduler.hpp/.cpp`、`search_engine.hpp/.cpp` | 任务状态、预算、上下文搜索 |
| `cbo/properties.hpp/.cpp`、`statistics_provider.hpp/.cpp` | required/derived、DuckDB 统计与派生缓存 |
| `cbo/cost_model.hpp/.cpp`、`physical_candidate.hpp/.cpp` | 成本服务、原生物理候选及子请求 |
| `cbo/cost_based_optimizer.hpp/.cpp` | 统一入口和逻辑诊断服务 |
| `src/include/duckdb/execution/native_physical_plan_builder.hpp`、`src/execution/physical_plan/native_physical_plan_builder.cpp` | 最终方案构造及计划/布局/CTE 上下文，不做算法重选 |
| `src/optimizer/optimizer.cpp`、`src/include/duckdb/optimizer/optimizer.hpp` | 原生规则上下文及过渡适配；旧全局流程逐步退出 |
| `src/execution/physical_plan_generator.cpp`、`src/execution/physical_plan/plan_*.cpp` | 提取合法性/候选/构造逻辑，审查全部原生实现 |
| `src/main/client_context.cpp`、`src/planner/planner.cpp`、`src/include/duckdb/planner/planner.hpp` | 主规划链、逻辑诊断、EXPLAIN/PREPARE 等入口接入 |
| `src/optimizer/CMakeLists.txt`、`src/execution/physical_plan/CMakeLists.txt` | 按现有 object/unity 模式接入构建 |
| `test/optimizer/cbo_*.cpp`、`test/optimizer/cbo/*.test`、`test/optimizer/CMakeLists.txt` | 内部不变量及 SQL 回归，复用现有 runner |
| `dev_docs/new_optimizer/acceptance/`、`reviews/` | 实施后生成的阶段证据与评审 |

规则和算子的实际修改文件以 S0 清单为准。不得为了形式一致将全部原有文件搬家，也不预建多层空目录。

## 3. S0：建立基线并冻结实现合同

**目标：** 让后续每个工作包都有清楚的输入、输出、覆盖范围和验收方法。

**工作包：**

- [x] 核实分支、源码版本、构建目标和支持平台。当前源码已默认 C++17；以独立 `build/s0-msvc-release` 验证 MSVC Release，不把历史 `build/` 缓存当验证证据，也不称为 `build/reldebug`。
- [x] 审计 `RunBuiltInOptimizers`、matcher/rewriter、Join 枚举、聚合回调及全部 `CreatePlan` 分支；建立规则和物理能力清单，记录合法性、统计依赖、禁用选项、原生构造和测试。
- [x] 审计普通查询、`Planner::Optimize`、`CreatePreparedStatementInternal`、`ExtractPlan`、BIND_ONLY、绑定前 statement 优化、EXPLAIN 各模式、扩展、Catalog 构造回调、嵌套规划、CTE/递归及非查询命令；记录 SQL PREPARE 的独立子计划入口 `plan_prepare.cpp`。
- [x] 冻结原生 payload 的节点级复制、列映射、Group 身份、候选提交、属性/统计/成本、预算和最终构造合同。
- [x] 冻结主入口提案 `CostBasedOptimizer(Binder &, ClientContext &)` 和 `unique_ptr<PhysicalPlan> Optimize(unique_ptr<LogicalOperator>)`；输入承接现有 FULL planner 去相关化后的原生树，单独定义共享搜索服务的逻辑诊断接口。
- [x] 冻结现有 `Optimizer &`/`PhysicalPlanGenerator &` callback 的原生上下文 facade；后置 hook 接收初次完整搜索胜者的原生逻辑表示，只触发一次。由于旧接口无法证明 opaque 状态未修改，调用后保守重新导入，仅运行必需 lowering、implementation、属性和成本搜索，不重新开启一般关系 exploration，最终再构造执行节点。
- [x] 制定 GPOS/ORCA 依赖替换清单，标明每项机制的原源码、复用部分、去耦修改及验证方法；排除 ORCA operator/MD/DXL 和项目特定依赖。
- [x] 选择最小 SQL 语料及规模，记录当前结果、物理形态、规划/总查询时间和 buffer 内存；冻结机器、数据、线程和内存设置。11 case、198 次结果及 154 份 profile 已验证；RSS 与纯执行墙钟未采集，见 S0 验收。
- [x] 在基线报告中确定规划耗时、峰值内存、执行时间的允许退化范围和噪声判断方法，后续不得为适配结果临时改口径。

**交付：** `acceptance/s0_baseline.md`、`rule_inventory.md`、`physical_capabilities.md`、`interface_contracts.md`、`migration_map.md`；记录真实命令、版本和测试覆盖。

**验收：** 每个现有 pass、物理选择入口和规划入口有归属；接口无双 Catalog/双 operator；最小闭环至少有两个可比较方案；基线与目标平台验证项可复现。S0 不以大面积改代码或空框架作为成果。

## 4. S1：DuckDB 原生 Memo 与身份合同

**依赖：** S0；**主要文件：** `memo`、`native_operator_view` 及 `test/optimizer/cbo_memo.cpp`。

**工作包：**

- [x] 先建立白盒用例：同一语义节点去重；输入顺序敏感节点区分；不同扫描身份不合并；合法列映射可统一；估计字段变化不制造不同语义节点。
- [x] 实现稳定 Group/Expression ID、原生 payload 所有权、插入/去重/组合并；采用 DuckDB allocator、容器和指针包装。
- [x] 实现组 ID 规范化、合并后的引用及缓存失效、候选循环检测；明确 hash/equals 不变量。
- [x] 为受支持原生节点实现局部参数复制及受控树片段物化，覆盖不可序列化 bind data；禁止简单要求所有节点支持旧序列化 Copy。
- [x] 建立逻辑树→Memo→原生树的验证通路，覆盖自连接、重复列、projection map、嵌套类型、相关作用域和多次分配 TableIndex。

**接口成果：** 稳定的 `GroupId`、`GroupExpressionId`、原生 payload 视图、`InsertGroupExpression`/`MergeGroups` 与抽取合同；具体声明写入 `interface_contracts.md`，S2 只依赖已冻结声明。

**交付：** 可测试 Memo、原生身份/复制实现、框架测试和 `acceptance/s1_memo.md`。

**验收：** 上述不变量测试全部通过；原生计划往返后的类型、绑定和 SQL 语义一致；重复插入及组合并不产生悬垂引用；本阶段仅声称 Memo 能力，不声称 CBO 收益或完整执行接入。

## 5. S2：原生规则适配和有界任务调度

**依赖：** S1；**主要文件：** `rule_registry`、`native_rule_adapter`、`search_scheduler`、现有表达式/关系变换入口。

**工作包：**

- [x] 定义规则分类、匹配结果、候选提交和列映射合同；把 expression matcher 接到原生标量表达式，关系匹配支持 child Group，不引入 ORCA pattern operator。
- [x] 先迁移标量规范化及必需 lowering 的适配，覆盖 NULL、排序规则、volatile、可抛错表达式及函数身份；保留 secure view 统计屏障的先后顺序。
- [x] 选择现有 partial aggregate 变换为首个关系候选案例，将合法性、生成和经验收益阈值拆开，保留原方案。
- [x] 适配 Join 查询图和合法重排基础，允许提交多个候选；不把旧 DP 最终唯一结果等同于完整 Memo 搜索。
- [x] 实现单线程可复现任务依赖、规则触发记录、组变化重新调度和循环防护。预算覆盖匹配绑定、候选生成和插入，循环中接入 DuckDB 中断检查。
- [x] 验证关闭/禁用规则行为、预算边界及取消传播；真实内部错误不得被当成“预算耗尽”吞掉。

**接口成果：** Explore/Implement 任务分类、规则 ID 与原生注册、候选 sink、预算状态和停止原因。此阶段可暂不注册完整物理实现，但不能把规则输出直接覆盖 Memo 原方案。

**交付：** 规则适配机制、首批规则、受预算约束的调度器、`cbo_rules.cpp`/`cbo_scheduler.cpp`、`test/optimizer/cbo/rule_semantics.test` 和 `acceptance/s2_rules_search.md`。

**验收：** 规则来源清单无 ORCA xform；同一原生输入可保留至少两个合法形态；相关/异常/副作用断言通过；反复调度终止；预算与取消可控。尚无可行物理计划时，不伪造预算回退成功。

## 6. S3：属性、统计、成本和上下文搜索

**依赖：** S1/S2；**主要文件：** `properties`、`statistics_provider`、`cost_model`、`search_engine`。

**工作包：**

- [x] 定义 required/derived/satisfies/enforce 接口，覆盖输出列、顺序/NULL 方向、相关性与重扫；拓扑/分布字段从此阶段存在，单机仅启用真实能力。
- [x] 建立从 DuckDB 元数据和估算器获取统计的只读服务，将统计派生与会修改计划的传播步骤隔离；测试未知统计、跨事务/Catalog 变化、参数重绑定及缓存版本。
- [x] 移植按 required context 求最佳子方案、成本缓存和 best 更新的机制；不同属性请求、相关上下文和规划环境不错误共享胜者。
- [x] 定义 DuckDB 成本输入：global/local rows、width、估计组数、实现能力、内存/线程预算及子成本；去掉 ORCA 外围隐式按 segments 缩放。
- [x] 注册初版原生成本服务；在确定的非负成本模型下实现有依据的下界和剪枝。以小型候选集合穷举验证最优解和剪枝不丢最优方案。
- [x] 建立 incumbent 生命周期和预算返回合同，以框架测试中的显式可行候选验证；产品原生保底 implementation 由 S4 注册。预算耗尽只能返回已有合法方案，没有可行方案时明确失败。

**接口成果：** 属性集合与 child request、查询级统计视图、`CostEstimate`、优化上下文 key、`BestPlan` 和显式可行性/预算结果。S4 使用这些合同，不另外计算一套物理成本。

**交付：** 属性/统计/成本服务、搜索引擎、穷举对照测试、`cbo_properties.cpp`/`cbo_cost_search.cpp` 和 `acceptance/s3_properties_cost.md`。

**验收：** 同组在 Any/有序等要求下可有不同胜者；属性补齐合法且计价；未知统计可规划；元数据遵循事务可见性；穷举对照在固定语料中一致；取消、预算和无可行方案各有独立断言。本阶段不能用人工成本排序宣称真实执行更快。

## 7. S4：Implementation 到原生物理计划的闭环

**依赖：** S3；**主要文件：** `physical_candidate`、`cost_based_optimizer`、`native_physical_plan_builder`、原 `plan_comparison_join`/`plan_aggregate`/`plan_get` 及主调用入口的受控分支。

**工作包：**

- [x] 从原生 planner 提取适用性、候选参数、属性请求与构造入口；最小范围为 scan/filter/projection、合法 inner comparison join、一类已有聚合变换及必要 order/limit。
- [x] 在最小支持范围内注册可行的原生保底方案，先建立 executable incumbent 再展开可选搜索；覆盖预算耗尽有/无 incumbent 的两条路径。
- [x] Implementation 只生成原生实现候选，子节点仍通过 Group/优化上下文引用；最终选择后才创建带具体 children 的 `PhysicalOperator`。
- [x] 提取原生构造服务，统一 `PhysicalPlan`/Arena、列引用与布局、projection map、依赖收集和析构归属，保留 root Verify/debug vector wrapper；构造器不重新选择算法。
- [x] 在新入口直接返回原生 `PhysicalPlan`，以开发期显式选择入口执行有限语料；未覆盖查询必须明确报告覆盖限制或在进入新路径前选择既有路径，不能在内部失败后静默回退。
- [x] 验证多种数据规模/选择率下候选选择可改变，且实际执行的算子、输入方向、子属性与 `BestPlan` 完全一致；以“聚合原位置/已有下推变换”和合法物理实现组合证明联合竞争。
- [x] 验证最终列布局、嵌套类型、NULL、执行内存及重复执行资源释放；补齐逻辑诊断快照的初版，不因 EXPLAIN 而执行候选。

**交付：** 可执行最小新 CBO、原生 implementation/factory 接口、`physical_selection.test`、`aggregate_alternatives.test`、`cbo_physical_builder.cpp` 和 `acceptance/s4_native_physical.md`。

**验收：** 主边界为原生逻辑树→原生物理计划；无 ORCA operator/MD/DXL；不存在选中后算法重选；实际构造与搜索一致；至少两个真实可行方案参与竞争且通过 SQL 对拍；规划和执行指标有记录。通过后才评估剩余工程量及切换风险。

## 8. S5：扩展规则与算子覆盖，接入全部规划入口

**依赖：** S4；**主要文件：** S0 清单中的规则、物理服务及 planner/client_context/extension/诊断入口。

**工作包：**

- [ ] 按族接入 outer/semi/anti/mark/delim Join、聚合/distinct/grouping sets、window/TopN、set operation、CTE/递归、UNNEST/表函数及原生固定实现；每族独立列出能力和正确性门。
- [ ] 处理列裁剪、列生命周期、投影放置、build/probe、动态过滤、公共子表达式及物化决策的相互依赖；凡改变成本的后处理进入搜索或触发明确重估。
- [ ] 将现有 `Planner::Optimize` 与物理生成职责接入统一服务，避免重复运行旧 pass；关闭 optimizer 时仍执行 mandatory lowering 和原生合法 implementation。
- [ ] 保留 `ExtractPlan` 与 EXPLAIN 的逻辑/物理视图、SQL export 和 profiler 语义；验证 SQL/ANALYZE/JSON/WEB 及 prepared variants。BIND_ONLY 与未绑定参数不提前生成物理计划；API prepare 和 `plan_prepare.cpp` 的 SQL PREPARE 子入口使用同一优化策略，EXECUTE/rebind 正确传递元数据和依赖。
- [ ] 适配现有优化器扩展输入、hook 时机、Catalog DML 构造回调与嵌套规划，保留必要的原生上下文 facade 和表函数专用能力。后置逻辑 hook 对初次完整胜者只调用一次，调用后保守验证/重新导入，只运行必需 lowering 与物理属性/成本搜索；测试 opaque 状态和估计字段修改不漏检、不重新开启关系 exploration、修改实际进入物理输出、无 hook 时复用搜索结果，以及预算耗尽后的 mandatory reseed。EXPLAIN/ExtractPlan 使用同一逻辑表示。未知扩展算子通过其原生固定实现合同处理，不凭不完整能力强行探索。
- [ ] 接入 DML/DDL/事务/固定命令及副作用 CTE；验证取消、失败清理、计划复用和并发连接隔离。
- [ ] 逐项关闭规则/能力清单，标明哪些是规范化、哪些参与搜索、哪些原生固定实现；分别记录归属、实现状态、验证状态和证据，不得遗漏既有本地增强规则。

**交付：** 全覆盖矩阵、原生入口接入、`planning_entrypoints.test`/`prepared_rebind.test`/`side_effects.test`、必要 API/extension 白盒测试和 `acceptance/s5_coverage_integration.md`。

**验收：** S0 清单的实现与验证全部闭合；原先可支持的语句与类型不存在未解决能力缺口。任何缺失或未验证项均阻止 S6 默认切换，除非用户明确批准范围变更。逻辑诊断无执行副作用；参数/元数据变化不会复用失效选择；扩展顺序和嵌套上下文保持正确；新路径不依赖整套旧 optimizer 的隐藏失败回退。

## 9. S6：成本校准、产品验收、默认切换与清理

**依赖：** S5；**主要文件：** 成本服务、配置/profiler 接入、旧规划流程和构建依赖。

**工作包：**

- [ ] 用相同数据、机器、线程和内存配置进行新旧路径 ABBA 对照，覆盖小查询、Join 图、聚合、TopN、嵌套类型、未知统计和 spill；采集规划/执行时间、RSS、I/O及实际行数。
- [ ] 分开诊断估计错误、公式排序错误、能力描述错误和运行时瓶颈；校准原生估价器，避免逐 SQL 特判。
- [ ] 用测试专用指定候选/小空间穷举对照检查排序质量，记录所选计划相对候选的损失；不要求所有查询物理树与旧路径相同。
- [ ] 按 S0 冻结的阈值和统计方法评估小查询规划开销、长查询总时间及尾部退化；没有测量依据时保持门未通过，不临时编造允许百分比。
- [ ] 在稳定节点完成所需全量正确性、配置、向量和目标平台验收；结果绑定源码与二进制身份。
- [ ] 切换前通过完整覆盖、正确性、预先冻结的性能门、C++17 和新 CBO 依赖审计，再切换默认入口；迁移期保留旧路径显式选择，仅作开发对照/止损，不在每个候选或失败分支重复运行。
- [ ] 新增设置和 profiler 指标通过 DuckDB 现有源定义及生成流程登记，不手工维护平行配置/日志系统或直接改写生成结果。
- [ ] 默认入口通过冻结的产品矩阵和代表工作负载验证、没有未解决差分后，完成清理评审。先验证新框架的保守搜索/固定 implementation 止损模式，再删除旧决策流程及其选择选项；删除旧路径和删除对应开关在同一切片完成，避免开关指向不存在的路径。必要的原生规则上下文/工厂可以保留，不以删除类名作为成果。
- [ ] 检查 CBO 依赖闭包和链接结果：无 GPOS、naucrates、ORCA operator、DXL、第二套 Catalog；记录迁入文件来源与许可。

**交付：** `acceptance/s6_correctness.md`、`s6_performance.md`、`s6_dependency_audit.md`、默认切换与止损说明、最终规则覆盖矩阵和目标平台结果。

**验收：** 默认切换前通过产品正确性门、预先冻结的性能门、外部入口兼容门、C++17/目标编译器门和新 CBO 依赖审计；切换稳定后完成旧流程/选项清理和原生止损模式验证，才标记 S6 全部完成。单个 benchmark 提升、代码编译成功或功能 PoC 成功均不足以默认切换。

## 10. S7：分布式规划前置合同验收

**依赖：** 合同从 S0 开始，集中验收依赖 S3/S4；**主要文件：** 属性/拓扑/统计/成本/能力注册和 planner-only 测试。

**工作包：**

- [ ] 明确 placement、host/worker scope、partition identity、hash/equality/NULL 一致性及 local/global order；元数据入口仍在 DuckDB。
- [ ] 验证 H=1 的本地并行模型；以模拟 H>1 拓扑验证要求传播、成本行数口径、复制与倾斜，不把 workers 直接当 hosts。
- [ ] 确保无远端运行时能力时 distribution enforcer 不可执行；planner-only 测试明确标注，不能将模拟 Exchange 送入产品 Executor。
- [ ] 记录未来 DuckDB 原生 Exchange、fragment/stage 调度、split 归属、序列化、背压、取消/失败、快照和 partial/final aggregate 合同。
- [ ] 形成后续分布式实施方案及依赖，分别列出真实多机正确性、扩展性和故障验收要求。

**交付：** `distributed_contracts.md`、planner-only 属性测试、`acceptance/s7_distributed_readiness.md` 及后续运行时工程边界。

**验收：** 单机计划只使用真实能力，拓扑和数据范围不混淆，未来分布式能力可通过同一框架扩展。该阶段通过不能标为“DuckDB 已支持分布式查询”。

## 11. 验证执行口径

测试执行前核实实际 runner。仓库建议使用 `make reldebug` 与 `build/reldebug/test/unittest`；当前 Windows 现场已有 `build/` Ninja Release 配置。不能在未核实工具链时机械套用路径或重配现有构建。S0 使用独立构建目录验证当前源码，实际配置、失败记录与运行范围见 [S0 验收](../acceptance/s0_baseline.md)。

以下是实施后的定向验证入口。新增测试文件需先接入现有 CMake/SQL runner；首轮确认列表发现测试，避免空匹配被误报为通过。

| 对象 | 验证入口及预期 |
| --- | --- |
| 框架白盒测试 | `<unittest> "[cbo]"`；所有新框架 C++ 用例使用此 tag，列表非空、零失败。 |
| SQL 规则和计划 | `<unittest> "test/optimizer/cbo/*.test"`；若 runner 不支持该 glob，按列出的文件逐个运行，不接受零用例。 |
| 警告约束 | `<unittest> "test/optimizer/cbo/*.test" --test-config test/configs/warnings_as_errors.json`；无非预期警告。 |
| 关闭 optimizer | `<unittest> "test/optimizer/cbo/*.test" --test-config test/configs/disable_optimizer.json`；结果/必需 lowering 测试通过，依赖优化形态的测试按现有 config 机制标注。 |
| 既有回归 | 按规则清单映射运行原有 `test/optimizer/`、SQL/API/extension 受影响测试，不只跑新增测试。 |
| 产品切换门 | 按仓库要求安排 `make allunit`、配置与向量检查；CI 修复时遵循 AGENTS.md 的完整检查序列。 |

不新增 `PRAGMA enable_verification`，不在 SQL 内循环切换 optimizer；使用既有 test configs。内部框架不变量可用 C++ 测试，SQL 行为优先用 `.test`，慢用例用 `.test_slow`。

每个工作包采用“先定义能揭示缺口的断言→确认失败原因→实现→定向通过→审查提交”的循环。没有运行的测试记为未验证；没有真实 Linux/Windows 编译与运行证据时，不标记该平台通过。验收阶段与日常定向验证分开，避免每个切片都跑全量。

## 12. 阶段证据、状态和 review

阶段验收记录至少包含：源码/分支/构建身份、变更范围、语料与数据设置、实际命令及用例数、失败与修复、结果/计划比较、性能与资源数据、未决项和退出条件逐项结论。S0 的实际进展与退出判定见 [S0 验收](../acceptance/s0_baseline.md)；S1–S4 已验收，S5 实施中，S6 待执行、S7 未启动。

Review 优先核对：

1. S0–S6 的单机替换范围及 S7 分布式前置范围是否符合预期。
2. 是否接受先冻结接口，再以 S4 的有限闭环验证框架、规则和物理构造，随后扩大覆盖。
3. 固定原生实现、逻辑诊断入口、扩展兼容及开发期旧路径对照的边界是否清楚。
4. 默认切换是否严格依赖完整覆盖、产品正确性、预先冻结的性能门及新 CBO 依赖审计，切换后旧流程/选项的清理条件是否清楚。

S0–S4 已完成验收；用户已继续授权 S5/S6，按 [执行计划](../plans/s5_s6.md) 推进；S7 仍属后续阶段。
