# 基于 DuckDB 的 yihudb 成果迁移设计

日期：2026-12-08。状态：用户已逐项确认迁移范围及主要架构选择；本文已按后续决策统一修订，实施前补做可实施性复核并形成计划。依据：[源码审计](source_audit.md)、[已定口径](decisions_and_open_items.md)。本目录保存本专项设计、计划与验收；原E盘存储优化专项继续暂停。

最终承载：Base为不可变列式文件；Delta仅RocksDB，无封存Delta文件层；单机每attached Rocks catalog一个Delta DB，表/tablet按namespace共享；提交必需的本地索引、版本、manifest与Delta共原子域。采用snapshot isolation、读己之写和默认持久提交。本轮不实现FE，只保留未来可拆分的职责、逻辑身份及版本边界。

2026-12-09定位模型修订：沿用`tablet + rowgroup + ordinal`，不设置独立rowset层。已发布RowGroupId不复用，回滚未发布分配沿原head恢复；保持位置的列维护只更新manifest，位置变化须创建新group并原子切换定位，旧快照保留旧映射。以group身份固定行布局，不再额外依赖LayoutEpoch。最新原设计纠正已删除incarnation、每行operation及列0生命周期，INSERT只追加Base，Delta恢复原列页载荷；RowIdentity/重复PK和额外版本继续按专项C7核对，不能认定历史设计已经用户批准。完整规则与格式改造边界见[存储合同最新修订](storage_contracts.md)。当前Windows定位收敛切片已验证，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_rowgroups_checkpoint.json)；未实现位置重排/split，不宣称这些运行能力已验收。

## 1. 目标、选型与交付边界

在当前DuckDB仓库迁移MySQL服务端/客户端及终端依赖，并沿原设计迁移RocksDB列式tablet存储。复用本仓库的SQL前端、catalog/类型/函数、优化入口、DataChunk/向量计算、执行器、任务调度及测试套件。保留原生存储，用户通过 `ATTACH 'path' AS r (TYPE rocksdb)` 显式使用新后端；普通SQL访问 `r.main.table`，不引入另一套SQL引擎。

用户已选择“仓内独立StorageExtension，包含普通DDL/DML与事务”的方案。只迁移表函数/私有写入API可以更快验证扫描，但不能完成SQL写入/事务目标；替换原生StorageManager会改变所有数据库默认行为，违反保留原生存储的要求。这两者不采用。

用户已选择：同一attached RocksDB catalog使用一个物理Delta RocksDB实例，逻辑table/tablet使用版本化命名空间。Base载荷不进入该DB，先生成不可变列式文件，再通过同DB WriteBatch原子发布文件引用、Delta/索引/本地catalog变更及可见版本，实现该catalog内多表/本机多tablet事务。不能声称WriteBatch覆盖了外部文件写入本身。

讨论过的承载替代：所有Base/Delta都存RocksDB便于单批提交，但Base列扫/维护受LSM组织约束，已被用户选择的外部文件方案取代；热Delta加封存Delta文件会增加读取与恢复载体，用户选择Delta受控且直接合并到Base，不实现这一层；每tablet独立DB或Delta与提交状态分库会新增跨DB协调，当前不采用。共原子域是本轮新架构的明确决定，不回写为旧专项已验收结论。

完整交付必须同时具备：客户端与MySQL服务端可构建运行、原生DuckDB后端、源码vendoring与许可、规范入口、RocksDB持久DDL/扫描/SQL写入/事务、资源和正确性证据。只有扫描或小样例通过不能收口。

不在本轮实现：FE角色/进程/元数据服务、分布式运行时/副本/Raft/2PC、跨attached catalog原子写入、旧测试数据/工具搬运、旧GPORCA/Velox/translator执行链、旧优化器成果再次迁移、全部DuckDB类型和所有DDL功能、旧开发磁盘数据的兼容reader/migration。未支持SQL形态必须明确拒绝；不声称有而不执行。未来FE扩展所需的职责和版本边界属于本轮结构约束，不新增空FE框架、RPC或模拟远端服务。

