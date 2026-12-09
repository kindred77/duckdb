# S6 合并、回收、资源与恢复实施跟踪

2026-12-09；活跃。S5当前Windows阶段已完成，执行[存储计划](storage_plan.md)S6及[设计](design.md)§6/8，不新增FE、RPC或分布式运行时。sanitizer、Linux及可能触发安全管控的操作按用户指令暂不执行。

## 源码复用审计与已定位缺口

- BaseSegmentWriter/Reader、PreparedBaseFile及文件/目录同步合同已存在；继续复用，不新增文件系统或列codec。
- StorageSnapshot/Transaction已有同native snapshot的manifest/Delta读取、稳定RowIdentity、布局检查、私有文件owner、收据/UNKNOWN和锁外PrepareCommit；维护须接同一PreparedCommit/WriteBatch发布，不能另造后台提交协议。
- 当前BaseEntry/EncodeManifest仅描述完整Base文件及行范围；ReadData对每个Base投影所有请求列，且同一Base order同时推进生命周期和所有值列。直接增加仅含一列的文件不能满足该合同，必须扩展manifest列覆盖及公共读取机制，不能为compaction另写扫描引擎。
- 当前Base的读取order沿用发布commit_version。锁外合并的输入水位与发布水位必须分开，否则发布前并发提交的新Delta会被错误遮蔽。被吸收范围必须包含列/范围/版本，不能按整个rowgroup删除。
- 当前MetadataChanges::bases为追加集合，BuildPreparedBatch合并旧manifest。维护需要显式替换选定列段的意图，仍复用同一元数据写集和原子批次；并保留旧snapshot的文件pin。DROP尚无物理回收，不以删除catalog记录当作GC完成。
- 现有StorageReservation/BufferManager/allocator及native cache/WBM owner可复用；尚未形成维护子限额、债务队列、持续写入背压与长快照历史的完整治理。固定预留不是精确RSS上限。

## 后续实施顺序

1. 固定manifest的列覆盖、输入水位与被吸收范围合同；新增只改一列不重写其他列、并发新Delta、旧snapshot、删除/重插和过期prepared布局反例，再实现通用供数与发布。
2. 在恢复引用及活跃pin共同保护下回收旧Base/Delta；有效引用缺失fail-closed，孤儿仅按可验证的未引用集合回收，不扫描清理未知目录。
3. 加入有界债务与维护配额、前台进展、取消/shutdown join，分别观测当前Delta和长快照历史，验证持续输入超过维护吞吐的背压。
4. 复用既有WAL/文件故障点；真实进程恢复用本测试拥有的子进程和确定性退出边界，避免外部任意进程终止、巨量分配或系统级故障实验。错误注入、子进程退出、硬件断电证据分开记录。
5. 按影响面选择定向、相邻及原生对照，归档Windows源码/二进制/结果身份；未满足必要门前不勾选S6，也不将未决资源/恢复转为独立遗留。

当前仅完成复用与缺口审计，未实现逻辑compaction、物理GC、维护调度或真实进程恢复，不宣称S6验收。
