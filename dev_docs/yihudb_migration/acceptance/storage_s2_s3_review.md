# S2/S3整体审查与修复状态

2026-12-09；独立只读审查范围57bfa753499..a321ff1bd00，约6334新增行；审查者未运行测试，不审查无关CBO逻辑。一次整体审查后由实施者修复，以RED→GREEN及相邻回归验证，不重复派审。

|发现|按实际影响评定|状态|
|---|---|---|
|I1 Base父目录同步依赖创建者，未完成writer交错可漏同步|Critical：可能已提交文件崩溃后不可达|已修复，RED0/1→14项相关通过|
|I2 Base元数据小额预留绕过严格宿主限额|Important|已修复，writer/reader两section均RED→GREEN，46项相关通过|
|I3 主键变长编码/复制发生在事务预算准入之前|Important|已修复，四section行为RED→GREEN，剩余预算控制通过|

I1始终同步文件、Base目录、父目录；覆盖首writer销毁/仍未完成及仅父目录同步失败，失败仅清理本writer文件。I2复用事务已有严格预留，提取无Rocks依赖的内部共享owner；宿主剩128字节拒绝2KiB元数据，恢复限额后计费回到基线。

原始日志位于本机.superpowers/sdd/storage_s2_s3/runs/s3-review-parent-{red,green}、s3-review-admission-{red,green}。构建成功，未执行full/sanitizer。一次测试构建因仓库禁止直接匹配DuckDB异常类型而失败，改用既有ExceptionMatches后取得行为RED；编译失败不计行为复现。

I3新增共享精确主键长度计算（含零转义），编码器及批次预检共同消费；在编码、目标复制、索引查找及重复目标集合构造前统一检查单记录/可读元数据/剩余事务容量。保守覆盖键向量、index/identity临时字符串、map与目标集合副本及string增长，不代表精确RSS。读取目标也在构造键向量前完成总长度检查。实际计数的RED分别为普通INSERT编码100003、零字节INSERT编码200003、UPDATE/DELETE复制100003字节，超限拒绝时均应为0；修复后满足，正常写入正向计数也已验证。

三项修复的产品源码组合验证131项通过、1项测试窗口失败：合法ID号段预留被新增测试误算为数据写入。仅在fixture预先预留ID再采基线，产品源码未改，重编后该用例5个section通过；包含前语句6000字节占用后的剩余额度拒绝、事务失效、rollback回基线、无新数据提交。保留原失败日志，不宣称一次132全绿，不重复已通过131项。小型汇总见[阶段验收](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_s3.json)。

审查认可共享codec/编码、statement overlay、PK incarnation、单WriteBatch、快照水位、真实WAL故障包装、正向延迟解码有界owner和受限收益口径。无Minor；三项均已完成RED→GREEN及范围匹配回归，当前Windows S2/S3代码审查门通过。SQL、维护及真实进程崩溃仍属后续阶段，整个专项未结束。

审查保留判断逐项裁决（已记录ledger）：

- SQL catalog/ATTACH/scan：S4必做，现有facade不证明SQL可用；误判会遗漏SQL接入。
- SQL DML/MERGE/upsert：S5必做；误判会遗漏普通写入。
- 逻辑合并、DROP/历史GC、维护背压、长快照：S6必做，现有pin不能代替验收；误判可能无界保留或错误回收。
- 真实进程崩溃/断电：S6补进程崩溃；IOStatus及正常重开不等同崩溃，不宣称硬件断电验收；误判会夸大持久性证据。
- 并行/整查询性能、RSS、持续写入：S6资源/S7性能仍待验收，2.9倍仅内部热点读；误判会夸大产品性能。
- Linux/其他平台：原生验收活跃，未执行sanitizer；误判会遗漏平台缺陷。
- FE/RPC/复制/跨节点执行：不在当前授权范围，序列化ID只证明扩展边界；误判可能导致未来重构。
- 表级粗粒度冲突、INSERT遍历tablet：保留正确性优先实现，尚无性能证据判为当前缺陷；误判代价为写竞争和扩展成本。
- 惰性访问过多元数据：保持有界拒绝，不承诺无限缓存；误判可能过度拒绝请求。
- 未读取的已覆盖历史页完整校验：前台校验最终选中页，不承担全历史scrub；潜在损坏留待相关读取或scrub发现。
- 旧开发格式兼容：按产品规范不维护，未知身份保留原数据并拒绝；开发fixture需显式重建。
- 原生Write抛出C++异常的假设：无已证触发链，已覆盖真实Status/IOStatus；保留异常安全风险，不虚构已发生失败。
- 无关CBO差异：不纳入存储审查；构建控制不等于优化器专项验收，优化器回归独立负责。
