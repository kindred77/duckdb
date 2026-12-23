# 存储合同与复用审计

2026-12-11 用户确认维护输入预算适配建议：每任务 max_input_bytes 默认改为 2 GiB、保持可配置，继续原页流式读取与 IO 限流；原 1 GiB 工作区、128 MiB 元数据批、2 GiB 磁盘输出及前台容量不变。超限按完整 RG 预算选择或明确拒绝，不拆散原子任务、不按输入大小机械放大内存。原待确认输入问题关闭；默认值适配与边界验证继续实施，确认不等于验收。P0/P1 持续推进。

2026-12-11 T5多输入合同：StageCompaction的显式RG列表重载要求既有kRewriteRows，不接受空/重复/不存在或超预算选择；单一表/tablet由接口作用域固定，不引入新模式。所有输入同一原快照预检，按来源独立读Base/Delta/bitmap，在一次原新RG生成过程中跨输入聚合，完整RG仍按同任务L1文件打包，一次发布PK、新来源和全部旧输入退役。原单RGAutomatic的fold/no-op/重写语义保留并共用生产原语；未选active和共享兄弟来源保持，输入顺序不形成外部行序合同。输入owner实际计量从同一工作区扣除，结束后恢复请求额度，未修改原默认或持久格式。原fence/UNKNOWN/旧快照/GC保护全部输入；删除后在其他RG重用的PK不能被旧删除槽清理覆盖。见[当前证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_multi_rg_compaction_checkpoint.json)，自动选择/调度及新RG默认仍待完成。

2026-12-11 T5当前行重写输出合同：原单输入维护入口可产生多个新RG并共享本任务L1文件，完整RG不能跨文件；原生成RG/PK/synopsis阶段保留受工作区约束的最小原行范围和精确编码字节/页计划，原快照回放只写物理Base，逐组校验计划与输出一致，不二次变更PK。输出在RG间按目标/硬上限、任务累计字节及原writer目录容量封口；CanStartRowGroup读取同一原计量，不扩大目录预算或增加格式/身份。计划无保留载荷、无临时RG文件，代价为额外有界读取/编码；旧每新RG强制Finish路径删除。多个输入RG的统一数据合并、输入容量/新RG默认及规模吞吐验收仍待完成；见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_rewrite_file_packing_checkpoint.json)。

2026-12-11 已确认维护磁盘预算接线：CompactionOptions.max_output_bytes默认2GiB，按同一任务全部未发布Base实际文件字节累计；flush、纯搬迁、fold、rewrite及prepare共同执行，继续遵守L0/L1单文件硬上限和完整RG边界。max_write_batch_bytes只约束原RocksDB序列化元数据原子批（默认128MiB），max_workspace_bytes保持原默认1GiB；前台元数据16MiB、私有Base与pending载荷共256MiB不变，前台direct insert不领取维护额度。维护输出不产生新pending载荷，prepare明确载荷额度为0；不再把外置文件字节加进Rocks批。每个新输出文件在创建前复用原env.GetFreeSpace，以该文件硬容量和原写批上限做保守空间预检，prepare再核对实际原子批所需剩余空间；不新增磁盘预留权威，也不以该检查代替T7百分比水位、并发治理或真实ENOSPC/UNKNOWN恢复。原输入128MiB及RG旧默认尚待下一步适配；未以小边界测试冒称2GiB文件规模验收。

2026-12-11 T6自动碎片整理当前切片：原节点维护worker在pending/文件两阶段有界交替，文件阶段先调用原Reclaim(1)，只保留F逻辑object_id续扫、不跨空闲持有snapshot。有效表/节点policy同时满足失效比例和最小失效字节才选完整当前有效RG集合，物理计量/再次manifest核验/搬迁读取共用一个输入上限，选择与writer共同服从请求工作区。超组数/输入/输出/工作区整任务拒绝，不静默搬迁前缀；原base-only fence、不可变文件、UNKNOWN和安全GC保持。纯搬迁不吸收Delta/bitmap，不改RG/ordinal/PK或tablet head。只读只观察，原merge lease和TaskScheduler关闭机制继续。L0累计大小/年龄整理、较大维护文件预算适配及硬背压仍待实现；此处不代表完整T6/T7验收。

2026-12-11 T6物理碎片计量通过：GetBaseFileFragmentation结合认证footer/列目录与同快照逐物理RG定点manifest/F校验，按实际stored区间并集计有效/失效字节，不用RG数量或bitmap比例推算。原reader共享同一目录/页元数据解码，逻辑scope/coverage/范围校验保留，旧重复内联路径已删除；无新持久统计键/格式或预算变更。3RG中仅退役一个2MiB大RG即可超过50%失效，bitmap逻辑删除仍为0物理失效；旧快照/重开、4KiB snapshot、精确输入少1字节、组数/工作区/取消及损坏一致性控制通过。实际依赖闭包构建成功，相邻93项通过；冻结源码/产物一致，全存储323项通过、0跳过、93秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_fragmentation_checkpoint.json)。计量不是载荷健康或安全删除证明，0引用仍走原GC。自动整理、数据重写多RG打包、大文件预算确认及新RG默认、硬背压/恢复和T8/T9继续，P0/P1未完成。

2026-12-11 T6文件/物理RG有界候选发现通过：OpenBaseFileScan复用原F/YHBU2、governed Native iterator/snapshot和64KiB控制租约，object_id续扫，不加载表/RG全目录；OpenBaseFileRowGroups复用认证BaseFileMetadata和原Base IO，点查表存在性及原72字节head，不解码整表schema，只读header/footer/root，不读列目录/页载荷。文件RG是物理候选，可已退役；F可含0引用或待DROP转换，不证明健康/当前映射/可发布/可回收，后续仍须原manifest、维护发布及GC校验。EOF/取消/错误归还，失败粘住，私有overlay拒绝；游标独立保留域、原快照阻止文件回收，EOF后原GC可删除。32文件与单文件根目录均在1KiB snapshot元数据额度下通过，源表整schema解码导致的真实小额度RED已修为点查；损坏F/错key、root checksum、载荷损坏候选不认证、缺文件及工作区拒绝均覆盖。实际公共头host/扩展/program目标闭包构建成功，冻结前后源码/产物一致，相邻85项通过、0跳过、14秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_file_discovery_checkpoint.json)。格式仍catalog22，原预算及既有生产写路径不改；不重复全存储316。自动层级/年龄/碎片选择执行、物理有效范围、数据重写多RG打包、大文件预算确认、新RG默认、硬背压/恢复及T8/T9继续，P0/P1未完成。

2026-12-11 T6文件层级/首次发布时间持久事实通过：原F记录扩为YHBU2，PreparedBaseFile owner携带生成层级，普通/攒批落地L0、原列折叠/行重写/纯搬迁输出L1；首次F的commit_ms复用原PreparedWriteBatch送写盖章，与manifest/引用/收据同一WAL批。共享文件只盖一个时间，部分/全部退役、DROP转换不重置年龄或层级；GetBaseFileState消费同一已提交快照，私有/错namespace/身份或损坏拒绝，未知合法对象无值。Prepare后推进时钟、时钟0在送写前失败且同prepared可校正后重试、部分/全部退役、旧快照/重开、fold来源、两类真实WAL UNKNOWN恢复及codec边界均通过。内部catalog22拒绝旧21并保留，Base2/YHM1v5/pending/原72字节head及所有预算不变；删除临时L0/0缺省适配，不双读回填。实际公共头扩展/host/program目标依赖闭包构建成功，相邻92项通过、0跳过、19秒；冻结源码/产物前后一致，全存储316项通过、0跳过、88秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_file_state_checkpoint.json)。F仅为治理候选，不代替当前table/manifest、旧快照/pin/恢复及安全回收证明，引用数不能推算碎片物理字节。自动层级/年龄/碎片选择、物理有效范围、数据重写多RG打包、大文件预算确认、新RG默认、硬背压/恢复及T8/T9仍开放，整体P0/P1继续。

2026-12-11 T6有界纯搬迁Native入口通过：StageBaseRelocation复用原WriteBaseGroups/BaseSegmentWriter多RG输出和base-only来源替换、F引用及GC证明；同表同tablet已sealed完整外置RG按L1目标/硬上限打包，不吸收Delta/bitmap，不改变原RG/ordinal/PK、原页目录或72字节tablet head。未选中兄弟RG继续使用旧共享文件，pending/不存在/重复/混合来源、输入/工作区/任务额度与初始取消拒绝；并发修改或prepare后取消整任务REJECTED并清私有文件。已有列折叠Base与较新Delta及删除物理槽共存控制通过，原始新Base值与逻辑更新/删除分开验证；真实WAL追加前及durable sync后UNKNOWN重开分别保留旧/新引用，Delta语义与行重写区分。真实运行RED为旧pending-only转发对四种外置搬迁场景返回0而非2。实际公共头相关扩展/host/program目标闭包构建成功，冻结前后源码与产物一致，相邻89项通过、0跳过、18秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_relocation_checkpoint.json)。原128MiB维护输入/写批及256MiB私有预算未扩大，当前仅显式Native入口；自动层级/碎片元数据与选择、数据重写多RG打包、较大RG/文件默认、硬背压/恢复及T8/T9仍未完成。1GiB/2GiB L1与原预算冲突已提出具体维护磁盘输出分额建议待用户确认，不能把未答复当批准；独立有界搬迁不依赖该答复，P0/P1继续。

2026-12-11 T5完整新RG文件切片通过：原row rewrite的物理批改为向同一BaseSegmentWriter连续Append，仅在新RG边界或任务结束Finish，删除旧compaction每批生成部分RG文件分支；原有界读取、bitmap/Delta吸收、原新RG选择/ordinal/PK重定位、synopsis、原子发布/退役和列折叠语义不变。完整新RG超过原文件/私有/任务上限则整任务失败，不能拆到另一个文件，也未扩大任何预算。真实RED为rewrite_batch_rows=2时5行新RG生成3文件而非1；现单RG跨批、多个新RG分别完整封口、硬上限拒绝、旧快照/重开及26/32MiB累计晚失败/取消均通过。未封口writer异常立即清理，晚失败控制验证已处理多个批次的PK字节且0残留，覆盖此前历史“生成私有文件后再rollback清理”的具体形态。实际扩展/测试依赖闭包构建完成，冻结源码/产物前后一致，相邻76项通过、0跳过、15秒，含事务/WAL/共享引用/回收/SQL，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_rewrite_complete_rg_checkpoint.json)。本切片每个完整新RG一个文件仍是中间态，多RG共文件/1GiB输出预算适配及新RG默认尚未完成；T4/T7硬背压/恢复等与T6—T9继续，整体P0/P1未完成。

2026-12-11 T5按页工作集切片通过：删除原整RG rows×all-columns×2048、全部Base bytes×64及Delta累计×64预估；复用ReadPageWorkspaceBound按当前投影/原页、相交Delta的encoded/decoded长度及固定元数据容量准入，Delta用PinnableSlice借用，同快照touched事实跳过无Delta列。临时固定/页租约计入原transaction.reservation.used，后续PK/目录Charge须与活动工作区同时容纳；释放只扣自身临时字节。行重写按有界物理批推进原ordinal/bitmap/PK，原自动折叠和页面膨胀fallback语义保持，资源不足不改选维护模式。真实RED中的64列×8192行在fold64MiB/rewrite128MiB下通过；8192行单原页以257行批在64MiB通过，26/32MiB保留为生成私有文件后的真实晚失败，rollback后文件/内存归还且无持久送写，prepare后取消同样通过。相邻60项通过、0跳过、13秒；实际host/扩展/program闭包构建成功，冻结后全存储305项通过、0跳过、86秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_maintenance_page_workspace_checkpoint.json)。原输入/工作区/批/私有Base默认限额未扩大，RG新默认未启用；T5多RG输出聚合/文件预算适配、T4/T7压力背压、T6—T8及其余P0/P1仍未完成。

2026-12-11 T4生产自动worker切片通过：可写SQL ATTACH接入节点原StorageExtensionInfo owner，原TaskScheduler producer/ASYNC队列承载维护，节点一个唤醒线程、至多一个维护任务；只读不注册。唤醒线程仅协助本producer，threads=1/async_threads=0仍可进展；取原merge lane非阻塞，不新增调度/事务/资源权威。全局pending续扫只保留原逻辑身份，新快照按64候选前缀推进，不在空闲期保留snapshot；原选择/writer处理sealed及按有效配置到期的active，原RG/ordinal/PK/Delta/bitmap不变。注销先取消并等待实际任务，原生送写已开始时等待结果且不提前归还lane；UNKNOWN沿原恢复栅栏停止送写，日志含原事务ID，重开分别恢复pending或已提交Base。69个年轻tablet后到期表、只读/重开、低并发、lane占用取消、内存归还和WAL故障均有控制。正常快进合入远端77f20cf3674（无本次路径交集），重建真实host/扩展/program闭包；相邻75项通过、0跳过、20秒，冻结后全存储303项通过、0跳过、83秒。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_background_checkpoint.json)。T4压力触发/积压背压、T5维护预算/新RG默认、T6—T8及其余P0/P1仍未完成；不把时间worker验收当整个专项完成。

