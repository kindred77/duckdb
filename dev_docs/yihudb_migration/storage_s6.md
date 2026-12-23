2026-12-13 P0/P1当前Windows补证与八门核对完成：最终变值热点夹具1通过/82秒/140样本/401输入冻结；正常整合排队CBO变换后4步闭包35.29秒，受影响11消费者通过10秒。性能基线及未归因的rewrite全扫描成本如实保留，未改生产设计、默认值或预算；旧长测/容量/恢复纪元不重复。当前范围见[退出门核对](acceptance/storage_migration_exit_review.md)与[检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pipeline_exit_checkpoint.json)，不扩称并行SQL、全平台或CBO结项。

2026-12-13 本轮收口记录已合入共享分支：审查并正常整合5044ac9af6d的CTE固定物化/扫描行数上界变更，合并128a1d8e4bb，Rocks源码/测试及规范无变化。实际26步闭包构建通过，105.571秒；只补统计/facts/归档隔离、真实CBO物化CTE依赖及四个SQL文件共9项通过、0跳过、10秒，171输入匹配，当前原生程序仍确认CBO默认false。编号2/3/4/5最终结论保持，不重跑容量/维护/恢复矩阵；CBO原Q16预算失败及其其他后续仍独立。详见[最终逐项核对 post_review_remote_integration](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_2345_requirements_audit.json)。

2026-12-13 本轮编号2/3/4/5实施及其受影响综合核对完成。按原编号合同及已确认原接口任务，17条要求逐项映射当前生产路径、原始运行/故障/规模证据和已定后置边界；24处原源码要求标记匹配，当前162项源码/运行产物仍与上次成功冻结记录相同。原65通过/1失败与后续3项纠正控制分别保留，default8GiB失败夹具前缀+原数据续验、default1GiB输出尾文件及SQL130条观测均不改写/加总。当前原生程序也确认debug_enable_cbo=false，规模对照覆盖实际默认，已有功能控制分别执行false/true；不为错误的“默认已开启”假设新增规模运行。详见[最终逐项核对 final_requirement_review_20261213](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_2345_requirements_audit.json)。

本轮没有新增生产改动或重跑测试矩阵；只做源码/构建身份、原始日志哈希和要求到消费者的交付复核。原OperationId和显式维护入口及已删表控制生命周期纠正均已实现并推送。这里收口的是用户要求推进的编号2/3/4/5及其必要接口/消费者跟进；整个迁移/S6/S7及其他专项交付不由本轮自动关闭。用户明确后置的并行SQL、软延迟、平台/复制等及独立CBO预算/历史问题继续留在各自后续清单。

2026-12-13 最终核对发现并纠正维护控制生命周期差项：原状态随tablet结束，迁移后却随catalog注册一直保留；8KiB预算下第三个临时表即无法准入，8秒不归还，真实RED已复现。现在沿原RunFiles阶段有界续扫空闲控制，只有Native精确表元数据缺失才能移除，队列/在途/Stop等待者保留并按同owner重查；Wait共享owner持有期间不提前返还。已不存在表的Stop不重建控制，活跃表暂停/最后结果及原预算保留。没有新增worker、配置、持久协议或查询公开入口。

实际依赖闭包构建成功，8轮建删/活跃anchor保持及相邻维护/UNKNOWN/回收/三个实际SQL文件最终12项通过、0跳过、29秒，162输入匹配。私有helper接线编译错误单列，未当产品RED；审查并快进合入远端CTE证据/文档提交，无生产改动，不重复构建或CBO矩阵。见[同一维护检查点 dropped_control_lifetime](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_explicit_maintenance_checkpoint.json)。整体迁移综合核对继续，已确认范围不再提问。

2026-12-13 第二次远端更新已正常合入并推送9ccdbea9afec：3fa950fd7ff仅修正Memo排队组任务身份，与存储/测试/规范无重叠。实际20步闭包构建通过；只补本次影响的Native SQL统计/facts及scan/dml/predicates共5项通过、0跳过、2秒，162输入匹配。此前维护24、SQL11及第一次整合7项保留各自源码纪元，不重复/加总，详见[queued_group_remote_integration](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_explicit_maintenance_checkpoint.json)。已批准接口切片实现及推送完成；整体迁移清单综合核对继续。

2026-12-13 显式维护提交1c643016011后远端更新导致首次push被拒；已审查CBO物理配方/回调Memo身份变化2339afc134f，无存储/规范重叠，正常合并88da83641068。存储与测试相对产品提交无差异；实际24步闭包构建成功，CBO unity、host/扩展/测试/program真实重建，92.709秒。只补Native SQL分析/facts消费者、接口装载与scan/dml/predicates SQL共7项通过、0跳过、2秒，162输入一致；不重跑维护/WAL/容量矩阵，不与此前24/11加总。证据见[显式维护检查点 remote_integration](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_explicit_maintenance_checkpoint.json)。原范围不再待确认，整体综合核对继续。

2026-12-13 原显式维护入口当前Windows切片通过：在原BaseMaintenanceRegistration上恢复逐表/tablet的Schedule/Wait/Stop，共用原owner、producer、单任务调度和tablet写隔离；重复请求合并、在途参数固定、原冻结游标及累计统计/类型错误保留。Stop只暂停并等待该tablet债务任务，落地/文件整理/GC继续；两个并发Stop完成前拒绝重新Schedule。真实在途取消被误报为UNKNOWN的RED已纠正，实际UNKNOWN携带transaction_id并保持恢复栅栏。控制状态受原metadata预算与宿主预留约束，注册销毁后归还；没有新增线程池、磁盘格式或阈值。

最终维护/接口C++24项通过、0跳过、78秒；单独补齐Rocks SQL11文件通过、0跳过、10秒，两批源码/运行161项哈希一致，不合并为一批计数。已更正此前SQL选择器误写test/sql/rocks/导致未匹配独立SQL文件的覆盖说明，P0的31/36和本批24保留真实C++计数，P0两项C++包装Native SQL消费门仍有效；不回写原始日志。见[显式维护检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_explicit_maintenance_checkpoint.json)。原OperationId与显式维护边界均已确认并实现，无需再决策；整体迁移最终综合核对继续，并行SQL已确定后置。

2026-12-13 原OperationId整事务迁移切片通过：已恢复调用方ID/摘要绑定、同catalog唯一、256字节边界、执行前幂等检查、提交gate内竞争复核、同批收据与同步确认。多表多语句、无修改请求、冲突/rollback/二进制ID/重开、并发同ID及首次提交/确认真实WAL前后故障有控制。无修改请求实际RED已纠正；catalog24→25拒绝旧开发目录，不双格式。远端CBO更新审查并快进整合，实际闭包构建成功，最终定向/相邻/SQL消费者36项通过、0跳过、6秒，161输入前后一致；各先前纪元单列不加总。见[收据检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_operation_receipt_checkpoint.json)。下一项为已确认的显式维护入口，无须再确认原范围；并行SQL已确定后置，整体迁移未收口。