## 2. 目录和依赖闭包

建议布局如下（新增命名是实施选择，不是既有源码事实）：

| 位置 | 职责 |
| --- | --- |
| program/common | MySQL纯编解码、跨平台socket/TLS所需最小传输；不包含旧数值/统计/catalog |
| program/dbclient | 连接/流式consumer、REPL、终端输出/编辑、进度和取消；不链接DuckDB执行核心 |
| program/dbserver | 原生DuckDB engine/session adapter、MySQL handler、Listener与入口 |
| extension/rocksdb | StorageExtension注册、catalog/transaction、原生scan/sink、DataChunk适配及迁移的存储实现 |
| third_party/rocksdb | 当前自有RocksDB源码分叉及必要构建输入/许可，无嵌套.git |
| third_party/replxx、third_party/indicators | 当前本地源码快照、许可、精简构建清单；无独立Git维护 |
| dev_docs/agents | 通用规范、构建现场、实际环境开关与旧条款迁移映射 |
| dev_docs/yihudb_migration | 本专项审计/设计/计划/主跟踪/遗留待办/验收与小型证据 |

保留实际存储依赖的memory admission/codec/bitmap/统计/maintenance，实现放在extension/rocksdb内部适当子目录；不整体迁移旧storage_common公共框架。先审计每项调用方，再决定下沉或并入，避免复制第二套DuckDB类型/表达式/算子系统。既有旧命名空间可在迁移时统一替换为独立后端内部命名，禁止借改名改变持久化数据含义。

第三方必须记录来源commit、提取文件哈希及本地改动，包含所有实际许可/NOTICE。replxx的LICENSE.md实际含多来源条款，不照抄旧README的MIT标签。复用现有lz4和mbedtls需要验证RocksDB及认证/摘要所需API；若仍需CRoaring/OpenSSL，单独给出确切缺口、统一CRT的发现/构建方式和许可，不能复制整个vcpkg或静默链接旧/MD库。开发机有库不等于产品依赖已闭合。

## 3. 构建和与优化器主线共存

不重配或复用另一主线的build目录。新建独立迁移构建，核实CMake generator、编译器、CRT、标准及实际命令；当前Windows D盘SSD，CPU i9-9900K；按通用重型-j8，链接并发控制在可用内存内；不与另一主线重型构建/性能采样叠加。换机重新探测，历史路径只作例子。

DuckDB核心继续C++17与本仓库默认CRT；存储和含span/stop_token的适配代码使用目标级C++20。C++20仅沿真实存储头依赖传播，不修改全局CMAKE_CXX_STANDARD。跨模块传递STL对象的所有目标CRT必须一致。新程序CMake显式列源码，不迁旧GLOB/全局flags/GPOS强制包含或旧静态glibc配置。

采用仓库现有extension构建/加载机制接入RocksDB，提供显式开关；默认原生存储不变。dbserver/dbclient作为显式产品目标，server链接当前duckdb_static及所需扩展。最终开发构建中可显式选择包含RocksDB，不给未启用的构建强加依赖。测试注册到当前DuckDB unittest/Catch与sqllogictest机制；不创建旧ninja tests/bench框架。

新CBO仍由原生连接规划入口选择，服务端不设置不同的隐藏优化策略。接入使用现有Catalog回调和LogicalGet/原生写入计划，不能复制Memo/规则/成本服务。若现行CBO缺少扩展callback接线，记录具体接口缺口，在其现有通用入口补最小适配；不自行回退另一优化器、覆盖另一主线修改或声称关闭CBO就是验收。定向覆盖原默认入口及CBO开启入口，对原有后端做对照；其他主线失败单列归属。

## 4. MySQL协议与客户端

