# A5：递归统计表达式的工作额度与取消

本切片跟进 [COUNT 统计规范化](gporca_alignment_a5_count_statistics.md)保留的递归回调粒度门；完整 Task 8/A5/A6 保持开放。

## 实际失败与修复

真实分组 COUNT 查询的 FILTER 使用包含 512 个 NULL 常量和末尾 true 的 COALESCE。独立原生统计传播与公共聚合消除保持单 COUNTstar 状态、完整 BIGINT `(3,3)` 输出。修复前实际 CBO 规则在局部工作额度 128 下仅记录 43 个工作单位便返回 COMPLETED 并插入候选（Memo 版本 3→5），没有按递归表达式工作停止。最终测试还直接核对绑定后 FILTER 超过 512 个表达式节点，避免把 SQL 文本长度当作实际遍历证据。

`StatisticsPropagator` 增加默认空的表达式 checkpoint，递归表达式入口在传播前调用。CBO 统计规则传入原有共享 GENERATE checkpoint；其他调用者保持默认空回调。沿用既有局部停止异常与完整候选发布流程，没有新的 COUNT 改写或预算清零路径。

修复后此用例在 128 个工作单位处停止、Memo 与候选记录不变；同一查询预算下重试完成，保留原始 COUNT 表达式。原生真实统计传播在第 100 个表达式 checkpoint 触发中断并传播 INTERRUPT，清除中断后从原始 Memo 副本重试、公共聚合消除与完整结果执行通过。

## 验证

实际结果及日志见[验收证据](acceptance/artifacts/alignment/a5_count_statistics_bounds_v1/result.json)。共享头文件改动后 24 个目标重建通过；新增用例 1/1，定向/相邻 45/45、13 秒，原生统计 SQL 14/14、2 秒，完整 CBO **655/655、0 跳过、158 秒**。原生聚合范围 206 通过、3 条件跳过（两个 longdouble、一个 TPCH），49 秒；公共 SQL 2/2，禁用优化器、warnings-as-errors、序列化配置各 2/2，原冗余排序配置门 1/1。

本纪元 AVG 盈利性第 38 行仍失败，DISTINCT 21 通过/2 个计划断言失败；没有修改原断言。781 源码/测试、8 运行文件、26 参考文件全阶段一致，原有 43 份工作文件保留检查通过。

## 证据边界与后续

本门证明已测试递归统计表达式入口及其 CBO 共享预算接线，不将单个内建回调自身计算、源非空分析或表达式复制等工作统称为已全部获得细粒度硬额度。完整规则/资源边界审计继续保留。未使用聚合状态清理、完整函数/类型/上下文、内在 VOLATILE、其余族/入口/规则，以及 A6 的完整产品与资源生命周期、真实性能/成本/留出校准和最终整分支审计仍须完成。原 AVG 盈利性及 DISTINCT 计划断言保持实际未完成状态。

## 远程集成

首次 push 时远程继续增加 Rocks pending payload/batch 与 pending source 读入/退休提交，已正常合并。[集成核对](acceptance/artifacts/alignment/a5_count_statistics_bounds_v1/integration.json)记录 18 个 Rocks/测试/存储文档路径。当前后端禁用且不在 Ninja 活跃闭包，合并前后 781/8/26 身份及原有工作保留检查完全一致，沿用本纪元结果，不声称运行该独立后端门。

后续[未使用聚合状态切片](gporca_alignment_a5_unused_aggregate.md)已验证状态下降的原生清理，当前完整 CBO 663/663；其他消费者上下文与完整规则审计继续保留。

## 同一绑定的聚合输入统计

GPORCA 的 `CExpressionHandle::Pstats(child_index)` 读取已推导的子统计。这里的逻辑规则只需要
DuckDB 已证明的非空性。保留 `NotNullExpressionAnalyzer`、`StatisticsPropagator` 和原生函数回调，
在一次 `native_aggregate_statistics` 绑定内构造一份输入列统计。列引用传播取副本，聚合回调接收独立
参数统计。通过 `GetStatisticsMap` 移回输入表供下一表达式使用。规则结束或中断即释放，不跨绑定、
阶段、事务或 Memo 版本共享。每个输入列、聚合调用和递归表达式仍检查工作额度。

新增回归交叉组合 1/32 个输入列和 1/32 个 COUNT。旧实现在 32 列输入增加 31 个调用时多用
1209 个 GENERATE 单位，单列输入只增加 248 个，差额 961 对应重复的 31 × 31 次列准备。
测试检查调用增加带来的增量不再依赖输入宽度，并核对全部 COUNT 都转换为 COUNT(*)。

修复后宽窄两组增量相等。原 512 局部额度下的 64 个过滤 COUNT 已能完成，保留该输入验证成功发布，
增加 128 个过滤 COUNT 检查同一额度下的原子停止和重试。32 和 128 两档仍用原输入验证中断。
82 项定向回归（含 Q16 原预算门）及 12 项相邻回归通过，0 跳过。开发 CBO 的 DISTINCT 整份文件通过，
AVG 仍停在第 38 行。见[十二组根候选诊断](gporca_alignment_a5_avg_sum_cost_audit.md#十二组根候选诊断)。
