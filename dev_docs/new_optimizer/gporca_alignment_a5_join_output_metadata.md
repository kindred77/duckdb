# Join 输出统计与片段坐标适配

本批提交 Comparison Join 的输出元数据桥接和片段坐标适配修正；**A5/A6、Task 8–10 继续开放，完整 CBO 不据此判绿**。见[验收记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_join_output_metadata_v1/result.json)。此前暂存的三份 Join 源码/测试纳入本批，便于远程 review。

原生 RelationStats 已持有部分 Join 输出的 NULL/范围事实，但 CBO 列统计侧表未接收。现与 Projection 共用类型及 collation 精确相等的复制路径；事实来自原生输出，不另造 JoinType 推导。NULL 扩展侧和 MARK 标记的不确定性保留。普通十种 JoinType 和既有 scoped current/baseline 矩阵验证侧表、缓存、零可选工作预算和 Memo 不变性；公共 SQL 验证 NULL、COUNT、DISTINCT、参数、重绑定及事务恢复。这些统计矩阵不宣称十种 Join 均完成全部物理/入口验收。

片段适配不再为同一原始组到自身重新计算槽映射；已校验的位置直接传递。输出由算子拥有、无实例重绑定且输出绑定逐列相同时，直接建立位置序列，省去两张哈希表。绑定不一致、实例重绑定或不同别名组仍走原通用算法。输入类型/collation 校验、重复绑定、换序和版本/陈旧片段保护保留；没有新增缓存、修改私有布局、放宽规则或改变成本/预算。

新增64列测试先观察到两个绑定均耗尽自己的384工作限额，修正后通过；覆盖展开/不透明输入、重复与换序引用、输出坐标，以及两次实际执行。独立定向：**ran tests: 35 passed, 0 skipped in 8s**；七份 SQL 默认及五配置通过。完整 CBO：**ran tests: 748 passed, 1 failed, 0 skipped in 203s**。Q16 失败仅涉及两种剪枝的 outcome/原工作限额四项检查，固定根、类型和完整结果检查继续通过；原 DISTINCT/AVG 的实际状态及未执行后缀见记录。

同一包含 Join 统计的完整闭包，工作量758336→695735，减少62601；215个活动逻辑表达式、规则触发、成本记录、249组/746表达式/206上下文/728候选、根计划和最终计划均逐字相同。这里比较完整打印图，不代替每个候选实际执行或全框架穷举。该闭包仍高于原300000上限，预算问题继续处理。

验证绑定20536项源码和10项运行输入，原290份工作保持。本批纳入此前待提交的 Join 桥接，更完整元数据暴露的预算问题继续按原始失败记录跟进。下一步继续搜索开销、原 DISTINCT/AVG 成本门以及完整全族/规则/入口、产品和资源验收。完整提交树构建与最终整体审查尚未完成。

推送时远程已更新至 `92613a91bda`，已无冲突合并 RocksDB 自动维护与宿主内存硬水位检查；9份源码差异均归远程存储/测试路径，当前CBO构建目标无需重编，10项运行输入字节不变。合并后61项片段、Join统计、规则/生命周期及公共SQL回归通过，原290份工作保留。见[集成记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_join_output_metadata_remote_integration_v1/result.json)；此前完整CBO及默认/五配置保留各自验证纪元，本机未据此验收远程RocksDB平台范围。
