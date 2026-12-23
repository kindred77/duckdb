# S4 原生catalog、DDL与扫描实施跟踪

2026-12-09；当前Windows阶段完成。上游依赖S3当前Windows阶段已完成，见[阶段验收](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_s3.json)。继续执行已确认[存储计划](storage_plan.md)S4，不增加新的产品选择或重新请求已授权事项。完成S4后继续S5、S6，目标不缩小为内部API。

## 目标与退出边界

原生StorageExtension注册rocksdb，支持ATTACH/重开、事务性schema/table DDL和Base+Delta扫描，复用DuckDB解析、绑定、类型、表达式、过滤和统计消费接口。当前不实现S5普通DML、不建设FE/RPC、不更改CBO规则。S4初始扫描并发明确为1，S7实现并行。

退出证据为storage_plan.md的attach/ddl/scan SQL及catalog生命周期测试，覆盖本地事务DDL发布/rollback、名称冲突、持久重开、未知目录拒绝、DROP/DETACH后旧plan/snapshot所有权、默认/CBO原生入口。未完成这些证据不勾选S4。

## 复用审计与实施顺序

稳定行定位适配审计（2026-12-09）：原生Binder::BindRowIdColumns按GetVirtualColumns返回的真实类型追加虚拟列，不强制BIGINT；现有StorageTransaction::Read(include_targets=true)已经产生同快照的RowIdentity+RowLocation，S1已有两者严格、带版本且无指针的codec。选择一个BLOB rowid作为原生DML载体，新增共享RowTarget组合codec只封装已有两个codec，不以物理ordinal冒充身份、不新增第二套定位索引或SQL计算。RowTarget值类型下沉到storage_contracts公共合同，调用方共用；目标只在投影需要时读取和编码，普通扫描继续不取目标。必须覆盖未知/截断/尾随格式、位置变化与生命周期变化、SQL真实读取/过滤/投影和更新前后身份，S5写入消费同一合同。此BLOB是版本化目标句柄，不承诺与DuckDB原生BIGINT rowid同型；当前布局信息只用于冲突/重定位校验，不等于永久物理地址。

继续审计storage_data.cpp发现已有EncodePrimaryTarget/DecodePrimaryTarget组合codec，格式YHP1，固定90字节加编码PK。实施改为将该既有实现提升为EncodeRowTarget/DecodeRowTarget及共享ROW_TARGET_FIXED_BYTES，删除原私有实现和声明、迁移PK准备批次/写入验证/点查等全部调用方；保留同一YHP1字节格式，不新增组合格式或兼容别名。解码先校验整体边界和位置，再分配身份PK；编码先验证v1身份长度与位置。SQL输出编码的两个临时字符串由同一StorageReservation在编码前按最大目标长度双倍加256字节预留，向量最终载荷仍由原生BufferAllocator计费，不把大PK临时复制藏在宿主预算之外。

已检索StorageExtension、Catalog/SchemaCatalogEntry/TableCatalogEntry、CatalogSet、DuckCatalog/DuckTransactionManager、TableFilterState/ColumnSegment::FilterSelection、CreateTableInfo二进制序列化、Identifier/identifier_tree_t、DataChunk及COLUMN_IDENTIFIER_EMPTY等原生API，以及S3 StorageSnapshot/Transaction/ReadData。

1. 先扩展S3供数的零列投影：复用同一生命周期流处理Base、Delta、DELETE及事务overlay，原生DataChunk::SetChildCardinality表达逻辑行数；不从rowset物理行数直接返回COUNT答案。检索确认DataChunk支持零列与显式cardinality，现有ReadData仅多了一项拒绝空投影的限制。覆盖Base/Delta、删除、旧快照、pending/finished overlay及空范围，计数证明读取生命周期而非用户值列。
2. 扩展同一元数据写集/WriteBatch提供持久schema/名称索引和对象发号。原S3 CatalogRecord只有ObjectId，不具备按原生名称lookup/枚举能力；不使用全表加载或名称hash充当无碰撞身份。大小写语义复用原生Identifier，元数据序列化复用原生CreateTableInfo。
3. 实现原生Catalog/Schema/Table wrapper和明确所有权。现有CatalogSet修改路径硬转换DuckCatalog/DuckTransactionManager，不能把S3事务伪装为原生Duck事务；由同一StorageSnapshot提供版本视图，禁止第二套MVCC。plan/bind owner保护旧对象，不能用无界永生cache规避悬空。
4. 接StorageExtension及原生TableFunction。复用TableFilterState和ColumnSegment::FilterSelection，在Base+Delta合并后执行支持的过滤；其他保留原生残余表达式，不复制SQL计算。批大小服从投影宽度与元数据预算，不能固定宽表2048行；统计可信度/剪枝边界分开，不能按旧Base界限丢弃Delta更新值。
5. SQL测试先RED再实现；S4非空fixture可由C++在同Native事务中写DataChunk验证SQL扫描，不添加仅为测试的产品SQL函数，也不把S5尚未接入的INSERT伪称可用。

