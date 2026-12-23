# Task 8 / A6：分组 DISTINCT 原生去重工作量

状态：本切片实现及回归完成；**Q16/AVG 计划门与完整 A5/A6 继续开放**。基线 `ee3638b12c9`。证据见[范围与结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_grouped_distinct_work_v1/result.json)、[实际 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_grouped_distinct_work_v1/red_tests/tests.log)及[归档说明](../../../acceptance/artifacts/alignment/a6_grouped_distinct_work_v1/README.md)。

分组 COUNT 与 COUNT DISTINCT 在100行输入的额外CPU均为400，实际固定执行每组分别20/7。未知统计时两者同为4；已知空输入按WHERE false证明零，不把观察为空等同于零语义上界。新增八组合共32次固定根执行，完整VARCHAR/BIGINT及每个g0–g3的结果/唯一性和物理根身份核对；Memo及Engine销毁后各重放两次。初始有六处CPU比较失败，其余结果/内存检查通过。

原生PhysicalHashAggregate为每个grouping set建立DISTINCT表；独立表先sink去重，再source回灌主表。旧PrepareAggregateHashState只对ungrouped分支计入去重表CPU，grouped只描述内存。现在共用每表定价路径，消费选定子统计，按当前set分组键加DISTINCT参数复用ExtractAggregationStats，去重输出数封顶输入。每个实际table_map身份只按普通HASH_AGGREGATE模型定价一次，不按COUNT/Q16名字加权。原有ungrouped标量更新N→D保留，私有辅助入口统一，无旧重复分支。

既有grouped主表sink及聚合更新仍保留粗粒度代理；FILTER选择率、复杂NDV、不同阶段/分组集合回灌与可跳过regular sink的更精细成本，实际峰值、偏斜及留出均未据此宣称校准。哈希layout/reservation/spill/unknown描述和资源拒绝未放宽；RBO、执行内核、公开ABI、系数和产品30万预算未改。

Q16诊断需分开解释：限定聚合规则搜索在7385工作内完成，原始成本1921.5388577677952，对应组中已有显式去重候选；完整规则的lazy两阶段直接Engine在30万耗尽，未完成，只有原始聚合定价。完整规则eager诊断的前置Check失败，未取得成本记录，不能记为引擎无方案或行为RED。原SQL失败可同时受实际定价和搜索进展影响；不通过提高生产预算或强选dedup绕过。

最终定向及相邻 **8/8、0 跳过**；完整 CBO **702/702、0 跳过，172 秒**。新增公共 SQL 含十条结果查询及一条预期转换错误，覆盖 NULL 分组键、混合聚合、FILTER、ROW 键、GROUPING SETS、排序 LIST、空输入、PREPARE 参数、事务重绑定/回滚及错误恢复。该文件及两份既有聚合公共 SQL 在默认、warnings、serializer、disabled 各完整通过。

20529 项源码与十个实际运行/runner 输入身份保持一致；运行输入前后核对完整字节哈希，阶段边界核对设备/inode/大小/mtime/ctime，原有用户工作保持。

原 DISTINCT 仍为22通过/1个计划失败，位置为 `distinct_aggregate_rewrite.test:431`；AVG 盈利性仍失败于 `avg_rewrite_profitability.test:38`。原断言未改，失败后的后续语句不宣称已验证。当前未新增计时或峰值测量，不能从补齐工作量直接推断性能收益。完整 Task8–10 范围不缩减。

## 当前 Q16 产品记录

[实际成本与阶段记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_grouped_distinct_work_v1/q16_observations.json)确认，默认产品第一阶段以2868工作完成，第二阶段消耗其余297132工作，结果为 `BUDGET_WITH_PLAN`，返回原始方案。直接完整规则搜索开/关剪枝也都耗尽，408组/435表达式，未对去重备选完成定价。当前带明确标签的eager诊断确认是探索未完成；这不是无可执行方案。

限定聚合规则的当前搜索则在7428工作完成：完整原始根成本2029.3020140342601，显式去重根2031.5998269114361，仍按成本选择原始。原始聚合本地额外CPU从86.4变为194.16315626646502，真实去重表工作不再遗漏；新增投影及上层成本也不能忽略。数值是模型工作量，不是计时，不能凭2.3的差额宣称实际快慢。

因此后续需同时推进完整规则的有界有效进展、分组主表/回灌与投影等通用成本核对及固定根实测；不能将限定空间误当产品穷举，也不能用提高产品预算或强选Q16形态关闭原门。诊断新增产品记录时的两次缺少完整PhysicalPlan定义/头文件错误保留为编译尝试，不计为生产RED。
