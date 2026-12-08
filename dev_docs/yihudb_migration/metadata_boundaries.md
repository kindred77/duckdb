# FE、存储元数据与数据载体的分层讨论

2026-12-08；状态：架构讨论，尚未批准替换design.md的承载方案。用户已批准首批四种存储值类型及显式单列PK限制；共享物理DB尚未批准。用户提出元数据独立RocksDB、数据另一个RocksDB或外部文件，以及未来FE负责元数据/解析优化的方向。

## 判断与推荐

赞成元数据/数据逻辑分层，以及FE负责SQL入口、原生DuckDB解析绑定/CBO、全局catalog和路由。不把“优化器需要元数据”推导为“全部page/Delta目录常驻FE”。区分三类：全局SQL与拓扑元数据、存储快照/manifest元数据、文件内页级布局/索引。单机可同进程实现职责边界，未来再按需要部署服务，不在迁移时先造完整分布式控制面。

| 信息 | 建议权威边界 | FE规划使用方式 |
| --- | --- | --- |
| 表结构、列ID/类型、约束、schema版本、表/分区/tablet身份与路由 | 全局catalog服务，服务FE；后续需复制/一致性协议，单独RocksDB本身不是HA | 版本化原生catalog视图 |
| 行数/NDV/直方图、宽度、范围与文件大小摘要 | 采集来自存储数据，catalog/统计服务提供带版本摘要 | 成本估计；缺失/过期保守，不读取外部开发统计 |
| tablet快照、rowgroup/rowset清单、Base/Delta文件集合、提交版本与删除可见性 | 存储元数据/manifest权威，单机可本地RocksDB，未来可独立元数据服务 | 取得快照token、范围和摘要，按需枚举任务 |
| page offset/length、编码/校验、列级zone map/bloom、Delta块内布局 | 不可变文件footer/索引与存储节点按需缓存 | 不全量常驻FE；细粒度剪枝在scan执行端，必要时按需提供规划摘要 |
| 主键→行位置/版本、变更冲突状态、事务决定 | 存储写路径及明确事务权威 | 不是仅供优化器的近似统计，不能用异步缓存代替正确性 |

同一schema可在存储侧保留版本化校验副本，和FE权威定义一致，不建立可独立改写的第二份catalog。成本统计允许受控陈旧；用于裁剪的边界统计必须对读取快照安全，不能因过期摘要错误跳过真实数据。

## 承载选择

1. 同物理RocksDB不同CF/namespace：迁移路径最短，数据/元数据一批原子提交；CF隔离不等于独立DB隔离，也不自动带来分布式能力。
2. 元数据DB与可变数据DB分开：可分别调参/缓存/维护，但写入跨两个独立原子域。先写数据后元数据需要版本化不可见写入、可见性决定、UNKNOWN恢复及GC；若数据直接覆盖当前可见值，仅改变写入顺序不能实现事务。不能沿用单WriteBatch承诺或称为免费解耦。
3. 元数据RocksDB + 不可变列式文件：更适合作为扫描优先OLAP的候选目标。Base与封存Delta按segment组织，page为文件内部范围，不每页建文件；元数据提交发布新manifest。可减少大payload进入LSM的潜在写放大并控制列式布局，但这些是待测假设，不是已证收益。小更新热Delta是否保留RocksDB需按PK写入、合并、提交/恢复成本验证。

候选文件发布顺序：生成事务私有不可变文件→按载体合同完成持久化/校验并确保可读→单权威原子发布manifest/可见版本与必要索引→查询只读取被其快照引用的文件。发布前崩溃留下孤儿文件，恢复后安全清理；发布后文件必须仍在。旧文件到快照/租约/未决事务均不再引用才回收；本地fsync/目录持久化和对象存储PUT完成语义分别实现。不能先发布引用后补写数据，不能更新原地文件或用单机rename假设代替对象存储合同。

这不消除跨节点事务：若多个独立元数据权威/可变数据参与者需同一事务提交，仍要协调协议。跨catalog schema变更/数据发布也必须定义授权与版本检查，不能因为都叫元数据就假设同一个原子批次覆盖FE和BE。

未来行存若只是可重建副本/缓存，可以定义异步派生与版本有效性；若是权威数据或参与同步一致读，则须加入同一事务可见性/恢复合同，不能简单加一个DB后独立双写。此项以后单独设计。

## 对当前迁移设计的影响

应先确定权威边界、SnapshotId/SchemaVersion/TabletId/ManifestVersion、事务发布及文件/块句柄；复用DuckDB Catalog和原生扫描计划，避免FE另造SQL解析优化框架。调整承载前需评估旧codec、rowgroup目录、PK索引、Delta更新、maintenance/reclaim和预算所有权的改造面。共享DB只是本机承载候选，不能现在写死为未来集群事务边界。

倾向候选目标“分层元数据 + 不可变Base文件，Delta热层另行取证”，而不是把所有物理元数据集中FE或立即把两套可变DB双写作为正式合同。最终迁移落地载体和分期尚待用户讨论，未启动实现。

## 核对依据

- [Doris FE元数据设计](https://doris.apache.org/community/design/metadata-design/)：FE接入/规划和全局元数据、日志与高可用。
- [Doris BE元数据内存分析](https://doris.apache.org/docs/dev/admin-manual/trouble-shooting/memory-management/memory-analysis/metadata-memory-analysis/)：BE亦持有Tablet/Rowset/Segment/索引元数据。
- [Doris列式存储](https://doris.apache.org/docs/dev/key-features/columnar-storage/)：列page、页索引及footer随segment文件布局。
- [Doris系统架构](https://doris.apache.org/docs/dev/features-architecture/system-architecture/)：存算分离形态另设数据层Meta Service，不把所有数据层元数据都放FE。
- 旧storage/src/column_page_codec.h：meta/pk/base/delta CF、rowgroup描述和page key；当前它们在同tablet DB中。拆DB/文件须重审提交原子域，不是单改路径。
