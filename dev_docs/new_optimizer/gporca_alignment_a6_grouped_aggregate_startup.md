# 分组哈希聚合的首批状态终结成本

在超出一个原生向量的分组数下，普通哈希和完美哈希的启动估计把全部输出组的状态终结都算在首批输出之前。回归固定这两种物理候选，检查启动与总成本之差，同时执行原生物理根核对输出行数。

GPORCA 按实际物理阶段描述聚合工作。DuckDB 的普通哈希与完美哈希在扫描输出向量时终结状态，分区聚合则在扫描前终结并存入结果集合。成本输入现在分别记录总终结工作和首个向量的终结工作。哈希扫描的启动估计按所选输出基数与原生向量容量的较小值计价，初始化、输入更新和合并仍计入现有启动项。分区聚合和无分组聚合沿用全量启动终结成本。

25 步增量构建和 58 项定向检查通过。本机构建的向量容量为 2048，两种候选都执行了 4096 个输出组。每组两个聚合状态，总终结工作为 8192，启动计 4096，剩余 4096 计入后续输出。此处验证的是成本工作单位及固定计划结果。

原 AVG＋SUM 夹具在改动前后都通过固定候选执行，已记录的定价与选择一致。原生 AVG＋SUM 的最小成本为 41.01953125，SUM＋COUNT 与分解投影的最小成本为 57.033203125。该夹具只有两个输出组，均在首个向量内。函数内部工作、动态局部状态与合并、真实启动延迟及留出校准继续待验。

完整搜索的九项诊断对照一致。该夹具的聚合组数估计均小于一个输出向量，可选工作为 472394，必需工作为 305097。两种剪枝模式仍耗尽原 300000 预算。

完整 CBO 按准确测试名分九批执行 816 项，815 项通过、1 个原预算用例失败、0 项跳过。

原 DISTINCT 与 AVG 验收仍在第 431 行和第 38 行失败，失败后的语句未计入覆盖。全量验证后快进同步了 RocksDB 源码、测试及存储文档。六个 CBO 构建目标预演无需重建，10 项运行文件及 29 份 GPORCA 参考一致。第 1–6 项整体验收继续开放。[验收记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_grouped_aggregate_startup_v1/result.json) · [同步校验](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_grouped_aggregate_startup_v1/integration/result.json)

## 串行普通哈希的首个 grouping set

所选计划已有按物理顺序排列的分组集合基数。串行普通哈希源先从一个集合返回数据，再推进到下一集合。首批终结成本现在读取第一个预计有输出的集合，并用原生向量容量封顶。后续集合的状态终结计入总成本。并行路径可能在多个源任务之间推进集合索引，继续使用原有首批估计。

固定候选的交错和聚簇表各有 655360 行、4096 个键。在 `GROUPING SETS ((), (k))` 下，两个聚合函数的首批终结工作由 4096 修正为 2，实际首批返回 1 行，总结果仍是 4097 行。回归同时检查空键集合置首和置尾、普通 GROUP BY、完美哈希，以及启动成本与总成本间的工作差额。

修复前后各执行 30 次固定计划，逐组核对 COUNT 和 MIN，输入、总初始化、总终结及合并估计一致。14 项定向及相邻检查通过，0 项跳过。

首批输出观测点还记录了全查询已完成的归并键查找。双线程普通布局的首批分别返回 2019 行。聚簇布局在首批前完成 2019 个查找，交错布局在常驻时观测到 8192 个原生查找，强制导出时观测到 4038 个导入查找。双线程计数包含同时完成的其他任务。单线程强制导出的两个布局在首批 2048 行前都完成 4096 个导入查找。归并启动成本还需区分必要分区和并行提前完成的工作。

[实测数据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_hash_aggregate_first_output_v1/result.json) · [探针补丁](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_hash_aggregate_first_output_v1/probe.patch)。在原生状态实测的探针上依次应用[键查找补丁](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_hash_merge_lookup_work_v1/probe.patch)及本轮补丁，使用相同的 Linux 共享库探针编译方式。