2026-12-11 T4时间触发维护入口通过：StageDueBaseFlush复用原有界选择/writer；sealed立即可落地，active按有效表/节点flush_wait_ms与当前来源min(commit_ms)判断，默认30秒。后续追加/重开不重置，回拨不提前触发，差值比较避免溢出；未到期RG仅推进本轮游标，后台下轮须以新快照重扫，不能永久跳过。原显式sealed-only/强制入口、输入/工作区/取消/发布fence均保留，无新格式。API编译RED及sealed-only转发真实运行2失败后修复；最终相邻61项通过、0跳过、11秒，含Delta/bitmap/PK/旧快照保留、取消与并发追加旧准备拒绝及原事务/WAL/SQL。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_flush_due_checkpoint.json)。自动worker、压力准入及取消关闭恢复仍未完成，T4/T7与P0/P1继续。

2026-12-11 T4待落地提交时间持久化切片通过：复用原PreparedWriteBatch盖章，在Native准入后的原送写回调中取同一Env/SystemClock毫秒值，与COMMIT版本及来源/PK/Delta/bitmap/收据同一原子批发布；时间语义沿用提交版本的送写盖章点。旧来源保留时间，新追加仅给新来源盖章，GetPendingBaseStats按当前已提交来源返回原页字节数/来源数/min时间，私有及不存在范围拒绝。Prepare后推进时钟、追加不重置、旧快照/重开、落地后当前清零均验证；时钟0在Native送写前失败，不消费prepared/不进入UNKNOWN，低层API校正后可再提交。内部catalog20、YHP1v2在页目录后追加u64 BE commit_ms；已提交必须正值，旧19开库前拒绝保留，YHM1v5/Base2/原列页和键不变。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_commit_age_checkpoint.json)。实际头依赖host/扩展/program闭包及最终冻结存储领域294项通过、0跳过、76秒。自动worker仍未启用，下一步消费最老时间并接后台触发/取消关闭恢复；T5—T8与P0/P1继续。

2026-12-11 T4有界维护选择/执行Native入口通过：StageBaseFlush新增按原CompactionOptions的groups/examined/input/after/through/stop选择重载，复用同表同tablet pending cursor及同一writer；默认只选sealed，显式提前落地包括active并封口。选择/写出共用原encoded scope输入、coverage/目录和reader+writer元数据workspace校验；仅容纳完整RG前缀时保留续扫位置，首个RG本身超限明确失败，续扫字段仅由该重载填充。一任务原子发布，独立任务不共文件，PK/RG/ordinal及Delta/bitmap保留。实际公共头/返回结构消费者与host/扩展/program闭包构建成功，最终相邻72项通过、0跳过、19秒；跨表/tablet、输入/examined/through、取消/旧准备拒绝、私有混写、旧快照和提前封口后RG4/ordinal0有控制。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_flush_selection_checkpoint.json)。该入口尚未由自动定时/压力worker调用，T4最老已提交时间/后台生命周期/关闭恢复及T5—T8继续，P0/P1保持活跃。

2026-12-11 T4待落地候选发现前置切片通过：复用PENDING_BASE目录、原Native snapshot/治理iterator和WorkspaceLimit，不取应用载荷值、不遍历整表RG目录；每次返回原table/tablet/RG身份后Seek跳过同RG全部page set/列，状态及64 KiB控制租约不随RG数增长。旧快照跨落地/DROP保持；当前DROP仍原子DeleteRange删除pending；私有overlay拒绝，候选不代替当前manifest/页/发布验证。EOF/取消/错误释放租约，失败重复调用仍失败。实际公共头host/扩展/program闭包构建成功，相邻40项通过、0跳过、12秒；32RG在原1 KiB snapshot元数据额度下流式遍历，domain handle销毁后cursor持有Native生命周期。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_discovery_checkpoint.json)。后台时间/压力触发、实际执行与关闭恢复消费者仍待T4继续，不能据此宣称后台已启用；其余T5—T8/P0/P1保持活跃。

2026-12-11 P0共享事务并发写绑定顺序已修复：在原生pre_bind入口取得原Rocks写lease后再冻结scan/catalog/统计事实，执行阶段才BeginStatement；PREPARE/EXPLAIN/绑定失败只释放规划permit，沿用Native失效策略。预备写EXECUTE通过原回调请求Native重新绑定，不运行时替换来源。普通/预备UPDATE、DELETE、INSERT SELECT、CTE、scalar subquery和冲突MERGE、空表新行与CBO空表预备输入、取消/嵌套拒绝/共享旧读视图均通过。正常合入远端d470679b443并重建实际依赖闭包，最终预定存储领域285项通过、0跳过、74秒，消除上一轮唯一失败；见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_shared_write_admission_checkpoint.json)。没有改变tablet/RG/ordinal、PK/Delta/bitmap、事务或资源权威；临时Native iterator扩展已撤销。T3生产持久攒批/大小批分流已有Windows功能证据，下一优先T4后台时间/压力/关闭恢复落地与T5维护预算适配，再推进T6—T8；RG新默认尚未启用，P0/P1目标持续。

2026-12-11 T3 生产 INSERT 分流已接通：同语句同 tablet 原列页累计不足128 MiB在原Rocks原子域持久pending，达到阈值复用T4完整RG/多RG文件生成；超过原private256 MiB暂存容量前有界生成私有文件，单个原批自身达到128 MiB沿原writer直接生成新RG并封口。RG/ordinal/PK/Delta/bitmap不变，来源替换与退役同批发布，失败无前缀提交；普通metadata16 MiB及组合private256 MiB未扩大。定向19项通过，最终存储领域284项为283通过/1失败/0跳过、74秒；唯一失败为旧producer基线已复现的共享事务并发UPDATE11而非12，保持P0活跃，不能宣称全绿。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_insert_checkpoint.json)。下一切片先修原写gate准入与冻结规划视图顺序；后台触发/背压、维护预算与新RG默认等T4—T8继续，P0/P1未完成。以下“未启动生产INSERT”仅为历史前置阶段。

2026-12-11 T3 私有 pending owner/序列化前置切片通过：BaseEntry 共享不可变原列页数据，复制前由原宿主 StorageReservation 准入，最后 owner 释放归还；私有 reader 直接消费受控页，committed reader 沿用原 Rocks snapshot/Get，共享原 codec/目录/行覆盖校验。内存来源仅报告实际解码工作，不伪报物理 Base IO。BuildPreparedBatch 将载荷与 PK/Delta/bitmap/事务状态同批编码，PrepareCommit 载荷额度扣除原私有外置文件占用，共用原 256 MiB；删除无条件文件 Retain 假设，overlay 副本补计 pending 目录。真实缺页 RED→GREEN；旧向量、重排选择/NULL、后续 UPDATE/DELETE、缺 owner/长度错/载荷超额拒绝、原子发布/重开与源 owner 释放均有控制。最终相邻 71 项通过、0 跳过、14 秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_private_source_checkpoint.json)。测试在原 StageData 元数据中替换未提交来源，未启动生产 INSERT 持久攒批；按语句/tablet 的 128 MiB 路由、后台触发及 T5—T8 继续，P0/P1 未完成。

2026-12-11 Native 新载荷准入切片通过当前 Windows 验证：冻结 PreparedWriteBatch 的精确载荷字节自动传递到原 NativeResources，普通部分仍按原 arena/16 倍/每记录 512 字节占原 128 MiB headroom，载荷保留原 16 倍估算、向同一宿主权威按需非阻塞取得租约，不新增固定预留。WriteLease 覆盖整个提交，原 WBM/gate 保持；host/WBM 拒绝、发布前取消、并发与 owner 生命周期均归还租约。8 MiB 载荷真实提交/同步 WAL 只读重开通过，同尺寸普通批仍拒绝。最终预定相邻 66 项通过、0 跳过、12 秒；并发准入精确 0 的独立进程控制 1 项通过、0 跳过，不与前批相加。真实 RED、两份夹具失败、实际依赖闭包及源码/产物身份见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_native_admission_checkpoint.json)。普通 INSERT 私有 pending owner/大小批分流、后台触发及维护预算适配仍待实施，不能据此声称持久攒批或 P0/P1 完成。

2026-12-11 用户已确认 Native 新增 Base 载荷准入适配建议：普通记录的原准入算法、默认 write_headroom_bytes=128 MiB 及其容量合同保持不变；新增 Base 载荷在同一 NativeResources 内按需扩展准入，继续受既有宿主内存、共享 WBM 和已确认载荷上限约束，不新增固定预留或资源权威。外置私有 Base 与待落地载荷共用原 256 MiB 容量，普通事务默认 16 MiB、大小批路径分界 128 MiB 均保持。本项从待确认转为实施，不以确认代替实现或验收，以下相反等待记录仅为历史。P0/P1 持续推进。

2026-12-11 Base落地Native API已扩展同表同tablet的RG选择span，单RG接口委托相同实现。任务独占输出文件，多个完整RG可共享一个文件和prepared owner；target/hard cap含目录/root/footer，不能跨文件拆RG。新文件开始时读取当前节点默认与原表覆盖，现有writer保留其捕获配置；无额外配置缓存/锁/版本。原未压缩页几何用于安全放入上界，需要时同codec按块预览实际编码字节；原目录编码为唯一元数据尺寸来源，无整RG内存/临时文件spool。任务内所有引用/封口/来源退役仍由原事务一起发布，其他任务不追加本文件。原目录/page/行位置、PK/Delta/bitmap及旧快照语义保持；后台触发/生产攒批等继续，数值默认未改变。

2026-12-11 原始Base落地Native API：StageBaseFlush作为原维护事务中的单RG操作，只复制Base层完整原页，不吸收Delta/bitmap或改PK；维护私有视图和stats仍消费原更新/删除。输出按原page set边界追加，manifest可以用整RG文件范围覆盖多个完整原页，逐原页验证目录/长度/新覆盖关系，不能覆盖半个原页或改变行位置。完整同步后按原提交批切换并退役pending范围，同时封口RG/清active槽；原并发fence、UNKNOWN、旧快照与回收证明保持。该标记是事务内状态，不新增持久格式版本；后台调度、多RG装文件及生产INSERT仍待完成。

2026-12-11 待落地来源读取/维护格式切片：当前内部 catalog 标记 v19、RG manifest YHM1 v5。每项在原长度前增加 source kind（0 外置文件、1 待落地载荷）；外置引用编码保持，待落地描述 YHP1 v1 含 catalog/table/object/schema 及列 ID/物理列序/原 page ordinal/完整页字节目录。单项来源互斥，不把待落地数据伪装成 BaseFileRef，不占文件 pin/F 引用；原 RG/ordinal/发布顺序不变。PENDING_BASE namespace（10）沿原 catalog/table/tablet，再接 group/object/column；载荷复用原 64 字节列页封装和 Native 列页 codec，读持有原 Rocks snapshot，吸收/DROP 随同原提交批删除当前来源范围，旧快照由原 MVCC 保留历史值。BaseFiles 只返回实际外置文件。未知/旧内部目录拒绝且保持原文件；当前先接通真实读取/维护消费者，普通 INSERT 分流与后台聚合仍在实施，不能据此声称持久攒批已启用。

2026-12-11 T1 节点配置入口：`SET GLOBAL rocksdb_base_policy = MAP {'base_l0_target_bytes':268435456, 'base_l0_max_bytes':536870912}` 复用 Native ExtensionOption/GlobalUserSettings；普通 SET/RESET 默认 GLOBAL，SESSION 不支持。类型为 MAP(VARCHAR, UBIGINT)，沿用 Native 设置类型转换；键复用下方同一 10 项注册表、大小写不敏感，未知键、大小写重复、NULL、非法值/组合整组拒绝。每次 SET 替换整个 map，未指定项恢复已确认默认值；RESET GLOBAL 恢复空覆盖。这是节点运行时设置，不写入表/tablet 或另建持久节点配置库，表级覆盖仍持久在 YHT1 v2。

SQL attach 的动态来源只引用 DBConfig，不引用创建连接；每次新文件生成及表策略校验读取一个完整全局 Value，再应用表覆盖，已挂载数据库和其他连接随之生效。无额外全局配置副本/缓存/锁/版本协议；Native 独立 domain 没有来源时继续用 StorageOptions.base_storage。BaseStorageDefaults 返回当前解析后的节点默认值；读取旧文件不套用后来生成策略，现有预算和 L0/L1 硬上限仍叠加，原磁盘格式不变。DB/节点生命周期须覆盖 domain，外部提供的运行时来源须线程安全。来源一致性、创建连接销毁、跨客户端、动态 L1 fold/rewrite、真实 MySQL DuckDbSession 双客户端控制及相邻验证见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_node_policy_checkpoint.json)；不据此宣称 TCP、分布式或 T3—T8 完成。

