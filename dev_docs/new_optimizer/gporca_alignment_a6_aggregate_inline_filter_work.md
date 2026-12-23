# 无分组聚合的 FILTER 求值共享

固定图回归验证了一个独立于投影共享的重复计费。三行输入上，两条无分组聚合查询都只投影一列。一条查询的两个普通聚合共享同一 FILTER，另一条查询各自使用不同的 FILTER。执行器在第一条查询中按一个过滤槽位求值，旧 CBO 却把两条查询的额外工作都计为 27。

`AggregateExpressionSlots` 现在用于原生聚合投影、执行器过滤槽位登记和 CBO 估价。固定配方中的相同普通内联 FILTER 只计一份求值，已在投影层计入复用的列引用只扣一次。DISTINCT 的 FILTER 仍按去重输入阶段计费，volatile FILTER 仍在投影中独立求值。DISTINCT 参数使用独立投影槽位，CBO 估价省去对这些参数的共享查找。

参考 GPORCA 的 `AggregateExtraCost` 和 `CPhysicalAgg::FAggregateWork`，过滤求值与状态更新、合并、终结属于不同的执行工作。当前修复校正了过滤求值的发生次数，保留每行节点单位这一现有估价尺度。状态工作及端到端成本参数校准继续开放。

实际反例已转绿。32 项定向检查、4 项默认原生 SQL 通过。完整 CBO 的 796 项分八批验证，795 通过、原 Q16 预算失败一项、0 跳过，无热中止。九项 Q16 候选和成本图对照一致。可选工作从 492415 降至 492261，必需工作从 308534 降至 308518，抵消了上一切片的槽位查找开销。原 300000 预算在两种剪枝模式下仍耗尽，原 DISTINCT 第 431 行和 AVG 第 38 行仍失败。失败后未执行的语句不计覆盖。[验证结果与原始日志](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_aggregate_inline_filter_work_v1/result.json)

验证前后 20547 项源码、10 项运行文件、16 份参考的身份一致，原有 290 项内容保留。本项关闭内联普通 FILTER 的重复估价，完整第 4 项与第 1–6 项仍开放。
