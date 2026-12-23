# 受控混合负载下的多轮 Native 回收

2026-12-15。P0/T1 的增量证据，复用 `rocks_multiwriter_cost` 与 F 盘现有 runner。未修改生产源码、持久格式、默认值、事务冲突保护或资源权威。整体优化专项继续活跃。

## 范围与复用

原测试只推进一个固定 SST horizon，完成后不检查后续写入的新候选。新增测试模式 `mutation_native_reclaim_continuous`：532480 行、同表双 tablet、两个 SQL 写者和两个读者，60 秒窗口内依次在不早于 1/21/41 秒启动三个独立 horizon。每轮显式 Flush 后使用原 NativeReclaimOptions，单次最多 1 closure、128MiB 输入、64MiB workspace，每轮最多 64 次调用，完成后才清空 continuation 开启下一轮。

默认 Base 后台保持启用；这里的 Native 回收由测试显式调度，不能声称验证了自动 Native 调度、长期维护债务稳定或内部写提交并行。CSV 保留原字段并尾追加 horizon；旧 run 不改。缓存 A/B、T4 原职责和 T6 延期边界不受影响。

## 结果

两次真实测试 bundle 重建通过（首轮 46.429 秒）；原单 horizon 小档控制 1 项/5 秒通过。最终 continuous 小档 1 项/15 秒通过，冻结及 CSV 检查通过，25 条内存采样正确保存。

正式 `native_continuous_formal_02`：1 项/149 秒、0 skip，driver 150.796 秒，输入冻结与 CSV 检查通过。

| horizon | 调用数 | 实际 closure | 已知拒绝 | 完成时间（窗口秒） |
| --- | ---: | ---: | ---: | ---: |
| 0 | 4 | 3 | 0 | 5.383 |
| 1 | 4 | 1 | 2 | 25.596 |
| 2 | 3 | 1 | 1 | 44.719 |

两写者分别 117/102 次成功、107/122 次已知拒绝，未出现其他结果状态；最长无成功 ACK 间隔约 4.503/7.767 秒。两读流分别完成 218/358 次请求。仅 horizon 0 观测到 closure 与成功 SQL 事务的墙钟区间交叠，horizon 1/2 未观察到该交叠；窗口内进展不等于每轮内部写提交并行。各 20 秒窗口均有客户端成功进展；在截止前已发出的事务可能于 60 秒后完成，不把这些事务丢弃。

旧快照全值校验通过；8 个退休 Base 文件在快照保护期间存在，释放后由默认 GC 删除，窗口约 107.451 秒时退休字节归零。释放后独立 Native 回收又完成 1 closure，并最终 has_more=false；当前全值、旧视图和重开检查通过。并未证明所有 SST 历史字节被擦除。

## 保留的失败与证据限制

`native_continuous_formal_01` 保留 FAIL：第二 horizon 首次调用因必要 SST 已被 RocksDB 压缩而拒绝。原严格测试把任何拒绝判失败；修正后仅 continuous 测试模式保留拒绝、原 continuation，并在既有 64 次上限内于后续 tick 再调用，三轮仍必须完成。正式第二轮真实出现两次竞争拒绝后成功，第三轮一次拒绝后完成，没有增加生产重试或放宽 UNKNOWN。

现有 `native_reclaim.cpp` 将 atomic preflight 的部分 Aborted/Incomplete 映射为 OutOfMemoryException；本次原文明确为 SST 竞争，不能按异常类型宣称内存不足。后续归因应保留原始原因，是否需要更明确的错误分类另按原合同审计。

新增 runner 验证器局部变量曾覆盖最终保存的内存采样列表，影响首个小档和正式第二轮的原始 RSS 明细；运行中采样/停止线逻辑仍执行，结果未触发停止线，但本页不报告正式 RSS 峰值，也不据此宣称资源峰值验收。旧结果不改写。修复仅涉及验证器局部变量，最终小档和单 horizon 控制分别完整保存 25/9 条样本；不为修复报告变量机械重复正式窗口。

## 证据与后续

原始 run 均在 `F:/db_test_data/storage_tuning_20261213/runs/native_continuous_*`。源码、最终测试 bundle、cache、runner 与 manifest 在 `evidence/native_continuous_final_20261215a`；五个生产模块哈希与前轮归档完全一致并复用原归档引用。正式测试绑定其原 inputs 身份，不冒充最终 runner 的新哈希。小摘要见[检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/storage_tuning/Native%E6%8C%81%E7%BB%AD%E5%9B%9E%E6%94%B6%E6%A3%80%E6%9F%A5%E7%82%B9.json)。

本切片补齐了受控重复 horizon 的进展证据。P0 更长混合维护债务、正式资源明细与更广容量仍开放；P1 Base 读取/认证及 DML、非 PK 条件/聚合，P2 PK/写入摊销继续推进。

共享远端6187efa3e91/19b983c7357已审查并正常合并：绑定历史归并在同一Memo修订保留节点/附加键/统计位置，修订或作用域变化重验、整表完成才替换，新历史插入前关闭借用迭代器。公共rule_registry.hpp依赖闭包六目标8步/55.822秒真实重建通过；native_continuous_merge_green_01为12项/18秒、0skip，冻结/CSV及27条内存样本通过，含原单horizon控制及Base/CBO实际源/列事实/staged/多tablet。core C++仍OFF，不冒称远端183项core单测；源/六模块/cache归档native_continuous_merged_20261215a，原正式维护窗口仍绑定原冻结模块，不重复长窗口。
