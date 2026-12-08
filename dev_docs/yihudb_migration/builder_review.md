# 迁移设计可实施性审阅

2026-12-08；状态：设计审阅完成，非代码/产品验收。

## 最终承载修订复核

用户已确认外部不可变Base、Delta仅RocksDB/无封存文件层、每attached catalog一个Delta DB、提交关键本地状态共域、SI/读己之写/默认持久、本轮不做FE。对统一改写后的设计再次独立只读builder check，结论为“nothing important left”。已核对文件先持久化再发布、同snapshot manifest/Delta、旧文件及Delta历史保护、DDL持久与进程内发布、UNKNOWN/孤儿回收、本机同catalog事务和跨catalog限制、statement overlay、防Halloween及CBO原生接入边界自洽。

Base容器、具体持久化API、GC水位和故障注入点由实施计划按源码审计细化，不要求再次架构拍板。后续补充的当前QueryResultStream/测试bundle事实已进入设计和计划；代码尚未实现，不将本次复核当产品验证。

## 首轮记录（历史）

按brainstorming技能的builder-check要求，由独立工程审阅者只读审阅design.md、source_audit.md及相关源码，问题限定为会阻碍制定实施计划的重大缺口。

发现一项范围冲突：设计首批要求显式单列PK，但验收同时要求CTAS成功；原生CTAS从SELECT生成列、没有声明PK入口，不能两者同时成立。已修正：首批RocksDB CTAS明确拒绝，使用显式带PK建表加INSERT SELECT验收导入；原生DuckDB CTAS保持。未来无业务PK表/CTAS须设计真正内部行身份，作为后续事项，不偷偷合成对外业务PK。此为实施者为保持现有类型/键范围作的选择，随设计供用户审阅。

另补语句可见性不变量：扫描固定语句开始时的事务私有写集版本，读本事务此前修改，不读当前语句sink新产生的修改，防止UPDATE/DELETE/MERGE的Halloween问题。此为正确性必需条件，不新增产品范围。

审阅者对共享DB原子域、同版本数据/catalog快照、DDL/私有写集预算、MySQL独立Connection、DataChunk首批类型限制和CBO主线隔离未发现其他阻碍制定计划的重大缺口。该结论不是所有细节已验证；实现仍需测试/审查。共享DB是尚待用户批准的架构提案，不记为已定口径。