2026-12-11 T1 SQL 表配置入口：Rocks catalog 接通原 CREATE TABLE WITH、ALTER TABLE SET/RESET 回调，不改 Native 语法。选项名为 `base_l0_target_bytes`、`base_l0_max_bytes`、`base_l1_target_bytes`、`base_l1_max_bytes`、`base_flush_wait_ms`、`base_l0_merge_wait_ms`、`base_l0_merge_min_bytes`、`base_fragmentation_percent`、`base_fragmentation_min_bytes`、`base_max_files`，与原 10 个 presence bit/成员共用 constexpr 注册表，名称不区分大小写。表达式复用 Native ConstantBinder/EvaluateScalar，只接收非 NULL 整数，组合约束仍由原策略解析校验；SET 只更新指定项，RESET 删除指定覆盖并恢复继承，未知项或非法组合整体拒绝。

表覆盖仍只持久在原物理 YHT1 v2；SQL CreateInfo 的持久副本不保存配置表达式，重开及 catalog 加载不重新求值。RocksTableEntry::GetInfo 按其已捕获的物理覆盖生成 WITH；配置修改在原事务发布并刷新 read view/current entry cache，旧 entry owner 由同事务按原 EntryBudget 保留，旧绑定和已返回 metadata 不被修改/提前释放。无新格式或版本协议，不支持无关 ALTER/CTAS/partition/sort 功能。实际 INSERT 硬上限、回滚/多选项失败、prepared query、只读、重开、SQL/Native 同一物理权威和旧 entry 稳定见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_policy_sql_checkpoint.json)。节点 SQL/server 设置入口及后续触发/攒批仍活跃。

T1 Base 配置持久合同：StorageOptions.base_storage 为节点默认，StorageTableDefinition.base_storage 按字段可选覆盖，未覆盖字段在生成文件时继承节点默认，不写入 tablet head；默认数值沿用已确认方案。StorageTransaction::SetBaseStoragePolicy 复用原表元数据事务、可见性、回滚和 table fence，空覆盖恢复继承；不修改已发布 Base 或原 RG 持久策略。普通 INSERT 新文件按 L0 硬上限，rewrite/fold 输出按 L1 硬上限，同时保留原 private Base、批次及 reader/writer 资源上限。读取旧文件不套用后来生成策略，无法容纳完整合法单元时写入明确失败且原数据保留。

内部 catalog.identity 版本 18；YHT1 表记录版本 2 保留原固定字段和 schema/commit 盖章偏移，在原列/tablet 列表后追加 u16 BE presence mask，bit 0—9 依次为 L0 target/max、L1 target/max、flush_wait_ms、l0_merge_wait_ms、l0_merge_min_bytes、fragmentation_percent、fragmentation_min_bytes、max_files；仅对置位字段依序写 u64 BE 值。max_files=0 的显式覆盖与缺失继承不同，未知 bit/版本、截断/尾随、非法值和不一致大小拒绝；新增解码对象计入原元数据准入。旧开发目录在 native open 前拒绝并保留，不回填或双读旧格式。该切片仅完成 Native 配置 API/存储和硬上限消费；SQL/server 配置入口、目标大小封口、时间/整理/文件数触发随后续任务接入，不冒充后台攒批或 P0/P1 完成。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_policy_checkpoint.json)。

2026-12-10 用户已确认此前三项建议：新增文件/落地配置采用节点默认、表覆盖、tablet 沿用所属表，节点背压保持节点统一控制；同语句同 tablet 未压缩用户列页字节（含页头）达到 128 MiB 时大批直落 Base，否则持久攒批，两路共用原事务/RG/ordinal 规则；GC 采用目标文件的持久引用、退役、快照水位、pin、完整身份作有界安全证明，不逐候选全表检查，无关文件损坏仍由读取及恢复检查报告。三项不再待确认，继续推进 P0/P1；未决的新设计仍须先提出。

T2 共享文件引用状态：内部 `catalog.identity` 标记升至 `YHC1`、u16 BE 版本 17、u64 BE CatalogId；必需记录不能在旧开发目录上静默回填，旧/未知标记在 native open 前拒绝并保留文件。CATALOG namespace 中 `F + u64 BE ObjectId` 保存 `YHBU`、u16 BE 版本 1、u64 BE tablet、u64 BE manifest 引用数、u32 BE BaseFileRef 长度及原编码。完整文件身份和 tablet 必须一致，计数按 manifest 项而非不同 RG 数量维护；同一文件多个列范围/引用均单独计数。正数表示仍有当前引用，零仅用于等待安全回收的退役文件；保留最大整数拒绝，缺失/损坏/下溢拒绝发布或回收，零引用文件不能重新发布。新私有 prepared 文件才允许创建记录，普通引用变更使用原快照计数并依赖既有 table/manifest fence 拒绝过期准备，无新锁或版本协议。

manifest 新增/覆盖/整 RG 退役及分批 DROP 的引用增减，在既有 WriteBatch 内与引用切换一起持久发布；每个文件净计数未变化时不重复写记录。只有最后一个当前引用离开才写原 `R` 退役队列，commit 使用原盖章或已持久 DROP 版本。GC 要求持久计数为零，受快照水位、文件 pin、完整身份/物理校验及相关表/目标 scope 定点检查约束；文件删除及目录同步后同批清理 `R` 与 `F`。按用户已确认范围删除全表扫描，无关当前文件/manifest 损坏由读取及恢复检查报告；目标 scope 当前引用（即使伪造零计数）、坏身份/版本/manifest 仍拒绝回收。此切片不代表生产写入/后台落地/compaction 已完成多 RG 输出。

T1 文件元数据复用：BaseSegmentReader::Metadata 返回已校验的不可变文件 owner，可为不同 RG scope/投影构造独立 reader；原构造入口也使用同一校验实现。文件句柄、根目录与目录范围共享，页目录/解码缓存/指标仍按 scope 独立，不新增全局缓存。文件元数据保留准入计一次，首个文件+scope 总准入不超过原 max_metadata_bytes，后续 scope 使用剩余有界工作区；文件 root IO 只计实际读取方，复用方仅计自己读取的列目录。filesystem/DB 生命周期必须覆盖全部元数据 owner；owner 不能代替 snapshot/file pin 或持久回收证明。见[切片证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_shared_metadata_checkpoint.json)。

T1 文件模块当前实现：Base v2 既有 RG/列/物理类型及目录摘要字段支持多 RG；writer 显式 StartRowGroup 封口旧组，每 RG/列聚合目录，在封口时写出并释放页元数据，后续 RG 页可与既有目录交错。reader 校验全文件目录范围互不重叠，以及选中页与任意目录均不重叠，只读取目标 RG/投影目录；文件身份、目录/page 校验、原逻辑页长度证明及资源准入继续沿用。该模块能力不代表生产 INSERT/compaction 已切换多 RG 装文件或共享文件回收；见[规模切片](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_directory_scale_checkpoint.json)。

2026-12-10 最终 review 及碎片/落地/背压阈值已确认，完整数值与行为以[方案](storage_base_compaction.md)为准，覆盖下方相反历史描述。RG 524,288 行/128 MiB 是原整批追加封口阈值，保留空组接收完整合法超阈值批后封口，字节含原用户列页头；文件大小仍为严格硬上限。提前落地同时封口 RG；大批保留直落 Base；独立 compaction 任务不共享输出文件；原 schema 转换和并发机制保持，无既定安全转换就拒绝合并。配置作用域和 128 MiB 大小批分界已按上方最新确认确定，继续实现；新未决设计仍先提出。

2026-12-10 用户确认新默认大小：RG 上限 524,288 行/128 MiB 未压缩逻辑载荷，任一先到封口；L0 目标 256 MiB、硬上限 512 MiB；L1 目标 1 GiB、硬上限 2 GiB。文件大小为含目录/校验/footer 的编码后物理字节，完整 RG 不跨文件，文件数默认不限；均可配置，Delta 4096 行范围不随 RG 扩大。详见[完整方案](storage_base_compaction.md)第 1 节，替代原默认 65,536 行/64 MiB 的目标合同；现有代码/维护预算尚未适配验收，本次仅更新文档。

2026-12-10 最新目标设计见[Base 两层文件、RG 合并与持久攒批](storage_base_compaction.md)，尚未实现验收。L0/L1 多 RG 文件允许部分 RG 退役；RG 数据合并生成新 RG/原子更新 PK，文件纯搬迁保留 RG/ordinal/PK；按引用、快照与恢复安全边界回收。未落 Base 的已提交载荷允许与 PK/Delta/bitmap/事务状态暂存现有 RocksDB 原子域，长期 Base 仍为外置不可变文件。下方历史中“Base 载荷不进入 DB”、强制先落 Base 才提交及单 RG/单列维护等相反描述，不再作为目标合同；实际代码差距按完整方案第 7 节继续跟踪。

原staged源冻结输入合同：候选生成与Bind共用同一列/schema及调用证明；完整物理输入类型复用绑定entry的catalog列类型，EMPTY虚拟列必须声明BOOLEAN，平面/非行目标及无额外实参限制一致。Bind不得接受捕获后的positional/named实参或输入类型变更，拒绝时不安装staged数据；恢复原输入后仍可使用原冻结程序。先保持原容量门及已捕获列/投影/returned_types比较，再作逐列校验，不新增类型权威或输入缓存。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_original_staged_identity_checkpoint.json)。该局部检查不代表完整规划facts归档或C4关闭。

原列统计存储API：StorageDomain::Analyze显式调用现有游标扫描，不在规划时自动分析；原128MiB请求、65536固定+每列8192和默认65536字节NDV arena先准入，scan使用余量。精确NDV耗尽变未知，NaN和正负零归一，长字符串使完整端点失效；返回标量独立持owner。单条原统计envelope经writer gate核对source sequence后发布，原snapshot=source+1及revision新鲜度保留；当前共享DB任何介入写入导致冲突、其他后续写入导致未知，私有overlay不复用发布值，旧snapshot保留原结果。Native schema digest按已有物理column_id/type/PK/nullability映射，仍使用原校验和endpoint page codec。Native列统计消费、SQL分析和完整并发/发布故障验收继续，见[API证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_original_analyzed_statistics_checkpoint.json)。

原摘要解码scratch默认复用：ColumnScanCursor持有Native DataChunk与固定1024字节解码字节缓冲，字符串复用Native arena，容量受原16KiB摘要workspace准入覆盖。原进程开关YIHUDB_ROCKS_SYNOPSIS_DECODE_SCRATCH仅精确0关闭，启动后固定；关闭及未提供scratch的调用继续owned解码。两路共享原page codec校验/typed writer，owned输出完整成功后才发布；返回ColumnSynopsis的Value不借用scratch，后续复用、类型切换、失败或销毁不改变旧摘要。未新增持久格式、参数、缓存或预算权威；计数仅证明Allocator工作减少，不宣称SQL计时收益。当前Windows相邻38项、关闭控制7项及远端合入后10项分别通过，完整C4依赖/规划facts归档与其他纠正仍开放；见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_original_synopsis_scratch_checkpoint.json)。

原零final合同：消费方不需要数据列时仍保留精确过滤及行基数，不能把Native空projection_map的identity当作已裁剪。LogicalFilter::project_none显式区分零输出，且与非空projection_map互斥；只在既有可选列需求候选中启用，普通Native准备及合法候选保留。零需求来自列引用分析，计数、常量投影等同族消费者共享，不识别聚合函数名。Native snapshot复制、Memo等价/输入映射、fragment布局复制、子查询layout缓存及生成序列化保留零输出状态。ColumnBindingRewrite的子节点重写不得将零输出空映射冻结成identity；有/无绑定替换图均跳过这份不存在的输出投影，完整谓词绑定仍按原路径替换。所选staged源通过原Get工厂生成后按已冻结空类型集配置物理输出；原输入、完整早期谓词和owner不变，初始化复用现有零输出路径，ReadSelected输出零物理列及真实行数，late Base/Delta字节均为零。完整原候选资格/依赖与持久跨进程源计划归档仍须继续审计，本条不构成C4关闭。见[零最终列证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_original_staged_zero_checkpoint.json)。

原Filter最终列需求：完整谓词所用列属于early输入，消费方要求的列才属于final输出。NativeFilterRules在既有有界fragment/候选发射路径复用ColumnLifetimeAnalyzer产生可选需求候选，保留普通Filter、源过滤下推及Full，遵守COLUMN_LIFETIME开关。所选memo孩子槽将Filter输出映射为源输入位置，同一最终列集合用于工作量、冻结校验及物理构造；冻结校验含顺序、重复、来源和类型，EMPTY载体只允许BOOLEAN且不计物理final列。完成原Native类型/列绑定后，经既有CreatePlan(LogicalGet)直接生成紧凑物理源，不伪造过滤私有列。参数及完整早期输入继续按上段合同捕获。显式虚拟载体及上述自动零需求候选均已有证据；完整归档/重放及其余C4审计保持待办。见[本切片证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_original_staged_output_checkpoint.json)。

