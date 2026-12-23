# DISTINCT 回灌输入的读取成本

本切片补齐原生 DISTINCT 去重后回灌聚合状态的读取字节，完整 Task 8–10、A5/A6 继续开放。见[验收证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_distinct_replay_reads_v1/result.json)。

## 原因与实现

在父提交源码的真实产品入口中，Q16 全部规则搜索已完成：原始 DISTINCT 聚合成本148.745751953125，显式去重聚合148.765087890625，CPU均为148.4；差额对应79.2字节/4096的模型工作量。AVG 原始根41.01953125、共享根57.033203125，合法候选已实际定价，不能再归因为未生成。

PhysicalHashAggregate 的 DISTINCT finalize 按聚合和 grouping set 扫描去重结果，再 Sink 到主表；PhysicalUngroupedAggregate 同样扫描去重表更新标量状态。旧 CBO 只加入去重表 CPU 工作量，读取成本仍只有外部孩子输入，遗漏这段内部输入。

CostInput 现在显式携带每次原生 DISTINCT 回灌的行数、类型宽度及未知标记。NativePhysicalCandidateProvider 使用现有原生 DistinctAggregateData 的分组/参数布局和既有选定子统计 NDV，按每个真实聚合及 grouping set 记录回灌；去重表 CPU/内存的共享身份不变，多个聚合需要重读同一表时仍分别记录读取。

NativeStatisticsView 原有类型宽度算法成为共享入口；统计派生沿用 mandatory checkpoint，候选准备使用 NativeCandidateWork checkpoint，STRUCT/ARRAY 递归与原先规则相同。GROUPING SETS 的原生 source chunk 保留全部分组列类型，未参加的列填 NULL，并非从布局移除。

NativeCostModel 校验读取关系的算子域、数值和显式本地行数，去重输出不得超过外部输入。内部字节进入读取和阻塞启动成本，执行次数统一缩放，孩子成本只累计一次。CPU 代理、NDV 推导、内存准入、成本系数和原测试断言均未改变。

## 验证及边界

- 原八组合固定图夹具出现六处实际读取断言 RED；已知空输入保持零读取。最终继续核对完整 VARCHAR/BIGINT 结果、零/正常预算、已知/未知统计及 Memo 销毁后的固定根两次执行。
- 新增模型检查执行次数、启动成本、孩子不重复、未知统计传播及非法数值/本地范围/算子域拒绝；新增真实固定根覆盖普通/混合聚合、FILTER、GROUPING SETS、ARRAY/STRUCT 键、完整类型和元组。
- 定向及相邻：**ran tests: 55 passed, 0 skipped in 9s**；六份公共 SQL 默认与五种配置通过。
- 完整 CBO：**ran tests: 740 passed, 0 skipped in 192s**。
- 原 DISTINCT：**ran tests: 22 passed, 1 failed, 0 skipped in 8s**；AVG：**ran tests: 0 passed, 1 failed, 0 skipped in 0s**。具体失败行见证据，失败后语句不外推通过。
- 20535项源码、10项运行输入在最终批内稳定，原有290项工作保持。

这里的字节仍是既有 inline 类型宽度代理，不是可变 payload 或实际峰值测量；没有新增性能采样或声称模型工作量等于毫秒。分组主表 regular sink/回灌 CPU、函数 update/finalize、固定候选性能/资源校准及完整产品/框架/全族验收继续按主计划推进。
