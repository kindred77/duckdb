# S4 原生catalog、DDL与扫描实施跟踪

2026-12-09；活跃。上游依赖S3当前Windows阶段已完成，见[阶段验收](acceptance/storage_s3.json)。继续执行已确认[存储计划](storage_plan.md)S4，不增加新的产品选择或重新请求已授权事项。完成S4后继续S5、S6，目标不缩小为内部API。

## 目标与退出边界

原生StorageExtension注册rocksdb，支持ATTACH/重开、事务性schema/table DDL和Base+Delta扫描，复用DuckDB解析、绑定、类型、表达式、过滤和统计消费接口。当前不实现S5普通DML、不建设FE/RPC、不更改CBO规则。S4初始扫描并发明确为1，S7实现并行。

退出证据为storage_plan.md的attach/ddl/scan SQL及catalog生命周期测试，覆盖本地事务DDL发布/rollback、名称冲突、持久重开、未知目录拒绝、DROP/DETACH后旧plan/snapshot所有权、默认/CBO原生入口。未完成这些证据不勾选S4。

## 复用审计与实施顺序

已检索StorageExtension、Catalog/SchemaCatalogEntry/TableCatalogEntry、CatalogSet、DuckCatalog/DuckTransactionManager、TableFilterState/ColumnSegment::FilterSelection、CreateTableInfo二进制序列化、Identifier/identifier_tree_t、DataChunk及COLUMN_IDENTIFIER_EMPTY等原生API，以及S3 StorageSnapshot/Transaction/ReadData。

1. 先扩展S3供数的零列投影：复用同一生命周期流处理Base、Delta、DELETE及事务overlay，原生DataChunk::SetChildCardinality表达逻辑行数；不从rowset物理行数直接返回COUNT答案。检索确认DataChunk支持零列与显式cardinality，现有ReadData仅多了一项拒绝空投影的限制。覆盖Base/Delta、删除、旧快照、pending/finished overlay及空范围，计数证明读取生命周期而非用户值列。
2. 扩展同一元数据写集/WriteBatch提供持久schema/名称索引和对象发号。原S3 CatalogRecord只有ObjectId，不具备按原生名称lookup/枚举能力；不使用全表加载或名称hash充当无碰撞身份。大小写语义复用原生Identifier，元数据序列化复用原生CreateTableInfo。
3. 实现原生Catalog/Schema/Table wrapper和明确所有权。现有CatalogSet修改路径硬转换DuckCatalog/DuckTransactionManager，不能把S3事务伪装为原生Duck事务；由同一StorageSnapshot提供版本视图，禁止第二套MVCC。plan/bind owner保护旧对象，不能用无界永生cache规避悬空。
4. 接StorageExtension及原生TableFunction。复用TableFilterState和ColumnSegment::FilterSelection，在Base+Delta合并后执行支持的过滤；其他保留原生残余表达式，不复制SQL计算。批大小服从投影宽度与元数据预算，不能固定宽表2048行；统计可信度/剪枝边界分开，不能按旧Base界限丢弃Delta更新值。
5. SQL测试先RED再实现；S4非空fixture可由C++在同Native事务中写DataChunk验证SQL扫描，不添加仅为测试的产品SQL函数，也不把S5尚未接入的INSERT伪称可用。

## 当前状态

步骤2实施细化：扩展StorageSnapshot/StorageTransaction的`CatalogName(parent, Identifier)`与`CatalogObjects(parent)`，事务增加`AllocateObjectId()`和`SetCatalogName(parent, Identifier, optional<ObjectId>)`。parent=0表示catalog根的schema名称空间，其余parent为schema对象ID；新对象复用已有持久O号段发号，表继续使用CreateTable返回ID。CATALOG域增加`N + parent(u64) + ASCII折叠名称`键，值为现有Number编码的对象ID；原始名称由同批对象记录（后续原生CreateInfo）保存。索引和对象记录经同一MetadataChanges/PreparedWriteBatch/WAL发布，schema_changed复用已有DDL冲突门。未完成语句不对公开读取可见；内部设置检查pending/finished/同snapshot并拒绝重复名指向不同对象和缺失目标记录。枚举使用父范围内native iterator与有序finished overlay流式合并，不加载全库或完整payload。名称预算在编码/复制前检查，ID枚举容量有界；公开枚举继承现有Tables的值返回边界，S6继续验证实际RSS，不能宣称无限catalog容量。

测试先RED：同语句隐藏/完成后可见、重复名/父隔离、ASCII与UTF-8语义、名字/记录同批重开、旧快照DROP、并发DDL冲突、rollback、发号重开不重复及预算拒绝；复用test_domain_metadata.cpp和既有runner。文件范围为storage_domain.hpp/cpp、storage_domain_internal.hpp、prepared_batch.hpp及新storage/catalog_names.hpp；后者只处理名称键/lookup/枚举，避免继续堆大domain头，不新增DB/CF或格式兼容层。

步骤1已完成当前Windows定向验证：`s4-zero-projection-red` 0通过/1失败（原通路明确拒绝空投影）；现在去除空投影限制，在同一路径完成生命周期扫描后使用原生SetChildCardinality设置输出。`s4-zero-projection-green` 46项通过、0跳过，包含Base/Delta私有INSERT、pending/finished DELETE、旧snapshot、删除范围/幸存范围、空表及零列目标提取/输出Move。用指标确认零列不解码用户Delta页、不点查PK；rowset物理行数仍3而输出2，不能冒充元数据答案。初次测试构建的Catch三元表达式编译错误已修正，不记作行为RED。日志复用既有runs目录，见[检查点](acceptance/storage_s4_zero_projection.json)。

步骤2已完成内部接口检查点：3项新用例先RED（接口未实现），接通后39项名称/元数据/事务/快照/native facade/WAL/零投影相邻控制通过。后续测试补强未改产品代码：新增100个名称/2KiB枚举预算反例，范围枚举明确拒绝，单点和根范围枚举仍可用且计费回到基线；真实WAL append前失败/耐久Sync后报错的重开证明名称和对象记录同批不存在或同批存在。最终6项名称与WAL测试通过。见[检查点](acceptance/storage_s4_catalog_names.json)。

下一步为步骤3原生catalog/Schema/Table owner与StorageExtension注册，补SQL attach/ddl/scan RED。尚未宣称SQL catalog或ATTACH可用。复用既有Catch bundle和runner，不迁旧数据、工具，不执行full/sanitizer。H=1使用本地版本/范围；未来H>1可序列化相同ID、snapshot及范围，当前不把owner指针用作节点间合同，不宣称分布式运行验收。
