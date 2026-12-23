# 普通哈希聚合主表的原始输入与 DISTINCT 回灌键工作

旧模型用全部分组键乘原始行数估计一次主表访问。原生执行为每个 grouping set 建表和散列其键。没有 FILTER 和普通聚合的纯 DISTINCT 会跳过主表的原始行入口，等去重后再向主表回灌。含 FILTER 的聚合仍需用原始行建立所有组，即使 FILTER 过滤了全部 DISTINCT 更新。参考 GPORCA 的 `CPhysicalAgg::FAggregateWork` 和分组比较估价，成本按发生阶段消费相应行数。

候选和原生执行共用跳过普通 sink 的判定。普通哈希候选按各 grouping set 的实际键数计入原始行或逐函数回灌行。空键集合的原生合成常量键按估计输入批次数计价。独立 DISTINCT 去重表、回灌读字节和原有函数回调成本仍接各自的估价路径。分组表归并阶段在局部状态行上进行键查找，仍需接入单独的工作量。

四个固定候选使用同一张 16384 行的整数表。采样点分别计数主表原始输入、主表回灌和独立 DISTINCT 表的键，逐组校验结果。以下 CPU 数字是成本模型的额外工作单位，按探针精度取整。

| 查询形态 | 主表原始输入键 | 主表回灌键 | 去重表键 | 旧额外 CPU | 新额外 CPU |
| --- | ---: | ---: | ---: | ---: | ---: |
| 重复分组集合及空键集合 | 32776 | 0 | 0 | 32768 | 49160 |
| 纯 DISTINCT | 0 | 1024 | 32768 | 132166 | 116877 |
| FILTER 恒假 | 16384 | 0 | 0 | 65536 | 65536 |
| 混合普通与 DISTINCT | 16384 | 1024 | 32768 | 132166 | 133261 |

两版的键工作实测和结果一致。纯 DISTINCT 和混合查询的选定回灌基数均为 1094.4，真实 1024。调整修正的是该基数在执行阶段中的归属，回灌基数精度继续校准。11 步串行构建及 18 项定向和相邻检查通过，0 项跳过。

Q16 原预算用例改动前后在两种剪枝模式下都耗尽 300000 工作预算。默认配置的 DISTINCT 改写 SQL 通过，显式启用 CBO 的原计划断言仍在第 431 行失败。远程并入 8 项独立存储变更后，4 个运行文件哈希相同，受验证的三个构建目标无需重建。

[探针代码](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_hash_grouping_key_work_v1/probe.cpp) · [实测数据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_hash_grouping_key_work_v1/result.json)。探针使用和原生归并实测相同的 Linux 共享库链接方式，按 `-rdynamic` 构建。