迁移既有握手/auth、能力协商、分帧、结果元数据、NULL、文本结果、多语句多结果、错误和连接复用合同。功能能力位按实际支持发布，不冒充完整MySQL语法/服务端。普通SQL使用DuckDB语义；不引入通用MySQL SQL重写器。

进程拥有一个DuckDB实例，每个认证会话有独立Connection；会话的事务、search path、设置和prepared状态只属于该Connection。服务端engine接口使用DuckDB查询元数据和DataChunk，不暴露Velox/旧远程执行类型。共享协议库只处理协议字段，DuckDB类型到MySQL的映射只注册一处；客户端不依赖服务端逻辑类型。

结果使用当前Connection::Submit及QueryResultStream<ChunkFormat>逐chunk读取；普通QueryResult::Fetch/Collection会触发物化，不能误用为流式接口。提交错误先按HasError处理，流结束也要检查执行错误，不能把Fetch返回空一律当成功；多statement逐一执行/排空，写语句必须读到完成才能发送成功。按行编码线协议不可避免，但不先建全量旧Row/Value容器。输出以有界buffer发送；慢客户端只阻塞/背压该会话，关闭/取消释放native result、chunk和socket owner。帧长度累加使用溢出安全的减法界限检查，校验序号和最大逻辑包，覆盖零终止帧和跨帧边界。帧编码避免把完整大结果再次复制成frames向量。

集中定义DuckDB类型映射：signed/unsigned整数、HUGEINT、DECIMAL精度/scale、浮点、BOOL、字符串/二进制、日期/时间/时区及复合类型。能用标准MySQL类型精确表达则直接映射；无法表达的类型可用明确定义的文本结果并发布为字符串，使用原生规范化转换，禁止伪装数值/丢精度。NULL独立于空串/零。此处是协议输出转换，不代表RocksDB已支持全部这些存储类型。

保留MySQL客户端实际需要的少量会话兼容入口，按结构化handler实现：COM_INIT_DB/USE、DATABASE()、autocommit、BEGIN/COMMIT/ROLLBACK、PING、KILL QUERY和会话进度。USE明确映射DuckDB catalog/schema并回读事实，不仅改提示符；autocommit改变真实事务状态，状态位从真实连接状态产生。不得字符串匹配吞掉任意SET/DDL或伪造执行成功。未支持命令返回既有协议明确错误。

认证保留既有mysql_native_password及凭据配置合同，随机challenge和hash验证不退化。TLS能力只在实际传输实现完成并验证时发布；不复制旧catalog存储密码依赖或重新引入明文配置日志。取消由控制连接定位同用户/有授权的目标会话及当前query generation，再调用原生Interrupt；deadline和断连使用同一生命周期。禁止陈旧取消命中新查询。进度复用真实GetQueryProgress/原生指标，未知时显示indeterminate，不伪造split和整查询100%。查询错误/取消之后验证同连接可复用，失效事务按DuckDB语义要求rollback。

客户端保留replxx编辑/历史/密码、indicators进度、UTF-8、NO_COLOR、stdout纯结果/stderr诊断、CSV/TSV和有界table采样；不迁旧测试drivers或Python脚本。旧数据目录参数、Velox计划模式等失效参数明确去除或报错，不留无效别名。

## 5. Base文件、Delta原子域与持久化边界

一个RocksCatalog拥有本catalog的Delta DB/CF句柄和事务提交门；table/tablet只是共享owner下的命名空间view，不拥有DB生命周期。Delta、PK定位/约束状态、删除/版本、提交收据、manifest及本地catalog状态均在这个原子域；Base大块载荷位于其引用的不可变列式文件。所有CF的key编码统一含format/domain/table-id/tablet-id前缀；catalog元数据有独立domain。key构造/解析集中在codec，不能只在调用方零散加前缀。Get/MultiGet/iterator/merge/收据/统计/maintenance/reclaim全部必须通过相同命名空间合同；iterator设置边界并校验不会跨tablet。

