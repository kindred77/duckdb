# 扫描列统计采集与冻结快照

扫描关系统计先通过原生回调获取列域，CBO 在冻结原生列元数据时又调用一次相同回调。冷读取反例使用会随调用次数改变上界的提供方。关系统计得到上界 10，CBO 快照得到 20。存在隐藏过滤列时，关系仍得到可见列上界 10，CBO 快照得到 30。普通和扩展回调均可复现。

GPORCA 的 `CCostContext` 消费已派生的统计对象，固定孩子的统计对象与组基线分别保存。DuckDB 的原生扫描统计沿用同一数据流职责。CBO 从本次关系统计已采集的 `base_stats` 冻结原生列元数据，沿用完整类型及 collation 检查。过滤对当前列域的估计、底层存储范围，以及输入列和扫描输出列的绑定语义继续由各自的现有合同处理。普通扫描和带输入的表函数共用一次原生扫描列统计采集。

其他只读扫描形状、过滤表达式复制和原生适配层迁移仍属第 2 项。

11 步单并发构建、47 项统计及相邻检查、9 项带输入表函数检查全部通过。普通和扩展回调在单可见列场景由 2 次降至 1 次，带隐藏过滤列场景由 3 次降至 2 次，关系和冻结快照的原始上界均为 10。回调返回空值或不匹配类型时，冻结列元数据保持缺失。完整 CBO 分九批执行 802 项，801 通过、0 跳过，唯一失败为原预算门。

完整搜索的九项诊断对照一致，成本 DAG 差异为零，可选工作 476455、必需工作 305217。两种剪枝模式仍耗尽原 300000 预算。原 DISTINCT 第 431 行和 AVG 第 38 行仍失败，失败后的语句未纳入覆盖。验证前后 20547 项源码、10 项运行输入、16 份参考以及原有 290 项内容一致。第 1–6 项整体验收继续开放。[验收记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_shared_scan_statistics_v1/result.json)

发布前快进同步远程存储验收材料及一份 RocksDB 测试源码。本批源码和运行文件保持，六目标构建预演无需重建。[快进核对](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_shared_scan_statistics_v1/integration.json)
