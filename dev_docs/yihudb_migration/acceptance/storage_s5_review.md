# S5整体审查与处理

2026-12-09。一次独立只读整体审查，基线589d130ac491e35352c89feae2f25b80aaa56e45及S5工作区实现；审查者未构建或运行测试。审查时阶段不通过；本报告末尾记录修复与最终阶段结论。

## Important：共享事务的连接绕过语句锁

`JOIN TRANSACTION`和`Connection::CreateInTransaction`共享MetaTransaction，从而返回同一RocksTransaction/StorageTransaction。但RocksStatementState注册在各ClientContext的独立注册表中。一个连接FinishStatement合并finished overlay或Rollback清理状态时，另一个连接可能读取相同std::map；现有per-context锁不能覆盖它们。多个共享写语句也共用唯一pending集合。

接受。需要事务范围的同步和明确的语句读取视图，覆盖catalog entry/cache、finished/pending、读扫描、DDL/DML、失败清理及所有权；不能仅将现有连接锁改名，不能通过拒绝所有共享事务缩小原生SQL/API合同。等待必须可取消，不持有自身扫描/预算所需资源阻塞自己；长时间保留的读结果不能阻止其他共享连接合法进展。

## 安全回归证据

`[rocks_dml_identity]`在本地原生标量fixture暂停第一个INSERT的表达式，此时写语句已开始但尚未Stage；第二个继承连接执行另一个两行以内的INSERT。fixture限时唤醒并join，所有线程在断言前结束，不使用sanitizer、巨量分配、数据竞争压力或进程级故障实验。

`s5-shared-statement-red`为0通过、1失败，第二个连接报`Storage statement is already active`。该反例确定性证明共享语句隔离/协调缺口；不是对未同步std::map数据竞争的动态验收，也不宣称已修复读写竞态。初次测试编译缺少Catalog头已纠正，仅后续真实执行计作行为RED。

其余原生SQL/MySQL组合56项通过、0跳过，随后新增重复UPDATE/DELETE目标及upsert修改PK的2个SQL文件定向通过；这些局部GREEN不关闭本Important。无其他具体Critical/Important/Minor发现。按一次整体审查的约定，后续以RED→GREEN及范围匹配相邻回归验证修复，不重复整体审查。

## 修复与阶段结论

2026-12-09更新：S5当前Windows阶段完成。普通SQL INSERT/UPDATE/DELETE、PK修改/重插、ON CONFLICT及原生通用MERGE已接入同一事务；真实MySQL链路、默认/CBO、晚失败完整回滚均有证据。独立审查的一项共享事务Important已修复：事务范围可取消写入准入、固定语句overlay、catalog缓存同步及保留owner计费；共享INSERT/UPDATE/DDL/MERGE、等待取消、嵌套自等待、跨批视图和私有Base/Delta跨rollback释放控制通过。扩展组合65通过/1个手动生命周期fixture失败，补齐StatementEnd后该1项通过，格式化后5项通过；不宣称一次66项全绿。见[阶段验收](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_s5.json)和[审查处理](storage_s5_review.md)。S6/S7及Windows交付继续活跃，用户排除的sanitizer、Linux、分布式及高风险操作未执行。

事务操作短锁与不可变读视图使shared reader不遍历writer正在修改的映射；Delta记录发布后const共享，只复制有界metadata并保留原owner。写准入在BuildPipelines，不在执行worker等待或元数据EXPLAIN阶段施工，DDL复用同协调器。执行线程登记用于拒绝嵌套自等待，登记表及视图表分配前计费、销毁后释放。原反例与顺序读视图反控均RED→GREEN；未使用sanitizer或并发std::map竞争实验。一次整体审查的Important已处理，不再发起复审。