Base文件由逻辑对象ID、格式/schema版本、rowgroup/列段/页索引、范围及校验组成，page是文件内部单元，不每页单独建文件。先审计复用DuckDB FileSystem、压缩、缓冲和既有列page编码，确定可独立读取及列段替换的容器；不直接使用带整个原生数据库生命周期的文件作可搬运segment。首个运行载体按本地SSD设计，使用可扩展文件访问边界；对象存储尚未实际承诺/验收，不预建第二套reader。

逻辑tablet继续作为未来分裂/迁移/调度的稳定身份，但物理DB不再等于tablet。CF按数据族共享，不按table无限新增CF。cache/WBM/limiter/Env等使用实际shared owner，只预留/报告一次；保留per-tablet工作预算和计数。DB级flush/stall/暂停影响同catalog所有tablet，必须在风险与测试中显式覆盖；不能把共享视为无成本。

持久本地catalog保存schema/table/tablet身份、列类型、主键、布局和格式版本；路径只作本地定位，不作为稳定对象ID。首次ATTACH初始化空目录；重新ATTACH从持久元数据恢复，不靠服务端注册的内存表映射。DDL通过事务暂存并在commit统一发布。DROP的物理回收延迟到旧snapshot/plan owner释放之后，不能先删文件；未知/旧格式fail-closed、不覆盖来源目录。只新建本次临时测试数据库，不转换旧开发数据。当前catalog通过DuckDB原生适配使用，不设置FE权威副本或跨库双写；未来FE可以接管逻辑catalog服务边界，再单独设计授权/复制/发布协议。

本次更改共享DB key空间是内部格式改造，应提升格式并迁移所有产品调用点，不维持旧独立DB reader/writer或新失败回旧路径。旧E盘/冻结F盘源数据保留原状。本轮不要求已有开发数据升级。

## 6. 事务、隔离、提交与恢复

RocksTransactionManager接入Start/Commit/Rollback；同一RocksCatalog内事务共享一个开始快照，并捕获同版本catalog元数据。隔离合同为snapshot isolation及读己之写；不承诺serializable，不允许脏读。事务首次触及该catalog时捕获快照，与当前DuckDB延迟事务获取方式一致，不冒称跨attached catalog全局时间戳。

SQL sink消费DataChunk只暂存事务私有写集；autocommit也必须等整个statement成功后提交，不能每chunk立即安装。更新/删除读取定位结果携带稳定行身份和版本，不把临时chunk位置当持久rowid。同一事务多语句按顺序合并PK最终状态，处理insert→update→delete、重复key、PK变更以及部分列“未提供”和NULL的区别。读扫描/lookup统一叠加私有写集，不能只为PK lookup实现读己之写。

每条语句固定其开始时可见的私有写集版本：能读到本事务前面语句的修改，但扫描不能读回当前语句sink新产生的插入/更新，防止UPDATE/DELETE/MERGE的Halloween问题。语句结束后才把其私有增量纳入后续语句可见状态；语句晚失败不得留下半批可见结果。

先采用通用有界私有列批/索引，不重写完整存储副本：复用DuckDB列集合和有预算的PK定位状态；所有owner和临时索引计入事务预算。超过上限在发布前明确报资源错误并失效事务/回滚；不得OOM或分段自动提交。可spill部分复用DuckDB已有临时存储，未实现spill则明确限额，不能宣称无限大事务。保留后续大事务spill/分段持久intent方向。

首版并发控制允许按被写table/tablet版本做保守乐观冲突检测：提交门内核对从快照读取的版本，任何不能证明安全的竞争均拒绝而非覆盖。命名空间DDL/catalog版本也校验。若维护改变物理定位，须验证相应layout generation或在最新布局重新准备；不能以逻辑值未变跳过物理一致性。此为工程选择，可能造成不同PK并发的额外冲突，验收必须量化，后续可通用细化到key/范围，不能用“有锁”宣称高并发已达标。

