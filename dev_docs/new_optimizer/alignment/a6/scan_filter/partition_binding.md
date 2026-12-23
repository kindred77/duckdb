# Task 8 / A6：范围分区绑定与原生追踪边界

状态：本切片与原 Q16 严格预算门已验证通过，完整 A5/A6 继续开放。[结果与身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_partition_binding_v1/result.json)、[原始证据](../../../acceptance/artifacts/alignment/a6_partition_binding_v1/README.md)。

## 根因与框架修复

原生 `PartitionedExecutionTraceColumns` 只沿一元 Projection/Filter 链到无孩子的 Get。CBO 的范围分区规则此前使用完整 FilterRegion，枚举 Join、Aggregate、SetOp、Dummy 等原生追踪不支持的区域，复制、派生统计后才由原生服务拒绝。

原预算诊断复现 300000 单位耗尽：范围聚合规则有 273 次生成、没有候选产出，合法性和生成合计消耗 88265 个 GENERATE 单位。普通与回调计数版本的成本、工作分类、Memo 和上下文结果一致；计数没有改变预算消耗。

现在原生追踪和 Memo 匹配共享 `PartitionedExecution::CanTraceInput`，新增完整绑定的范围输入链模式。支持的 Projection/Filter/Get 链及其中各逻辑备选仍枚举，原生列键、统计、行组、NULL、顺序前缀、范围、重叠、volatile/副作用与资源检查保持。对原生已拒绝的输入类型，在绑定阶段停止展开。原 FilterRegion 仍服务其余有效消费者，分区规则的旧使用已替换，晚到的重复 Get 孩子数检查已移除。

这与 GPORCA 的规则模式先确定有效匹配范围、再调用原生实现的流程一致；没有按 Q16 名称、数据规模或目标算法分支，也没有禁用规则、提高预算或修改成本系数。

## RED 与受支持域控制

六种输入直接经过实际范围聚合规则：Cross、Join、Union、嵌套 Aggregate、Dummy 的五项旧行为均触发生成而失败；Projection/Filter/Get 正向控制通过。修复后六种形态全部通过，失败记录保留。

19 项已有范围分区控制通过，包含 Order/Aggregate/Window、隐藏键、前缀证明、NULL 分组、范围覆盖/重叠、固定图执行、统计权重、压缩、配置关闭及零预算。另两份原生分区 SQL 通过，包含真实范围与 collation。原生模式的支持范围由同一谓词定义，统计与最终生成资格继续归原生服务。

## Q16 与集成结果

| 检查 | 当前结果 |
| --- | --- |
| 绑定、游标及 Q16 严格门 | 10 通过，0 跳过 |
| 已有分区控制 | 19 通过，0 跳过 |
| 原生分区 SQL | 2 通过，0 跳过 |
| 六份公共 CBO SQL：默认及五配置 | 每组 6 通过，0 跳过 |
| 完整 CBO | 725 通过，0 失败，0 跳过，186 秒 |
| 原 DISTINCT：手动 CBO | 22 通过 / 1 失败 / 0 跳过 |
| 原 AVG：手动 CBO | 0 通过 / 1 失败 / 0 跳过 |

Q16 保持原 300000 预算、4096 首阶段、完整规则和原严格断言。当前 ABI 重新编译的诊断在关闭/开启剪枝时分别以 **269658 / 270452** 单位完成；原无效分区规则触发由 273 降至 0，物理优化上下文由预算停止时的 11 个推进到完成时的 82 个。两种模式选中成本均约 165.163，初始方案约 2024.302；这些是模型工作单位，不是耗时倍率。逻辑表达式数量仍为 85，仅此计数不作为全候选集合相同的证明。

产品回归在两种剪枝模式下验证完成状态、预算未耗尽、选中成本不劣于初始方案，销毁优化对象后同一物理根各重放两次，完整类型和两行结果正确。MemoPattern 的 ABI 改变后，旧诊断二进制未复用。

20535 项源码/输入、10 项配置运行/runner 输入在验证和诊断期间保持身份，原有工作哈希保留；六份相关源文件通过官方格式检查。证据对应含原有未提交工作的工作区，不能代替完整提交树独立构建/测试。

## 剩余事项

原 DISTINCT 第 431 行与 AVG 第 38 行计划断言仍失败，后续语句不据此宣称验证；Q16 搜索完成不等于其原 DISTINCT 计划盈利性门通过。

继续原生固定候选的成本组成、实际执行/留出/峰值校准。Task 8 其余族、规则、入口、上下文与旧代码退出，Task 9 完整语义、配置、并行、资源、取消、重绑定和恢复，Task 10 完整提交树与最终独立 review 均保持开放。此处只关闭原有 Q16 严格完成门和本分区绑定切片，不扩大为所有查询/规模的预算或性能证明。

## 远端集成

实现提交 `38c69a208f3` 后，正常合并远端 `02823a933ad`，无冲突。变更仅含当前未启用的 RocksDB 扩展、对应测试/恢复脚本及迁移文档；当前构建图不含这些扩展/测试输入，六份专项源码、十份实际运行/runner 输入和原有工作哈希保持。未因此机械重复完整 CBO，也未将本切片验证外推为 RocksDB 验证。见[集成身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_partition_binding_v1/integration.json)。