## 当前状态

2026-12-09更新：I2公共解码边界修复已完成当前Windows定向验收。ReadString先调用ReadStream::VerifyReadSize，MemoryStream用减法检查剩余输入后才分配字符串；安全4KiB反例RED→GREEN，空串/嵌入NUL/合法4KiB及越界位置/长度溢出控制通过。公共API依赖闭包构建成功，catalog/DDL/扫描/事务/快照与原生序列化组合57项通过、0跳过。I1、I2均已处理，结合既有阶段证据及一次整体审查，S4当前Windows阶段完成。S5普通SQL DML、S6维护/资源/真实进程恢复继续活跃；S7及Windows发布交付后续推进，sanitizer、Linux和分布式按用户指令暂不执行。见[阶段验收](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_s4.json)。

以下为按时间逆序保留的历史实施记录，旧“待修复/未完成”不代表最新状态。

I2实施审计与验证范围：公共ReadStream新增VerifyReadSize非消费检查，MemoryStream以减法校验剩余容量（包含位置越界和长度加法溢出）；BinaryDeserializer::ReadString在分配前检查，直接填充返回string，删除临时数组。catalog始终以记录精确长度建立非拥有MemoryStream，记录已受4MiB共享租约的16倍保守准入控制，所有消耗输入的字符串长度总和不可能超过记录输入字节，不能由短记录扩成任意声明大小。现有vector/map/ColumnList逐元素读取，无按未校验count预reserve；本修复不声称任意原生对象图的分配均精确计费或给出RSS硬上限，S6 native资源范围仍活跃。未新增专用catalog解析器。

本次修改ReadStream虚函数表和MemoryStream实现，影响核心及所有派生流的ABI。只重建Rocks扩展不足，须在同一Release配置完整构建当前核心、shell、test扩展、MySQL程序及所用bundle/本地扩展仓库的依赖闭包；不在构建中修改源码。定向验收选择安全损坏长度反例、合法字符串/边界、catalog/DDL/事务及原生序列化SQL控制。构建依赖闭包不等同授权全库full测试，暂不启动full或sanitizer。

I2安全反例：`s4-catalog-decode-red`用原生Serializer生成声明4KiB字符串、只保留长度头的有界MemoryStream，观察到解码器向stream发出超界payload读请求（1而非0），对应代码先分配后ReadData。未做巨量分配实验。该测试当前保留在工作区，修复尚未实施。原生容器Read<vector/map>逐元素读取、不预reserve声明数量，ColumnList复用同一vector路径；现有DeserializationPolicy只有类型/literal许可，没有输入或分配预算。下一步在原生输入/解码公共边界解决，避免专用CreateInfo解析器。I1合并远端CBO后已重新构建，`s4-budget-cbo-merge-green`4通过、0跳过。

I1修复检查点：共享固定读成本已供扫描和底层共同消费；变长目标编码前计算可容纳前缀，扫描只对该专用容量信号同快照缩批，单行超限/损坏/宿主OOM保持拒绝。有效长PK反例RED→GREEN，预算/SQL/过滤/事务/快照组合35通过、0跳过，补无漏重与CBO末批过滤后2项通过。详见[审查与证据](acceptance/storage_s4_review.md)。I2 catalog解码边界仍待修复，S4未完成。

2026-12-09整体审查已完成，结论见[审查与裁决](acceptance/storage_s4_review.md)。两个Important阻塞为扫描目标预算与catalog解码分配前边界检查。已补宽表实际SQL反例：显式PK及隐藏PK均在`s4-budget-red`失败，错误为Storage read metadata exceeds budget；底层共享成本计算接入扫描后`s4-budget-fixed-green`1项（两个section）通过。变长PK同族反例继续取证；catalog解码修复尚未实施。不勾选S4，不以之前60项候选通过关闭阶段。