提交顺序：冻结/校验私有写集→需要新Base时先在提交门外生成事务私有不可变文件并完成文件/目录必要持久化及校验→在提交门内校验冲突/约束/layout版本→生成纳入Delta、删除/索引、本地catalog、Base manifest引用及已吸收范围、收据和generation的单WriteBatch→一次WAL启用且默认sync=true的DB Write→成功后无失败发布进程内状态→调度维护。普通小更新只写Delta；大批新行可以直接生成新Base，不能强制所有数据双写。提交前分配及资源检查不得在发布后才失败；进程内发布需预分配/无失败安装，若无法满足则从已提交元数据重建并停止该catalog新操作，不能返回“回滚成功”。文件准备完成不等于事务提交，提交门外准备的结果过期时须拒绝/重准备，不阻塞全部查询完成编码/文件写入。

同DB WriteBatch通过发布引用与版本提供多表/tablet原子可见；读取一次捕获对应manifest与Delta的native snapshot，旧读者持有旧文件/版本租约，不能组合不同时间的manifest和Delta。事务私有写集不触发产品maintainer。Rollback释放未发布状态及私有文件，文件若未能即时清理则由可验证的孤儿回收处理。恢复先重放RocksDB WAL/本地catalog权威manifest、核实引用文件存在且完整，再接纳新请求；只有无提交引用、无未决事务且不受活跃快照保护的文件才能删除。Write返回I/O失败但结果不确定时，按持久事务ID/收据查询确认或将catalog置为需恢复状态，禁止盲重试返回成功或把UNKNOWN说成确定未提交。跨进程并发写同一路径须按RocksDB独占打开规则拒绝，不以进程内mutex冒充多进程协议。

跨attached catalog写入沿用现有MetaTransaction::ModifyDatabase限制，一次事务只能写一个非临时attached database；不修改其全局规则。原生与Rocks读可以组合，但不宣称全局一致快照。跨进程/跨节点多DB事务仍需后续复制/协调/epoch/fencing设计，单机共享DB机制不能自然等同分布式2PC。

## 7. DataChunk、类型、扫描与计算

后端入口直接接DataChunk，统一列类型映射和列ID。首批保留旧存储可证类型BIGINT/DOUBLE/BOOLEAN/VARCHAR，单列主键BIGINT或VARCHAR；PK必须非NULL，普通列NULL与缺列分开。DDL明确验证类型、主键、默认值与约束。未支持DECIMAL/时间/嵌套类型、复合主键、外键/触发器/任意ALTER等必须绑定时拒绝；后续按公共类型/能力注册扩展，不逐查询转换凑通过。无显式PK的表首版明确拒绝，不自动暴露伪业务主键。原生CTAS无法声明该PK，因此首版RocksDB CTAS在绑定/规划阶段明确拒绝，导入使用显式CREATE TABLE带PK加INSERT SELECT；不拒绝原生DuckDB catalog的CTAS。本项为审阅后由实施者选定的首批限制，不是用户要求永远不支持CTAS；后续隐式内部row identity须单独设计，不能让“必须PK”与“CTAS成功验收”并存。上述限制在最终产品文档列明，不把它们写成永久上限。

输入使用当前Vector::Values/Writer与适用的类型擦除统一格式，支持flat/constant/dictionary、selection/slice、NULL和空批；不为了读取无条件Flatten，不逐cell构造旧variant Row。同步消费的借用必须在调用结束前完成；异步事务私有状态复制到自有/受预算管理的列缓冲，不能保留上游可复用chunk指针。

SQL upsert使用本仓库原生 `INSERT ... ON CONFLICT (pk) DO NOTHING/DO UPDATE`，不增加私有UPSERT语法。当前Binder::GenerateMergeInto将该语法转为MERGE，故GetStorageInfo必须真实报告主键唯一索引合同，Catalog::PlanMergeInto及对应原生sink动作也在范围内，不能只实现PlanInsert就声称支持upsert。EXCLUDED表达式、action条件和重复输入冲突沿用当前原生绑定语义；已有行与同statement私有写集冲突由同一约束路径处理，禁止静默改变成last-row-wins。通用MERGE复用同一动作设施，未支持形态在绑定/计划阶段明确拒绝。