原完整Filter/Get staged合同：完整AND逐分量只有一个本扫描物理列，复用Native安全/一致性求值条件；任意跨列分量不因估计值而获得资格。Native候选通过filter_scan_input请求一个普通直接TABLE_SCAN，所有权/列映射按所选memo孩子归一化，再在实际重建图验证完整谓词，移除已消费表达式，保持Native投影。源ColumnSegment过滤后，由ExpressionExecutor在早期选中行上算完整残余，组合选择向量后提交原ordinal及token；空选择继续消耗token。参数值捕获为类型一致的常量，列表/嵌套值/字符串和AST计入现有绑定上限及宿主租约，Copy共享不可变owner，执行可变副本另记；重放前改值或结构拒绝。自动存储谓词继续复用现有编译器，显式空/已捕获决策不重推导，同一捕获决策用于成本和执行。FILTER_SCAN只在融合父节点计一次完整原页/chunk工作，逻辑孩子提供性质/统计和内存证明，不再叠其普通IO/CPU；原Full保持合法候选。此为当前H=1 Native执行证据，完整最终列需求和持久/跨进程归档、codec及全消费审计继续，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_original_staged_filter_checkpoint.json)。

Native源模式候选沿用原Full/early-late竞争：TableFunction可选get_staged_scan与get_scan_work共用规划期事实state，函数无回调或源无完整列filter时保留原模板集；H=1下已有完整Native列filter的LogicalGet可返回不可变TableScanPlan，缺事实保持普通候选。源程序经现有Native recipe/extractor/builder传递，构造物理图前逐项校验绑定view/物理列/类型/投影/filter AST，安装捕获的mode及batch行数，初始化和输出容量须匹配，不在执行期重选。early及late原页/chunk模型共享同一有界事实，固定Delta缺失探测同样计价，late不按匹配率缩IO；selection_rows及candidate_batches仅增加现有Native CPU相对工作，不搬旧复制常数。Native引用供数无旧适配器复制收益，原工作量可合法选Full。测试侧零工作量对照只证明CBO选择→冻结→构造→真实供数，不是生产统计或性能证据。该候选目前覆盖列filter已在源内的完整谓词；直接Filter/Get的完整多列残余、尚未捕获值的参数/嵌套常量owner以及融合源工作只计一次、完整计划归档继续迁移。现有动态/多列hint或未知捕获保持Full，不伪报SQL不支持。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_original_staged_plan_checkpoint.json)。

原SQL源ScanReadMode保留Full和EarlySelectionLate：默认GetScanFunction绑定Full，显式模式重载在绑定时捕获；Copy/Equals及compiled谓词替换保留mode/view/策略。初始化从Native完整列过滤状态收集并重映射early物理列，late去重物理列经最终投影恢复顺序、重复和零列基数；运行期按已绑定模式调用Next或NextCandidates/ReadSelected，不自行重选。空选择消费token后继续扫描，已返回向量独立持owner；EOF重置、失败/取消终止、错误初始化lease拒绝。额外投影/ordinal选择缓冲经现有StorageReservation及原workspace上限准入。阶段指标来自真实游标，Native引用供数不报复制工作，profile关闭不制造零值。显式staged缺完整Native evaluator拒绝；当前行目标适配仍仅Full。此执行切片尚不开放自动CBO staged资格；其完整多列残余/依赖/冻结计划/成本竞争继续迁移，现有成本回调对staged保留unknown，禁止当Full计价。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_original_staged_source_checkpoint.json)。

Full规划工作量沿用原CTabletScanCost的普通扫描子集：从同一绑定view完整采集Base/Delta/visible/synopsis布局，验证共同page-set，固定chunk缺失键探测也计入，不按谓词匹配率缩小IO。无删除按原模型计两遍读取，有删除只计必需预检的一遍下界；逻辑编码字节是相对工作代理，不是外置Base设备IO实测或统一上界。通过TableFunction可选get_scan_work交给现有NativePhysicalCandidateProvider/NativeCostModel；缺事实保持原合法SCAN估计，不改变候选资格。仅H=1；无回调的普通Native源保持既有估计。输入和索引按原16MiB/65536条事实及128MiB请求workspace有界，64组覆盖全源；缓存归单次CBO provider，按entry/捕获view/策略复用并在规划结束释放，不挂执行绑定。容量保守unknown，损坏/IO/取消传播；未捕获完整谓词决定的automatic源不擅自重推导。early/late候选、依赖、计划捕获和成本竞争继续迁移，Full切片不构成C4完成。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_original_full_scan_work_checkpoint.json)。


## Base 文件层级与首次发布时间

内部 catalog22，沿用原 `CATALOG + F + object_id` 文件引用键；YHBU2 value 为 magic/version(6)、tablet(u64 BE)、引用数(u64 BE)、level(u8：0=L0，1=L1)、首次发布 commit_ms(u64 BE)、引用编码长度(u32 BE)及原 BaseFileRef。总长为35字节加引用编码；未知层级、0/超过INT64_MAX的已提交时间、旧版本及长度/身份不匹配均拒绝。Base2文件、YHM1v5 manifest、原72字节tablet head及pending格式不变；catalog21在Native开库前拒绝并保留目录，不猜值或回填。

普通/持久攒批落地输出为L0，原列折叠、行重写和纯搬迁的维护输出为L1。层级从原PreparedBaseFile owner带入首次F发布，不作为文件名、目录、文件mtime或reader推断属性。首次发布时间与manifest、F引用、事务收据在同一原WAL批中，沿COMMIT盖章的原送写前回调取Env毫秒值；不是Stage/Prepare或ACK时间。共享文件只发布一个F时间；部分/全部退役及DROP队列转换保留该时间和层级，不能重置小文件整理年龄。

StorageSnapshot::GetBaseFileState读取同一已提交快照中的F，返回原引用、tablet、引用数、层级与首次发布时间；私有overlay拒绝，未知合法对象无值，错namespace/身份或损坏拒绝。F是治理候选事实，不替代当前table/manifest验证和安全删除证明；DROP可尚未完成引用队列转换，引用数为0也不代表旧快照/pin/恢复不再需要文件。物理有效/失效字节不能由引用数、行数或bitmap删除比例推算；有效范围计量与自动选择仍按T6继续。

## 当前纠正合同（2026-12-09，覆盖下方历史实现）

可选source统计只从绑定view观察原GetStats可见槽：全源64组、16MiB输入，空tablet探测至多64次；有has_more、预算耗尽或无法完整观察时未知，不发布部分计数或用next_row_id替代。完整值通过现有TableFunction.cardinality提供estimated cardinality，has_max_cardinality=false，不授权SQL count常量答案；该观察不读Base数据或Delta/synopsis布局。按绑定惰性捕获一次完整值或unknown，Copy及predicate替换共享同一owner/预留；容量恢复后须新绑定才重新观察，损坏和取消不缓存为未知。统计容量/准入拒绝复用Native OUT_OF_MEMORY分类，可选观察仅对该类/分配失败保持unknown；参数、坏元数据、IO和取消传播，不按错误文本吞异常。GetStats首组输入及容器容量不再误报普通InvalidInput，续传仍撤回整个超限组。此入口不构成完整模式IO成本事实，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_original_source_statistics_checkpoint.json)。

原扫描read view随绑定捕获：GetScanFunction取既有RocksStatementState::ReadView，RocksScanBind持有该不可变StorageSnapshot；Copy及compiled谓词替换共享owner、Equals包含本地view身份，Initialize只读绑定view，不重新获取当前事务overlay。后续已完成命令、rollback和DROP不能改变仍持有的绑定/输出所见数据；原snapshot及private Base/Delta/bitmap owner承担准入和文件寿命，不另造snapshot。普通SQL数据相关EXECUTE仍每次重绑，捕获该次view；这里不改变Native prepared cache或事务合同。该本地shared owner只用于运行期身份，不序列化指针或冒充全局MVCC；规划统计/模式成本须从同一捕获view派生，后续接线仍活跃。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_original_bound_view_checkpoint.json)。

原storage_predicates捕获保留三态：无值允许按运行时完整谓词推导，显式空表示规划已知不能完整简单表示并禁止再次推导，非空保存原物理列/操作/精确typed Value。规划复用pushdown_complex_filter观察逻辑原合取及既有源内过滤，不移除Native表达式；Copy共享不可变owner及一次宿主预留，Equals包含状态和值（含NaN）。原128MiB默认绑定workspace限制保留，字符串容量/向量及增长重叠通过现有StorageReservation计费。运行期完整表示成功可用完整谓词；有非简单hint时退回已编译安全原子集，非空捕获缺完整Native evaluator则拒绝。源内通用单列表达式能力接既有pushdown_expression及ColumnSegment/ExpressionExecutor，核心单列、volatile/throw资格保持，不实现另一套求值器。此合同不构成扫描模式/成本选择完成，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_original_compiled_predicates_checkpoint.json)。

原SQL过滤策略YIHUDB_ROCKS_SQL_PRUNING：进程环境开关，仅精确字符串0关闭，未设置、空串和其他值均启用。在GetScanFunction绑定阶段捕获为不可变storage_filtering，Copy保留、Equals比较；同一次绑定的初始化/执行不重读。关闭时不构造存储predicate、不启用摘要剪枝，Native残余过滤仍完整执行。此策略不决定Full/early-late候选与成本。Windows用进程环境读取兼容loadable模块，POSIX保持getenv；不存在值回退到启用，无新增会话设置。宿主原RequireRebindOfDataDependentPrepares每次EXECUTE重新绑定，因此捕获该次新值；不保证最初PREPARE值跨重绑保留。真实复制绑定与默认/CBO重绑行为见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_original_scan_policy_checkpoint.json)。

按[专项主文档](主跟踪文档.md)迁移冻结原实现，禁止擅自更改设计。INSERT只追加Base，删除InsertStorage双路线；Delta只保存用户列更新，不再存列0生命周期。group/ordinal不复用，行可见性由原DeleteBitmap及同一snapshot/private overlay决定；删除后重插使用新位置，已删除位置不重新绑定。

已删除RowIncarnation、creation transaction/ordinal、每行operation序号及其Base/Delta/扫描/维护载荷。持久PK值及私有PK索引恢复原8字节LE32 group/ordinal定位，删除重复catalog/table/tablet/PK载荷；普通列UPDATE不重写PK索引。读取时从索引key所属查询命名空间重建临时目标，并验证group范围及原bitmap。当前SQL目标适配仍暂存catalog/table/PK和定位，primitive合同为v5；RowIdentity及SQL临时重复PK目标继续按C3/C7纠正，不将其当作用户批准的原设计。下方S1逻辑incarnation合同及列0载荷格式已失效。

BIGINT PK恢复原符号位翻转的8字节BE，字符串PK为原字节（含空串/NUL），最多1024字节；类型由schema决定，删除类型tag、转义及终止符。键准备先检查原长度及现有事务/元数据预算，再编码/复制；删除失去Delta消费者的max_record_bytes配置，不引入替代外层限额。原二进制SQL列/键类型映射仍待纠正。

Delta值恢复原格式6：32字节LE头（magic 0x59484433、format、group、schema列序号、chunk、位置字节数、列页字节数、delta_page_rows），随后原portable位置集和64字节原列页头/未压缩载荷。位置是group内绝对ordinal；NULL位图为1表示NULL，列类型/offset布局复用原规则，经现有Vector注册表适配。完整记录必须满足tablet持久page_max_bytes；private同一group/column/chunk累计合并为一页，冻结视图保留旧不可变页。持久与私有索引都使用固定BE32 group/schema列序号/chunk键（已批准catalog/table/tablet命名空间前缀保留），首次私有修改加载snapshot中的累计页；提交覆盖同一key，旧snapshot由原生Rocks版本保留。删除Delta的commit/statement/piece字段和stamp；读一次固定Get或不可变overlay，不再遍历历史键。

原InspectColumnDeltaEnvelope恢复为借用式元数据观察：验证身份、32字节头、非零位置/值长度、完整封装长度及chunk覆盖域，不解码位置集或值。完整DecodeDeltaRecord共用封装检查并继续验证page_max_bytes、64字节列页下限、位置及值；观察成功不能证明单元格有效或授权剪枝。此入口是原有界统计/布局采集的前置，原有界GetStats已接入，见下述统计合同；规划消费者继续迁移。

原有界GetStats恢复独立元数据观察：max_groups/input/workspace及after/through按原整组续传，超限组不贡献计数、布局或continuation。row_count/page_count是物理槽与page-set；可见槽由可选delete bitmap合并采集，不能冒充谓词匹配、NDV或SQL count(*)。Base布局是原逻辑页字节/物理schema序号，Delta布局是已存chunk的完整覆盖域与编码长度，空布局不表示零缺失键探测；synopsis未知/dirty没有已知值范围。所有布局共享不可变已准入owner，字符串保留容量计入同一租约。使用真实tablet publication_revision；synopsis snapshot_sequence仅为本地副本token。input_bytes计已接受Native key/value（含命名空间前缀），不是物理IO上限。枚举不读Base数据，也不填充SnapshotCore长期group/manifest缓存；私有overlay、fold/retired组与同一读取视图一致。Full SQL profiler已有消费入口；原CBO模式/计划成本及early-late SQL消费者继续迁移。

