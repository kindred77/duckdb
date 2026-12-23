# Task 8：原生 DISTINCT 聚合候选的生成边界

状态：边界修复切片已验证；完整聚合族、Task 8 与 A5/A6 继续开放。
基线 `7485ab9199d`；[结果与范围](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_aggregate_generation_bounds_v1/result.json)、[源码与运行身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_aggregate_generation_bounds_v1/identity.json)。

## 问题及修复

64 个不同 DISTINCT 参数的合法查询，使用真实 BIGINT 表时，原生多阶段改写和完整结果阳性对照均通过，但实际 CBO 抛出 `Native rule fragment result limit exceeded`。旧匹配片段默认深度 64、结果节点 256，与原生展开后的形状不一致。8 列对照通过；原始失败保存在验收材料中。

DISTINCT 规则现在按实际 Memo 节点/深度限制复制片段，并把同一查询、阶段和规则作用域的 GENERATE 工作预算接入共享原生 MultiStageAggregateRewriter。检查点覆盖聚合选择、参数集合比较、分支生成、拼接和输出映射；拼接过程中逐步检查形状，完整结果也在递归类型解析前检查。

局部或总额度停止、形状容纳不下时，丢弃尚未发布的自有候选，原计划继续保留；取消和真正的原生异常继续传播。候选只在完整捕获后经过既有发布流程，Memo 的验证、发生身份和原子插入合同不变。原生调用的新增回调默认为空，不改变原生改写策略，也不另写聚合算法。

## 运行验证

- 功能 RED：真实表、宽度 8/64 的原生生成结果全部正确，CBO 在 64 列时抛出上述错误。修复后两种宽度均通过实际 Can/Should、CBO 物理构造及正常公共查询，逐列验证 64 个 BIGINT 结果，未通过拒绝合法查询规避问题。
- 局部工作额度 32/128/1024/4096：准确停止，查询总预算仍可用，无候选记录，Memo 版本及原始成员保持；解除局部限制后在同一累计查询预算中恢复，生成一个完整候选并执行验证全部结果。
- Memo 深度 20 的控制：展开不适配时正常结束，保留原始成员且没有半成品发布。
- 原生检查点触发真实 Interrupt，错误类型/消息传播；清除中断后重新生成并执行，完整结果正确。
- 公共输入暂存控制增加单独的 `COUNT(DISTINCT nextval(...)) FILTER (WHERE false)`；累计八种形态、两种预算共 16 个直接 CBO 检查和 32 次正常 PREPARE 执行，检查结果与序列求值次数。
- 定向及相邻 27/27、0 跳过；完整 CBO 636/636、0 跳过，145 秒。原生聚合 SQL 范围 204 通过、3 条件跳过，48 秒；两个 longdouble 和一个 TPCH 跳过不计通过。相关 SQL 的 disable_optimizer、warnings_as_errors、verify_serializer 门各 1/1、0 跳过。
- 所有最终门保持 728 源码/测试/配置、8 运行、26 参考文件身份一致；原有 42 文件字节保持，另一个头文件的用户差异仍可经既有三次合并逆向恢复。一次新增中断断言写法不符仓库要求导致的编译失败单独保留，修正测试后重新构建才开始控制验证。

## 范围及后续

本切片没有完成聚合排序/非空上下文、完整函数/类型/策略、原 DISTINCT 的两个计划断言或 COUNT/AVG 排序断言。上述断言保留原先失败状态，本次不重复运行；候选的真实成本和资源校准仍归 A6。不以公共查询执行充当宽候选固定物理根执行证明，也不声称完整 API、默认产品或性能门已完成。

最初用 range 建表前的输入阳性对照在 CBO 准入处被拒，尚未进入候选生成；其原生注册实际为 table-in-out。该现象属于原定表函数输入待办，本次改用普通真实表隔离生成边界问题，不把 range/generate_series 排除出 Task 8。

后续[选定聚合排序/非空上下文](gporca_alignment_a5_aggregate_contexts.md)已验证；继续依[全族审计](gporca_alignment_a5_family_audit.md)推进完整聚合规则和剩余入口；废弃接口随替代切片删除，每个验证通过的切片及时提交、push。

## 远程集成

功能提交 `2292a81a334` 首次 push 因远程前进而拒绝，随后正常合并 `a2bce9846f4`、`4bf4346ef68`，无冲突。远程八个路径仅涉及 Rocks base 文件元数据和存储文档；当前后端 OFF，ninja 未包含对应源码。合并后全部活跃源码、运行、参考与用户工作保持身份完全一致，因此未机械重建/重测，也不将未运行的 Rocks 测试计通过。见[集成记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_aggregate_generation_bounds_v1/integration.json)。