扫描由TableCatalogEntry::GetScanFunction发原生TableFunction，bind持有事务/table identity及schema，global持有snapshot与任务范围，local持有cursor和局部计数。投影/列裁剪先接全；过滤与统计复用DuckDB原生TableFilter/统计接口，仅推下语义等价且真实支持的谓词，剩余由DuckDB执行，NULL/排序/浮点不相容时保守不推。统计来自持久数据/sidecar，缺失走原生保守估计，不读旧外部TSV。

输出为原生DataChunk，默认独立拥有或明确pin存储owner；保留旧列批连续拷贝优势并按新API重写。字符串/NULL/BOOL损坏、late失败与指标发布必须遵守全批成功后发布合同。scan只供数，表达式、过滤剩余项、agg/join/order/window等使用DuckDB原生执行，不在服务端或storage复制计算引擎，不以元数据答案绕过真实向量计算。

先正确单worker闭环，再复用原生任务调度和旧页范围/容量预付，验证1/2/4线程、偏斜、大页、预算拒绝进展和取消。MaxThreads必须反映真实能力，不能只改线程数不做多local预算/指标合并。最终并行能力和性能单列证据，不以迁移完成冒充旧并行优化问题已解决。

## 8. 资源、维护和分布式扩展合同

复用原node authority/lease与DuckDB BufferManager预留设施，在一个清楚的边界将native cache/WBM/headroom固定预留计入宿主预算，按owner只记一次；请求scan/txn子限额在该域下分配。不要把所有malloc/RSS误称为memory_limit硬上限，allocator/native超额、pinned输出、持久cache与维护分别观测；无法覆盖的成本必须写明。回收/取消不提前释放仍被结果/旧快照持有的租约。

后台maintenance复用迁移的compact/reclaim/IO_USER配额机制，纳入Delta DB命名空间和transaction generation。引擎逻辑compaction固定输入版本/范围、按受影响列或范围生成新Base、发布manifest及被吸收Delta范围；不是依赖RocksDB内部LSM compaction，也不生成额外封存Delta文件。并发新Delta不能被整个rowgroup范围删除误伤。行位置变化须验证layout generation/重映射。旧文件与Delta历史到快照和恢复安全水位后回收；长快照保留量与当前扫描Delta量分别计费，不静默过期已有快照。

维护调度同时考虑Delta字节、相关列更新密度、扫描合并成本、预计重写成本和债务年龄；先取证再校准阈值，不追求每次更新后Delta清零。持续新增维护工作超过可用能力时，必须有界背压/拒绝而非无限排队或内存增长。提交不等待全量compaction，维护不能阻止合法前台查询无限期进展；DROP、DETACH、shutdown应按owner停止并join任务，不析构仍在使用的DB。逐tablet维护与DB级stall的冷热干扰、snapshot/GC、共享headroom和错误传播为必测边界。

本轮不实现FE。查询/存储/catalog职责不相互嵌入，复用DuckDB原生接口；将local Rocks handle/cursor/mutex留在本地运行时，公开table/tablet/schema identity、范围、文件对象ID、版本与generation，后续远端可序列化，不把shared_ptr/本地路径作为未来节点间计划合同。不创建空FE框架、RPC/复制/选主代码，也不另写SQL解析和优化路径。本轮H=1原生执行，不声称H>1通过。未来迁移需要table namespace导出/导入、快照栅栏和复制协调，逻辑身份不等同当前共享DB路径；这些保留独立待办。

## 9. 开发规范迁移