Full SQL profiler沿用原rocks_scan.total.*、native.*和read_mode名称，使用原OperatorMetrics累计CounterSnapshot：同来源取max、不同来源求和，重复/乱序/部分刷新不重复累加，溢出先验后才改数值，普通extra_info覆盖不丢累计计数。profile关闭时不输出未测零值；开启后保留活动cursor及已完成tablet的真实累计工作，EOF/失败关闭cursor但保留纯值，失败不恢复。EOF先Reset输出再置0行，消费者已保留的向量由各自owner继续保护。当前Native Full引用向量，无旧中立批次到Native的复制，scan_rows_copied如实为0；native filter_input/selected/output是Native阶段实际行数，不能替代storage返回/查询结果或设备IO。early-late SQL指标随原捕获扫描模式/CBO消费者继续迁移。

物理schema恢复第0列为PK的原约束；直接存储Create/Encode/Decode拒绝非规范顺序。SQL catalog在约束解析完后稳定移动PK到首项，其他列相对顺序不变，逻辑column ID及DuckDB CreateTableInfo保持SQL顺序；Base与Delta使用同一映射。Delta键禁止物理列0，读和维护跳过PK Delta探测。中间/末尾SQL PK、PK更改、普通更新、冲突更新、CBO及重开均有真实消费者证据；原维护列折叠/行重写及目录重算的当前切片见下段；完整调度及tablet head恢复仍待完成。

维护沿用现有table write_version及manifest generation校验，拒绝准备后输入被用户写入改变的提交；这是原Compact writer串行区在已批准两阶段事务中的必要适配。删除covered_input_version及对应manifest/读/退休分支，manifest为v4；原tablet head/revision字段及粒度仍属C7审计。历史页defer开关、延迟覆盖owner及专属指标已删除，固定累计页仍验证部分覆盖、NULL、旧snapshot、冻结私有视图和读分配释放。

Base保留已批准的外置文件容器，移除生命周期列；零用户列投影仍验证文件身份/元数据，行数从group范围及bitmap得到。实际Base writer/reader和维护使用tablet持久页参数，为原64字节逻辑页头预留空间，重开时运行参数不能覆盖创建时持久值。原group目录格式6及行数/字节双阈值继续使用；列折叠重算各原page_set目录字节及group.bytes；投影读取在解码前按同一snapshot/private发布次序验证当前Base覆盖与原页目录；外置物理分页的decoded_length消除重复位图/字符串offset开销，再加原64字节页头，必须等于当前page_bytes且行边界一致。零列投影验证原PK页元数据，不解码隐藏PK；完整Delta覆盖不能代替缺失Base。维护在采用group.bytes估算前验证全部当前Base列元数据。该必要外置容器适配不新增持久目录或格式；物理payload的checksum/编码检查仍由原reader执行。

共享PK解析恢复原LookupRowLocations/MultiGet及ResolveRows的按group批量ProbeVisible。INSERT对完整批去重并按tablets检查唯一性；UPDATE/DELETE在按写入group分段前校验完整列类型/NULL/形状、目标去重及可见位置/归属，并解析完整键批；任一后段schema约束、缺失/失效目标或重复目标无效，不生成前组私有写集。共享列验证主体沿用现有schema/Vector入口，不新增平行类型规则。pending覆盖finished，再覆盖native snapshot；命中的私有定位同样校验group边界及native/finished/pending bitmap，删除旧逐行Get和私有命中直接返回路径。单键适配继续返回当前临时RowTarget，维护重写复用同一原生批量定位/解码，持久值仍为原8字节；Raw MultiGet返回的密集定位按原探针位置映射，缺失和不可见标为空。原LookupColumns存储主体已按group/page组织探针，保留输入顺序/重复/缺失过滤与positions，输出PK首列及按请求顺序的非PK projection；空projection取全部非PK列。共享ResolveRows已决定同一不可变视图的可见性，选中页不重复读取bitmap。外置Base按物理页一次校验/解码后选择散射，Delta复用同一ReadData解码/散射主体。ReadRequestOptions沿用原128MiB/stop_token，返回DataChunk及其元数据owner在移动/回滚/源视图释放后仍有效；组/页临时charge在最终聚集后释放。投影使用现有逻辑column ID映射，DataChunk采用原生移动所有权，不引入持久字段。冻结原SQL适配器通过扫描游标消费，不含LookupColumns主键访问候选；按原扫描合同在C4/C6继续迁移，不将新增SQL索引访问作为纠偏任务。临时重复PK目标继续归C7。

SQL Full扫描恢复原filter_prune/projection_ids合同：输入投影覆盖输出列与私有过滤列，原生TableFilterState在输入坐标上筛选，之后按规划给定的输出投影返回，保留顺序与重复。空projection_ids通常表示输入全列；实际物理源输出类型为空时，返回真正零列批次并保持可见/过滤后基数。零匹配批次继续扫描，行目标和普通列一起按相同选择返回；返回向量独立保留底层owner。删除旧按输入列直接输出/在输出坐标上过滤路径，使用既有DuckDB投影及过滤能力。该切片保持Full读取，不据此宣称原候选token、late列读取、synopsis或扫描模式成本竞争已完成。

原ColumnScanCursor控制协议接入StorageSnapshot：普通Next与NextCandidates/ReadSelected互斥，单个pending token以本地随机16字节authority、sequence、group/page归属校验，选择必须是当前可见候选的严格递增子集。空选择在late准入/IO前消费token；取消、解码失败和协议错误均使该cursor终止，已返回的buffer/ordinal owner独立保留。早期已读列按选择复用，缺失late列走共享ReadData，不重读已决定的bitmap；Native行目标保留现有临时适配。游标按原逻辑页边界和namespace Seek/private overlay遍历，SQL Full已删除其重复group列表/范围重试，使用同一Next。

原workspace_limit.h保留原子非阻塞子限额/owner算法并接既有宿主admission；128MiB默认、4096批上限及已准入内部4096读取生效，SQL仍服从原生输出容量。原lookup页估算与读取metadata行宽单处复用；保留结果经原生Vector auxiliary owner带走租约，owner仅保留charge/metadata，不形成DataChunk自环。完整early逻辑页缓存已恢复：每组一次bitmap，按整页可见行加载并保留Base/Delta结果，再按packed行切批，非首批不重复读取；slice采用原输出估算，Native row target复制另受既有批预算约束。页/组切换及失败释放cursor缓存，外部向量独立保留页和slice租约；零列页保留可见ordinal/基数及Base元数据证明而不解码隐藏PK。内部页的metadata来自已准入完整页workspace，不能用原4MiB单批上限截断原65536行页。原retained late prepared sources已恢复：缓存同一冻结页/投影的Base物理源与Delta owned编码/view/decoded vector及稀疏映射，并记住缺失Delta；不会预物化整页late结果。首个非空选择按原PrepareColumn校验所有相交Delta，未选中损坏同样拒绝，列式lookup共用该验证。预算允许且页仍有后续候选才保留；复制输出在完整保守源floor仍被覆盖时转移租约，否则共享并固定源floor；下一slice不足先丢弃late源后重试一次，跨页/取消/失败清缓存而不提前释放外部结果租约。实际Base decoder/载荷计数来自既有BaseReadMetrics。原精确predicate已恢复七种操作、typed RHS及全声明前置验证；读取列取输出/early与过滤列并集，完整可见页先过滤再切批，同步选择ordinal/targets并移除私有过滤列。SQL Full仅在完整单列AND可转换时下传，NULL测试不受collation限制，完整Native residual继续保留。原64字节YHP2/format6列页封装恢复共有Write/ReadOriginalColumnPage，Delta调用同一主体，原内嵌重复实现已删除；physical column ordinal及group/page身份、原NULL位图和四类型载荷保持，摘要Group sentinel UINT32_MAX与零行extrema页可经同一入口读取。原collect_metrics恢复默认关闭且无指标对象、游标精确累计及失败工作保留；staged的early/late只归属真实data读取，空选择不增输出，成功返回后才计returned_rows/output_batches。Base按外置物理页载荷尝试/成功字节及codec页行计量，metadata不算数据Get；Delta计来源获取、成功编码字节及稀疏解码页行，缓存命中不重复，独立于批次成功时才发布的原有仪表。原Group/Page持久摘要及allow_pruning已接入：同native snapshot/不可变overlay读取，同批写入append/dirty/维护重建及退休；dirty/unsupported/absent marker保守，必需缺失/坏摘要拒绝。原Group/Page候选和non-NULL过滤证明按原开关执行，所有输出仍经过精确Native选择。SQL只对完整可转换AND请求剪枝，完整Native residual保留。该实现仍不是完整原扫描：原Native codec性能路径、摘要统计布局采集、SQL profiler导出、捕获predicate身份/策略与模式成本、SnapshotCore累计缓存及完整任务/调度继续按主文档迁移，不关闭C4/C6。

维护恢复原CompactionMode/Options/Stats和逐组PrepareCompaction语义：自动模式干净组无数据写集合；只对Delta触及列逐原page_set折叠并保持边界；有删除、强制行重写或折叠页膨胀则批量MultiGet校验原PK定位、筛选可见行，按原1024行默认/容量失败减半重建，原子发布新定位并退休源group、Delta、bitmap/债务、manifest及Base引用。删除任意first/count/columns维护接口及逐键absorbed清单。当前入口是单组准备，原多组游标/调度、tablet active/cursor/revision及原发号机制仍待C6/C7恢复，不能宣称完整维护已迁完。返回Stats为准备预览，成功发布仍以CommitOutcome为准。

外置Base回收先收集有界退休候选并释放iterator，再流式验证同表所有tablet/group的当前manifest，避免只检查退休记录声称的tablet而误删另一个tablet的活跃文件。合法整组退休允许源manifest缺失，但活表必须同时无源group描述符且write_version覆盖退休版本；仍要求无旧snapshot/pin、无当前引用及物理footer/scope一致，先删除文件并同步目录，再清理退休记录。跨tablet伪造退休记录已有真实失败反例及修复证据；UNKNOWN/未发布孤儿确认等C8其余范围继续活跃。

catalog标记v16在native open前拒绝旧格式并保留文件，不兼容双读旧身份载荷。当前切片证据与剩余范围见主文档；后续历史编码/阶段记录只证明其各自源码，不覆盖本节。

原tablet head取代裁剪YTP1 policy：同TABLET_METADATA namespace主键保存72字节YHH1 magic 0x59484831/u32 LE format6；offset8/12为u32 next_group_id/active_group_id，16/24为u64 next_row_id/publication_revision，32为原schema标记1，36为u32 group_max_rows，40/48为u64 group/page_max_bytes，56/60为u32 bitmap_merge_max_operands/delta_page_rows，64为u64 bitmap_merge_max_bytes。默认next1/active0/row0/revision0，空tablet没有目录占位组；各tablet独立分配原u32 group，UINT32_MAX保留，全局catalog对象发号不再充当group发号。active非sealed且容得下整批才追加，超限封旧组后按head创建新组，整批在空组超阈值仍保持原整批并封存。next_row_id累计追加物理位置（含rewrite输出），不是可见row_count/count(*)；每完成一个非空写命令Finish推进一次revision，多DataChunk只一次，未完成语句不进入finished视图，最终与数据同批提交。rewrite临时清active，最终封存输出并恢复原active（源本身active则恢复0）；未发布head分配随原batch rollback，已发布组/ordinal不重绑定。Native事务的不可变私有head与旧native快照分别保留各自状态；临时目标跨视图生命周期仍归C7后续审计。catalog16拒绝旧裁剪head目录，不双读YTP1、不从目录/全局commit推算revision。


原synopsis key复用TABLET_METADATA的(catalog,table,tablet) namespace，后接原`Z + u32 BE group + u32 BE physical column ordinal + u32 BE page`；UINT32_MAX page表示Group。value沿用YHZ3 magic 0x59485A33、u16 LE版本6、Coverage(1 supported/2 absent/3 unsupported/4 dirty)、Group/Page身份和物理rows、presence及可选Page交集，内含原YHP2 extrema列页并附SHA256，总长不超过1024字节。STRING端点上限256字节，Page候选端点按原181字节保守准入；未知/dirty不带端点。INSERT union保留dirty，UPDATE校验所涉Page/Group后清界限置dirty，DELETE保留保守旧范围，fold对受影响列各原Page重建并union，rewrite通过原append生成目标摘要并同批退休源范围；DROP由同namespace表范围删除。新必需元数据不双读旧开发catalog14，文件保留且attach在native open前拒绝。


2026-12-09补充：原DeleteBitmap持久删除、命名空间合并、链债务、每tablet持久策略及snapshot/private overlay消费者已接回，旧Delta tombstone生产路径删除，catalog v5拒绝旧v4并保留文件。生产write/iterator/前台IO准入已接回；C2—C8仍按主跟踪文档推进；不将本切片记作整个C1/C5或专项完成。