2026-12-13 用户已确认此前全部建议，三项不再待确认：OperationId对应整个Native事务、同catalog唯一、最多256字节，保留内部transaction_id；ID/请求摘要/收据与数据同一Rocks原子批，重试先验摘要并同步确认收据、不重放数据，不新增SQL语法。显式Schedule/Wait/Stop按表/tablet复用现有维护owner：Stop只暂停Delta/bitmap债务维护并等待该类在途任务安全退出，持久攒批落地、文件整理和GC继续；Schedule恢复并请求一轮，Wait返回所请求工作的统计/错误，重复请求合并且在途参数固定。原未完成并行SQL另立后续待办，本轮完成原已实现能力迁移及受影响综合验收。下面“未答复/待确认”段落均为定案前历史。执行任务见[实施计划](storage_plan.md#已确认原接口迁移任务2026-12-13)。

2026-12-13 已实现生命周期退出审查完成：对照提交责任/Retain noexcept、pending TryAdmit/Set只增准入与只减返还、rollback/私有owner、GC水位/pin/零引用/身份及目录持久化→Native清理顺序，未发现需新增生产修改的缺陷证据。确认上一60项已包含真实私有rewrite/relocation的WAL前/持久后UNKNOWN与重开控制，未重复测试。此为root源码与既有运行证据审查，遵守不分agent限制，不假称第二独立审查者或全迁移完成，见[审查记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_2345_requirements_audit.json#implemented_lifecycle_exit_review)。

独立可执行的实现、默认容量/自动GiB和相应审查已完成当前证据；下一必需接口为原OperationId映射与原显式维护Schedule/Wait/Stop边界，已提出的范围问题连续多轮未答复。按用户“未决先确认、禁止擅自改设计”约束，不擅自选API/持久协议，不再靠重复已证矩阵制造进度。原未完成并行SQL是否额外补完是另一可选范围问题。整体仍有待办，后续接口施工及最终受影响消费者验收依赖确认。

2026-12-13 WAL前独立维护故障差项已纠正：真实SST输出失败插入本批容量复核时，原实现本批write_attempts/sequence未增却返回UNKNOWN，pending多保留162字节；Native准入后的压力分支也保留同一准入并在下一轮抛错。现在沿原before_write责任边界记录本批submitted，未提交出口返还推测pending并由原reject返回REJECTED；已进入边界的失败继续UNKNOWN，成功的并发写仍COMMITTED。私有Base保留/安全GC沿原协议。没有新增API、格式、阈值或资源权威。

pending/私有Base×复核/准入后压力四种真实交错RED→GREEN；最终默认相邻及11 SQL共60项通过、并发七项通过，0跳过，49/4秒，197项冻结一致，实际闭包构建及格式检查通过。两处夹具保护错误单独保留，未当产品RED；未重复全域/规模/进程矩阵。见[同一回收检查点 precommit_independent_fault](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_native_reclaim_checkpoint.json)。原接口范围等待原问题答复，整体未收口。

2026-12-13 WAL前独立维护故障分类审查启动：原Install在提交前发现已有维护故障时明确“未尝试”，当前Commit的catch仅判断整个domain.recovery，可能在自己的before_write尚未执行时将另一维护故障算为本批UNKNOWN，并因同一全域判断保留未提交pending准入。先用真实Native SST输出失败和既有文件系统容量复核接缝受控交错，分别覆盖pending及私有Base（测试RG字节配置仅为使原大小批分界可达，不改生产默认）；证明本批write_attempts/sequence不变、恢复仍fenced、结果非UNKNOWN、pending额度返还、私有文件沿原安全回收/重开。复用Native Env/FileSystem、原事务和Catch，不加生产测试hook/新协议；待真实RED后沿既有本批提交责任标志区分，不改变已进入提交边界的UNKNOWN/收据语义。仅必要定向及WAL/准入/回收邻接，不重跑规模/全域。

2026-12-13当前面板核对及远端整合：1af6fab491e集中编号2/3/4/5完成证据与剩余范围，复验7份原始日志及28项源码，保留65通过/1失败与后续修正，不改写全绿；纠正旧fold“不复制未更新列”的冲突指令。随后正常merge654e6ceeefe合入8eb2ff59f5b的CBO统计/探索来源生命周期修改，无存储/规范重叠；实际公共头/host/扩展/program闭包93.49秒构建成功，Rocks规划/归档/早期依赖及全部11 SQL共22通过、0跳过、22秒，194项冻结一致。原GiB/8GiB/资源/进程纪元未重跑；远端Q16/SAMPLE两项未决保留，不冒充全分支通过。见[核对及整合证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_2345_requirements_audit.json)。

2026-12-13 远端CBO整合验证预声明：本地文档核对1af6fab491e后正常merge 654e6ceeefe合入origin8eb2ff59f5b（产品51ccf0452bf），涉及Memo/rule_registry/statistics_provider七个源码/公共头及CBO测试，无存储/规范/专项文档交集，存储机制未改。远端既有Q16预算/SAMPLE两项失败保留原记录，不因合入声称全分支通过，也本轮不重跑全CBO或更改这些未决门。

公共头影响所用host/扩展/program实际闭包，先原生Release j8重建并核对真实对象；随后冻结源码/输入/产物，定向Rocks staged identity/filter、分析统计、facts SQL/归档provider隔离、早期依赖三控制、Live/退化/layout work，以及全部11个既有Rocks SQL。新Stats proof影响SQL消费者而不影响直接Base大小/GC/资源API，因此不重复48项API、GiB/8GiB或进程/负载矩阵；旧证据保留原纪元。未确认的原接口范围不施工。

2026-12-13 默认GiB健康L1后台消费者验收通过：复用原1,572,864行/192提交与默认RG、L1目标1GiB/硬限2GiB，显式准备两个健康源后由原worker替换。源合计1,630,138,016字节，输出主文件1,203,500,164字节及尾文件426,637,852字节；源2→输出2，不声称文件数下降。原RG编码/全行Base PK顺序、全值、旧快照、单RG重写、共享文件余下RG、GC与重开均通过。1项通过、0跳过、301秒；193项冻结一致，生产未改。Windows累计峰值工作集215,310,336字节，采样工作集峰值207,253,504字节，与宿主额度另列。见[同一物理内存检查点 automatic_l1_default_target](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_physical_memory_checkpoint.json)。

新夹具初次误要求唯一输出，依据原target封口代码在自动阶段前终止专属进程，保留前缀并标ABORTED_FIXTURE_INVALID；修正为允许RG尾文件后按预声明补跑此新增分支一次，未重跑旧显式GiB、8GiB、持续负载或进程矩阵。其余专项与原显式维护接口范围等未决继续，不能把该规模门当TB/无限长期或全专项收口。

2026-12-13 原显式维护入口的迁移边界待确认：冻结 Tablet::ScheduleMaintenance / WaitForMaintenance / StopMaintenance 已实现逐tablet请求合并、当前任务参数固定、完成统计/错误及停止等待；当前 BaseMaintenance 只有自动注册/循环与注销等待，没有对应显式入口。建议复用现有维护owner/Native调度，按表/tablet恢复：Stop只暂停该tablet的Delta/bitmap债务维护，WAL持久攒批落地、文件整理和GC继续；Schedule恢复该tablet并请求一轮；Wait等待当前请求并返回原统计或错误。由于旧单tablet Compact任务与当前综合后台阶段范围不同，已按用户“未决先确认”一次异步提出，不视为已批准，不改生产API/实现。原 OperationId 与未完成并行SQL范围待决保持，不重复询问资源复用/软延迟；独立默认GiB自动聚合验收继续。

2026-12-13 GiB夹具修正及重跑依据：新夹具误要求约1.5GiB全部合为唯一文件，与原目标封口规则不符。已在真实自动阶段之前依据 storage_data.cpp 原writer达到target即finish的代码确认，终止经PID/父子命令验证的专属测试进程，保留794,624行/82.123秒前缀及全部日志/物理内存采样，标ABORTED_FIXTURE_INVALID，不算产品FAIL或规模通过。改为验证全部源文件退役、至少一个输出达到1GiB、每文件≤2GiB且允许RG尾文件；新增报告原源/输出数及最大实际输出字节。原旧快照不能跨进程重建，因此需要按修正夹具新跑这一分支来证明完整快照/退役/GC链，不重跑旧显式分支或其他长矩阵，生产一字未改。

2026-12-13 默认 GiB L1 自动聚合验证预声明：已核对原 GiB scale 用显式 StageBaseRelocation 生成≥1GiB文件，原健康L1后台消费者只在缩小目标与RG数控制中有证据，不能混为默认目标的真实后台发布。复用同一隐藏 scale 测试、原1,572,864行/1024字节VARCHAR/192提交、默认RG与L0/L1限制及shared Native owner，新增测试配置 DUCKDB_ROCKS_BASE_SCALE_AUTO_L1=1：准备两个各自小于默认1GiB目标、合计≥1GiB的健康L1文件，再由原BaseMaintenance消费，原两个源文件退役，输出至少一个达到1GiB目标且所有文件≤2GiB；达到目标后封口，允许完整RG尾文件，原RG/PK/ordinal/全值、长快照、单RG重写、pin/GC/重开控制继续。生产源码、默认值和预算不变。

本次只运行新增自动分支一次，不重跑已证显式GiB分支、8GiB pending、持续写入和进程矩阵；旧证据缺真实默认目标自动消费者，因此值得此范围。沿原8分钟测试内deadline与600秒runner界限，原生Release j8构建后冻结输入/产物，独占build与数据；复用既有scale memory采样器/原runner记录phase及物理进程内存，不自建基准框架。结果只证明默认GiB自动L1闭包及该fixture，不声称TB/无限长期或性能收益；有失败先保留现场，不自动再跑整规模。

2026-12-13 原 concurrent Reclaim 故障顺序纠正完成：上一入口迁移遗漏了“普通写尚未完成时，维护失败不等 writer 即发布故障”的原协议。受控 Native Write 持 domain.gate 时，维护失败需等待写结束的真实 RED 已复现；现在同一恢复权威分别保存写与维护故障位，维护发布不取写锁，后完成写成功仅清自身位，维护位仅 reopen 释放。删除旧 writer 引用及重取锁分支，不新增持久状态/版本/调度/资源权威，原并发写结果与收据语义保持。

完整成功/失败组合及双失败两种完成顺序均已控制；最终默认故障/事务/GC/pending等待/后台关闭相邻48项通过、并发rewrite-all 4项、Pause+noop回退8项分别通过，0跳过，40/2/3秒，193项冻结一致、实际内部头依赖闭包及格式检查通过。前轮“写先结束”证据未被冒充此门，检查点已明确修正旧review结论，见[同一检查点 recovery_fault_order](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_native_reclaim_checkpoint.json)。C5/C6/S6/S7及原待决范围继续，不机械重复全存储/规模/进程矩阵。

2026-12-13 原 concurrent Reclaim 故障顺序差项：冻结原 `concurrent_reclaim_cases.h` 已覆盖写入未完成时维护独立发布 UNKNOWN、写成功不得清维护故障，原 Reclaim 的 Outcome 明确不等待 writer。现 Native Fence 重新锁 domain.gate，前轮仅验证“逻辑写先完成”的顺序，不能证明原协议。先在既有 StackableDB 测试包装器加入受控 Native Write/CompactFiles 交错 RED，随后复用 domain 恢复权威，分开进行中/残留逻辑写与维护故障位，维护位仅 reopen 清除；仍一份恢复栅栏，沿原入口统一判断，不新增持久状态、版本、调度或准入权威。验证成功/失败四种组合、未结束写锁下维护返回、后完成写不清维护位、资源归还及重开；稳定后仅必要故障/事务/GC 邻接，原生 Release j8，禁止运行中修改源码。

2026-12-13 Native SST/真实域联合控制完成：同一 catalog/default CF 实测 Base+pending、PK/Delta/bitmap、旧快照及回滚后的私有视图、跨 tablet/表数据、既有 prepared、receipt；每闭包检查读取/locator/source identity，物理回收不增逻辑序列、不使 prepared 冲突。原 RG rewrite 后再次 SST 回收，旧视图仍可读已退休 Delta/bitmap，旧 Base 在最后视图释放后仅由原 Base GC 删除；重开验证重定位、删除、pending 载荷与隔离表数据。冻结原生产调用链未发现 Reclaim 后台消费方，保持显式入口，不自动增设后台 SST 任务。

仅新增测试与专项证据，生产及其他产物保持上一提交不变；初跑夹具的同表跨 tablet 重复 PK 正确拒绝，修为不同 key 后保留原唯一性。最终 default+原控制 8 项/并发 rewrite-all+逻辑写控制 2 项分别通过、0 跳过、2/1 秒，后者要求实际 SST 闭包数非零，193项冻结一致。见[同一回收检查点 domain_integration](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_native_reclaim_checkpoint.json)。此联合控制完成，不冒充全部调度、负载、恢复或 C5/C6/S6/S7 收口。

2026-12-13 原 SST 回收真实域隔离验证启动：上一切片已完成独立入口和底层边界，尚未用同一真实 Native 存储域联合证明 Base/持久攒批/PK/Delta/bitmap、旧及私有快照、既有 prepared 和 Base GC。复用当前 Catch bundle 与 StorageDomain/事务/Flush/StageCompaction/Reclaim，不新增生产 hook、调度或 API。核对原 storage/src、execution、program、translator_duckdb 的生产调用，未发现原 Reclaim 后台调用方，不因新入口而自动新增后台 SST 任务。

验证步骤：同表跨 tablet 及另一表写入，外置 Base 与 pending 同时存在；提交 UPDATE/DELETE 与私有回滚视图；显式逐闭包 SST 回收，验证快照和 locator、receipt、逻辑序列/prepared 不变；随后原 RG rewrite 退休，继续 Native 回收并验证旧视图/文件 pin，释放后仅原 Base GC 删除；最后重开检查全部产品状态。默认和原 clean=0 rewrite-all 两种进程配置分开，后者必须实际完成 SST 闭包，避免自动 compaction 已使默认无工作导致假覆盖。仅新增控制和必要邻接，不重跑全库/规模/CBO。

2026-12-13 原有 Native SST 有界回收入口已迁入：新增独立 `StorageDomain::ReclaimNative`，复用已迁 RocksDB bounded closure 原语；当前 `Reclaim` 继续负责外置 Base GC。范围按既定单 catalog/default CF，未宣称 tablet SST 隔离。原输入/metadata/闭包预算、session/seed 续传、取消、atomic/Pause/concurrent/clean/noop 开关与 UNKNOWN 栅栏均保留，metadata 租约覆盖 plan 生命周期；不新增 SQL、格式、调度器或资源权威。

Windows 原生 Release j8 实际依赖闭包通过；默认含相邻 41 项通过、0 跳过、15 秒。回退组合暴露测试把原默认64闭包误当1的假设，仅修夹具显式限制及默认断言，生产与其余产物未变；修正后 default 7、Pause+noop回退 7、concurrent+rewrite-all 8 项分别通过、0 跳过，193项冻结前后一致，计数有重叠不相加。提交前源码对照 review、格式与差异检查通过。详见[回收入口检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_native_reclaim_checkpoint.json)。该入口切片完成，后台消费者/综合隔离及 C5/C6/S6/S7 继续，不将它冒充整体收口；未重复全库/规模/CBO。

# S6 合并、回收、资源与恢复实施跟踪

## P0-1定位收敛实施（2026-12-09，当前Windows切片已验证）

用户已恢复P0/P1实施。真实Base/Delta写入先复现写满后仍为同一ID（1 != 1）的两个失败分支，再实现group元数据、追加/封存、持久ID分配及组内ordinal。分配复用持久O号段，新table的首group为命名空间内1，后续不复用，回滚/重开允许空洞。默认行数上限65536来自旧column_page_tablet.h，测试显式配置小边界，性能调优留在P1。

旧RowsetId、LayoutEpoch、ReconfigureEmptyRowset及对应路径已移除，不保留兼容包装。文件内旧rowgroup计数仅为Append批次索引，改称batch_index；稳定物理身份来自BaseReadScope中的RowGroupId。scan按同snapshot枚举group；同一输入跨组拆分、不同组同ordinal的更新/删除走统一Stage/ReadData。schema/manifest/commit及incarnation保留，prepared检查group存在性、普通表写版本及Base manifest generation，不允许原地改变group布局。

新格式：catalog.identity YHC1 v3；公共key/值及Delta记录v2；Base容器v2（根项80字节，rowgroup/batch/column坐标）；group元数据YHR1 v2（id/行数/range大小/sealed）；manifest YHM1 v3；退休记录YHRT v2。RowLocation为30字节，RowTarget固定部分82字节，Delta提交盖章offset为51，manifest项提交盖章前scope为24字节。未变的表结构YHT1及DROP标记YHDT显式读取v1。旧目录在native open前拒绝并保留，无升级/双读工具。

已观察：首版生命周期测试1项含Base/Delta两个分支通过；删除旧字段后的合同/Base/元数据组合26项通过；随后多group/ID重开、真实67584行SQL跨组扫描与UPDATE/DELETE/重插、维护/退休/DROP/WAL组合18项通过。两批有重叠，不宣称44项一次通过。格式同步初跑17通过9失败，根因是Base trailer硬编码v1、未变表头读取默认版本变化及损坏测试目录offset，修正后上述定向通过。编译中的旧聚合初始化fixture已同步，编译错误不当行为RED。

下一次相邻验证范围预先固定：新增rowgroup边界/旧目录保护、contracts/Base/chunk、transaction/snapshot/prepare、metadata规模/名字、compaction/reclamation/DROP/WAL、catalog/filter/native scan/DML identity，以及attach/ddl/scan/dml/transactions/upsert/rowgroups SQL。物理坐标和公共格式变化直接影响这些消费方，原68项与26/18项早于最新跨批/旧格式补充，不能证明现实现完整；采用精确tag/文件，不跑全库或所有领域清单。源/头闭包构建并核实真实依赖，格式化后执行此组合；性能/协议全域不重复。P0-1未完成前不勾选S6，不启动Linux/sanitizer/分布式。

最终结果：`p0-rowgroups-formatted-build`退出0；`p0-rowgroups-final-controls`98通过、0跳过、49秒。随后PK lookup移除对初始group=1的加载依赖，仅验证table/tablet命名空间；`p0-rowgroups-lookup-cleanup-build`退出0，rowgroups/native事务/真实dml/upsert控制9通过、0跳过、1秒，不机械重跑98项。源码/二进制与各批身份分别保留在[检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_rowgroups_checkpoint.json)，Ninja依赖检查确认storage_domain对象依赖公共合同及DROP/退休头。源码不再有旧类型/API，损坏目录与历史证据保留。此前工作区DROP实现一并适配新group并验证；P0-2的归属证明/未发布与UNKNOWN孤儿、P0-3/4及P1仍待完成，不勾选整个S6。

下列rowset/layout检查点为改造前历史，保留原源码/证据身份；与最新group合同冲突时以上文为准。

2026-12-09；活跃。S5当前Windows阶段已完成，执行[存储计划](storage_plan.md)S6及[设计](design.md)§6/8，不新增FE、RPC或分布式运行时。sanitizer、Linux及可能触发安全管控的操作按用户指令暂不执行。

## 源码复用审计与已定位缺口

- BaseSegmentWriter/Reader、PreparedBaseFile及文件/目录同步合同已存在；继续复用，不新增文件系统或列codec。
- StorageSnapshot/Transaction已有同native snapshot的manifest/Delta读取、稳定RowIdentity、布局检查、私有文件owner、收据/UNKNOWN和锁外PrepareCommit；维护须接同一PreparedCommit/WriteBatch发布，不能另造后台提交协议。
- 当前BaseEntry/EncodeManifest仅描述完整Base文件及行范围；ReadData对每个Base投影所有请求列，且同一Base order同时推进生命周期和所有值列。直接增加仅含一列的文件不能满足该合同，必须扩展manifest列覆盖及公共读取机制，不能为compaction另写扫描引擎。
- 当前Base的读取order沿用发布commit_version。锁外合并的输入水位与发布水位必须分开，否则发布前并发提交的新Delta会被错误遮蔽。被吸收范围必须包含列/范围/版本，不能按整个rowgroup删除。
- 当前MetadataChanges::bases为追加集合，BuildPreparedBatch合并旧manifest。维护需要显式替换选定列段的意图，仍复用同一元数据写集和原子批次；并保留旧snapshot的文件pin。DROP尚无物理回收，不以删除catalog记录当作GC完成。
- 现有StorageReservation/BufferManager/allocator及native cache/WBM owner可复用；尚未形成维护子限额、债务队列、持续写入背压与长快照历史的完整治理。固定预留不是精确RSS上限。

## 后续实施顺序

1. 固定manifest的列覆盖、输入水位与被吸收范围合同；新增只改一列不重写其他列、并发新Delta、旧snapshot、删除/重插和过期prepared布局反例，再实现通用供数与发布。
2. 在恢复引用及活跃pin共同保护下回收旧Base/Delta；有效引用缺失fail-closed，孤儿仅按可验证的未引用集合回收，不扫描清理未知目录。
3. 加入有界债务与维护配额、前台进展、取消/shutdown join，分别观测当前Delta和长快照历史，验证持续输入超过维护吞吐的背压。
4. 复用既有WAL/文件故障点；真实进程恢复用本测试拥有的子进程和确定性退出边界，避免外部任意进程终止、巨量分配或系统级故障实验。错误注入、子进程退出、硬件断电证据分开记录。
5. 按影响面选择定向、相邻及原生对照，归档Windows源码/二进制/结果身份；未满足必要门前不勾选S6，也不将未决资源/恢复转为独立遗留。

当前列覆盖/输入水位、维护原子发布及已退休Base回收切片已实现，见下文；DROP清理、未发布/UNKNOWN孤儿回收、维护调度/完整资源治理及真实进程恢复未完成，不宣称S6验收。

## S5收口后的实现裁决与首批切片

S5代码61421fd36e7已提交，合并远端两项仅CBO文档的变更后以245d3d00f19推送；源码与已验证二进制未因文档合并改变，不重复构建/回归。下一步直接实施S6，不重做S5整体审查。

1. 扩展现有BaseEntry/manifest，显式携带有效用户列集合与固定输入commit水位，生命周期列0仍由每个文件提供。新Base发布版本与数据覆盖版本分开；按列比较值版本，不能只因生命周期较新就把所有旧列标成已覆盖。普通完整Base使用全部列集合，列替换可保留其他列的旧引用，不新增平行reader。
2. 合并按现有Delta行范围边界准备，保留物理ordinal及layout，不为列合并重建PK索引或搬移幸存行。复用ReadData生成物理范围及生命周期，删除槽以明确的生命周期墓碑保留；新Delta的版本高于固定输入水位时正常覆盖新Base。普通Base中无效生命周期仍须报损坏，不能把所有NULL都静默解释为墓碑。
3. 维护意图进入同一MetadataChanges/PreparedCommit。纯维护不覆盖旧snapshot的table/rowset计数，也不因普通新Delta的table write_version变化必然拒绝；核对schema/layout及该rowset的manifest generation。manifest generation采用集中构造的同域固定宽度记录，与manifest同批发布，提交门只比较固定字段，不在门内重新枚举/复制完整manifest。普通Base INSERT也维护该generation；所有读取、恢复和GC消费同一键合同。
4. 被吸收Delta按列、行范围及输入commit上限收集并原子删除，包含已被新Base生命周期覆盖的列0记录；不删除并发新版本。原生snapshot继续保护旧Rocks版本，文件回收同时检查manifest范围/列覆盖、快照水位与pin。旧文件仅在其整个有效列/生命周期范围都有较新引用后退休，不能只检查某一列或首个range。
5. 现有catalog.identity直接使用EncodeSnapshot固定字节，无法独立表达新的磁盘布局。manifest新格式与独立catalog格式标记须同一切片落地；旧标记在打开RocksDB之前拒绝，保留目录全部字节。不改S1的Snapshot/Base容器v1黄金字节，不引入旧开发格式双读或自动清库。

首批测试先用真实BaseSegmentWriter生成只含生命周期及一列的文件，验证未改列仍从原引用读取、覆盖水位之后的新Delta不被遮蔽、删除/重插不复活；再验证新manifest编码、旧目录拒绝及提交fence。随后才接维护准备/发布API、GC和调度。此处是依据已确认设计作出的实施裁决，不是这些能力已实现或通过验收。

## 列覆盖/输入水位读取切片（2026-12-09）

- 真实文件反例首先因`Base projected column missing rows`失败；BaseEntry现在显式记录有序有效用户列集合，公共ReadData仅投影该文件负责的列，逐列维护值版本，文件遍历顺序不影响未修改列。
- 新Delta反例实际返回100而不是200：Base发布commit=5、覆盖输入commit=3，commit=4更新被错误遮蔽。读取现在使用输入commit及该commit内最大操作序，保留后续Delta，同时吸收输入commit内全部操作；普通INSERT Base仍使用原发布次序。
- 合并文件的NULL生命周期代表已删除物理槽，只有显式覆盖输入水位的文件允许。墓碑及新incarnation重插反例先因NULL生命周期失败，再实现读取；普通Base相同NULL仍拒绝，不返回半批。此切片测试用内部manifest fixture，尚非对外维护API。
- manifest升级为YHM1版本2，携带列集合和覆盖输入水位；catalog.identity使用独立YHC1版本2标记。旧Snapshot形式标记在RocksDB打开前拒绝。反例证明旧实现虽最终拒绝，仍先修改了空Delta目录；修复后目录保持空、标记全部字节不变。不提供旧开发格式双读或自动升级，Snapshot/Base容器v1合同不变。
- 第一次相邻组合47项通过、0跳过；输入水位GREEN初跑暴露Catch分支复用持久目录（前一分支commit=4保留至后一分支），改为各分支独立路径后2项通过。新增墓碑/重插及manifest编码往返后2项通过，原始失败均保留在本地独立run。
- 已fetch审查远端f54d49ffa92（原生CBO单目统计成本及其测试/证据），无政策/存储重叠，快进到796d30ce8b8。最终验证使用实际合并源码构建所用shell/扩展/程序依赖闭包。

最终相邻验证范围：列文件/旧格式反例、零列生命周期、事务/快照/合同、prepared发布及WAL故障、catalog/只读/实际扫描和DML/upsert SQL。原因是manifest编码长度/提交stamp偏移、目录标记及逐列合并改变了这些直接消费方；既有S5二进制证据不能覆盖本次磁盘合同，47项早期组合也早于水位/墓碑修复。采用精确tag及SQL文件，不运行全部存储、协议、优化器或全库清单，不做性能/全量ABBA；S6资源/GC/崩溃及S7性能尚未由这些测试证明。

最终结果：`s6-column-final-merged-build`构建退出0，`s6-column-final-controls`57项通过、0跳过、38秒，包含7个列覆盖测试分支及旧目录保护。源码/二进制哈希、每次RED/GREEN和未完成边界见[切片证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_s6_column_checkpoint.json)。下一切片为公共ReadData物理槽/生命周期输出、同域manifest generation和维护Prepare/Publish，不重做S5或机械重跑本组合。

## 维护准备/原子发布切片（2026-12-09）

`StorageTransaction::StageCompaction`使用原生事务固定snapshot，在完整Delta行范围内选列，复用ReadData物理槽/生命周期输出和BaseSegmentWriter，分批准备新不可变文件。删除槽保持原ordinal；不压紧幸存行、不重建PK。维护意图进入同一MetadataChanges/PreparedCommit，原子追加manifest并逐键删除该snapshot内被吸收的列/范围Delta（含生命周期列0），不修改table/rowset计数和普通写版本。当前一个事务每rowset准备一个连续范围计划，允许生命周期单独合并；不和普通用户写集混用。

manifest generation键集中构造为该rowset的ManifestKey后接字节`G`，值为8字节BE ManifestVersion；缺失代表初始generation 0。所有Base发布（含普通INSERT）在同一WriteBatch更新它。Prepare在锁外捕获该snapshot的generation并生成固定字段fence；提交门只读取固定宽度generation及rowset布局，不枚举或复制manifest。普通Delta更新/追加不改该generation，维护仍可发布；任一并发Base发布使旧prepared结果拒绝，两种发布方向都检查。schema/layout仍走同一提交栅栏。

初始5个发布分支全部因未实现维护API真实RED，随后发布/列覆盖/prepare组合5项通过。反向控制只临时移除普通Base写的generation fence，复现普通prepared Base在维护后错误COMMITTED（1而非期望REJECTED 2）；同时一个新增文件缺列测试把reader构造放在异常断言之外，已修正fixture。恢复产品源文件备份哈希162f34f064ea6094113a565a1a332d015303862763a86e35f0c757cb55b8dfb4后5项通过。另加范围外Delta保留、生命周期单独合并、跨2行批次的物理槽、UNKNOWN前后真实WAL IOStatus及重开、1KiB事务配额/非法范围/未知与重复列失败，格式化后compaction/prepare组合7项通过、0跳过。

最终相邻验证将在本次稳定源码上覆盖compaction、列覆盖、合同/旧格式、事务/快照/prepare、WAL、catalog/只读/实际扫描及DML/upsert。此次更改的是事务元数据合并、Prepare冲突栅栏、WriteBatch记录/stamp和ReadData公共输出；前切片57项早于这些机制，7项定向不足以检查全部直接消费方。仍使用精确tag/SQL文件，不运行全领域清单，不机械重复S5或性能ABBA。GC、维护子配额/队列/背压/取消/shutdown、真实进程退出恢复和S7尚未完成；错误注入+正常重开不是进程崩溃或硬件断电证据。

最终验证：`s6-compaction-admission-build`退出0；`s6-compaction-final-controls`61项通过、0失败、0跳过，39秒。包含7个发布/竞争分支、跨批槽位、4个准入失败分支及2种真实WAL注入模式。证据和源码/二进制身份见[维护发布检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_s6_compaction_checkpoint.json)。旧Base仍保留在manifest，新文件只替换读取时的有效列/生命周期；逻辑覆盖不等于已完成引用裁剪或物理回收。下一切片处理所有列/生命周期范围覆盖证明、manifest引用退休及snapshot/pin保护的GC，再接资源调度和真实进程恢复。

## 引用退休与有界回收切片（2026-12-09）

- Prepare在锁外证明旧文件整个生命周期范围及每个有效用户列，都由输入水位足够且发布次序更晚的引用覆盖。按区间并集检查，不因某一列或首个range已合并就退休跨范围文件；严格更晚发布使覆盖关系无环。引用移除与退休记录、manifest generation、已吸收Delta删除同WriteBatch发布。
- 退休记录复用CATALOG namespace的未占用`R + ObjectId`，不是另开DB或把MANIFEST namespace当根目录（后者要求非零table/tablet，首轮实现已由实际失败纠正）。记录带退休commit、tablet、完整BaseReadScope及BaseFileRef；退休版本在既有prepared batch固定偏移盖章。Base引用复制、覆盖区间和退休序列化的scratch在构造前预留，包括列集合容量。
- `StorageDomain::Reclaim(max_records)`有界扫描该队列，游标跨调用前进并在末尾回绕，阻塞项不永久挡住后续对象。当前manifest仍引用、活跃native snapshot水位早于退休版本、文件pin尚存均禁止删除。文件及目录持久删除后，才sync WAL移除退休记录；清理WAL状态未知时同domain恢复栅栏，不盲重试。文件已删但记录仍在可幂等重放；未知目录文件不参与扫描清理。
- 两个独立保护反控：只临时移除快照/pin判断，惰性旧快照和独立pin各自复现提前回收1而非期望0；原始2失败保留。产品头恢复备份哈希3c4849f42f9e704c2d29e47d2af5c2a3c9934904f67b88a9422f9d6104b8af96后相关组合10项通过。
- 审计新增物理身份反例：退休记录把正在使用文件的table ID改为另一ID时，原候选未拒绝回收。真实RED后，记录补齐完整物理scope，删除前复用Base reader验证文件身份/长度/元数据校验和；损坏当前引用、缺失当前Base、未来退休版本、只读、物理删除后重放及未知文件保留控制通过。这里只验证有退休证明的对象，不冒称完成DROP或所有孤儿GC。
- WAL注入同时覆盖合并发布的退休记录原子性，以及GC文件删除后、退休记录清理前/后的两种IOStatus失败；正常重开保持当前Base可读。错误注入和正常重开仍不等于真实进程退出或硬件断电。

最终相邻验证范围：reclamation、compaction、列覆盖、合同/旧格式、事务/快照/prepare、WAL、catalog名称、只读/实际扫描和DML/upsert。退休改变manifest列表/提交stamp并新增CATALOG键消费，scratch复制准入也影响普通Base准备；此前61项早于这些机制，10项定向不覆盖catalog名称及真实SQL直接消费者。因此在稳定格式化源码与合入远端CBO聚合成本修正54ce9c0297c后构建所用host/扩展/程序闭包，再跑上述精确组合；不做全领域清单或性能ABBA，不因文档收尾重复旧范围。

最终结果：`s6-reclamation-final-merged-build`退出0，`s6-reclamation-final-controls`68项通过、0失败、0跳过，40秒。来源、二进制哈希、RED/恢复及WAL证据见[回收检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_s6_reclamation_checkpoint.json)。下一步继续DROP的namespace/文件退休、未发布与UNKNOWN孤儿确认回收，再推进有界维护债务/子配额/背压/取消/shutdown及真实进程退出恢复；不据本切片勾选整个S6。

提交67512dced8d后，推送前fetch发现c984b0850f3：仅CBO集合运算成本、优化器测试及证据/计划文档，无政策或存储重叠，已合并为a071cb81353。存储源码与68项证据身份不变；原生host改变后重建所用依赖闭包，补`[rocks_reclamation]`、`[rocks_filters]`、`[rocks_sql_scan]`及dml/upsert SQL。理由是实际过滤对照包含EXCEPT ALL、默认/CBO及真实供数，而独立GC控制检查合入后的使用链；不机械重跑68项或冒称其是在新host上一批全绿。`s6-reclamation-setop-merge-build`退出0，`s6-reclamation-setop-merge-controls`7项通过、0跳过、27秒；新host哈希及命令已补入同一检查点，原68项身份保留。

## C6原页任务能力重新定位（2026-12-13，只读核对）

本节核对2578b634574时源码，不根据历史未勾选项重新施工已完成维护/回收。原column_page_tablet.h包含ColumnScanRange（group范围和每组半开page范围）、ColumnScanTaskPreparation、PrepareFullPageTask及CreateScanTaskWorkspace。原Prepare只允许未读的单Full页：计算包含所有输出切片的峰值并尝试预留；未预留保留同cursor串行Next/再次预留能力，空/剪枝任务返回0，取消/错误保持原合同。CreateScanTaskWorkspace验证同runtime父作用域，再用既有WorkspaceLimit::CreateWithCapacity领取整个任务容量。

当前Native ScanReadPlan和ColumnScanCursor没有对应range/PrepareFullPageTask公开能力；RocksScanState只持单一cursor，未override GlobalTableFunctionState::MaxThreads，继承值1。因此单游标已可正确供数不等于原任务能力完成，下一独立实施点应是原范围/单页预留接口及实际消费者，而不是重复完成过的维护worker或重开资源选型。

复用点已存在：storage/workspace_limit.h的tryReserveCapacity/CreateWithCapacity/hasPrepaidScanParent及宿主共享workspace，现有snapshot/不可变private owner、选择性读页缓存和Native TaskScheduler。原C5资源边界保持，不另建线程池/节点预算，不将未实现的页任务或并行SQL写成已验收；该方向独立于待确认的OperationId事务范围，可以继续推进。此为源码差项定位，尚无新接口运行验收。

## 原C6页任务实施步骤（沿原合同，不新增设计）

按writing-plans/executing-plans在当前分支实施，不用子代理/新worktree。原spec为冻结column_page_tablet.h/.cpp的ColumnScanRange、PrepareFullPageTask和CreateScanTaskWorkspace；workspace_limit.h既有预付容量是共同权威，范围先于预留、预留先于实际并行消费者，不能仅加MaxThreads就声称迁完。

- [x] 当前Windows范围前置完成，见下方证据；单页预留/共享workspace/实际任务消费仍需完成。原要求：storage_domain.hpp声明原四字段ColumnScanRange及OpenColumnScan范围重载；storage_domain.cpp在既有Native/private RG游标限定(after,through]和每组[first,past)页，不改默认全域接口/身份/格式。test_scan_cursor写编译RED，随后真实两RG/四页、Base+Delta+bitmap、旧/private视图、空/反向范围、投影/targets与原默认相邻GREEN。
- [x] 当前Windows接口切片完成，见下方证据。单页任务：同一cursor恢复PrepareFullPageTask；未读单Full页才可准备，先观察/保留原页工作集，按同一工作区预留完整输出切片峰值；不足返回未预留且仍可串行/重试，空/剪枝0，不提前消费第一批。原Next/staged互斥、取消/失败粘住及输出owner额度覆盖不变。
- [x] 当前Windows接口切片完成，见下方证据。子工作区：复用CreateReadWorkspace及WorkspaceLimit::CreateWithCapacity恢复原同runtime父作用域验证、任务一次预付/不重复计费、超限/取消拒绝与保留输出生命周期；不建立新池或等待自己持有的配额。
- [ ] 实际消费：在上述能力与定向边界稳定后接既有Native TaskScheduler/表函数任务状态，保持普通候选/成本及快照/metrics/取消合同；只有实际有界并行和串行保底证据匹配时关闭原C6任务，不以接口测试冒充SQL接线。每切片实际依赖闭包、定向/必要相邻和显式commit/push，不机械全域/规模复跑。

### C6范围前置检查点（2026-12-13）

[原范围证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_original_scan_range_checkpoint.json)：缺ColumnScanRange/重载的编译RED后，恢复原(after_group,through_group]和每组[first_page,past_last_page)；默认全范围接口委托同一游标。Native iterator及private RG合并同范围，页边界仍用原不可变逻辑网格，不按物理Base文件切身份，不新增codec/数据版本。

最终十项通过、0跳过、2秒，181项输入/产物冻结保持，公共头实际host/扩展/program依赖闭包及改动行格式/diff检查通过。真实两组四页拼接等于完整扫描，Delta/bitmap/旧快照、canonical targets、空/反向/越界范围、空范围predicate校验、范围内staged token/ReadSelected、整组pruning和private owner跨rollback均通过。首次实现脚本匹配旧缩进而未安装API，后续纠正后再构建；不冒称运行期缺陷。此前一项GREEN与最终十项重叠，分纪元保留。

下一步直接恢复未读单Full页PrepareFullPageTask及既有父workspace预付合同：原Prepare先通过AdmitReadPage保留Base/Delta预检与页工作集，不先解码用户输出；未预留仍能普通Next/重试，空/剪枝为0，所有输出切片保留容量。Native已有ReadPageWorkspaceBound/ReadData及compaction页Delta预检可复用核对，不能用读取并消费第一批替代准备。范围能力只是此原任务前置，不关闭C6/S6/S7，不声称SQL已并行。

### C6单Full页准备及任务工作区检查点（2026-12-13）

[原任务接口证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_original_scan_task_checkpoint.json)：恢复未读单页PrepareFullPageTask和同runtime的CreateScanTaskWorkspace。准备保留原页及编码Delta工作集，不解码用户值、不消费首批；峰值包含全部输出切片。整峰值不足返回未预留，保留串行读取或释放占用后重试；空/剪枝任务为0。复用原WorkspaceLimit预付能力和ReadDataCache/Delta读取，Full准备不建立稀疏ordinal映射，指标只计一次。取消/失败粘住，关闭cursor不提前释放仍由输出持有的额度。

公共头实际host/扩展/program闭包构建成功；最终28项通过、0跳过、9秒，181项冻结及改动行格式/diff检查通过。包含长字符串、1024字节PK、私有Delta owner跨rollback、外部占用重试、串行回退、任务子作用域单次计费及取消后输出保留。前面1/2项控制与最终组合重叠，分别保存不相加。预算结论为既有workspace合同，不宣称RSS或所有独立host元数据都由任务预付。

下一项是实际Native任务消费者：核对现有有界RG枚举、SnapshotCore缓存并发及共享预算，再接表函数global/local状态和原生调度。仍不能只修改MaxThreads，不能引入新线程池、无界任务表或等待自身输出额度；接口通过不关闭C6/S6/S7。

### C6实际消费者的原方案映射（2026-12-13，只读核对）

已按冻结原HEAD核对原并行扫描spec/plan，见[映射证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_original_scan_consumer_audit.json)。原任务接口没有生产调用方，原专项也明确尚未完成真实source并行；其既定方案是先single-local，再接有界任务。当前迁移不能越过该阶段，也不能将旧未完成项描述为已完成迁移。

下一切片严格沿原方案：global保留配置/唯一领取权，local真正拥有cursor、TableFilterState及ExpressionExecutor，完整范围只由一个local移动领取，MaxThreads保持1；绑定对象身份和global/local归属校验，拒绝缺失、重复或跨global混用。现有直接回调测试迁入init_local，删除null-local旧用法，不增加兼容回落。Full/staged、指标累计、EOF/失败和保留输出共同验证。之后才接真实多worker。

原任务枚举明确复用GetStats的BaseScanLayout及max_groups/max_input_bytes/after_group_id，不请求Delta布局或值载荷。当前GetStats已有共享workspace和private overlay支持，应直接复用；维护枚举器只支持committed，不能用于SQL私有视图。SnapshotCore元数据方法已有递归锁，但锁存在不等于并行资源验收；实际生命周期/缓存重复加载和额度进展仍随消费者验证。公共OperatorMetrics已有数值source/snapshot原语，不另建指标合并通路。

### C6 single-local已接线（2026-12-13，当前Windows）

[执行与验证证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_original_scan_local_checkpoint.json)：global只保留唯一待领取执行计划和绑定身份；init_local移动领取同一计划后，local拥有cursor、TableFilterState、ExpressionExecutor、失败状态及指标source。过滤状态和执行器在local初始化，原已重映射的表达式/谓词RHS不额外复制。借用的过滤模板由Native PhysicalTableScan静态/动态filter owner保活，初始化后释放该临时引用。锁保护一次领取，绑定内容相同的另一FunctionData也不能领取；缺失local、重复领取及跨global混用拒绝。原调用绑定不匹配后的粘住失败语义保持。

17处既有直接初始化调用已迁入init_local，删除旧null-local用法；公共指标仍用现有数值快照，不新增归并通路。编译及宿主/扩展/program实际闭包通过，新注册入口真实RED→GREEN；最终28项通过、0跳过、61秒，181项冻结保持。MaxThreads仍1，未接实际并行任务。

补验发现MySQL节点策略旧断言仍要求小批INSERT同步生成Base，已按确认的pending/WAL方案和现有SQL控制同步：事务内INSERT成功/rollback，跨会话读到节点设置，节点reset后表覆盖仍保留。生产写入逻辑未改。真实MySQL wire Rocks DML/默认-CBO/事务、该节点策略及base_node_policy SQL三项通过、0跳过、1秒；最终182项冻结和改动行格式/diff保持。28项命令中的不存在mysql.test模式没有选择任何MySQL用例，不计覆盖。

下一步保持原任务枚举/准入方案：GetStats只取有界BaseScanLayout，不提前读取Delta载荷；global分发有界页任务，local独占状态，资源不足仍可单worker推进，取消/EOF/失败须唤醒及排空。真实多worker、staged动态峰值和进展/性能验收仍未完成，C6/S6/S7继续活跃。

### 页任务接线前的原拒绝协议校正（2026-12-13，当前Windows已验证）

冻结原column_prepared_page_cases.h明确要求：staged token遭PrepareFullPageTask拒绝后仍可ReadSelected；column_page_tablet.cpp在GuardReadCall内直接返回InvalidArgument，不调用Stop。当前Prepare把资格拒绝放在统一Fail捕获内，清掉pending/缓冲并粘住错误，已偏离原协议。先扩展现有rocks_scan_task_prepare：已开始ordinary及非单页拒绝后可继续读取，staged逐批拒绝后原token/晚列和无重复读指标有效；观察RED后仅将调用资格校验移出破坏性失败路径，保留实际读取/资源/取消的失败处理。随后定向及相关普通/staged/SQL回归，不重复整域或规模测试。真实并行消费仍独立活跃。

本校正同时补原Task3已完成但迁移尚缺的并发控制：共享GetStats Base页布局枚举同RG三页，在同一scan额度预付后交给现有Native TaskScheduler三个实际worker读取；预检不解码/不重复Get、范围并集与canonical target、销毁原view后完成、已完成输出继续持有额度和取消后最终归零。只扩展既有test_scan_cursor，不新增生产线程/队列/预算或审计共享整数；这不是SQL并行接线验收。

[本轮证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_original_scan_prepare_refusal_checkpoint.json)：资格拒绝导致后续Next粘住的真实RED后，仅将Prepare资格校验移出破坏性失败捕获，既有终止错误优先和实际读取/取消失败处理保持。非单页、已开始ordinary拒绝后可继续；staged每批拒绝后原token/晚列有效，拒绝不增加Get或Base解码。原staged-only反例未单独执行，不冒称独立RED。

同RG三页经共享GetStats Base布局枚举及同一4MiB额度预付，Native REGULAR池三个worker同时进入有界门，随后各自完整读取。预检后提交id4更新及id6删除，最新视图五行；销毁原view后旧任务仍返回六行旧值、既有Delta和canonical group/ordinal，读取不增加Delta Get。任务结束及父取消后额度仍随保留输出，最后释放归零。无新生产线程池、队列或审计共享整数。

最终17项通过、0跳过、8秒；187项输入/产物冻结及改动行格式/diff保持。公开/内部API不变，实际host/扩展/program闭包构建通过，后续只重编新增控制。测试曾误用不存在DELETE_ROWS枚举，修正为既有DELETE后编译通过，不计运行缺陷。原1/2项控制与最终17项重叠，不相加。SQL source仍MaxThreads1，真实有界任务队列/阻塞唤醒及并行SQL尚未接线，C6/S6/S7保持活跃。

### C6共享读视图累计RG缓存校正（2026-12-13，当前Windows已验证）

原ReadView::Impl只保留schema/head/Native snapshot，不将历次访问的RG/manifest累积为视图常驻；当前SnapshotCore::RowGroup与Bases返回独立值副本，但将全部访问对象留在metadata限额内，只有ColumnScanCursor显式释放，点查/Read/维护等会累积。这是主文档已登记的C6缓存差项，也是页任务共享视图前置。复用既有metadata_gate、row_group_charges和ReleaseRowGroupCache，不新增缓存池/参数/持久格式。

先在test_domain_metadata新增单view、小metadata额度、多个单行RG的顺序Read/Lookup和保留输出反例，分别覆盖pending及外置Base；旧快照跨更新仍正确。RED后只在原RG缓存准入不足时释放既有可重建RG项，Table保留及单RG/manifest本身超限拒绝不变；准入/异常回滚按当前加载项实际已收字节核对，避免释放旧项后恢复陈旧used。核查所有返回均按值/独立pin，不释放活跃输出。之后原metadata预算、PK/列读取、维护、Native页任务和SQL相邻验证。真实SQL任务队列/唤醒仍独立未完成，不以本项替代。

[缓存校正证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_snapshot_rg_cache_checkpoint.json)：8192字节单视图访问第3个pending RG即失败的真实RED后，复用原metadata锁/占用表/释放方法，在必要准入不足时淘汰可重建RG/manifest缓存；不增大额度、不新增池/参数、单对象超限仍拒绝。Table/RowGroup异常只退本次已收字节，不恢复淘汰前的陈旧used。返回的目录/manifest按值和独立pin保活；Prepared group fence已有Native快照key保底，缓存缺失不跳过冲突验证。

pending及外置Base各32单行RG在同一8KiB视图完整Read/Lookup，保留旧输出跨淘汰/更新/视图销毁正确。未来提交manifest在已淘汰旧缓存之后仍被拒绝，额度等于表/实际缓存及显式占用之和，无半成品缓存；归还占用后合法RG可再载入。Native三worker控制另加8KiB跨三RG分支，有界GetStats max_groups1按真实续扫值枚举/释放布局；旧同RG三页分支保留。两种分支均验证冻结旧快照、预检/逻辑Get及输出最终释放。

内部头实际host/扩展/program闭包构建通过（105秒），最终61项通过、0跳过、25秒，187项冻结及改动行格式/diff保持。覆盖元数据、PK/列读、原维护/多RG/选择/GC、prepare退休栅栏、普通/private/staged及真实scan/dml/upsert SQL。原1/2项控制重叠不相加。未测RSS/性能，不宣称改善比例；本轮只纠正原读视图工作集边界，不关闭实际SQL页队列/唤醒或C6/S6/S7。

### C5/C7原运行时bitmap合并阈值入口（2026-12-13，当前Windows已验证）

冻结原Tablet::SetBitmapMergeLimits(max_operands,max_bytes)已实现：writer排他下修改现有head，publication_revision递增并持久安装；0/0会使后续删除物化bitmap，而不是追加merge operand。当前仅创建选项和持久head字段，缺少运行时入口，属于已有能力遗漏，不是原未完成的并行SQL施工。

沿现有Native事务增加SetBitmapMergeLimits(table,tablet,max_operands,max_bytes)：复用Table/Head、TouchTablet、现有表写版本fence与同一Prepare/Commit，方法本身不直写DB，不更新域级创建默认，不新增SQL/格式/资源权威。原单命令映射一个Native statement/commit；配置与同事务删除原子发布，旧快照固定旧head。Table定义保持，仅沿现有写fence避免陈旧head覆盖并发写；单tablet值修改不影响同表其他tablet或其他表。

先缺API编译RED，再验证禁用/重新启用、同事务DELETE原Put/Merge债务、Abort/Rollback、旧快照/私有视图、scope/只读/重开和双向陈旧提交。使用原WAL注入补配置发布前/Sync后UNKNOWN及恢复栅栏。只复用现有头/发布/bitmap机制，原SetBitmapMergeLimits测试作为行为基准，不重开已确认资源复用边界。

[本轮证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_bitmap_runtime_limits_checkpoint.json)：缺API编译RED后补原运行时入口，未变更bitmap算法/格式/创建默认。现有Table写fence保证双向陈旧提交被拒绝，TouchTablet按原statement递增revision；单tablet配置和同事务DELETE通过同批发布。原0/0后实际持久debt为0 operands/1 baseline input，旧/私有view、Abort/Rollback、其他table/tablet、重开及重新启用均通过。

真实WAL追加前及持久sync后错误均保留UNKNOWN/recovery；已打开事务的setter也不能越过栅栏。重开收据与head/删除分别一致为旧/新，无部分配置；后续setter可继续。中间三项2通过/1夹具失误为只读BeginStatement在断言外先拒绝，修正夹具后生产不变。最终39项通过、0跳过、12秒，187项冻结、公共头实际68动作依赖闭包（122秒）和改动行格式/diff检查通过；前面2/3项不与最终叠加。

C8同时校正活动storage_plan/implementation_plan/design中仍指向incarnation、rowset/layout epoch、禁止累计Delta及废弃CompactionPlan接口的指令；历史验收计数不改写。extension/rocksdb与test/rocksdb限定源码搜索旧标识无匹配，不等于完整C8已验收。原未完成的真实并行SQL source本轮是否补完已提请确认；未获确认不新增消费者，原API迁移与其他验收继续，不暂停总体目标。