dev_docs/agents/AGENTS.md为适配后的产品通用规范，根AGENTS保留可发现入口及DuckDB专属编码/API约定；在开头明确优先级避免两份冲突权威。旧规范逐条分为保留、适配、历史实现约束、未决，给出映射，不整段复制失效命令。保留full必要性、Linux代理sanitizer限制、收益/资源权衡、通用机制、先审计复用、平台原生验收、未决不提前关闭和分布式方向。CBO决定候选/成本，storage报告真实能力，adapter不重选算法。

build-and-sites描述探测与已核实现场；env-and-key-files只记录新代码实际消费开关。旧测试脚本/数据、Velox/ORCA专用开关/旧测试编号、旧静态glibc发布口径不进入当前执行命令。未决记录在本专项目录遗留待办，保留旧文档位置与原因；原专项保持暂停。

## 10. 顺序、验收与退出判据

实施顺序：规范/来源与依赖清单→精简协议库及vendoring→原生DuckDB server/client闭环→DataChunk与存储承载重构→catalog/事务/SQL写入→扫描统计/原生计算与资源验收。具体测试先失败再实现，阶段可提交但全目标不缩小。性能优化仅在迁移正确性和计时口径成立后判断；不照搬旧收益数字。

| 门 | 必要证据 |
| --- | --- |
| 边界/构建 | 新产品目标与extension构建通过；无GPOS/Velox/旧translator依赖；无嵌套.git和绝对E/F源码链接；CRT/标准一致；默认DuckDB存储对照 |
| 协议/终端 | Catch黄金字节/分帧/认证/类型/NULL/错误；真实loopback查询、多结果、取消/deadline、同连接复用、流式慢客户端；非TTY纯CSV/TSV、密码不回显；真实交互平台未测则保留 |
| 批边界 | flat/constant/dictionary/slice/NULL/empty/长串、输入复用后独立拥有、NULL/缺列、预算/失败不发布 |
| SQL/类型 | sqllogictest显式带PK建表/INSERT SELECT/UPDATE/DELETE/upsert合同及聚合/join/order/window组合；Rocks CTAS/无PK及其他未支持类型/约束明确拒绝、原生CTAS对照保持；完整值及逻辑类型oracle |
| 事务 | 多chunk语句晚失败无部分写入、多语句rollback、读己之写、并发快照/冲突、同catalog跨表/tablet提交；DDL与数据原子性、取消/断连、commit I/O UNKNOWN和恢复 |
| 持久化 | DETACH/重开和子进程故障边界；格式未知fail-closed；WAL恢复一致；旧快照与DROP/维护owner安全 |
| 资源/性能 | native/scan/txn账本、宿主预留、pinned输出/回收、并发/dirty/长快照/维护追赶；拆供数/计算/连续链路并验证全值；墙钟/RSS/CPU/I/O按范围报告 |
| 原生/CBO | 当前优化策略不变；原生后端相邻回归、新后端默认/CBO入口定向，失败清楚归属，禁止通过关优化器隐瞒接线缺口 |

新测试使用DuckDB现有sqllogictest/Catch基础与duckdb_add_test_bundle(SOURCES ... LINK_LIBRARIES ...)接入现有runner；临时数据由SQL/测试体生成，不迁旧测试集或工具。当前分支使用shell+test extension+测试bundle，生成test/unittest.py/.bat包装器；先核对构建目标与--list-tests，不假定存在旧unittest.exe或搬旧ctest框架。需要故障注入时复用现有test/extension机制和测试子进程设施；确实缺少的测试帮助代码限定在当前runner中，先记录复用审计。日常不跑full/全量benchmark，必要整体验收启动前说明影响面/去重依据。Linux与其他硬件未实际运行不得标通过。

退出：用户四项迁移目标及上述必要门有范围匹配的实际证据，未决独立事项单列且不破坏核心事务/正确性/预算条件。完整DuckDB类型、分布式事务/运行时、超RAM长期soak等不因有限平台验收被关闭；在产品限制和遗留待办如实记录。实现与设计不一致必须改设计/证据或修实现，不能用“迁移”免除工程质量要求。