2026-12-09 C1a历史检查点（后续持久消费者进展见上段）：按[专项主文档](主跟踪文档.md)迁移原设计，禁止实施者擅自重构。C1a已从冻结源码迁回原DeleteBitmap/position_set_codec，原位置编码已接入Delta真实读写；DeleteBitmap的持久删除合并及资源依赖仍待接回，不算C1完成。当前Delta envelope为独立v3，positions字段改回原portable Roaring，identity/value字段暂未改变；catalog.identity为v4，旧目录打开前拒绝并保留。下文S1历史“不迁bitmap wrapper/使用u32列表”的决定已失效，不得据此恢复替代路径。证据见[原位置编码回迁检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_original_positions_checkpoint.json)。

## 2026-12-09用户确认：沿用tablet/rowgroup/ordinal

本节记录P0-1时期的定位收敛，覆盖下文S1—S6中将rowset作为独立布局层的设计；与原设计不一致部分由上方当前纠正合同覆盖。实施前代码使用`RowsetId/LayoutEpoch/RowsetIndex`且每tablet固定rowset=1；P0-1当前Windows定位收敛切片已验证，见[实施跟踪](storage_s6.md)及[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_rowgroups_checkpoint.json)。下文原编码字节和验收记录描述历史实现，不作为新格式证据；S6和P0/P1仍活跃。

- 物理定位沿用`TabletId + RowGroupId + ordinal`；catalog/table由完整存储命名空间确定。rowgroup定义共享稳定行位置的一组行，ordinal是组内槽位，不是文件offset、page编号或DataChunk行号。不再增加独立rowset层；文件内分批/页索引不得成为第二套行身份。
- RowGroupId在所属table/tablet内持久分配且不复用；先可靠预留发号上界再使用，回滚/崩溃允许空洞。原group/ordinal持久字段为uint32，适配层现有宽类型别名必须在编解码前校验原范围，不能截断；额外宽化仍由C7核对，不能据此认定已批准改变原设计。
- 同一group内已分配ordinal永不重新绑定另一行；允许有界追加新槽位，删除保留原bitmap状态。PK删除后重插分配新位置，不产生incarnation、不复活旧Delta。按原默认65536行/64MiB双阈值整批换组及封存；页上限4MiB、Delta页4096行，创建参数持久化，不能自行调参替代迁移。
- group状态为可追加、已封存、已退休；封存后不再追加，但允许已有行的Delta更新/删除及保持位置的列维护。达到阈值或主动封存后，新行进入新group；group分配、追加行数、封存及PK/Delta/Base引用在同一原子提交中发布，追加竞争按group状态/行数等写入版本校验，不能重叠分配槽位。
- 只替换列文件、改变编码/压缩或吸收Delta且保持行位置时，保留RowGroupId/ordinal，只推进manifest版本及覆盖输入水位。rowgroup与Base文件独立，一个文件可含多个group，一个group的列可来自多个文件。
- 排序重排、删除槽压紧、行组拆分/合并等改变位置的操作必须分配新RowGroupId；禁止原地复用旧ID解释新布局。此规则下无需独立LayoutEpoch标识行布局，schema/manifest/commit版本仍各自保留。当前列合并继续保留槽位，本条不自动扩大为立即实现重排功能。
- 位置变更必须在同一提交中发布新group及文件引用、PK定位、受影响Delta/删除状态的转换或已吸收水位、旧group退休状态。输入快照之后的新写入必须保留、转换或使维护拒绝，禁止遗漏；不能仅切换PK而遗留旧位置更新。
- Prepare记录输入group身份、存活状态、schema及相关manifest generation；提交门验证位置仍有效、无引用覆盖竞争。过期prepared写入拒绝或从最新快照重新准备，不能将旧ordinal套到新group；保持位置的纯Delta并发不应仅因manifest版本变化一概冲突。
- 同一native snapshot固定group枚举、PK/Delta与manifest视图。旧snapshot和独立pin继续持有旧映射及文件；仅有完整退休/未提交证明且无活跃引用、满足恢复边界时回收。未来tablet迁移不能改变RowIdentity，本轮不实现split/RPC。
- 收敛覆盖公共codec、PK/Delta/Delete键值、group元数据、Base目录/范围、manifest/generation、prepared fence、scan/lookup/DML、维护/退休/GC及恢复全部消费者；不能仅将rowset重命名为rowgroup。当前固定rowset=1不能证明已实现多group枚举/追加/封存。
- 磁盘格式显式升级并在打开RocksDB前拒绝旧/未知目录，保留原文件；不双读旧开发格式、不自动升级/清库。新增反例覆盖多group同ordinal、ID不复用、重插隔离、保持位置的列替换、过期prepared拒绝、旧快照及UNKNOWN重开；未实现的重排不能凭合同宣称验收。

2026-12-08；S1技术定稿及当前Windows验收已完成，证据见[验收记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_s1.json)。执行范围为Base选型、Delta/身份合同、最小依赖及合同测试；不把这些交付冒充S2文件读写、S3事务或SQL后端可用。

## 目标、退出与边界

落实[存储计划](storage_plan.md)S1。退出证据：下述合同无TBD；公共编码的行为反例与往返/隔离/边界测试通过；固定来源RocksDB源码在仓内构建，原生bundle实际访问临时DB验证snapshot/原子批次/重开及LZ4；扩展开关关闭时原生目标图无新增依赖。继续当前分支，小批提交push。旧数据、旧测试工具不搬；不做FE、分布式运行时、catalog/DDL/DML施工，不修改CBO规则。

## 审计和Base选型

| 候选/检索位置 | 已有能力、缺口与取舍 |
| --- | --- |
| 旧storage/src/column_page_codec.{h,cpp}及storage_common/src/column_vector.cpp | 已有独立列page、NULL位图、固定宽度/字符串offset、分列目录/二分页定位；EncodeColumnPage实际写plain列缓冲，压缩来自RocksDB SST，不是已有独立高阶编码器。耦合旧ColumnVector、schema/bitmap/error、rocksdb::Slice及格式6；不把整套codec/旧类型搬进新产品。复用布局/边界检查/按列读取思想，S2直接接原生Vector迭代器/Writer，不走旧variant Row。 |
| 原生src/include/duckdb/storage/table/column_segment.hpp、function/compression_function.hpp及src/storage/compression | 原生压缩回调依赖ColumnSegment、DatabaseInstance、BlockManager、ColumnScan/Checkpoint状态；不是可直接放入外部文件的独立segment API。不把原生数据库文件当对象文件，不复制原生数据库生命周期。独立的压缩/编码原语可按编码ID后续复用，不提前宣称全部原生编码已接通。 |
| extension/parquet/{parquet_writer.cpp,parquet_reader.cpp,column_writer.cpp}与CMakeLists.txt | 原生DataChunk、多编码、投影/rowgroup/page定位和可交换文件均可复用；替换单个列段需要新文件或重写footer，当前writer以整文件schema/rowgroup组织，另带Thrift/Parquet/Snappy/Brotli等依赖。可作导入/对照载体，但本轮不把Parquet封装成另一套存储catalog，也不为单列维护重写整rowgroup其他列。 |
| 原生FileSystem/FileHandle、Allocator、BufferManager、第三方LZ4及mbedTLS | 文件range访问、上下文/本地与未来远端接口、宿主内存治理、压缩和SHA256均有基础，必须复用；目录持久化能力在S2做目标平台审计/最小通用扩展，不新增文件系统/缓存/allocator/crypto框架。 |

**实施者选择：独立、可版本化的列page容器v1，复用旧布局成果和原生基础设施。** 初版plain固定宽度/offset列编码加可选LZ4 block；以编码/压缩ID扩展，不能按查询/类型名叠专用读路径。初版不以此宣称达到原生DuckDB的压缩率或扫描性能；S2/S7以实际字节、解码与整链路测试验证。没有把旧SST压缩误当成独立page编码收益。

文件初次写入可容纳多个rowgroup和多个列，page只是文件内范围。维护单列时新建包含该列所需范围的替换文件，manifest只替换相应列段引用，保留其他列文件范围；不一page一文件、不重写无关列。共享文件中失去引用的范围暂不单独删除，整文件无任何snapshot/恢复引用后回收；空间碎片作为后续合并债务计费，禁止回收仍被其他列引用的文件。

### Base容器v1

- 固定64字节header按顺序为magic `YHBASE01`（8字节）、u16版本1、u16 flags=0、u32 header_size=64、u64 CatalogId/TableId/ObjectId/SchemaVersion、16字节保留0。Base容器字段采用LE；S1的key/值合同采用固定BE。对象ID是逻辑身份，路径不是身份。
- payload由独立列page组成，其后是独立列目录、footer根索引和trailer。根索引只放列目录定位/摘要；前台只读共享根索引、投影列的page级目录及其page，不读非投影列的page级元数据。统计缺失不影响合法读取。
- 固定32字节trailer按顺序为u64 footer_offset、u64 footer_length、u16版本1、u16 flags=0、u32 trailer_size=32、magic `YHBFEND1`（8字节）。所有范围先用减法校验，不先按损坏长度分配。
- footer根按顺序为magic `YHBDIR01`（8字节）、u16版本1、u16 flags=0、u32 entry_count，再接88字节根项：u64 rowset/layout/rowgroup、u32 column、u8 physical_type、3字节保留0、u64 directory_offset/directory_length、u32 page_count、u32保留0、32字节列目录SHA256。按rowset/layout/rowgroup/column排序，坐标唯一。每个独立列目录为magic `YHBCOL01`、u16版本1、u16 flags=0、u32 page_count，接按first_row递增的page项：u64 first_row、u32 row_count、u16 encoding、u8 compression、u8保留0、u64 offset/compressed_length/decoded_length、u32 null_count、u8 stats_flags、u32 stats_length、32字节page SHA256及stats_length字节统计。stats_flags=0时长度0；=1时依次为u32 min_length/min_bytes/u32 max_length/max_bytes，值按对应物理类型编码；无有效值、NaN或不能证明边界可信时不写min/max。
- 所有page范围不重叠且早于列目录，列目录不重叠且早于footer根；目录/行覆盖与manifest预期一致。条目计数/字段乘加先按剩余长度约束，拒绝未知标志、额外尾部及非法范围。S2实现writer/reader同一套序列化，不由消费方各造解释。
- BaseFileRef绑定CatalogId/TableId/ObjectId、SchemaVersion、格式1、规范相对定位、文件长度和footer根SHA256。对象定位规范为`base/<16位小写十六进制ObjectId>.yhb`，catalog root由运行时解析，不允许绝对路径/路径穿越。根摘要绑定列目录摘要、列目录摘要绑定page摘要/坐标/编码/范围；读者校验header/trailer/根、所需列目录和实际投影page，不为前台投影强制全文件校验；全文件scrub属于独立完整性工作。SHA256复用现有mbedTLS。
- physical_type的稳定ID为BIGINT=1/DOUBLE=2/BOOLEAN=3/VARCHAR=4，S2与原生LogicalType在唯一注册点映射。page编码ID1为plain固定LE（BIGINT/DOUBLE 8字节、BOOLEAN 1字节），ID2为VARCHAR offsets32LE+字节。解码后的字节先放ceil(row_count/8)有效位，再放定宽数组或(row_count+1)个offset及字符串字节；validity bit=1有效、尾部未用位0，NULL定宽槽为0，NULL字符串不占字节；offset从0起单调且末项精确等于字节数。NULL与空串分开，BOOLEAN只接受0/1，超32位offset明确拒绝。压缩ID0=none、1=LZ4 block；仅在节省实际字节时选择压缩，压缩前后长度/资源上限均校验。以后增加编码ID，不读旧开发格式6。
- 文件必须通过宿主FileSystem和预算owner写入/读取；Finish仅产生prepared对象，不表示提交。文件/必要目录持久化、引用发布、取消与孤儿回收遵循既定设计；S1不虚构这些运行期能力已完成。

## 公共逻辑身份与编码

所有持久ID/版本用固定宽度整数；ID为正且不取UINT64_MAX，UINT64_MAX保留作无效/上界，增长溢出必须拒绝。CommitVersion允许0表示初始空快照，SchemaVersion从1开始。仅负责同catalog版本，不宣称跨catalog/节点全局时间。

`RowIdentity = CatalogId + TableId + EncodedPrimaryKey + Incarnation{creation_transaction, creation_ordinal}`。creation_transaction为本catalog内预分配且不复用的正事务ID，creation_ordinal是同事务中新行的唯一序号（从0起），不可回绕。该身份在Stage之前产生，支持提交前读己之写；它不是CommitVersion，提交版本到提交门才确定。删除后同PK重插必须分配新incarnation；修改PK按删除旧身份/插入新身份处理，不继承旧patch。旧快照依旧持有旧身份。

