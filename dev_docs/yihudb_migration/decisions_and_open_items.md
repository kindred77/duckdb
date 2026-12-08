# 已定口径与剩余决策

2026-12-08；状态：主要架构选择已由用户逐项确认，实施计划编制中，尚未实施。本文件记录最新口径，覆盖旧设计和讨论中的相反提案。

## 已确认，不再反复讨论

- 基于当前D盘DuckDB仓库二次开发；不迁旧GPORCA/Velox/执行桥，不改另一优化器主线的职责和状态。
- 迁移重构MySQL dbclient/dbserver、replxx/indicators源码及许可、通用开发规范；旧数据集和测试工具不搬。
- 原生存储保留，独立后端完整接入DDL/DML/事务和原生DataChunk；首批BIGINT/DOUBLE/BOOLEAN/VARCHAR，单列BIGINT/VARCHAR显式PK，Rocks CTAS暂拒绝，使用建表加INSERT SELECT。
- Base载荷存独立不可变列式文件，不存RocksDB value；文件内列page/索引按需访问，不一page一文件。
- Delta只存RocksDB，不设置额外封存Delta文件层；引擎逻辑compaction直接将Delta合并到新Base。RocksDB自身LSM compaction不是该逻辑合并。
- Delta与提交必需的本地状态处同一物理RocksDB原子域，包括PK定位/约束状态、行删除与版本、事务收据/提交generation、当前Base manifest及已吸收Delta范围等；不同职责可用CF/namespace隔离。不能把这些状态分到独立DB后仍声称单WriteBatch原子提交。
- Base文件先持久化/校验，再在本地原子域发布引用；旧Base和Delta按快照/租约/恢复安全边界回收，不覆盖并发新更新。该顺序与UNKNOWN恢复是正确性要求，不能当可选优化。
- 单机首版每attached Rocks catalog一个Delta DB，表/tablet按namespace隔离，提供该catalog内多表/本机多tablet原子事务。不是每tablet独立实例，也不是整个节点所有catalog强行共DB。
- 本轮不实现FE；只保持查询/catalog/存储职责分离、稳定逻辑ID和schema/快照/manifest版本、可扩展接口。无FE进程、元数据服务、RPC或选主/复制施工；不把本地指针/路径设计成未来节点间合同。
- 事务隔离为snapshot isolation+读己之写，默认持久提交，不承诺serializable；跨attached catalog写入遵循当前DuckDB限制。未来分布式原子性需独立协议。
- 分布式运行时、复制/2PC与未来行存不在当前已承诺实现范围；原E盘专项继续暂停。D盘当前SSD，环境路径按硬件重新探测。

## 本轮主要选择的确认记录

| 顺序 | 问题 | 用户已确认 | 影响边界 |
| --- | --- | --- | --- |
| 1 | Delta物理实例/本机事务域的粒度 | 每attached Rocks catalog一个Delta DB，表/tablet按namespace共享；同库多表和跨本机tablet原子事务 | 必须验证命名空间、shared owner、维护干扰和同库事务；不为跨DB事务作承诺 |
| 2 | 本轮FE | 现在不做，以后再说；结构上不能硬性妨碍未来落地 | 当前本地catalog事务所需状态与Delta共域；不做跨FE持久化副本双写，不预建空远程框架 |
| 3 | SQL事务隔离 | snapshot isolation+读己之写，默认持久提交，不承诺serializable | 验证写写冲突/快照稳定及读己之写；不能用同一“事务支持”标签掩盖允许的写偏差 |

以上三项已确认，不再反复请求相同批准。剩余文件布局、Delta粒度和维护策略由实施者审计收敛。外部载体当前按本地SSD实现作为实施选择，保留DuckDB FileSystem/对象句柄边界；用户未要求本轮远端存储产品交付，实际对象存储/HDFS支持仍列独立验收，不以抽象存在冒称通过。

## 技术上必须设计，但应由实施者先审计收敛

| 顺序 | 技术事项 | 要形成的具体结果 |
| --- | --- | --- |
| 1 | Base文件容器/布局与DuckDB复用边界 | 比较现有codec+原生FileSystem/压缩/缓冲、DuckDB列段可复用部分及Parquet适配；拿出扫描、投影、可替换列段、损坏校验、随机定位和依赖依据后选型。不先造新文件系统/缓存/编码框架，不直接把原生数据库文件当可独立搬运segment |
| 2 | Delta键值粒度与稳定行身份 | 同时支持PK更新和列扫描、NULL/缺列、删除再插入；避免旧整块读改写和逐行scan点查；定义Base重写时rowset/layout身份与定位重映射，禁止裸row ordinal永远有效 |
| 3 | Base/Delta/本地catalog快照与事务协议 | SnapshotId/SchemaVersion/manifest/Delta可见水位、私有写集、statement固定overlay、防Halloween、DDL rollback、commit收据/UNKNOWN；先形成状态机与故障窗口表，再写代码 |
| 4 | compaction与资源治理 | 按rowgroup/列债务与实际读合并成本调度，列段替换粒度、写放大、前后台份额、持续写入超过合并能力的背压、取消/关闭安全。目标有界债务，不每次Delta清零 |
| 5 | 长快照/历史回收与大事务 | 最新可读Delta和历史保留分别计费；默认保留所有活跃快照所需版本，不静默过期；写集/历史硬边界资源不足在发布前明确失败。若要自动终止老查询或持久历史保留SLA，另给用户具体策略确认 |
| 6 | 第三方与构建闭包 | 来源提取、许可/NOTICE、CRoaring/crypto/lz4实际复用、目标级C++20和统一CRT、独立构建；不影响CBO build及不带旧框架 |
| 7 | 接入与测试 | 原生Catalog/scan/sink/MERGE、统计及CBO可选路径、协议/取消/进度；现有DuckDB runner覆盖新边界，旧工具不迁、旧成绩不当新验收 |

这些事项多数影响正确性/性能，是本轮必须解决的活跃工作，不可仅登记遗留后关闭专项。各阈值和文件大小先由计数/实验校准，不向用户索要无证据常数。

## 后续独立范围

更多类型/复合PK/无PK表与CTAS、任意ALTER/外键/触发器、真实分布式事务/复制/在线迁移、行存及跨存储同步、对象存储平台与长期soak，分别保留验收边界。是否提升为当前范围须明确调整，不提前背负旧数据格式兼容。
