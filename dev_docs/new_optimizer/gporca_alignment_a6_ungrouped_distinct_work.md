# Task 8 / A6：无分组 DISTINCT 去重工作量与状态

> 后续联合流程诊断已定位并修复条件内存准入排名，见[后续切片](gporca_alignment_a6_cte_admission.md)。以下诊断和结果保留本切片历史纪元。

状态：本切片实现及回归完成；**原共享 DISTINCT、AVG 计划门及完整 A5/A6 仍未完成**。基线 `2b2b27fc9b7`。仅修改 CBO 定价准备、C++ 回归及新增公共 SQL；原生 RBO/执行内核、公共头文件、成本系数和产品预算未改。

证据见[结果与范围](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_ungrouped_distinct_work_v1/result.json)、[实际 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_ungrouped_distinct_work_v1/red_tests_actual/tests.log)、[最终验证](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_ungrouped_distinct_work_v1/validation_complete.json)及[归档说明](acceptance/artifacts/alignment/a6_ungrouped_distinct_work_v1/README.md)。

## 缺口与修复

同一份 100 行、含 NULL 的输入，原生普通 COUNT 返回 80，COUNT DISTINCT 返回 7，两个真实固定根各重复执行两次，完整 BIGINT 结果及根身份正确。原实际 CostContext 却把两者额外 CPU 都记为 200、固定内存都记为 0，DISTINCT 没有独立哈希内存描述；新增回归实际出现三处 CHECK 失败。

当前准备流程消费选定子统计，复用原生关系聚合统计估算每个 DISTINCT 键的去重输出数；聚合更新从输入行数改为去重后行数，孩子和 FILTER 表达式工作量继续保留。按原生 DISTINCT 投影身份建立去重表映射，每个实际占用表定价一次。去重阶段交给现有 NativeCostModel 的普通哈希聚合模型，未按函数名或原计划断言加权。

哈希状态复用现有原生 tuple layout、radix 保留量及 spill 描述。无分组分支只描述真实去重表，不增加一个不存在的主分组哈希表；标量状态继续保留为 resident 部分，非固定标量状态不获得 spill 信用。旧私有 helper 已改名并统一使用，没有留下重复入口。

标量状态本身仍沿用现有保守代理，变量/未知内存信心也保留；FILTER 选择率和复杂键 NDV 仍按原生统计可提供的范围估算。本切片不宣称精确测得总峰值或完成全部资源准入校准。

## 验证

最终 C++ 回归覆盖空/非空、已知/未知统计、零/正常预算八组合，共 32 次固定根执行；标量期望值独立给出，Memo/搜索对象销毁后重放。可证明的空输入用显式 WHERE false：仅观察到空表仍受原生成本一行下限约束，不能作为最大行数为零的证明。

定向及相邻 **12/12**；新增公共 SQL 含 12 条结果查询和 1 条预期转换错误，覆盖多个去重输入、FILTER、字符串/ROW 键、LIST、空输入、参数/插入/事务回滚及错误恢复。默认运行已包含在定向检查，warnings/serializer/disabled 三种配置各完整通过。最终完整 CBO **698/698、0 跳过，184 秒**。

20528 项源码身份和十个实际运行/runner 输入保持一致；运行文件在验证前后核对完整字节哈希，各阶段检查设备/inode/大小/mtime/ctime。原有用户工作保留。新工具首次缺少 audit 环境变量、初次空表夹具假设失败，以及开始测试前主动停止的过宽运行缓存哈希，均如实保留，不算生产 RED。

原 DISTINCT 仍为 **22 通过、1 个共享 fanout 计划断言失败**，位置为 distinct_aggregate_rewrite.test:36；AVG 仍在 avg_rewrite_profitability.test:38 失败。原断言未改，失败文件后续语句不冒称已验证。

## 联合流程仍待诊断

四个受影响 DISTINCT 夹具完成最终预检，共 24 次固定执行及两个预期失败的根/结果检查；没有新计时，旧 v2 性能数据仍属于原运行纪元。

| 夹具 | 限定聚合规则的原始成本 | 限定聚合规则的共享成本 | 完整产品返回 |
| --- | ---: | ---: | --- |
| 低基数主样本 | 84221220 | 67354278.287 | 原始 |
| 低基数留出 | 168441480 | 134704887.635 | 原始 |
| 高基数主样本 | 84473184 | 84556001.346 | 原始 |
| 高基数留出 | 169130166 | 169682122.262 | 原始 |

数值为模型工作量，不是毫秒。完整产品四组均报告 COMPLETED，消耗约 7164–7396 可选工作，三个聚合候选、pruned=0；两阶段返回成本均保持原始方案。见[实际搜索及阶段记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_ungrouped_distinct_work_v1/diagnostic/observations.json)。因此当前不能把结果归为预算耗尽，也不能宣称产品已获得旧实测的共享收益。

下一步先核对两种搜索空间的候选准入、请求/阶段身份、生成时机和父组任务恢复，证明同请求的较便宜方案在完整 Memo 中如何处理，再定位联合流程差异；不能只凭跨搜索空间的价差断定是剪枝错误。暂不重复尚未改变选择结果的性能批次，也不强选共享方案或抬高产品预算。

完整 Task 8 全族/规则/入口迁移、Task 9 框架/产品/资源验收及 Task 10 校准与最终审计继续开放。

交付时正常合并远程未启用的 Rocks 存储更新；本切片三份源码及十个运行输入未变。见[合并身份核对](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_ungrouped_distinct_work_v1/integration.json)。保留验证纪元，不声称运行了 Rocks 构建或合并后全套验收。
