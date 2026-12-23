# Task 8：聚合排序与非空输入上下文

状态：选定输入上下文切片已验证；完整聚合族、Task 8 与 A5/A6 继续开放。
基线 `d15254bfda3`；[验收结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_aggregate_contexts_v1/result.json)、[源码/运行身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_aggregate_contexts_v1/identity.json)。

## 框架与原生服务

原生阳性对照先证明两个合法变换及完整结果：COUNT/AVG 上方丢弃子排序，以及 grouped AVG 利用真实非空输入满足原生改写条件。旧 CBO 在两组中均缺少对应候选；原始结果正确，失败集中在候选存在性。

保留原始及通用聚合候选，追加 `native_aggregate_input_functions`。动态 Binding 显式匹配 Projection、Filter、ORDER 和叶子 GET；未知节点、需要独立求值的节点保留为已有 Group 的不透明边界。真实 GET 是复用原 Group 的只读边界，原生 NotNullExpressionAnalyzer 从实际表或 Filter 获取证明；不将布局占位视为真正空关系或伪造非空统计。

自有片段依次复用 AggregateFunctionRewriter 与 RemoveRedundantOrder，完整候选回到同一 Memo、Job、current/baseline 定价及固定配方流程。BINDING_LAYOUTS 依赖记录所有实际匹配表达式的身份，边界只读布局；未放宽“完全指定模式”注册检查或 Memo 发生身份检查，没有第二套聚合语义或强选 RBO 胜者。

## 预算与策略

共享原生函数改写新增可选工作检查点和禁用策略回调。检查点覆盖实际原生遍历、逐聚合改写、其他聚合的比较、helper 和输出映射；同一查询/阶段/规则预算继续消费。结果按实际 Memo 深度/节点限额检查，容量不足时丢弃自有未发布候选，原计划保留；中断及真实原生错误继续传播。共享形状检查也供已存在的 DISTINCT 路径调用，未另建预算或发布流程。

显式规则策略按既有 A5.5 合同拥有冻结的启用状态。测试实际复现过 COMMON_AGGREGATE 的冻结启用被当前查询开关覆盖：现有策略回调存在时以其为准，未提供时仍读原生查询设置。聚合函数与排序消除使用同一策略合同；普通原生调用的默认回调为空，原生流程不变。

## 验证与边界

- 两个初始候选存在性 RED 转绿；16 种查询/规则开关、NULL、Filter 非空证明、FIRST 顺序、volatile 输入边界及冻结后修改设置的控制通过。volatile 投影保持原 Group 身份，实际序列只求值三次。
- 三档局部额度 32/128/512 精确停止，Memo 和候选记录保持；同一累计查询预算恢复后完整执行 65 列结果。深度 2 能容纳原输入，不能容纳扩展时正常保留原计划，并执行原计划验证全部结果。真实原生检查点中断、清除及重试通过。
- 原有固定候选测试扩至 11 个原生阳性形态；真实 SearchEngine 同时定价原始及替代根，检查完整 current/baseline、有限成本和已产生候选中的最小成本。每个可行根经 NativePlanSelection/NativePhysicalPlanBuilder 构造并由真实 Executor 执行两次，核对完整类型/元组；不借 SQL 重规划证明固定执行。
- 四种公共形态 × 零/正常可选预算：8 次实际完整 Planner/Can/Should/CBO 物理构造，16 次正常 PREPARE/Execute，完整类型/元组正确，表查询原生重绑定标志保持。增加真正 SQL 文件中的排序、分组、NULL Filter、FIRST 与零预算用例供配置门运行。
- 定向及相邻 33/33、0 跳过；完整 CBO 642/642、0 跳过，153 秒。原生聚合 204 通过、3 条件跳过，56 秒；两个 longdouble、一个 TPCH 跳过不计通过。扩展 SQL 的普通门与 disable_optimizer、warnings_as_errors、verify_serializer 门各 1/1、0 跳过。
- 所有最终门绑定 728 源码/测试/配置、8 运行、26 参考文件；原有 42 文件字节保持，另一个头文件的用户差异经既有三次合并仍可逆向恢复。原始 RED、冻结策略 RED、构建及夹具修正的失败记录分别保留。

原 `remove_redundant_order.test` 在开发 CBO 配置下整份文件 **1/1、0 跳过**，包括此前第 29 行的 COUNT/AVG 计划断言；未修改或排除原断言。该门证明该文件的结果，不单独证明文件内每个形态均被 CBO 接纳。

原 DISTINCT 门再次为 **21 通过、2 个计划断言失败、0 跳过**：`distinct_aggregate_rewrite.test:36` 的 CTE/direct fanout 与 `distinct_ungrouped_filter_plan.test:13` 的过滤/去重形态。基础候选存在性不代替真实成本/资源选择与校准；失败后的其余语句仍未全部运行，不把两文件计通过。配置和 23 文件范围一并发布于验收目录。

上述证据没有关闭完整函数/类型/策略、聚合状态共享与统计相关准备、分组/相关形态或任意扩展回调。其他 Join、表输入、递归/共享状态、动作/扩展入口与全部规则审计继续归 Task 8；A6 仍须完整框架穷举/剪枝、产品/资源/并行/取消/重绑定/恢复及实际成本、资源与留出校准。本切片不声称完整 API、默认产品或性能门已完成。

## 远程集成

功能提交 `b1c5b106393` 首次 push 因远程前进而拒绝，随后正常合并 `3f1c0cfedff`，无冲突。远程十一条路径仅涉及 Rocks 共享 base 文件回收和存储文档；当前后端 OFF，ninja 未包含 Rocks 源码/测试。合并后 728/8/26 及原有用户工作保持身份完全一致，未机械重建/重跑，也不计未运行的 Rocks 测试通过。见[集成记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_aggregate_contexts_v1/integration.json)。

后续[原生公共聚合切片](gporca_alignment_a5_common_aggregate.md)已补选定重复状态消除与无变化发布控制，最新完整 CBO 648/648；COUNT/COUNT(*) 统计相关规范化、未使用状态及完整规则/成本合同仍开放。本页 642 保留为上下文切片的历史纪元。