本阶段整体审查候选（2026-12-09）：`s4-whole-candidate`60项通过、0跳过、15秒，覆盖共享合同、事务/快照/native WAL、名称、catalog/capacity/lifetime及attach/ddl/scan/readonly四个SQL文件。准备S4一次完整独立审查；未收到并处理审查结论前不勾选阶段完成，不开始以S5能力替代S4证据。

2026-12-09稳定目标：`s4-row-target-red`2项失败，分别为共享codec未实现和SQL找不到rowid；现复用上移后的YHP1 codec，SQL虚拟rowid为BLOB，GetRowIdColumns继承原生单列合同并由Binder按实际BLOB类型消费。source只在请求该列时取同一生命周期流的targets；编码前严格宿主scratch预留，过滤在完整输出上执行。`s4-row-target-green`组合codec通过、SQL测试失败（测试以GetValue<string>把BLOB转换成转义文本，解码失败），改用StringValue::Get读取原始字节；`s4-row-target-bytes-green`2项通过。补YHP1精确头/尺寸、位置变化、未知版本/截断/尾随/溢出长度、非空Base/Delta、更新身份不变、重开后删除重插身份改变且真实count5/sum127，最终`s4-row-target-controls`12项通过、0跳过。此删除/插入fixture仍通过同Native事务的DataChunk接口，未冒称SQL DML完成。

接下来的组合依据：本次将PK目标编码从storage_data私有实现提升至共享合同，准备批次、点查、写验证和SQL虚拟列均消费同一实现。12项合同/SQL验证不能覆盖已有提交/WAL/UNKNOWN和元数据预算/冲突；上一47项在codec迁移前，需一次合同、事务、快照、native manager、名称及S4 SQL/capacity/lifetime组合。无其他产品改动时不复跑协议/CLI/全库SQL或性能测试；组合稳定后做本阶段一次完整独立审查，再按证据处理必要问题，S4仍不提前勾选。

2026-12-09取消/容量补证：源回调先输出实际5行，再通过原生Interrupt中断下一次scan；销毁scan/bind后原输出仍可读取，销毁输出后宿主计费回到基线，清除中断并rollback后SQL可继续。四类型真实SQL CAST失败后同会话仍可查询。16MB宿主预算下ATTACH在创建目录前OOM且计费回到原值；64MB下实际保留原生绑定计划达到有界准入，清理后全部释放；DETACH保留plan owner/entry/DB锁，增大预算后的重开仍被旧owner锁拒绝，释放plan后weak entry失效、宿主计费回原值、重开成功。当前4MiB租约组的容量效率仍是可优化边界，不声称精确RSS或无限计划容量。

容量初始假设经证据修正：`s4-capacity-cancel`2项通过、1项失败，误认为64个PREPARE会固定物理计划；`s4-capacity-diagnostic`证明always_require_rebind=true、physical_plan=false、64个语句前后宿主计费均20MiB，根因是现有Optimizer::RequireRebindOfDataDependentPrepares。测试现分别验证默认PREPARE重绑定语义和真实保留原生绑定计划的资源合同，不改优化器或关闭其功能来凑容量反例。`s4-capacity-retained`、`s4-capacity-detach`各1项通过。新增scan.test及未知非空目录SQL无修改对照、schema/table IF NOT EXISTS/冲突补证后，`s4-boundaries-green`9通过、1测试输出分隔格式失败；改为sqllogictest逐值换行后仅`scan.test`定向1通过。没有一次10项全绿的虚构记录。S4仍需稳定行定位虚拟列及最终整体审查，普通DML和维护继续S5/S6。

2026-12-09只读与生命周期：原生旧事务跨DROP/同名重建仍读旧表，提交后预编译语句重新绑定新对象，DETACH后换别名重开读新值，`s4-lifetime-drop`1项通过。只读SQL先RED（不存在的目录被成功创建），现在StorageOptions.read_only由ATTACH传入；缺失目录/main拒绝初始化，真实OpenForReadOnly读取Base及仍在WAL中的Delta，低层写语句/ID发号/flush拒绝。普通只读column-family入口避免便捷接口误走完全压实reader；初次普通SQL重开遇到的WAL错误保留于`s4-readonly-green`，修正入口后`s4-readonly-wal-green`1项通过。无需修改vendor或绕过真实I/O错误。

