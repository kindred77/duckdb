# 同值Delta合并CPU优化

2026-12-16，P1方向继续，提前证明原型已撤下。承接[累计Delta写入工作量](累计Delta写入工作量.md)：原同值省PUT仍完整复制并重新编码累计页。既有同SQL/PREPARE历史画像显示准备复用后仍有合并成本，不将历史镜像秒数当当前收益；复用原wide四case、Stage/Prepare/Rollback CPU与正常读写对照，先取证后验收。

目标是在完整旧位置/header/类型/所有值解码之后，若所有新位置已在旧累计记录，且更新值在原持久化编码意义上相同，则进一步检查原记录的规范头/位置编码，提前证明原完整记录与原合并编码输出逐字节一致。只有证明成立才省去merged payload复制和重新编码；任何新位置、变化值或非规范编码都走原合并/编码/完整字节比较。不能把SQL相等当物理相等：DOUBLE比较位模式（含NaN payload/正负零），VARCHAR比较完整字节（含NUL/Unicode），NULL与空串、BOOL及BIGINT保持原编码。

检索复用ColumnCodec单注册表、EncodeDeltaRecord/WriteOriginalColumnPageView/EncodePositionSet、StageGroupData及原WriteMetrics。不新增第二套格式/类型分支或旧值可信缓存；规范prefix验证应共用原写入头生成逻辑，避免复制格式定义。旧完整payload必须照常验证，不能仅看header或命中位置跳过未修改值。表/tablet/RG/ordinal、累计Delta、索引/bitmap、DirtySynopsis、表写版本/并发fence/收据/sync ACK/UNKNOWN及原128MiB/16倍准入全部保持。

先扩原rocks_delta_identical工作量门：同值三个列的旧/新scatter都为0，只有VARCHAR改变时只该列scatter；先构建仅测试体，保留原实现RED。再补物理相等、非规范头/位置保守回退、NULL/空/NUL+Unicode/负零/NaN及旧值损坏的定向门。公共Base/Delta内部API变化须真实六目标依赖闭包。语义/资源门通过后，以冻结同夹具对照核对CPU、真实工作量与正常读写，不凭减少PUT或单轮墙钟宣称完成。

数据/源/模块/driver在F:/db_test_data/storage_tuning_20261213/evidence/delta_unchanged_cpu_20261216a，run独立命名。不重跑P0 60/600秒、139264行或全领域；原P0公平性/更广容量、无主键表及缓存/T4/T6边界保持。

## 原型与反证

delta_unchanged_red_01冻结RED：同值三个列仍scatter9个旧值，目标0。实现后delta_unchanged_green_01的物理位/字节身份、规范header/位置编码与原同值fence共7项通过；delta_unchanged_neighbors_01的12项损坏/位置/列页/partial/private/预算门通过。公用Codec注册表扩物理比较，DOUBLE按位、字符串按完整字节；规范prefix检查复用抽出的原32/64字节头生成代码。old_values完整解码保留，旧记录的非规范位置或保留头字节回退原路径，未改格式与最终完整字节比较。真实公共头六目标81步/156.657秒重建，最终补可选比较器无能力时保守回退后再六目标重建，final_image保存全部改动源。

原wide四case诊断delta_unchanged_compare_01通过，identical_128的旧/新scatter7164/2304→0/0，仍41 mutations/10029B，其他三case准备批字节/准入和完整12阶段/24查询/旧快照/rewrite/reopen保持。Stage独立墙钟约30.7→25.6ms、合法PREPARE约27.8→23.4ms，但逐调用线程CPU约15.625ms粒度、样本反向，不能据此宣称CPU下降。

正常ABBA四run均语义通过，但same-value autocommit进程中位A59.676/59.908ms、B63.089/67.812ms，存在明确反证；单列写A121.672/124.890ms、B123.015/121.806ms，PK及非PK读的A有跨进程漂移。原型暂不验收、不推送该优化结论，不能用scatter下降掩盖同步提交退化，也不重复同一ABBA求绿。

下一诊断复用原Logger，在RocksTransactionManager的有写提交内只于DEBUG计Prepare/Commit阶段，日志异常隔离；关闭时不读时钟/格式化，不改ACK/REJECTED/UNKNOWN处理。测试专用commit模式保留autocommit，连续32次同值SQL，批次前后各读一次线程/进程CPU，降低逐调用时钟量化干扰；导出每查询耗时及32条提交事件，日志/核验成本不冒充正常性能。未切到显式BEGIN以免改变自动提交生命周期。实验control仅将新提前证明条件编译关闭，其他Codec/头复用/测试/日志完全相同；单独保存commit_control_image后立即恢复候选条件，再构建比较。原正常ABBA及before_image/final_image身份不改写。阶段Commit包括其原前置错误信息/校验和Native提交，不直接等同物理fsync或IO等待。

## 撤下依据与后续方向

两次commit诊断均完整通过原夹具的值/类型、旧快照、rewrite与重开门，且各有32条COMMITTED、41 mutations/10029B事件。原始run及可复算commit_summary.json留在上述F盘证据根：

| 指标 | control（提前证明关闭） | candidate |
| --- | --- | --- |
| 32次SQL总墙钟 | 2.681秒 | 2.375秒 |
| 批次主线程CPU | 0.859秒 | 1.109秒 |
| 批次进程CPU | 0.969秒 | 1.125秒 |
| Prepare中位 | 46微秒 | 47.5微秒 |
| Commit阶段中位 | 50.795毫秒 | 45.159毫秒 |

该单对诊断的墙钟下降不能消除正常ABBA反证，批次CPU也未证明获益；不将Commit墙钟直接归因为IO。决定撤下提前证明生产分支、专用比较/规范prefix接口、仅服务该原型的头生成重排和测试；完整补丁及源码保存在withdrawn_source_20261216。原已接受的完整重编码后逐字节相同省PUT机制保留。仅保留通用DEBUG提交阶段诊断和现有wide夹具的可选32次autocommit模式，默认关闭。

源码确认VectorScatterWriter<string_t>会调用AddBlobToHeap复制非inline字符串；原DecodeValues<string_t>对未持有解压owner的普通页亦调用WriteValue复制，随后累计合并再散写和编码。因此旧值解码、合并与重新编码仍为活跃方向，不能以散写计数7164→0直接推断总CPU降低。下一步复用原codec/WriteMetrics定位各阶段真实字节、分配与CPU成本，再选择机制。若评估借用旧payload，必须先证明完整验证不减、pin/私有记录owner覆盖使用期、异常不逃逸；当前不新增借用API或改变格式/预算。

## 撤下后集成核验

基于远端b9a1cc84af6（CBO callback只读边界、slot单遍映射及属性移动）合入后，六目标实际87步/191.103秒重建，归档diagnostic_integrated_image。delta_commit_diagnostic_integrated_01的9项/37秒、0skip、冻结通过：32次autocommit诊断及原wide完整值/旧快照/rewrite/reopen、原同值记录省PUT、Native提交/回滚/实际UNKNOWN恢复、提交冲突及两项规划source门。driver精确核验32条CSV及COMMITTED mutation/byte合同，旧50模式×5种writer配置250组一致，两个历史诊断CSV离线通过新增门。delta_commit_diagnostic_shared_sql_01的24项RBO/CBO实际CLI重放冻结通过，含重复输出、CTE、分组/排序及PREPARE；不证明特定候选已选或性能提升。本机core C++测试OFF，Linux未运行，不扩大为整体验收；原P0未决不重复长跑。
