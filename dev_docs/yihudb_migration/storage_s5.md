# S5 普通SQL DML与upsert实施跟踪

2026-12-09；当前Windows阶段完成。S4已完成当前Windows阶段验收，见[验收](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_s4.json)。执行[存储计划](storage_plan.md)S5，后续继续S6、S7及Windows交付；用户明确暂不做sanitizer、可能触发安全管控的操作、Linux验证和分布式相关工作。

## 复用审计与状态

- 原生Catalog::PlanMergeInto已经将动作映射到PlanInsert/PlanUpdate/PlanDelete，保留原生绑定、表达式、EXCLUDED、条件及类型转换；不新增SQL执行器或独立upsert路径。
- S3 StorageTransaction已有BeginStatement/Stage/FinishStatement/AbortStatement、固定statement overlay和完整事务提交；S4虚拟BLOB rowid复用共享YHP1 RowTarget codec。所有SQL写入口消费同一事务及定位合同。
- 原生ClientContextState::StatementEnd在executor/plan销毁后、事务提交前执行，且每个状态均收到失败通知。选择该公共生命周期完成整个SQL语句，而非每个物理action Finalize提前发布；通用MERGE多action共享同一statement状态与锁。
- Statement状态持有共享StorageTransaction owner，不捕获可能被事务管理器销毁的RocksTransaction裸指针。失败清理私有状态并使原生事务失效，避免原生连接继续使用已关闭的存储事务。
- 重复UPDATE/DELETE目标复用原生RowIdDeduplicator及宿主内存管理；目标解码在复制PK前准入，不新增无预算std::set。
- 首个真实SQL反例为test/sql/rocksdb/dml.test，覆盖多chunk INSERT、缺列默认值、NULL、UPDATE、DELETE USING、多语句回滚、晚重复PK和同语句读写隔离。此为首次RED前的历史状态；当前实现及验收见下文。

## 顺序与退出门

1. 取得真实SQL DML RED，接入统一statement状态与单worker写sink。
2. 完成稳定目标UPDATE/DELETE、PK修改/重插、跨表事务及晚错误/取消反例。
3. 真实报告PK约束，复用通用MERGE接ON CONFLICT，验证重复输入、EXCLUDED和条件。
4. 覆盖默认/CBO与原生存储对照、MySQL服务端显式ATTACH相同后端；同族定向稳定后做S5整体审查，归档源码/构建/测试身份。

当前不声称RETURNING、任意MERGE形态或无限事务容量。超限必须发布前失败，不自动分段提交；未实现形态在规划时明确拒绝。首批四种类型及单列BIGINT/VARCHAR显式PK保持既定合同。

## 当前检查点与验证范围

2026-12-09更新：S5当前Windows阶段完成。普通SQL INSERT/UPDATE/DELETE、PK修改/重插、ON CONFLICT及原生通用MERGE已接入同一事务；真实MySQL链路、默认/CBO、晚失败完整回滚均有证据。独立审查的一项共享事务Important已修复：事务范围可取消写入准入、固定语句overlay、catalog缓存同步及保留owner计费；共享INSERT/UPDATE/DDL/MERGE、等待取消、嵌套自等待、跨批视图和私有Base/Delta跨rollback释放控制通过。扩展组合65通过/1个手动生命周期fixture失败，补齐StatementEnd后该1项通过，格式化后5项通过；不宣称一次66项全绿。见[阶段验收](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_s5.json)和[审查处理](acceptance/storage_s5_review.md)。S6/S7及Windows交付继续活跃，用户排除的sanitizer、Linux、分布式及高风险操作未执行。

以下为历史实施检查点，旧“阻塞/进行中”不代表最新结论。

共享事务修复候选：短期operation_gate保护StorageTransaction的全部读写状态；SQL写语句在原生BuildPipelines阶段取得同RocksTransaction的可取消租约，DDL复用同一协调器，不在各连接另设互不相见的写锁。准入在调度执行任务之前，避免占满worker等待及MERGE先读输入。嵌套写若等待自身执行线程明确报错，不静默死锁；普通独立共享连接继续可写，等待取消后原生事务按既有合同失效/回滚。