只读持有现有Delta LOCK的原生独占租约，先排斥写实例，DB销毁后才释放；失败路径RAII释放。当前同一路径不支持多个独立只读实例并存，需要现有LOCK可被原生锁API打开，不声称只读文件系统挂载支持。`s4-readonly-files-isolated-green`1项通过：非空Base/Delta读3行sum60、零引擎写尝试、内部写接口拒绝、目录未创建、打开/读取/关闭前后所有文件名与字节一致、RW→RO与RO→RW竞争都明确报锁冲突、释放后可写重开。首次文件对照混入竞争写实例的失败打开（Rocks在取锁前可创建诊断LOG），已分离只读无写证据与写竞争证据，未将其算只读写盘或隐藏原始失败；新测试的异常断言按当前ExceptionMatches公共设施修正后编译。

本批验证范围依据：read_only默认false，但修改了DomainCore的打开/Write/Allocate及BeginStatement公共入口，影响事务和恢复核心。只读SQL或单个文件对照不能证明旧写入/WAL/UNKNOWN/元数据冲突路径未变；选择已有rocks_transaction、rocks_snapshot、rocks_native_transaction、rocks_catalog_names和S4 catalog/SQL代表做一次定向组合。上一144项源身份在这些变化之前，不能代替本批；不重复协议/CLI/全库SQL、性能ABBA或sanitizer，待这批证据后仅按新增问题补测。

2026-12-09过滤下推：`s4-filter-red`先在原生优化后scan能力断言失败；现在GlobalTableFunctionState初始化原生TableFilterState，在Base/Delta及事务overlay合并后复用ColumnSegment::FilterSelection与DataChunk::Slice，不另建谓词解释器。单列过滤按原生ProjectionIndex消费，过滤专用列保留供数、由上层投影删除；多列optional pruning hint不作剪枝，其必需残余表达式由DuckDB执行，GetStatistics仍未知，不按陈旧Base范围丢弃更新。`s4-filter-types-green`5项通过、0跳过，覆盖默认/CBO、四类型/NULL/IN/LIKE/复合残余、重复投影、更新值越界、空结果及首2048行全被过滤而后续Delta仍有数据；以原生存储SQL双向EXCEPT ALL作对照。S4仍待完整生命周期、取消/失败、容量及只读打开合同验收。

2026-12-09一致性补强：持久SQL CreateTableInfo与物理StorageTableDefinition在同一事务视图中交叉校验列数、列ID、类型、可空性及主键位置，复用既有Definition转换和entry预算，不新增类型解释通路。四种不一致负例在修复前均被错误接受，修复后查询及DETACH/重开查询均明确拒绝；`s4-schema-match-green`共4项通过、0跳过，含SQL/CBO、attach和DDL相邻控制。首次Catch SECTION共用路径导致后续section重复建表，已改为独立路径；有效RED为`s4-schema-match-red2`的四个查询未报错反例。S4仍未关闭。

上一检查点代码已提交e5c2c96caad并推送；合并优化器主线至81e144d7eae后构建成功，`s4-native-cbo-merge-green`3项通过、0跳过。144项组合证据仍对应合并前源码，不追溯改写其身份。

最新检查点：原生SQL catalog/DDL/扫描与CBO接线当前Windows组合144项通过、0跳过，见[验收清单](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_s4_native_catalog_checkpoint.json)。ATTACH、建表、事务rollback、重复名/类型/PK/CTAS限制、非空Base+Delta聚合/过滤、旧事务/新事务及PREPARE、DETACH后重开均已覆盖；SQL fixture写入通过同Native事务的DataChunk入口，不是已接通SQL INSERT。复制声明正/负控制与原生表CBO对照均通过，普通表达式和过滤/聚合由DuckDB执行，零列计数仍扫描实际生命周期。S4尚未关闭：过滤目前走原生残余表达式、尚未下推；DROP/DETACH/失败/取消的生命周期矩阵及容量边界需补；只读ATTACH底层打开合同尚待处理；普通SQL DML、维护/GC/资源稳态/真实进程崩溃分别属于S5/S6。

