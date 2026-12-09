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

## S5收口后的实现裁决与首批切片

S5代码61421fd36e7已提交，合并远端两项仅CBO文档的变更后以245d3d00f19推送；源码与已验证二进制未因文档合并改变，不重复构建/回归。下一步直接实施S6，不重做S5整体审查。

1. 扩展现有BaseEntry/manifest，显式携带有效用户列集合与固定输入commit水位，生命周期列0仍由每个文件提供。新Base发布版本与数据覆盖版本分开；按列比较值版本，不能只因生命周期较新就把所有旧列标成已覆盖。普通完整Base使用全部列集合，列替换可保留其他列的旧引用，不新增平行reader。
2. 合并按现有Delta行范围边界准备，保留物理ordinal及layout，不为列合并重建PK索引或搬移幸存行。复用ReadData生成物理范围及生命周期，删除槽以明确的生命周期墓碑保留；新Delta的版本高于固定输入水位时正常覆盖新Base。普通Base中无效生命周期仍须报损坏，不能把所有NULL都静默解释为墓碑。
3. 维护意图进入同一MetadataChanges/PreparedCommit。纯维护不覆盖旧snapshot的table/rowset计数，也不因普通新Delta的table write_version变化必然拒绝；核对schema/layout及该rowset的manifest generation。manifest generation采用集中构造的同域固定宽度记录，与manifest同批发布，提交门只比较固定字段，不在门内重新枚举/复制完整manifest。普通Base INSERT也维护该generation；所有读取、恢复和GC消费同一键合同。
4. 被吸收Delta按列、行范围及输入commit上限收集并原子删除，包含已被新Base生命周期覆盖的列0记录；不删除并发新版本。原生snapshot继续保护旧Rocks版本，文件回收同时检查manifest范围/列覆盖、快照水位与pin。旧文件仅在其整个有效列/生命周期范围都有较新引用后退休，不能只检查某一列或首个range。
5. 现有catalog.identity直接使用EncodeSnapshot固定字节，无法独立表达新的磁盘布局。manifest新格式与独立catalog格式标记须同一切片落地；旧标记在打开RocksDB之前拒绝，保留目录全部字节。不改S1的Snapshot/Base容器v1黄金字节，不引入旧开发格式双读或自动清库。

首批测试先用真实BaseSegmentWriter生成只含生命周期及一列的文件，验证未改列仍从原引用读取、覆盖水位之后的新Delta不被遮蔽、删除/重插不复活；再验证新manifest编码、旧目录拒绝及提交fence。随后才接维护准备/发布API、GC和调度。此处是依据已确认设计作出的实施裁决，不是这些能力已实现或通过验收。