扩展既有StorageSnapshot捕获有界不可变finished overlay，所有SQL扫描/同语句catalog读取共用该视图。仅复制元数据映射，Delta编码载荷共享不可变owner；复制前单独预留元数据，原事务租约随共享owner保留，回滚不提前归还仍被读视图引用的额度。catalog entry缓存及预算由同事务锁保护；协调器/执行线程集合及读视图注册表也在新增节点分配前向同一宿主预留，清理后归还。未修改持久字节格式，未引入分布式锁或新的SQL执行路径。

原共享写反例已转绿；新增UPDATE/DDL/MERGE共享写、等待deadline、嵌套自等待、私有Base/Delta跨回滚及释放基线、跨批读取固定overlay控制通过。顺序反控仅临时把扫描恢复为动态StorageTransaction读取，安全第二批由0变10而失败；恢复候选字节后相关8项通过、0跳过，源码反控已撤销。一次读视图CheckActive早于原生aborted检查的错误消息回退已纠正并由transactions.test验证，未放宽既有预期。

本轮最终验证范围：上述源与定向8项已稳定，独立审查仅一项Important已进入本次修复，不重发审查。root finished/pending同步、Delta载荷owner、Snapshot公共读取及catalog缓存改动覆盖事务领域，原56项不足以覆盖未被其tag选中的元数据规模、热点延迟解码所有权、prepare预算/原子批次与目录持久化。故选一次现有catalog/事务/快照/native manager/名称/metadata/prepare/hot/deferred/zero-projection/primary-admission/native durability及SQL/MySQL组合，覆盖具体受影响入口；不扩展到未改动的Base codec、协议全清单、全库SQL或性能长跑。原证据保留身份，未以本轮二进制变化机械重跑全库；本组合完成后仅按新增失败定向补测。

最新状态：整体独立审查已完成，发现共享/继承事务的连接绕过per-context语句锁。安全两连接协调反例已取得真实RED，见[审查与处理](acceptance/storage_s5_review.md)。此项阻塞S5收口；下一步须统一事务范围同步及稳定语句读取视图，并覆盖catalog缓存、DDL/DML、取消及保留输出生命周期。不得以之前组合GREEN关闭问题。下文“审查进行中”保留为历史检查点。

真实SQL dml.test先RED于未接通PlanInsert；接入后1项通过。upsert与PK修改两个反例分别RED于未报告唯一约束、未转删除再插入；GetStorageInfo从同事务真实物理定义报告PK后，upsert通过。transactions.test首次使用`query I nosort con1`把con1当成label而非连接名，纠正为`query I con1`后快照/冲突/失效回滚通过，不将fixture错误冒称产品缺陷。

加强后的dml/upsert/transactions及真实MySQL loopback共4项通过、0跳过。覆盖默认/CBO、三千行多chunk、晚CAST/重复PK失败、有限事务预算拒绝、受影响行数、UPDATE FROM/DELETE USING、同语句读写、重复upsert源原生去重、EXCLUDED/条件和通用MERGE；服务端两个真实连接验证未提交隔离、rollback、commit后可见及错误后复用。新增测试的Catch INFO三元表达式编译问题已纠正，不记作行为RED。

本批改变RocksTransaction存储owner、语句生命周期和GetStorageInfo公共适配，SQL新增4项不能替代已有DDL/目录、native manager、WAL/UNKNOWN、快照与namespace路径。选择一次rocks_catalog、rocks_transaction、rocks_snapshot、rocks_native_transaction、rocks_catalog_names、rocks_mysql及当前Rocks SQL组合；不重跑全库SQL、协议/CLI清单或性能ABBA。S4旧57项在这些修改之前，故不是本批证据。S5独立整体只读审查进行中，未收结论前不勾选S5；S6/S7继续活跃。