当前资源口径：Native entry缓存按事务持有有界不可变对象，计划可保留entry/schema/AttachedDatabase及同一预算租约，缓存释放不提前返还计划占用；不是全局永久缓存。预算默认每组最多4MiB、解码成本保守估算，序列化scratch及数据向量走BufferAllocator，不能冒称精确RSS。大量prepared statement或一次触及大量catalog对象的容量/预留效率仍纳入活跃资源审计，不把有限规模绿色结果当无限容量保证。上下文外catalog扫描、额外DDL类型和数据库大小报告当前明确拒绝，不伪造成功/数值；GetStatistics缺失走未知统计，不依赖外部文件。

原生SQL接入实施中：ATTACH→main schema→显式PK建表→DETACH/别名重开已由`s4-sql-attach-red-v3`转为`s4-native-attach-green` 1项通过。非空SQL测试通过Base/Delta计数、聚合、过滤及PREPARE跨事务读取新值/旧事务保持旧值；DDL事务rollback、重复名称、无PK/不支持类型/CTAS拒绝及原生CTAS对照已通过。SQL测试仍待完整组合/生命周期/过滤下推及只读模式验收，S4不关闭。首次新增测试使用旧QueryResult API及Catch三元语法导致编译失败，改为当前Complete/Collection接口后取得有效执行；DDL一处regex未覆盖整条消息已修正，仅重跑该SQL文件通过，不把测试格式错误算产品缺陷。

CBO接线已取得行为RED：`s4-cbo-scan-red`在ShouldOptimize断言失败。审计CanOptimize、TableScanFunction/TableFunctionMultiFileWrapper、FunctionData::Copy、BaseTableFunction复制/相等机制，确认只有既有seq/multifile来源获准，Rocks已有不可变绑定/完整owner复制却无能力声明。为此在既有BaseTableFunction增加默认false的`supports_bind_data_copy`，相等比较消费该属性，Rocks单处注册true，CBO现有准入门机械消费；保留原seq/multifile合同，无查询名/后端名分支、不改候选/成本/规则或另建规划路径。验收要求ShouldOptimize=true且SQL实际执行，另覆盖显式未声明的拒绝和原生扫描对照，不以开CBO设置但实际回旧入口算通过。该公共头影响实际ABI，构建全部相关shell/动态扩展/两个迁移bundle及本地repository，使用-j8/link2；这不是启动全库full的理由。当前尚待编译/转绿。

上述CBO检查点已转绿：公共头实际依赖闭包已重编；第一次声明后仍失败，定位到BoundTableFunction构造器手工逐项复制行为字段，漏传新能力。现改为直接复制既有BaseTableFunction行为基类，保留独立的声明/调用参数处理，删除约50行易漂移赋值。`s4-cbo-copy-green` 3项通过；补显式禁用声明的负控制、原生表准入/实际执行、GetTable元数据回调及非空DETACH/重开后，`s4-native-catalog-controls` 3项通过。Schema/Table共享有界entry租约；类型/父schema不匹配明确拒绝，加载失败返还未发布的额度；建表输入转换也先预留有界元数据scratch，序列化视图在复制前由事务准入。尚未宣称完整S4完成。

组合回归启动依据：本次BaseTableFunction布局和公共绑定构造器影响所有表函数，影响面超过存储领域10%；3项新SQL/CBO测试无法覆盖原有协议、parquet多文件、原生range命名参数和事务错误边界。复用S3原128项组合范围，加入本次名称索引/严格准入/零投影/SQL测试及原生range、系统catalog代表。旧S3证据对应旧结构和构造器，不能证明本次ABI与回调复制；此批源码已定向稳定，以一次组合验证去重，不执行全库SQL full、性能ABBA或sanitizer。仅失败项或产品实变才补对应回归，不机械反复全领域长跑。

步骤2实施细化：扩展StorageSnapshot/StorageTransaction的`CatalogName(parent, Identifier)`与`CatalogObjects(parent)`，事务增加`AllocateObjectId()`和`SetCatalogName(parent, Identifier, optional<ObjectId>)`。parent=0表示catalog根的schema名称空间，其余parent为schema对象ID；新对象复用已有持久O号段发号，表继续使用CreateTable返回ID。CATALOG域增加`N + parent(u64) + ASCII折叠名称`键，值为现有Number编码的对象ID；原始名称由同批对象记录（后续原生CreateInfo）保存。索引和对象记录经同一MetadataChanges/PreparedWriteBatch/WAL发布，schema_changed复用已有DDL冲突门。未完成语句不对公开读取可见；内部设置检查pending/finished/同snapshot并拒绝重复名指向不同对象和缺失目标记录。枚举使用父范围内native iterator与有序finished overlay流式合并，不加载全库或完整payload。名称预算在编码/复制前检查，ID枚举容量有界；公开枚举继承现有Tables的值返回边界，S6继续验证实际RSS，不能宣称无限catalog容量。