主键类型tag区分BIGINT/VARCHAR。BIGINT为符号位翻转后BE64，字节顺序等于有符号数值顺序；VARCHAR按原字节序，0编码为`00 FF`、结尾`00 00`，支持空串、内嵌0和任意UTF-8字节，禁止非规范/截断转义。编码比较是二进制比较，不隐含SQL collation；首批主键比较合同为原生默认二进制语义，其他collation绑定时须明确验证支持。

RowIdentity序列化携带独立magic/版本、catalog/table、PK长度和规范PK、creation_transaction/ordinal；解析必须消费全部字节，未知版本、非法ID、截断/额外尾部及溢出均拒绝。运行时指针/路径、tablet、rowset和row ordinal均不属于逻辑身份。事务ID分配使用catalog持久high-water预留，须先持久化分配上界再发号；回滚/崩溃允许空洞，重开不能重用已发放区间。该分配状态不是SQL数据可见版本；S3负责实现并验证发号、提交和恢复窗口，不把S1编码测试冒充此保证。

S1值合同均为固定BE、无padding的串行字段：`YRI1|u16 format|u64 catalog/table|u32 pk_bytes|PK|u64 creation_transaction/ordinal`；`YRL1|format|u64 tablet/rowset/layout/ordinal`；`YRS1|format|u64 catalog/schema/manifest/commit`；`YRF1|format|u64 catalog/table/object/schema|u16 base_format|u64 file_size|u8 checksum_algorithm=1|32字节footer根摘要|u32 locator_bytes|locator`。Base文件最小长度112（64 header+16空根+32 trailer），最大不超过宿主有符号64位文件offset。canonical locator固定25字节，先验证长度再复制；所有解码拒绝未消费的尾部。UINT32_MAX保留作列/语句/piece ordinal上界，NextOrdinal/NextVersion统一检查增长，禁止调用方截断回绕。

`RowLocation = TabletId + RowsetId + LayoutEpoch + ordinal`仅表示某布局的定位。compaction重排更新locator；准备结果在发布前校验layout，不能把旧ordinal用于新布局。未来tablet split/迁移不改变RowIdentity，必须重定位PK索引并按同一发布协议安装映射；本轮不实现split/RPC。

## 命名空间、Delta粒度与扫描索引

一个attached Rocks catalog拥有一个物理DB。CF仅分数据族，不按table/tablet创建无界CF。所有key都有统一前缀：`magic YRK1 | format u16BE=1 | domain u8 | catalog u64BE | table u64BE | tablet u64BE`。Catalog/CommitReceipt域的table/tablet为0；TableMetadata域table>0、tablet=0；TabletMetadata/PrimaryKey/Delta/Delete/Manifest/RowsetIndex域table/tablet均>0。domain是一次注册的稳定枚举，Get/MultiGet/迭代/merge/maintenance/收据消费相同codec；不在调用点手工拼前缀。

范围读提供包含下界和排除上界：上界由完整前缀的二进制successor生成，迭代器设置上下界并再次校验解析得到的namespace。不得因共DB误读相邻table/tablet；CF本身不替代namespace。

Delta采用**每事务语句列批的不可变小记录**，不再Load旧整块patch再Put累计块。旧column_delta.cpp::Stage/Flush有先Load、累积positions/values再编码Put同group/column/chunk的路径，本次明确替换该机制，不迁其原样实现。

Delta key后缀：`layout u64BE | rowset u64BE | column u32BE | row_range u64BE | commit u64BE | statement_ordinal u32BE | piece_ordinal u32BE`。这些坐标非零约束由公共codec验证（column0专用于系统行身份/存在性；用户列从1起；row_range/语句/piece从0起）。commit正且不取保留最大值，layout/rowset为正。Delete域column必须为0，其余格式相同。

value的40字节固定头依次为magic `YDV1`、u16版本1、u8 operation（Insert=1/Update=2/Delete=3）、u8 physical_type、u32 position_count、u32 positions_length、u32 identities_length、u64 encoded_values_length、u16 encoding、u8 compression、u8保留0、u64 decoded_values_length（均BE）。随后依次为positions、identities、编码列值；positions为严格递增的u32BE范围内偏移（长度=4*count），identities逐位置为u64 creation_transaction、u64 creation_ordinal、u32 operation_ordinal（长度=20*count）；乘加先检查。列值复用上述Base列page缓冲（有效位含在缓冲内），不重复设计类型/NULL编码。

系统列0的Insert/Delete记录type/encoding/compression/值长度均为0；用户列仅Insert/Update，包含显式validity及本次提供列的值。Insert写系统身份/存在记录及完整列；Update只写提供列；Delete写存在性墓碑。不存在某列patch代表未修改，NULL patch是显式值。value中的位置只在key所指layout内解释；应用patch还须验证incarnation，不让删除重插或布局重用继承旧修改。operation_ordinal来自原生SQL动作规范化，不借其实现任意多输入last-row-wins；语义裁决在S5接原生DML规则。

RowsetIndex保存正的`delta_rows_per_range`，在同layout内不可变；row_range是floor(ordinal/delta_rows_per_range)，位置相对该范围起点，乘法/末端均先检查，不能越过rowset行边界。划分大小是S3有计数依据的策略参数，不写死为文件格式常数。单条记录只含本事务本语句本piece的修改，不包含前次提交的累计patch。

RowsetIndex/Manifest持久记录rowset布局、有效行范围、列段引用、存在Delta的列/范围和已吸收水位。它们与Delta/PK同批提交。扫描先枚举snapshot下rowset/范围，再对投影列按上述前缀作范围迭代，一次取得批记录并在列批中merge，不逐行点Get；只访问所需列。新Delta可改变Base范围，旧Base min/max不能单独用作组合扫描的裁剪依据。

PK key为PrimaryKey namespace后接规范EncodedPrimaryKey；其value保存完整RowIdentity、当前RowLocation、可见版本及删除状态。点查只将PK映射为位置，再按范围/列读取值；不复制一套全行数据。更新/删除/重插、scan/lookup、maintenance共用身份和key编码。

## 快照、提交与未来扩展

S6列覆盖读取切片（2026-12-09）：catalog.identity为`YHC1`、u16 BE版本2、u64 BE CatalogId；在任何RocksDB打开之前严格校验全部字节。旧Snapshot形式标记及未知标记拒绝，不更新、迁移或清理目录。DB内SnapshotDescriptor与独立Base容器继续使用原v1合同。

manifest使用`YHM1`、u16 BE版本2、u32 BE引用数。每项依次为u32引用编码长度及BaseFileRef v1字节，五个u64（rowset/layout/row_count/first_row/发布commit）、两个u32（statement/piece）、u64覆盖输入commit、u32有效用户列数及递增正u32列ID。生命周期列0隐含；有效用户列集合可为空。解码先验证列字节范围，再构造有界集合，列ID须存在于同快照表结构。覆盖输入commit为0代表普通INSERT Base，使用发布commit及statement/piece排序；正值不得超过发布commit，表示已吸收该输入commit及之前的全部操作。合并文件使用输入commit内最大操作序与Delta比较，NULL生命周期仅在此类文件中表示删除物理槽；普通Base同值为损坏。各列值版本独立于生命周期更新，未覆盖列继续读取其他引用。维护准备/发布及generation fence已接同一事务，引用退休/物理回收仍在S6实施。

每rowset的generation记录为ManifestKey后接单字节`G`，value固定8字节BE ManifestVersion；缺失为初始0。所有Base发布都在同一原子批次写入当前发布的ManifestVersion，普通纯Delta提交不改该记录。Prepare从其native snapshot捕获generation与布局，提交门核对最新固定字段，防止普通Base与维护双向覆盖引用列表。维护只删除同snapshot中明确选中的列/完整Delta范围记录（含生命周期列0），不更新旧table/rowset计数；提交版本高于输入的Delta不在删除集合内。维护使用普通BeginStatement/StageCompaction/FinishStatement/PrepareCommit/Commit生命周期，失败失效/rollback、持久文件和UNKNOWN收据合同相同。当前维护事务不混用普通写集，每rowset一次连续范围计划；已退休Base的回收见下文，DROP/孤儿及维护调度继续实施。

S6退休记录复用CATALOG namespace（table/tablet为0）的`R + u64 BE ObjectId`，不与`C/N/O/T`记录重叠。value为`YHRT`、u16 BE版本1，随后u64退休commit、tablet、rowset、layout、row_count、first_row，u32 BaseFileRef v1编码长度及其字节。退休commit在同一WriteBatch盖章；引用移除需要该文件所有有效用户列及生命周期的整个物理范围被输入水位足够、发布次序严格更晚的引用覆盖。固定scope是删除前物理身份核验的必需字段，不能只信队列中的table ID或相对路径。

`Reclaim(max_records)`只扫描此持久队列，返回完成清理的记录数（包含文件已删后的幂等重放），不把0解释为所有历史已释放。旧snapshot水位小于退休commit或pin仍存时跳过；有界游标可继续检查后续记录。当前manifest不得再引用目标，当前引用文件缺失/截断、记录版本/身份异常均拒绝；目标仍存在时由Base reader校验真实scope、身份、长度和元数据校验和。文件删除/目录sync在先，退休记录sync WAL删除在后，native错误触发domain恢复栅栏。对象ID不重用、Base发布generation fence及持久退休证明共同防止检查后再发布旧引用；文件I/O不占用提交门。此合同覆盖已退休Base，DROP与未发布/UNKNOWN孤儿确认、自动调度及完整维护资源治理仍活跃。

S4本地catalog名称索引：使用CATALOG namespace完整31字节前缀，随后tag `N`、u64 BE parent对象ID（共40字节固定前缀）及非空、无NUL的折叠名称。parent=0为schema根名称空间，其余为schema对象ID；UINT64_MAX保留。名称逐字节调用原生StringUtil::CharacterToLower，语义与Identifier一致，只折叠ASCII，不改UTF-8字节；原始名称保存在同批对象记录的原生CreateInfo中。value为现有Number编码的正、非保留ObjectId（8字节），对象payload仍在`C + ObjectId`记录；不将名称hash当身份。`N`与`C`、表结构、Delta/manifest和收据经同一WriteBatch发布，沿用schema版本冲突检查和同native snapshot。枚举仅扫描parent范围，与已完成语句overlay有序合并，ID容量受预算限制；不全库加载对象payload。未完成语句公开读取不可见，内部绑定可检查pending集合；SQL DDL负责对象类型、父子结构及DROP依赖策略，低层索引不新增SQL语义。新schema对象复用持久O号段，和CreateTable/Base对象共用发号；rollback允许消耗ID，重开不复用已预留号段。

`SnapshotDescriptor{CatalogId, SchemaVersion, ManifestVersion, CommitVersion}`为可序列化值合同，manifest/commit可为0代表初始空状态；没有进程地址或本地绝对路径。运行时StorageSnapshot另外持RocksDB native snapshot和文件租约，同一次native snapshot读取descriptor/manifest/Delta。描述值不能替代运行时pin，也不能任意重新打开后宣称历史仍在。

同提交内先按statement ordinal、再按piece/操作顺序裁决；先选snapshot可见commit，再选该提交内最终操作，不把物理iterator顺序误当SQL语义。每语句固定前语句overlay，当前sink写入不能反馈本语句扫描。

提交状态为`CommitOutcome{COMMITTED, REJECTED, UNKNOWN, transaction_id, commit_version}`。COMMITTED必须有正commit_version；REJECTED/UNKNOWN不得捏造已提交版本，均保留稳定transaction_id；UNKNOWN先查同DB持久收据/恢复，不盲重试。Delta、PK、删除/可见版本、catalog、manifest/吸收范围和收据同WriteBatch；默认WAL+sync。Base载荷不进入DB。

H=1使用本地DB/native snapshot和原生任务调度；H>1未来传逻辑ID、版本、范围和对象定位，按fragment/split重新获取受授权的本地/远端读取句柄。当前mutex/DB指针/租约不是跨节点协议，不因值合同可序列化宣称分布式事务已完成。FE仍不施工。

## 待落地字节计量与后台软触发

内部 catalog 21 引入同 WAL 原子域的派生计量；旧 20 在 Native open 前拒绝并保留文件，不双读或回填。原 72 字节 tablet head、RG/ordinal/PK/Delta/bitmap、YHM1v5/YHP1v2 和 Base2 均保持。键是原 CATALOG namespace 的完整 31 字节前缀加 `P`，随后可有 u64 BE table 和 u64 BE tablet：catalog/table/tablet 键长分别为 32/40/48 字节；value 是 8 字节 u64 BE，范围 0..INT64_MAX。

catalog 初始总数为 0，新表及每个 tablet 同批初始化 0；计量取当前 manifest 仍保留的 pending 原列页字节，包含 64 字节原页头。按最终来源列表增减，追加、原始落地、来源完全覆盖/行重写退役与 DROP 同批处理。仍被来源引用而尚未整体退役的页继续计费；逻辑删除不提前扣减。历史 Native snapshot 保留的旧来源不算当前积压，历史磁盘/内存仍按原长期治理计费。