测试先RED：同语句隐藏/完成后可见、重复名/父隔离、ASCII与UTF-8语义、名字/记录同批重开、旧快照DROP、并发DDL冲突、rollback、发号重开不重复及预算拒绝；复用test_domain_metadata.cpp和既有runner。文件范围为storage_domain.hpp/cpp、storage_domain_internal.hpp、prepared_batch.hpp及新storage/catalog_names.hpp；后者只处理名称键/lookup/枚举，避免继续堆大domain头，不新增DB/CF或格式兼容层。

步骤1已完成当前Windows定向验证：`s4-zero-projection-red` 0通过/1失败（原通路明确拒绝空投影）；现在去除空投影限制，在同一路径完成生命周期扫描后使用原生SetChildCardinality设置输出。`s4-zero-projection-green` 46项通过、0跳过，包含Base/Delta私有INSERT、pending/finished DELETE、旧snapshot、删除范围/幸存范围、空表及零列目标提取/输出Move。用指标确认零列不解码用户Delta页、不点查PK；rowset物理行数仍3而输出2，不能冒充元数据答案。初次测试构建的Catch三元表达式编译错误已修正，不记作行为RED。日志复用既有runs目录，见[检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_s4_zero_projection.json)。

步骤2已完成内部接口检查点：3项新用例先RED（接口未实现），接通后39项名称/元数据/事务/快照/native facade/WAL/零投影相邻控制通过。后续测试补强未改产品代码：新增100个名称/2KiB枚举预算反例，范围枚举明确拒绝，单点和根范围枚举仍可用且计费回到基线；真实WAL append前失败/耐久Sync后报错的重开证明名称和对象记录同批不存在或同批存在。最终6项名称与WAL测试通过。见[检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_s4_catalog_names.json)。

下一步为步骤3原生catalog/Schema/Table owner与StorageExtension注册，补SQL attach/ddl/scan RED。尚未宣称SQL catalog或ATTACH可用。复用既有Catch bundle和runner，不迁旧数据、工具，不执行full/sanitizer。H=1使用本地版本/范围；未来H>1可序列化相同ID、snapshot及范围，当前不把owner指针用作节点间合同，不宣称分布式运行验收。

步骤3初始真实SQL RED：新增`test/sql/rocksdb/attach.test`，加载rocksdb后ATTACH失败于`Unrecognized storage type "rocksdb"`（`s4-sql-attach-red-v3`，0通过/1失败/0跳过），现已转绿。先前一次sqllogictest指令缺空行、一次require因本地repository未部署而跳过，均不算行为RED。复用原生`duckdb_local_extension_repo`目标部署本地构建产物后取得上述失败；SQL阶段后续构建应包含rocksdb_loadable_extension并更新repository，不能用旧动态库或require跳过冒充通过。

原生生命周期进一步审计：AttachedDatabase已有enable_shared_from_this，MetaTransaction/Transaction::Get可提供同catalog的RocksTransaction；CatalogEntryRetriever与CatalogEntryLookup仅返回optional_ptr/回调，没有对象共享owner可直接复用。CatalogSet的Duck事务硬转换仍不适用。实施选择为事务范围内有界不可变entry缓存、scan/plan bind持有entry及其schema/AttachedDatabase owner，提交释放缓存但保留plan引用所需租约；不使用永久全局entry cache。GetCatalogVersion须使用同一事务descriptor，扫描在执行时取当前事务视图，不能把prepare时的数据快照永久固化。初始化main通过现有存储事务与原生CreateSchemaInfo持久化，不在server注册内存表。重开别名变化仅改运行时catalog qualification，不改逻辑对象ID。序列化优先原生BinarySerializer及有界非拥有MemoryStream/BufferAllocator；接收序列化视图时须在复制到私有字符串前检查剩余事务容量，避免重新引入I3同类先分配后准入问题。上述对象/SQL实现与验收仍待完成。