表/tablet 更新沿用原表及 manifest 并发校验；catalog 总数在原提交门内读取最新值，根据本批增减计算，并用原固定宽度 publication stamp 盖章，与来源/PK/Delta/bitmap/收据同批。不同表从同一旧快照准备后均成功提交，不能用各自旧总数覆盖汇总。已存在表缺失或异常计量拒绝，不能默认为 0；派生计量不替代 manifest/页/文件身份与发布校验。公开 Snapshot 计量接口仅消费 committed snapshot，旧快照和重开按同一 Native 可见性读取。

原节点维护 owner 按 NativeResourceOptions 的 tablet 512 MiB、node 4 GiB 软水位提前封口/落地，沿用原有界选择与 writer。字段 `pending_tablet_soft_bytes` / `pending_node_soft_bytes` 在创建原 NativeResources 时配置，须为正且不超过 INT64_MAX，不增加固定资源预留。节点观察包含登记的可写和只读 catalog；跨独立 Rocks 实例的采样仅用于保守后台触发，不是跨库原子准入或硬水位许可。只读仅登记观察，不调度维护写入；首次可写登记才启动原节点唤醒线程。

硬等待、减速/恢复状态、内存/磁盘/文件数水位及完整 SQL 动态配置仍按 T7 实施；不能把本次积压计量和后台软触发当作完整背压验收。没有新增 WAL、并行资源权威或调度框架。

## 依赖闭包决定

本地只读打开合同（2026-12-09）：ATTACH READ_ONLY使用真实Rocks只读恢复，允许读取已提交WAL，不初始化缺失目录/默认schema、不发号、不允许写语句或flush。因Rocks普通只读打开自身不取锁且与写实例共存行为未定义，当前显式持有已有Delta LOCK的原生独占租约，生命周期覆盖DB关闭；同一路径多个独立只读实例并存及完全只读文件系统挂载尚未支持。该租约不进入持久身份或未来节点间协议；不构造第二套事务状态机。

固定旧源码RocksDB `dd25101f21944f7edf5a8b83d3879995f53f793e`，不更新fork，不搬其嵌套Git、测试/示例/bench/build。以原CMake库源清单和头include闭包提取，保留完整Apache/GPL/BSD/第三方NOTICE，清单记录每文件原始哈希与本地修改。旧THIRD_PARTY_ROCKS.md的8d2149记录落后于实际源码，不能代替HEAD证据。

DuckDB当前LZ4是命名空间隔离的plain/stream实现，没有HC。本轮复用它给Base与Rocks LZ4使用，不增加第二份LZ4或外部/MD二进制；Rocks的HC编码路径须如实不注册/拒绝，不能用plain冒充HC。默认所需LZ4及格式兼容的解码能力保留，具体适配修改入来源清单并测试。

CRoaring仅在S2/S6需要稀疏位置/删除bitmap时审计迁入实际依赖，不为S1身份codec提前编译无消费者库；当前不迁旧bitmap wrapper。SHA256直接复用已有mbedTLS，不迁旧OpenSSL封装。RocksDB CMake重写为目标级C++20、静态CRT/PIC/RTTI/可移植ISA/Windows UTF-8文件名，不继承旧全局FORCE、/MD、vcpkg或工具/benchmark开关；默认原生配置不加载此扩展。

CRoaring复用点已核对旧storage/src/position_set_codec.cpp及THIRD_PARTY_ROARING.md：已有portable Roaring、bounded deserialize/internal_validate、ordinal边界、union输入/输出/工作量准入；它不是RocksDB自身的编译依赖。本轮Delta envelope使用严格递增u32 positions，不新增第二份bitmap实现；后续压缩/删除集确有消费者时优先迁其验证/预算机制并纳入统一position encoding，不能直接照搬旧/MD二进制或无预算deserialize。旧OpenSSL SHA256封装与现有mbedTLS重复，明确不迁。

### Base 候选发现消费规则

OpenBaseFileScan按同一Native快照流式返回原F状态；after仅是object_id扫描位置，不是永不回头的提交水位。后续worker空闲时仅保留逻辑身份，EOF后用新快照从头循环，不能遗漏较晚发布的低ID文件或较低ID的引用变化。F状态不隐式过滤DROP队列或已退役文件。

OpenBaseFileRowGroups要求同快照中正F引用及存在的表/head；保留原快照/域owner，root文件句柄先于owner释放。候选来自认证文件根目录，按RG去重流式返回，包含已从当前manifest搬走的物理RG；调用方必须核对该RG仍引用候选文件，再沿原事务fence发布。metrics仅计实际文件根元数据读取，列目录/载荷未读不代表损坏不存在。请求剩余额度约束原root元数据预算，EOF/取消/异常归还；空只读事务仍沿原规则是committed视图，有finished私有写集的overlay才拒绝。

### 当前文件物理碎片计量

GetBaseFileFragmentation返回同快照下完整文件的file/live/dead字节、物理/有效RG数、核验引用数与实际元数据读取量。认证root/列目录给出实际stored范围；当前manifest中仍有本文件引用的物理RG整体视为占用，包含尚未整体替换的列折叠旧来源。有效范围取并集，固定header/trailer/root header保留；不把引用计数或逻辑bitmap洞当物理失效。按文件footer中的RG定点读取manifest/generation与RG键，不扫描整表目录，不增每RG统计键；与F总引用不一致、缺失或损坏即失败。0引用文件交原GC核验，接口不靠0F直接推算可删空间。

沿用StatsOptions输入、组数、工作区与取消上限；只返回完整统计或错误，不返回半份结果。input_bytes计文件root/列目录及所检查RG/manifest/generation记录字节；F/table/head前置点查仍由原元数据读取权威治理。载荷不读，不能认证数据健康；dead_bytes是当前已失效物理范围，旧快照/pin/恢复可继续占用文件，维护发布和安全删除仍走原证明。格式仍catalog22/Base2/YHM1v5/YHBU2，未放大任何既有限额。

2026-12-11 L0 发现切片合同：原 F 仍为文件持久引用/层级/发布时间权威，L(table,tablet,object)、U(table,tablet) 和 Q(table,tablet) 只是与 F 同原子批更新的派生发现索引/计量/候选。U 仅按有效物理文件计整文件字节，部分 RG 退役不减，最后一个引用退役才减；L1 不计入。Q 仅在至少两个有效 L0 文件时存在，不表示已达到大小/年龄阈值，也不限制文件数；读取与搬迁仍验证原 F/manifest/目录。原全局 F 与新按 scope 游标共用原快照、受治理迭代器及 64 KiB 请求控制额度，逻辑 ID 续扫，不缓存全表列表、不占空闲快照。内部 catalog 升至 23，旧 22 在打开 DB 前拒绝，不做旧格式双读或自动回填；Base/YHBU 编码保持。该发现基础不代表 L0 自动聚合消费者完成。

2026-12-11 L0 整理生产入口已接通：StageDueL0BaseRelocation 从同 scope 有效物理文件中有界选择至少两个文件的完整当前 RG 集，先校验原 F/目录/manifest 再复用纯搬迁。大小资格使用原 scope 字节；年龄单独触发须实际选择到期文件，新文件不重置旧文件时间；跳过超预算文件不授权部分选择或提前搬迁年轻文件。后台沿原 worker/merge lease，pending、碎片、L0 三阶段轮转、逻辑 scope 续扫，保留只读/取消/关闭/UNKNOWN 语义。落地/搬迁/大批写入共用既有目录容量预测，在完整 RG 间封口；原格式、配置作用域、资源与原子发布权威不变。证据见 storage_l0_merge_background_checkpoint.json，GiB/TB 规模与 T7 综合治理仍开放。

2026-12-11 页目录容量适配：原Base2与原4MiB固定工作集不变；writer在扩容前准入旧/新vector容量，独立准入编码暂存并在实际owner释放后返还；reader沿原目录遍历按认证页数reserve并计入排序范围/元数据暂存。CanStartRowGroup复用同一增长/编码预测。每次元数据读取仍受原max_metadata_bytes/4限制，过宽投影可显式拒绝，失败完整返还；未授权Native维护膨胀提议仍待答复，不启用新RG默认，容量实证见acceptance/storage_rg_geometry_capacity_checkpoint.json。

2026-12-11 单tablet pending硬准入：默认1GiB硬/256MiB恢复（512MiB软），按原持久计数与准备批正净增长判断；仅当前景增长可能达硬限或该scope仍处滞回时等待，恢复需降至恢复值并重新满足本批容量。自身批达到硬限明确拒绝，不拆批、不等未提交自身载荷。等待在WAL前释放原domain.gate，不持Native写入/merge租约，保留事务快照/私有owner及原fence，使用原25ms间隔、stop token和SQL InterruptCheck；回调锁外，成功/UNKNOWN唤醒，可能已提交的批不反报取消。原后台消费有界运行时压力信号提前落地已提交数据，保持RG/ordinal，原fence变化仍REJECTED；运行时滞回不是持久数据权威。节点与其他水位及综合进展仍未完成，证据见acceptance/storage_pending_tablet_hard_checkpoint.json。

## 原C3消费者与C7文本类型边界核对（2026-12-13）

原Rocks tablet的ColumnType只有int64/double/bool/string；column_batch.cpp::PhysicalType将kString映射为kVarchar。公共storage_common库另有kVarbinary并不代表Rocks tablet曾支持BLOB。原validateColumnValue及columnValueIsNull对kVarchar检查UTF8，允许内嵌NUL；原PK编码函数保存任意二进制字节与“用户VARCHAR入库是否合法”是两个合同，不能互相代替。不新增BLOB或放宽文本类型设计。

此次真实缺口是Native StageData只校验shape/type/nullability，短文本由synopsis创建Value时偶然拒绝非法UTF8；超过摘要端点上限的512字节非法文本会绕过而被接受。实际反例已RED→GREEN：在公共StageData形状/schema校验后，复用Value::StringIsValid和Vector.ValidValues迭代每个非NULL VARCHAR，不构造逐格Value/字符串副本，在分组/编码前拒绝。验证只在外层写入口执行，不在每个拆分RG重复；主键/普通值、INSERT/UPDATE共用。原类型、key、格式、字节/资源上限及原子发布不变。

[本轮证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_original_string_ingress_checkpoint.json)：35项通过、0跳过、8秒，178项冻结保持，实际构建闭包与改动行格式/diff检查通过。新增控制包含合法UTF8多字节边界、ASCII/NUL、空键及1024字节键，经外置Base、Delta更新、bitmap删除、两个RG重写和重开后精确字节一致，旧快照不变；2/512字节非法主键/普通值INSERT及512字节UPDATE均拒绝，无可见PK/数据变化。原任意0..255字符串夹具违背UTF8合同，及单个过大输入批误期望拆成两个RG均属于夹具纠正，不冒称生产RED。

C3生产消费链核对：原translator_duckdb/src没有Lookup/LookupColumns调用，原Tablet::Lookup行适配器消费LookupColumns；不能把新增SQL/CBO PK访问候选列迁移必做。当前共享ResolveRows/LookupRowLocations供实际DML、标量PK、LookupColumnsData及维护重写使用；Snapshot/Transaction的列结果统一输出Native DataChunk和密集probe positions，原分组bitmap、选页/重复/缺失/owner控制保留。该消费对应关系和本轮数据验证完成，不重开新的点查优化器；整体C3/C8逐项审查及C7 OperationId/收据、临时目标/重复PK边界仍按主队列推进。

## C7临时目标与重复目标生命周期（2026-12-13，当前Windows）

原ReadView所属对象校验与Native RowTarget值载体分开核对：现有snapshot/cursor token仍持原owner；RowTarget仅为Native虚拟BLOB rowid传递逻辑表/规范PK及tablet/RG/ordinal的短期适配，不新增持久per-row incarnation/operation。实际写入重新解析PK并核对当前可见坐标；已发布位置不可重绑定，回滚未发布位置允许按原head语义复用，不能为避免复用擅自恢复全局发号。

RocksStatementState在原Native写入准入后持固定输入ReadView，预编译写入要求重绑定，StatementEnd清理reads/admitted；PhysicalRocksWrite复用Native RowIdDeduplicator，生命周期属于每个global sink，存储pending的statement_targets不跨命令沿用。RowTarget是指定域中目标的值，不冒称认证capability，不凭手工构造或跨域拷贝值另造持久身份规则。

[本轮证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_private_target_lifetime_checkpoint.json)：新增真实SQL控制同时跑默认优化器/CBO，未提交n=10时编译UPDATE，回滚后新n=100明确复用相同私有坐标，旧预编译执行得到101、后续独立执行102；重复DELETE匹配只计一次，回滚保留原值，下一语句可再次正常删除。旧私有snapshot跨update/commit/delete仍为100，另行不变。三项定向通过、0跳过、4秒，178输入/产物冻结保持、测试bundle/repo及改动行格式通过；无生产代码/新版本字段变更，不把正向退出控制冒充新缺陷RED。

原OperationId/收据另有真实未映射能力，已提请用户确认Native事务范围，见决策清单；不由本次目标生命周期通过推定批准，也不暂停其他独立任务。
