# Base 文件与持久攒批实施任务

## 最新用户确认：三项审计纠正按建议实施（2026-12-12）

用户明确“都按你的建议”，覆盖下方三项历史待确认状态；授权不等于实现或验收。继续当前分支施工，不新建worktree、不重新讨论已确认边界。

1. **P0 完整RG列fold**：保留原fold资格、RG ID/ordinal/PK及选中Delta吸收语义；物理上复制未更新列，与更新列一同打包成一个完整不可变RG Base。接受额外读写放大，原子切换全部引用，旧快照及共享源其他RG继续有效；原输入/输出/工作区/批及Native预算保持，超限拒绝。删除逐列页创建文件的废弃路径。
2. **P1 健康L1聚合**：同表同tablet，至少两个各自小于现有L1目标的健康L1文件，累计物理大小达到目标（默认1GiB）才触发。复用完整RG纯搬迁、任务独占输出、原发布/快照/GC和预算，L1默认硬限2GiB。不新增年龄/数量触发，低流量尾部暂留；不吸收Delta/bitmap或改RG/ordinal/PK。
3. **P1 可选文件数**：按每tablet统计受管理Base物理文件，L0/L1均计入，同文件多RG计一次；包含有效、退役未安全删除、已登记未发布输出。节点默认/表覆盖，默认0关闭，80/100/60比例保持；不增加前台软延迟。硬限制针对需要新增Base的前台准入，必要维护沿原空间/资源证明继续；实际卷磁盘统计保持独立。

实施按1→2→3。每项先运行可暴露缺口的定向RED，再实现并验证同族/原子冲突/旧快照/取消/UNKNOWN/预算及重开，更新证据后及时提交push。复用原reader/writer、发现游标、Native资源、WAL/原子批和测试runner；不新增持久层/并行维护框架。最终稳定后按实际影响决定必要组合，不机械重复已通过规模/进程矩阵。

## 当前生产施工队列（2026-12-12，默认启用机制Windows组合检查点完成，专项未整体收口）

本表是当前优先级与依赖入口，替代下方历史“下一步”描述；历史测试与检查点保留各自源码/运行纪元，不合计成整体完成。目标仍是完成全部 P0/P1；已实现项保留证据索引。最新健康L1审计复现RG计数预算边界，0.1项优先于进一步扩规模，用户已确认并已完成本切片定向验证；第6项综合资源、恢复和规模验收继续保留。

| 顺序 | 生产事项及验收状态 | 当前事实与依赖 | 完成证据要求 |
| --- | --- | --- | --- |
| 0 / P0 | 列fold单RG单文件（已纠正） | 已将原逐列页建文件路径替换为完整RG单文件；保留原RG/ordinal/PK、Delta吸收、原子发布和快照/回收语义。增加未更新列复制成本已获确认 | 已实现完整RG换文件，删除逐页建文件路径；32项定向/相邻、自动债务1项及SQL/工作区检查点见文末，不冒充整体专项验收 |
| 0.05 / P0 | 恢复原tablet维护/写隔离（当前Windows组合通过） | 原60秒持续598次写入未见Base发布，停写后才清空；只读原a81b9c39871证实原tablet writer与迁移整表乐观fence不等价。用户已明确按建议继续，不再待确认 | 原暂停隔离、失败资源退出及满压力组件均有RED→GREEN；最终7项定向和105秒完整持续门通过，407次提交、各scope2次负载内发布、实际尾部不超过23.974秒；403 C++＋11 SQL组合414项通过、0跳过、347秒，见文末 |
| 0.06 / P0 | 受保护维护的表级pending合计（已纠正） | 原8GiB实测发现跨tablet合计覆盖，0.076秒小型RED证实；沿原gate和原子批固定宽度stamp重验表合计，默认值/格式不变 | 5项直接＋78项去重相邻及2项最终控制通过；实际8GiB硬等待/恢复/清空/旧新全值前缀通过，原长run保留夹具FAIL；同保留目录26秒回收/重开/三级计数/资源归还续验通过，见默认容量证据 |
| 0.1 / P1 | 健康L1自动聚合（计数分离已实现并定向验证） | 原文件整理消费者已接同表同tablet健康小文件聚合；至少两个各自低于目标的文件，累计物理字节达到现有L1目标才纯搬迁，不新增年龄/数量触发 | 原33项相邻/SQL及22项冻结WAL保护保留；已按确认分离为节点默认4096/4096，候选发现64及原预算保持；256RG两组自动正控制、4096RG快照子预算拒绝控制通过，见文末检查点 |
| 1 / P0、P1 | 维护准入与租约进展 | 已实现：Base不持bitmap merge lease，真实维护按原Native/宿主按需准入，默认1GiB，普通128MiB保持；完整524288行RG重写提交/重开和自动落地已GREEN，见文末检查点 | 原直接及37项相邻/WAL/SQL保留；新增自动Base/真实bitmap flush/WBM stall联合进展及相邻6项通过，见文末。已有取消/联合压力另有具体证据，不将短控制冒充长期容量 |
| 2 / P0 | 新 RG 创建默认 | 已实现并验证：新tablet524288行/128MiB，已有持久策略保持。完整默认RG重写提交/重开、宽列目录、bitmap、多RG打包及SQL跨新边界通过 | 28项定向及相邻/SQL通过、0跳过、16秒；见文末新默认检查点。生产规模证据继续进入第6项，不将默认切换冒充规模验收 |
| 3 / P0、P1 | 自动 Delta/bitmap 债务维护 | 已接原worker第四phase及原StageNextCompaction；原RG索引有界发现、逐tablet冻结上界、64候选续扫，原fold/rewrite及原子提交保持 | 两分支运行RED→GREEN；70RG/单iterator/旧快照/重开、发现边界和WAL UNKNOWN通过，最终27项相邻/SQL通过。联合压力/吞吐与综合恢复继续并入第6项 |
| 4 / P1 | 组合内存与硬背压治理 | pending tablet/node硬/恢复已实现；本轮内存70/90/50已接原Native节点迟滞与原提交等待/重验，加入膨胀预测和WAL前实际占用复核。前台软减速继续后置 | 5项内存控制/58项相邻、三条件联合控制、两域六tablet八阶段及进程组合均有分纪元证据。实际8GiB节点容量已按独立前缀/续验闭合，S7布局与SQL成本有原纪元证据；不以这些证据冒称TB/无限长期容量 |
| 5 / P1 | 磁盘与可选文件数治理 | 已接实际卷20/10/25共享迟滞、查询失败前台拒绝、与memory/pending联合等待及WAL前复核；维护原绝对空间证明保持。文件数按每tablet80/100/60已接，默认关闭；I登记和安全GC同批增减物理拥有计数，维护继续原预算进展 | 9项磁盘/内存控制通过；相邻原批次65通过/1旧夹具失败，修正后3项准备批控制通过；卷状态共享计费/最后owner释放、其他健康卷、双向压力恢复及真实WAL覆盖。文件数29项相邻、一次组合399通过/旧夹具修正后1通过及6实际进程点通过；更长期过载/空间/规模继续 |
| 6 / P0贯穿、P1收口 | 综合T8与规模证据 | 已有局部文件/WAL/创建/明确放弃/GC进程窗口、取消关闭、多代历史和连续微水位证据；它们不证明长期资源边界。已有1572864行/约1.5GiB实际Base的长快照、单RG重写、回收及重开检查点通过；两域六tablet八阶段384MiB持续生产、356次反复等待及尾部自动清空已通过（634秒）；GiB真实进程峰值工作集约222.4MiB/私有提交约216.4MiB、历史文件回收与重开通过，范围见文末，最终综合依赖第1—5项真实生产行为 | 持续超维护吞吐、多tablet/多域、长快照及历史占用、组合压力/并发恢复，预声明影响面并冻结后做必要一次综合/规模，不因链接变化机械重复 |

2026-12-12最新施工结论：三项审计纠正均获用户确认并已实现，列fold单RG单文件、健康L1按目标自动聚合、每tablet可选物理文件数限制均有定向/相邻证据。最新一次当前存储组合399通过/1旧手工安装夹具漏计数，夹具修正后失败项通过；生产不放宽下溢/UNKNOWN，6个受影响真实进程退出点通过。当前生产入口不重复施工，下一步聚焦第6项的长期/更大规模与整体专项验收，不把Windows功能检查点冒充TB/百亿行验收。

| 本次2/3/4/5审计项 | 当前实现/证据 | 真实未完成边界 |
| --- | --- | --- |
| 2 新RG默认与原持久几何 | StorageOptions/新head为524288行、128MiB，原head保留；RG默认/完整RG容量/领域组合检查点 | 已实现Windows功能，不再只改常量或重复默认验证；完整单RG单文件合同已随fold纠正验证；更大规模保留在第6项 |
| 3 自动Delta/bitmap维护 | 原worker第四phase、有界原RG发现与StageNextCompaction；27相邻、UNKNOWN及组合证据 | 调度/原身份及列fold单文件布局已实现；已纠正单文件布局，保留原fold身份和原事务语义；不重复原默认/调度施工 |
| 4 联合内存/pending治理 | 原节点owner/70-90-50、原等待及WAL前复核；直接控制、两域持续负载及压力进程退出 | 前台软减速按用户后置；更大规模/长期资源证据保留其范围，不新增资源权威或机械重跑已证路径 |
| 5 实际卷磁盘/可选文件数 | 实际卷20-10-25、容量错误拒绝、联合恢复及原绝对空间维护已实现 | 文件数80-100-60每tablet消费者及健康L1小文件消费者已实现；生命周期/原子批/旧快照/UNKNOWN与相邻、进程证据见文末 |
| 当前组合/规模检查点 | 一次400组合399通过/1旧夹具失败，失败项修正后通过；GiB/实际内存/持续负载及进程恢复各自保留纪元 | 新发现的三项生产缺口已分别纠正并验证；整体P0/P1长期资源与TB规模仍不能据局部证据关闭 |

2026-12-12最新组合结论：当前2/3/4/5生产机制和三项已确认纠正均已落地；原规模/连续生产证据保留各自运行纪元，最新400项组合保留399通过/1夹具失败的原记录，失败夹具修正后通过。文件数仍默认关闭，前台软延迟与复制仍后置；继续第6项，不重复资源复用选型或整域/旧进程/慢规模。

2026-12-12最新用户决定：前两项按建议实施，具体为bitmap回调专用merge lease、Base复用原单任务/工作区/Native准入，维护1GiB资格改由真实维护提交识别；磁盘按实际卷共享，容量查询失败明确拒绝相关前台写入。前台软水位减速先不做、以后再议，25ms算法撤出当前施工范围和退出门；现有软水位提前触发后台、硬等待/恢复及原取消/UNKNOWN不变。此前三项确认阻塞已解除；本段覆盖下方相反历史等待记录，确认不冒充实现或验收。内存/磁盘/可选文件数的硬水位及恢复治理仍须实施，不因软减速后置而删除。

本轮静态审计读取 `native_resource_options.h`、`native_resources.cpp::TryAdmitWrite`、`base_maintenance.cpp::Run/RunPending/RunFiles/RunL0`、`storage_domain.hpp::StorageOptions` 与已有准入/配置消费入口。只更新施工队列，无生产/测试改动，不构建或重跑测试；此前 a955b3b01f5、990bfc3ca0b、53252356d92、909ed142a33 的检查点仍保留其明确范围。

2026-12-12 C8最新投影成本集成通过：在879a7ff580f检查点后再次正常合并远端570d2a2abd2，合并身份a9f1851aafd；7个新增生产/测试路径仍无存储/规范交集。Windows实际依赖重建成功，受原生投影构造与选计划变化影响的11个存储SQL全部通过、0跳过、2秒，139个源码/输入/产物冻结不变；未重跑不受该后续影响的存储API/进程或CBO全域。见同一[集成证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_unpublished_reclamation_integration_checkpoint.json)的projection_followup，17项旧检查点保留原纪元不混用。存储源码逐字等于8f6fa3bb68a，P0/P1剩余登记内部kill、缺目录/OS错误及组合恢复继续。

2026-12-12 C8检查点远端集成通过：存储提交8f6fa3bb68a已正常合并远端15020607c91，合并身份879a7ff580f；远端19个CBO/过滤生产/测试路径与本轮存储/规范无交集，存储源码和测试逐字保持。当前Windows实际host/rocks/test/program闭包重建成功；11个存储SQL及6个登记/回收直接控制共17项通过、0跳过、6秒，134源码/输入/产物冻结不变。见[集成证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_unpublished_reclamation_integration_checkpoint.json)。原70项与18+8进程证据保留各自纪元，未因链接变化重复全存储/CBO/规模验收；本次不代替远端CBO专项验收。P0/P1与登记内部kill、缺目录/OS错误及组合恢复继续。

2026-12-11 P0-2/C8未发布归属回收已接入原ReclaimFiles：复用原收据判定、gate/pin、Native准入/WAL与Base头/目录校验；R/I候选共用max_records/metadata预算并交替优先，处理前复核登记，UNKNOWN/活跃pin/F或退役/身份矛盾不删除。完整与64/96字节未完成输出、缺失文件、只读/16分支身份/预算保护、低ID UNKNOWN与退休pin不饥饿、普通两表大批同事务只放弃一个输出及私有视图均通过。Native登记准入拒绝后可进展；清理I的实际WAL写前失败/同步后报错已验证原恢复栅栏及幂等1/0重放。审查另实证FileExists=false不能证明缺失的RED，改严格NULL_IF_NOT_EXISTS打开并返回真实存在状态，正常隐藏文件正确移除，损坏头保留I。最终相邻70项通过、0跳过、31秒；原18进程矩阵通过，严格打开修正后仅重跑受影响8场景亦通过，所有保留Base哈希不变，拒绝创建者的输出被清理、原数据/收据保持。115最终源码/输入/产物冻结不变、实际依赖闭包/格式/Black通过，无全域/CBO/规模重复。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_unpublished_reclamation_checkpoint.json)。第一切片准入/私有视图缺口已补；仅当前生产回收功能检查点完成，新登记内部kill、缺失父目录/OS删除与同步错误、压力/关闭/长历史综合仍开放；未知文件继续保留，P0/P1继续。

2026-12-11 P0-2/C8创建归属与原子处置已接入生产：四处原writer统一在64字节头同步后、用户页写入前，沿原Native准入/WAL登记I/object归属（120字节）；原pin随PreparedBaseFile owner保持，原业务原子批发布时删除登记、未采用输出明确标记放弃。原TransactionCore按每物理文件2048字节计入既有预算，Abort维护转普通提交保留记账；宿主拒绝该记账后按原失败契约使事务无效，RED已实证。catalog升24、Base格式不变、普通16MiB/Native128MiB不扩。创建pin RED、发布/普通大批后DROP/rollback/Abort继续与宿主拒绝、登记WAL两错误窗和原数据/收据均有控制。相邻39项通过；预声明唯一full实际364通过/2旧夹具失败/0跳过、128秒，修正late-prepare旧零WAL及producer尚存活旧无pin假设后8项定向通过；增加持久登记/无F/无收据/实际owner释放证明，不修改生产以迁就夹具。精确还原两个夹具后源码哈希等于full冻结版本，115输入仅该测试源及bundle变化，其余113不变；不重跑full。原18场景进程矩阵全部通过。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_creation_ownership_checkpoint.json)。仅本生产接入检查点完成：I记录回收消费者、登记送写前准入拒绝/私有视图/部分采用与GC组合、新登记内部kill及部分输出恢复仍待完成；P0/P1继续，未知文件继续保留。

2026-12-11 创建归属第一切片整体回归预声明：真实 producer pin RED、AbortStatement 记账准入失败后仍可 Finish 的 RED 均已复现并修正；最终定向/相邻39项通过、0跳过、31秒。四处生产 writer、原 PreparedWriteBatch 与内部公共头/新 catalog24 影响整个存储创建/读取/维护/回收闭包，超过存储领域10%；相邻尚未覆盖全部类型、统计/索引/目录消费者，旧 catalog23/无创建登记的 full 不能证明这些新路径。因此在9个改动C++文件格式固定点和真实host/扩展/program依赖闭包成功后冻结源码/输入/产物，先原18场景进程矩阵，再只运行一次 cpp:yihudb_rocks_tests:* 与 test/sql/rocksdb/*。不并行构建/测试、不重跑CBO/规模/Linux/sanitizer；若该次full失败，仅按根因修复并复核失败及必要相邻，不能因测试bundle重链接自动重复全域。生产回收消费者及新登记内部崩溃窗口仍是后续切片，不据本次通过关闭P0-2/C8/T8。

2026-12-11 T7后台真实IO注销/最终关闭切片通过：threads=1/async=0，原producer实际落地在Local FileSync前挂起，普通注销和最后owner关闭两分支均等待IO完成且不提前归还工作额度；释放IO后原merge/iterator/write headroom归零、宿主内存回到保留旧snapshot的基线，无残留私有Base。按原取消/提交竞态允许整体取消或整体发布，原RG/ordinal/PK、当前及旧视图、共享pending计量均一致；不以thread-start推定stop线性化点。定向1项（两分支）及含本用例的相邻17项通过，0跳过、28秒，10源码/产物/输入冻结不变，测试bundle构建及改动行格式通过；仅新增测试。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_background_io_shutdown_checkpoint.json)。本子项完成，持续超吞吐/长期历史、其他组合背压、待确认租约修正与T7/T8综合仍开放，不重复全领域；P0/P1继续。

2026-12-11 用户确认按最新建议实施未发布 Base 持久归属证明：采用本计划对应八项协议，原 Rocks catalog 登记创建归属、业务原子批完成发布或明确放弃、原收据/pin/引用/身份共同证明回收；每物理文件新增头同步和 Native WAL 同步，登记前及旧未知文件继续保留。本次仅将该建议转为已确认待实施，不宣称生产回收已完成，也不将独立磁盘策略或 merge lease 范围一并视为批准。先收尾正在验证的后台 IO 注销/关闭切片，随后按 P0-2/C8/T8 实施、逐项验证。P0/P1 保持活跃。

2026-12-11 T7后台IO与注销/最终关闭生命周期切片启动：核对T1—T8实际源及现有检查点，节点/tablet硬水位和简单文件/WAL/GC进程窗口已有证据；维护1GiB准入/新RG默认、自动债务、其他组合背压及未发布归属仍开放。本切片复用现有LocalFS FileSync暂停、原BaseMaintenance producer和原NativeResources，在threads=1/async=0下实际后台落地IO挂起，分别由另一线程注销登记、或释放外部runtime后注销最后登记而触发最终关闭。验证IO仍挂起时注销不提前返回、工作信用仍保留；显式释放IO后注销/关闭完成，原租约/iterator/write headroom无残留，源数据与旧snapshot始终一致。竞态允许原契约下整体提交或取消，只检查完整来源切换与资源生命周期，不凭thread-start或等待超时宣称已观察到stop请求/取消线性化点，不冻结待确认merge lease的持有范围。仅新增测试，无生产停止接口/钩子/锁；先两分支定向，再原后台/节点/WAL/GC及SQL相邻，不重跑全领域/CBO/规模。P0/P1继续。

2026-12-11 T8 GC物理删除退出切片通过：原已提交rewrite的旧Base有零F/退役证明，真实RemoveFile调用前与成功返回后两窗口分别观测删除0/1次、目录同步0次及旧文件在/不在，父进程确认存活后kill/wait。新进程始终恢复原rewrite COMMITTED，旧F0仍在并由原Reclaim完成1次清理（可重删或确认已缺失），第二次为0；当前F1/新RG/PK和值100、已吸收Delta/bitmap、独立pending30及catalog保持，当前Base验证前后哈希相同且最终只保留当前文件。普通用例两次真实暂停释放并完成一次Remove/一次目录同步，无NoOp/杀runner；复用同一LocalFS观察器与原发布验证函数，删除旧内部专用函数名不留别名。两场景定向及包含原16场景的18场景矩阵全部通过，GC/WAL/Base/SQL相邻29项通过、0跳过、7秒；测试bundle、clang-format/Black通过，15源码/运行输入哈希不变。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_gc_remove_process_checkpoint.json)。与此前目录同步后/清理WAL前后窗口衔接，不改生产GC/格式/资源或新归属协议，不重复全域，不宣称断电/系统调用内部中断或全部T7/T8收口；原未决边界不重复提问，P0/P1继续。

2026-12-11 T8 GC物理删除进程退出切片启动：复用上一切片CheckpointLocalFileSystem/BoundFileSystem、WalFault及单一driver，新增真实RemoveFile调用前与成功返回后（尚未DirectorySync/清理WAL）的两个窗口。已提交rewrite产生旧Base零F/退役证明及当前L1，独立pending仍在；父进程核对实际Remove次数/目录同步0、旧/新文件存在状态后kill/wait。新进程沿原Reclaim删除或确认旧文件缺失，重放目录同步/原子元数据清理1次、再回收0；创建收据始终COMMITTED、当前Base及值/PK/Delta吸收/独立pending保持，驱动确认当前Base哈希不变。普通无环境模式两次真实暂停释放并完成回收，不杀runner；原收据/引用/物理校验合用同一验证函数，删除旧专用包装名不留别名。先两场景及默认控制，再原16+新2矩阵与GC/WAL/Base/SQL相邻去重；不全领域/CBO/Linux/sanitizer，生产删除规则/资源/格式/未决归属协议不改，不将进程kill冒充断电。P0/P1继续。

2026-12-11 T8 Base文件/目录同步退出切片通过：复用BoundFileSystem/真实LocalFileSystem和原WalFault暂停，实际完成计数FileSync/base目录/catalog目录分别为(0,0,0)、(1,0,0)、(1,1,0)、(1,1,1)的四个边界确定性kill/wait。新进程均恢复原创建事务REJECTED/version0，旧pending总量及RG字节、PK/ordinal、Delta UPDATE/bitmap DELETE、独立pending及catalog完整；当前F和Base来源未发布，原GC保留未分类输出，驱动验证前后其哈希相同，不以外部标记授予删除权。普通无环境参数用例四次真实暂停释放再提交，非NoOp。四场景定向后，扩展单一驱动共享checkpoint路径并删除旧内部Wal专用包装，原12+新4的16场景矩阵全部通过；原WAL/GC/Base/SQL相邻28项通过、0跳过、7秒。测试bundle构建、改动行clang-format/Black检查通过，14源码/运行输入哈希不变；见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_sync_process_checkpoint.json)。仅测试/驱动变更，不执行P2的完整facts/ANALYZE，不改生产格式/水位/归属协议，也不重跑全域。进程kill可保留OS页缓存，不宣称真实断电/系统调用内部中断；GC物理删除/目录同步边界及其他组合、维护准入/新RG默认等继续，P0/P1保持活跃，原未决问题不重复提交。

2026-12-11 T8 Base文件/目录同步进程退出切片启动：当前完整facts/SQL ANALYZE归T9/P2，本轮保持P0/P1顺序。复用现有BoundFileSystem、LocalFileSystem、WalFault暂停/释放、test bundle/run_tests和单一进程驱动；仅测试派生真实本地FS，在Base文件FileSync前/成功后、base目录Sync成功后、catalog目录Sync成功后四个不同阶段暂停，父进程确认存活后kill/wait。已提交来源为pending+PK+Delta+bitmap，后台原单RG落地尚未返回，更未追加业务发布WAL；新进程必须恢复原收据REJECTED、全部旧pending和可见值/定位，F与Base来源未发布。实际计数区分同步阶段，不以文件存在或睡眠推定持久化；OS页缓存可能在kill后保留未显式同步内容，不能冒充断电。现无持久归属的输出继续保留，驱动比较kill后和验证后文件哈希，不从测试标记授予删除权。普通无环境参数执行四种暂停释放并真实提交，不留NoOp或杀普通runner的用例。先四场景和正常控制，再与原12场景及WAL/GC/SQL相邻去重验证；生产代码/格式/水位/归属协议不变，不全域/CBO/Linux/sanitizer。未决问题不重复提交，P0/P1继续。

2026-12-11 P0-2/C8孤儿归属审计/反例通过：Base2头不含tablet/transaction，O仅通用预分配上界；原收据不能由文件反查。测试用原rewrite生成已发布L1并先正常回收旧Base，再删除该活跃文件的F派生记录；同时合法分配一个ID后由独立writer生成无发布归属的有效文件。两者均为合法头/校验和/已分配ID且无F/退休记录，但前者仍被当前manifest引用，后者并无域内创建证明，均须保留。原Reclaim为0且不增加元数据写，重开及物理读取10/20、990/1000均通过，原提交收据仍COMMITTED。定向1项、包含本用例的去重GC/WAL/Base/SQL相邻26项通过、0跳过、6秒；测试bundle构建/改动行格式通过，7源码/6产物哈希不变，生产GC/格式/资源未改，无全域重跑。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_orphan_ownership_audit_checkpoint.json)。已在实施计划新增“待确认：未发布Base的持久归属证明”详细建议：原Rocks内登记头已同步的生产输出、原原子批完成发布或明确放弃、按原收据/pin/引用/身份有界回收；新增每物理文件一次头同步和一次Native WAL同步，0—64字节未登记间隙及旧未知文件继续保留。尚未批准实施，不据审计关闭P0-2/C8/T8；其他P0/P1继续。

2026-12-11 P0-2/C8孤儿回收归属审计启动：Base2文件头只有catalog/table/object/schema，footer给RG/列/页而没有tablet/所属transaction；持久O计数是通用对象预分配上界，包含未使用号段，不证明文件创建来源。现有ResolveCommit需transaction ID，无法从文件反推；F缺失既可能未发布，也可能已发布文件的派生记录损坏。当前Reclaim只消费持久退役/零引用证明，不能靠文件名/header/O上界直接删除。先补当前已发布L1删除F的物理有效反例、以及合法已分配ID但未经过存储域文件发布的外部文件保留控制，复用现有Base writer/reader、Native原始WriteBatch及ReclaimFiles，不改生产GC或格式；定向后原GC/WAL/文件/SQL相邻，不重跑全域。完成证据后提出同原RocksDB内的文件生命周期意图设计以供确认，不以当前目标或通用规则推定新增协议已获批准；主模型/资源边界不改，P0/P1继续。

2026-12-11 T7磁盘查询基础最终审查补强并通过：原始OS信息查询与字节换算分开，新旧getter共用同次查询实现；旧helper仅转换原字段，不因新增capacity/其他字段不可表示而丢失原本有效的空间结果。最终实际host/扩展/program闭包构建和同一11项定向/相邻通过、0跳过，3源码/6产物最终哈希前后一致，改动行及新头格式检查通过；此前1/11初步GREEN独立保留，不合计或重复全域。见storage_disk_space_query_checkpoint.json最终阶段。磁盘准入边界仍等待原单次问题答复，查询原语不代表20/10/25水位已启用；P0/P1继续。

2026-12-11 T7磁盘查询基础切片通过：在原base_file_system.cpp共用一次OS查询，GetLocalDiskSpace返回capacity/available/free，未知返回nullopt；旧GetAvailableDiskSpace复用此实现且继续Windows取调用者available、POSIX取f_bfree，不新增Rocks专用副本/扫描/缓存/预算。新轻量common头不改FileSystem主头，无需新增实现文件/构建注册。缺信息stub的REQUIRE(info)真实RED后已删除stub；Windows UTF8/空格及父子目录、缺失/空路径定向1项通过，包含新用例的临时文件默认/显式额度/失败重试/隔离、原维护绝对空间/节点UNKNOWN/SQL相邻11项通过、0跳过、4秒。实际host/扩展/program依赖闭包及改动行格式检查通过，3源码/6运行产物哈希前后一致。RED原始Catch日志与JSON已保存，外层echo的GBK编码异常单独记录，不重跑凑证据。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_disk_space_query_checkpoint.json)。Windows容量保留OS调用者/配额语义，不伪称物理整卷容量；POSIX仅代码适配/审计，未测Linux不冒称验收。新增按卷或全节点共享水位/迟滞及查询失败策略已单次提出待确认，未收到答复前不接入磁盘准入/配置，不因查询通过关闭T7；其他P0/P1继续。

2026-12-11 T7磁盘查询基础切片启动/策略边界待确认：现有FileSystem::GetAvailableDiskSpace仅返回可用字节，POSIX实现用f_bfree，Windows用调用者available；Native env.GetFreeSpace同样不提供总容量。不能由单个free值计算20/10/25百分比，也不能假定多catalog同卷或节点只有一块盘。新提出一次边界确认：建议同实际文件系统卷共享水位/迟滞、健康卷可写；容量查询失败前台明确报错、必要维护沿原绝对空间检查。等待答复不接入准入/迟滞/配置作用域。独立推进原通用OS查询扩展：同一次OS调用返回capacity/available/free，旧GetAvailableDiskSpace复用同实现且保留两平台原取值语义，不新增生产注入钩子/资源权威。轻量独立common头避免改动所有FileSystem头消费者，实现在既有base_file_system.cpp，测试复用Rocks bundle/原FS/独占UTF8与空格目录。先缺信息真实RED，再实际本机有效/无效/不存在路径、父子目录容量及旧helper相邻，按依赖闭包构建；不全存储/CBO/Linux/sanitizer，Windows证据不当Linux验收。该基础不等于磁盘水位或T7整体完成，P0/P1继续。

2026-12-11 T7/T8跨域减量UNKNOWN/旧快照组合通过：A域438字节/3RG、B增长146将达节点584硬线而在WAL前等待；A一次落地RG1/2本可降至146恢复线，真实Append前/成功Sync后IOStatus错误两路UNKNOWN均仍保守计438。B经过后续两次原取消检查仍阻塞，write_attempts不增且PK不可见，取消返回INTERRUPT且无B故障。A原快照在UNKNOWN后仍读完整旧pending/无Base；关A句柄但旧snapshot owner仍在时节点438，释放最后owner才归还。重开原收据分别REJECTED/COMMITTED、持久pending438/146；仅REJECTED新建显式落地事务，随后B新事务提交使节点292，原RG/ordinal/PK和值不变，RG1/2共享一个Base。两模式定向1项通过，包含该用例的去重WAL/节点/GC/SQL相邻20项通过、0跳过、7秒；14源码/运行输入哈希前后一致，测试bundle构建及改动行格式检查通过。首轮仅夹具漏设max_groups=2被原默认1正确拒绝，已显式设夹具额度，不放宽生产限制。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_node_unknown_flush_checkpoint.json)。生产代码/设计/资源/格式不改，不重复全域；不是进程kill/断电或长时间历史空间计费验收，也不声明运行时迟滞跨detach重开持久化。其余组合压力/软减速、维护准入/新RG默认、孤儿GC和综合T7/T8继续，P0/P1保持活跃。

2026-12-11 T7/T8跨域减量UNKNOWN与旧快照组合切片启动：复用原WalFault两类真实WAL IOStatus、原节点微水位和StorageTransaction/StorageSnapshot。域A有3个pending RG，域B增长到节点硬线前等待；A一次落地两个RG降至恢复水位，WAL追加前/成功Sync后报UNKNOWN时均保守保留A旧占用，验证B仍无WAL追加且可取消，旧快照继续读完整pending旧视图。关闭A句柄但旧snapshot owner仍在时不得提前归还节点占用；所有原owner释放后按既有生命周期关闭，重开用原ResolveCommit/持久计数核对两种结局，必要时显式新建维护事务完成落地，再验证B新事务推进。不会把跨detach/重新打开的运行时迟滞当持久水位，不变更原模型/GC/资源/事务，旧UNKNOWN无自动重试。先定向两WAL模式，再原节点/UNKNOWN/GC及必要SQL相邻；测试新增而非生产变更，不重跑全领域/CBO。长时间历史空间计费、硬件断电及所有压力组合不因此完成。

2026-12-11 T7节点待落地硬/恢复水位切片通过：原共享NativeResources按打开Domain的持久PendingBytesKey汇总，WAL前短临界区原子预占正净增长，跨域统一4/8/2GiB软/硬/恢复；原domain.gate/fence、25ms锁外可取消等待、单tablet水位和事务语义保持。净增长自身达硬值在WAL前拒绝，减量维护继续；成功释放差额，WAL前失败RAII归还，UNKNOWN保留max(旧,新)，最后owner关闭移除、重开按持久值核对，含只读观察。旧后台逐域快照汇总路径删除，原worker消费同一节点计量及迟滞，不新增持久键/池/调度，不改原merge租约范围。临时仅禁用节点阈值分支时跨域测试真实RED，恢复后6项定向、31项相邻通过；实际依赖闭包构建后冻结8源码/6产物，一次完整存储357项通过、0跳过、121秒，随后12个进程恢复场景通过。收尾头文件相邻声明格式检查失败后统一格式，仅空白变化（原头完整哈希复原匹配、去空白字节相等），其余7源码不变；最终闭包重建及17项定向整合、12场景恢复通过，冻结最终源码/产物哈希一致。两纪元独立记录，不重跑全域或合计数量。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_node_hard_checkpoint.json)。微水位覆盖跨域迟滞/取消/打开释放、Native拒绝与同prepared重试、真实WAL UNKNOWN增长保守计量及原后台低软水位落地进展；不是GiB/TB规模验收。其他组合压力/软减速、持续超吞吐/长快照、维护准入/新RG默认、孤儿GC及综合T7/T8继续，P0/P1未完成。

2026-12-11 T7节点硬水位切片启动：沿已有共享NativeResources新增同一owner内的运行时pending聚合及迟滞，原持久PendingBytesKey仍唯一事实，不新增持久键/池/调度。每Domain打开由持久总量加入，最后owner释放减去本域；提交在原domain.gate内重验fence后、原WAL之前原子预占正净增长，跨域共用节点8GiB硬/2GiB恢复与4GiB软，单批净增长自身达硬上限明确拒绝；减量维护不等待节点硬水位。成功按实际新总量释放差额，WAL前拒绝归还预占，UNKNOWN保守保留max(旧,新)，故障域原恢复边界不变；重开重读持久计数。节点短临界区不执行DB/IO/回调，不持有等待，复用原25ms可取消提交等待和后台节点软水位通路。先微水位跨域并发/迟滞/取消/打开释放与真实WAL控制，后同族相邻。新增共享计量影响全部提交及打开/关闭，审计超过存储10%；定向稳定后冻结源码/产物，仅一次全存储收口，旧347/此前WAL矩阵不含节点硬准入，不当本次证据；不全CBO/Linux/sanitizer/性能。原merge租约待确认项不改。

2026-12-11 T8 GC清理WAL真实退出切片通过：原rewrite已提交后，旧Base经原退休/零引用/快照pin证明删除且DirectorySync返回，在GC清理批实际Append前或底层Sync/Fsync成功后暂停，检查旧文件不存在/新文件存在，再由父进程kill/wait。两个新进程都恢复原rewrite的COMMITTED收据、正确新RG/PK/值、独立pending及catalog；前者F零引用仍在，Reclaim补清理1次再为0，后者F已清除且重复Reclaim为0，当前新Base始终保留。两场景定向通过后，同源码完整恢复矩阵12项通过、实际运行输入哈希在相邻后仍一致；原WAL/GC/选择/SQL相邻15项通过、0跳过（5秒），不相加冒称全领域。测试bundle构建与格式检查通过，远端核对无新增；仅测试与驱动改动，生产GC/持久格式/预算/租约范围不变。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_gc_process_checkpoint.json)。仅补齐删除完成后的清理WAL窗口，删除/目录同步内部、部分WAL、断电、未发布孤儿与长快照/压力综合仍开放，T8/P0/P1不关闭。

2026-12-11 T8 GC清理WAL崩溃窗口切片启动：审计原ReclaimFiles为持久退役/零F引用与快照/pin证明→校验并删除旧Base→DirectorySync→同一原WAL删除退役/F记录。复用现有WalFault两暂停点、已提交rewrite夹具及单一进程驱动，新增reclaim两场景：实际旧文件已删除后，清理批Append前或成功Sync后kill/wait；新进程确认rewrite收据始终COMMITTED、当前新Base/PK/pending/值保持，前者零引用证明仍在并可重放清理，后者证明已清除且重复回收无工作。检查点只观察文件不决定删除，生产代码/格式/资源/原GC规则不改。先两场景定向，再既有WAL/reclamation与恢复矩阵去重相邻，不跑全领域。文件删除或DirectorySync内部及真正断电、未发布孤儿和综合T7/T8继续开放。

2026-12-11 T8 WAL临界点远端整合通过：已审查并FF合入42cef4d0796（56d06a9024c的Native过滤输入性质及合并/证据，无存储或规范交集），实际host/扩展/program依赖闭包构建成功；新产物10场景恢复矩阵及6项暂停控制、统计default+CBO、SQL硬等待/scan/事务/DML通过、0跳过。测试源码、驱动和实际8项运行输入前后哈希一致，Black/diff检查通过。两阶段单独归档，不相加或冒称全领域验收；见storage_wal_process_checkpoint.json独立integration阶段。未发布Base安全分类/回收及原T7/T8剩余保持P0/P1活跃。

2026-12-11 T8 WAL临界点真实进程退出切片通过：复用原WalFault/FSWritableFile与test bundle/run_tests，普通混合mutation、pending→Base、吸收Delta/bitmap的新RG重写三类，各在实际Append前及底层Sync/Fsync成功后暂停，父进程确认存活后kill/wait，再新进程用原StorageDomain/ResolveCommit验证整体状态。六场景分别恢复REJECTED完整旧状态或COMMITTED完整新状态；精确值、PK/RG定位、pending字节、catalog、Delta/bitmap和F引用均通过，重写发布后原GC回收旧Base且保留新Base。加原四场景矩阵共10项通过、输入哈希不变；普通Catch两种暂停释放真实提交及原WAL/选择/SQL相邻13项通过、0跳过，不与矩阵相加。生产C++/格式/默认预算/租约范围不改。发现并保留P0-2/C8/T8缺口：Append前退出的flush/rewrite已完成输出没有F发布记录，原GC保守保留，须以明确归属与未引用证明完成有界孤儿回收，不能按外部检查点或文件名直接删除。文件同步/删除中间点、部分WAL写入或sync中断、真正断电和长快照/压力综合仍开放。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_wal_process_checkpoint.json)；P0/P1继续。

2026-12-11 T8 WAL临界点进程退出切片启动：复用现有test_wal_faults的WalFault/原FSWritableFile包装与原test bundle/run_tests协议，不新增测试子程序、生产钩子或产品环境配置。测试Env在实际Append前及底层Sync/Fsync成功返回后暂停；仅测试进程的启动参数选择外部检查点，父CLI驱动确认PID存活后kill/wait，新进程用原StorageDomain/ResolveCommit核对收据和整体数据。覆盖普通混合mutation（pending+PK+Delta+bitmap+catalog）、pending→Base发布、吸收Delta/bitmap的新RG重写与旧Base退役三类×两个WAL窗口；before预期REJECTED/旧状态，after预期COMMITTED/完整新状态，验证精确行、定位、pending字节、F引用及原GC安全性，不用外部证明文件替代产品回收权威。无外部测试参数时新增Catch用例必须实际验证两种暂停可恢复提交，不留默认NoOp或会杀普通runner的测试。初始定向暂停控制和六场景，再原WalFault全部消费者及必要SQL相邻，不全领域/CBO/Linux/sanitizer/复制。未发布文件的原安全分类/回收边界保持，未验证的文件同步/删除中间点及真正断电继续开放；不重开原资源复用选型或越过待确认租约范围。

2026-12-11 T8进程恢复远端整合通过：审查并无冲突合入b2ab85669d9（CBO opaque输入与空关系区分及证据，无存储/规范交集），合并420754a32bc后实际host/扩展/测试/program依赖闭包构建成功。新产物四场景恢复与5项统计default+CBO、SQL硬等待/scan/事务/DML整合通过；后续仅强化测试退出前私有视图：COPY定点查询确认INSERT999/UPDATE1/DELETE3返回1,1,0，再kill/reap和新进程验证全部消失。因新增该前置oracle，只重跑四场景矩阵，未重复未变SQL或全领域；22个独立恢复/约束oracle通过，二进制/驱动哈希前后一致，Black检查通过，见storage_process_recovery_checkpoint.json独立integration阶段。仍仅Windows已确认提交后/未提交尾部进程退出切片，不冒称WAL/文件/回收临界点或断电验收；P0/P1继续。

2026-12-11 T8已确认提交后真实进程kill/私有尾部切片通过：新增单一标准Python/原CLI恢复驱动scripts/ci/run_rocksdb_process_recovery.py，独占新目录、SQL/CSV/日志与每进程PID/退出码留存，父进程确认COMMIT后标记且句柄存活，再Popen.kill并wait/reap；Windows四个writer退出码均1。pending及Base+Delta+bitmap+新pending两类来源，各自有/无已执行但未提交的INSERT/UPDATE/DELETE尾部，共4场景通过、22个独立进程oracle完成、约4秒。pending没有Base；混合按同一INSERT内128个合法1MiB单行输入批达到128MiB逻辑分界同步发布共享Base（不依赖睡眠/物理文件出现推定发布），表flush_wait仅为夹具设1小时；新进程只读精确恢复3/128条数值行及原Base payload长度/MD5、新pending字符串，私有尾部不可见，必需Base缺失须报错且finally恢复，重复PK拒绝、私有PK/已删除PK可重新插入，Base哈希不变。二进制/驱动哈希前后一致，Black格式检查通过；生产C++/默认预算/格式/资源/调度未修改，无需为新增外部测试驱动重建旧产物或重跑全领域。首次夹具错误为PK文案不匹配及Windows COPY标记独占写期间读取，已修正；128行×1MiB单DataChunk超过原4MiB页预算而被拒绝，改为同语句合法分批，不擅改页预算/拆批规则，此输入边界继续归入容量核对，不当成产品修复。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_process_recovery_checkpoint.json)。仅证明当前Windows已确认提交后/私有事务尾部的进程强制退出，WAL/文件发布/回收临界点kill、UNKNOWN收据/长快照/压力交织及真正断电仍未验收，T8/P0/P1不关闭。后台租约建议仍待答复，不重复提问。

2026-12-11 T8真实进程退出恢复切片启动：现有run_tests/Catch隔离将测试进程异常视作失败，不提供跨进程提交标记→强制退出→新进程业务oracle；旧sequence crash是禁用的POSIX fork例，不能作为当前Windows验收。复用已构建DuckDB CLI/rocksdb扩展、标准Python subprocess/CSV和原SQL，增加单一小型恢复驱动，四组合复用同一流程：pending或Base+Delta+bitmap+新pending，各自有/无未提交尾部。提交边界用显式COMMIT成功后COPY标记文件确认，父进程确认子句柄仍活再kill/reap；未提交尾部在BEGIN内确认已执行但不COMMIT。混合前置用128行×1MiB可压缩payload达到已确认128MiB逻辑大批直落Base分界，长flush_wait禁用本例小批年龄落地；不以物理文件存在或sleep推定发布。新进程只读精确核对行与投影、原Base哈希与缺必需Base的失败控制，再验证重复PK拒绝及未提交PK可重新插入；运行目录独占新建、超时有界、句柄回收、命令/SQL/输出保留，无目录递归删除。先定向四场景及必要修正，不全领域/CBO/Linux/sanitizer/replication；不改变生产存储/调度/格式/资源语义，也不将已确认提交后的进程kill冒充WAL临界点中断或硬件断电。租约范围原问题仍等待，其他P0/P1继续。

2026-12-11 有界RG选择入口远端整合通过：审查并无冲突合入origin/cbo_20261204的33717a1a402（CBO列生命周期局部探索及验证证据，无存储/规范交集），合并7c5a1168890后实际host/扩展/测试/program依赖闭包构建成功。存储6源码保持合入前一致；新六产物/源码前后哈希一致，选择/预算/单iterator/宽描述符/真实WAL、原已分析统计default+CBO、SQL硬等待及全部11个Rocks SQL文件共17项通过、0跳过、5秒。见storage_compaction_selection_checkpoint.json独立integration阶段；不与合入前1/42项合计，不重复全存储。P0/P1及后台债务消费者、原待确认租约范围、维护准入/新RG默认与综合治理继续。

2026-12-11 T5/T6原有界RG选择入口切片通过：对照原a81b9c3987193bceab22da8cbc02a3735b1caa6d的Tablet::Compact及ScheduleMaintenance每步max_groups=1，StageNextCompaction沿原RG目录按after/through续扫、冻结原pass上界，最多准备一个有债务RG；干净跳过，Delta列fold，bitmap或显式模式行rewrite，全部复用StageCompactionData，不另设比例阈值。检查数与累计输入有界，已检查干净RG后余量不足保留原下一候选续扫，首次超限仍拒绝；输入预检容量用原InvalidInput子类型与损坏区分，原子事务/fence/UNKNOWN不变。共用DiscoveryScan的Next/NextKey复用同一关闭/取消/错误路径，原Base fact值上限不变，key-only不复制RG描述符；Native iterator上限1的真实RED后改为每候选返回前释放目录iterator，compaction再取原资源，无扩大额度/新锁或资源权威。原缺入口RED与单iterator RED已GREEN，32列×32批/2048行的描述符超过16KiB仍正确检查；精确输入/续扫、取消/非法scope/陈旧提交、列值及PK、旧视图和选择路径WAL追加前/持久后UNKNOWN重开通过。实际公开/内部头依赖闭包构建成功，冻结6源码/六产物前后一致；最终宽描述符1项与去重相邻42项通过、0跳过，16秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_compaction_selection_checkpoint.json)。只完成原逐RG选择入口，后台自动债务消费者仍待原租约范围建议确认；维护膨胀1GiB/新RG默认、节点及其他水位/软减速、综合恢复/规模和原剩余P0/P1继续。远端新CBO列生命周期改动已审查，无存储/规范交集，另行合入后按实际闭包与针对性整合验证，不将两阶段结果相加冒称全域。

2026-12-11 T5/T6原有界RG选择入口切片验证范围：对照暂停来源a81b9c3987193bceab22da8cbc02a3735b1caa6d的Tablet::Compact/ScheduleMaintenance及PrepareCompaction，原规则是目录有界逐RG检查、干净跳过、Delta列fold/bitmap或显式模式行rewrite，不另设债务比例阈值。StageNextCompaction每次最多准备一个RG任务，原after/through/max_groups_examined/input统计续扫并冻结pass上界；复用原StageCompactionData和DiscoveryScan，没有新持久键/格式、锁、事务权威或资源池。输入预检容量用原InvalidInput子类型区分于损坏，以保留已检查干净RG后的安全续扫，不吞损坏；首次超预算仍拒绝。Native iterator上限1真实RED后改为候选发现返回前释放，沿原逻辑ID重新定位，无额度扩大。先定向选择/预算取消陈旧/宽描述符与两类真实WAL，再对原显式compaction、多RG/packing、Base文件/fragment/L0发现及后台、pending硬等待/SQL、原bitmap和WAL与11个Rocks SQL文件作去重相邻；共用DiscoveryScan的Base值上限仍保留，新增key-only消费不解码/复制整RG描述符。公开头/内部头实际依赖闭包构建，格式化后冻结源码/产物；不跑全存储或全CBO/性能/Linux/sanitizer，不将入口切片当自动后台治理完成。后台债务消费者仍待原租约范围问题答复，不重复提问或绕过确认。

2026-12-11 T7前台SQL硬等待/取消切片通过：真实SQL先复现隐式提交前ClientContext清除deadline而硬等待超过max_execution_time的RED，再复现跨catalog只读参与者提前取走deadline的RED。原RocksStatementState沿成功语句结束保留同查询的隐式提交deadline（含尾部只读语句），仅原有写事务在WAL前既有回调取一次检查；只读参与者不取，显式COMMIT继续当前query deadline，旧语句deadline不影响后续显式提交。复用原锁、上下文时间源及事务/UNKNOWN语义，无新持久权威或版本，不延伸ClientContext整体生命周期、不在WAL后补取消判断。新测试复用原StorageExtension/RocksCatalog/事务管理入口，以微水位验证真实阻塞，覆盖隐式/显式手动取消与超时、跨catalog只读先提交、多语句尾部只读、等待时另一连接读取、取消无数据发布/无recovery/租约归零、恢复后重试与detach重开；五种生成路径作为1个Catch testcase通过。夹具初始同名类型/不完整类型编译失败及配置强持Native owner清理异常、缺活跃事务等已修正并保留失败记录，未当作产品RED。最终实际公开头依赖闭包构建成功；冻结5源码与六产物前后哈希一致，定向1项/相邻29项均通过、0跳过，含真实WAL及全部11个Rocks SQL文件；最终增加多语句控制后因生产条件修正重新验证该相邻范围，未重复全存储或全CBO。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_sql_wait_checkpoint.json)。仅该T7子项完成；原租约范围建议仍待确认、维护膨胀1GiB/新RG默认、节点/其他水位/软减速、持续超吞吐与长快照、综合恢复/规模及自动债务继续，P0/P1保持活跃。

2026-12-11 T7前台SQL等待/取消切片验证范围：新真实SQL测试先证实隐式提交清除deadline后硬等待不超时，再证实只读catalog先提交会误消费保留deadline，两项真实RED均保留。仅在原RocksStatementState成功语句结束时保留隐式提交deadline，原写事务在WAL前的既有回调取一次；只读参与者不取，不改变ClientContext整体生命周期或WAL后结果。最终先定向四组合（隐式/显式×手动/超时），再原硬等待/作用域/后台、Native事务、真实WAL与Rocks SQL扫描/事务/DML/upsert等相邻；源代码/产物冻结后执行一次该组合，不跑全存储、全CBO、Linux、sanitizer或规模。公开头实际依赖闭包构建；新增fixture弱引用Native owner并沿原StorageExtension/RocksCatalog/事务管理入口，无生产测试开关。等待/取消时间边界只证明当前微水位功能，不冒称默认GiB吞吐及完整T7/T8通过。

2026-12-11 T7租约进展实证：新增原Catch bundle定向探针，单merge lane下持有租约，真实bitmap memtable flush进入原merge回调后等待；Native写入先准入，随后仅调低同一WBM水位引入真实memtable压力，同步写入进入IsStallActive。释放租约后，不先恢复WBM水位，flush和写入均完成且bitmap/写入值核对通过。此为原生边界可解除等待链的特征验证，结合BaseMaintenance::Run整任务持租约跨Publish/DomainCore::Write的调用链证实进展风险；尚不是自动后台端到端复现或修复验收。已提出一次具体修正建议待用户确认：bitmap专用merge lease仅由原回调持有，Base复用既有节点单任务/工作区/Native写入准入，不新增资源池或提高并发；已批准维护膨胀1GiB保持，资格由真实维护提交识别。未答复前不擅改该边界，其他P0/P1继续。审查合入的优化器比较引用不存在的get_partition_stats_bounded导致真实构建失败；删除该失效比较（已有BaseTableFunction相等判断比较实际get_partition_stats），实际host/扩展/program闭包构建成功。探针1项、相邻13项均通过，0跳过，含bitmap/WAL持久化、普通准入、后台、已分析统计及实际SQL事务/DML；不重复全领域，不冒称维护准入或新RG默认已完成。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_merge_lane_progress_checkpoint.json)。

2026-12-11 用户确认维护写膨胀准入建议：仅持有原 merge lease 的维护提交，在同一 NativeResources/宿主权威下沿原公式按需准入，每任务膨胀上限默认 1 GiB、保持可配置；前台普通写膨胀 128 MiB、原维护工作区 1 GiB、原子写批 128 MiB、共享 WBM、原事务与 UNKNOWN 恢复语义保持。本项从待确认转为实施，覆盖以下相反等待记录；确认不等于代码已修改或验收通过。实施须先核对单 merge lane 下维护任务、bitmap 回调与 WBM flush 的租约生命周期，避免等待自身持有资源，当前仅有静态疑点、尚未复现，不能自行拆分资源池或扩大并发。完整 524,288 行 RG 重写须从当前 WAL 前容量拒绝转为持久发布及重开验证，随后再验证新 RG 创建默认；P0/P1 继续。

2026-12-11 T7单tablet硬/恢复切片通过：原512MiB软/1GiB硬/256MiB恢复可配置并校验次序，原PendingByteUpdates提取有界正净增长事实（全局净零的混合DDL/INSERT仍检查增长tablet），原Commit在同domain.gate/fence内判断，等待释放提交锁、不持Native写入/merge租约；原25ms检查、stop token和SQL InterruptCheck接通，回调在锁外。滞回为有界运行时派生状态，256字节/项按需计入既有宿主预算、原元数据上限控制，64项清理/恢复返还；不加持久权威/版本/事务协议，不刷新快照或改冲突粒度。自身批达到硬限明确拒绝以免等自己，默认256MiB私有容量低于1GiB硬限。原producer消费阻塞信号，使低于软水位的年轻已提交数据也可提前封口落地；旧fence变动仍REJECTED，由新事务重试。缺等待及后台不进展真实RED后GREEN，5项定向与26项相邻通过，覆盖跨请求滞回、取消/回调、无关表进展、多表净零、低async和真实WAL前/持久后UNKNOWN唤醒与重开。公开头实际依赖闭包构建成功。本次full347项实际346通过/1手工夹具失败/0跳过、129秒，冻结一致；唯一夹具漏传新增scope容量，按生产补齐后14项复测全通过，生产源码和其余五产物未变，保留346项证据、不机械重跑或篡改full为全绿，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_tablet_hard_checkpoint.json)。节点/内存/磁盘/文件数、软减速、SQL真实等待及T7/T8综合/规模、原待确认维护准入、新RG默认和自动债务仍开放，P0/P1继续。

2026-12-11 当前T7切片回归范围预声明：新增单tablet净增长准入簿记接入原PendingByteUpdates/PreparedWriteBatch，原Commit在相同fence内可释放domain.gate等待并接SQL InterruptCheck，Write成功或UNKNOWN唤醒等待，后台消费有界运行时压力信号；影响所有提交、INSERT/DDL混合批、后台与恢复，审计超过存储领域10%。旧342项冻结在本机制前，不包含可取消等待、原fence冲突及WAL UNKNOWN唤醒。缺等待、低于软水位后台不进展已运行RED；5项定向GREEN覆盖滞回/取消、批自身超硬限、低async后台、多表净零及真实WAL两窗口（1秒）。先相邻提交/载荷/维护/资源/WAL与真实SQL，然后代码/审查稳定、冻结源码与六产物，仅一次全存储C++/rocksdb SQL，不扩全CBO/Linux/性能；失败只补对应域。节点/内存/磁盘/文件数、软减速、SQL等待端到端及T7/T8综合仍开放，不能以该单tablet切片冒称全部背压完成。

2026-12-11 T7单tablet硬水位切片启动：按已确认1GiB硬/256MiB恢复（软512MiB）在原持久提交前限制待落地净增长，复用原Rocks字节计数、原domain.gate/提交fence，不刷新快照、不增加事务版本/锁协议。等待释放domain.gate和Native写入/merge租约，接原stop token及SQL InterruptCheck，沿原25ms等待检查间隔；原后台落地、读取、回收继续。运行时滞回仅为同domain.gate内有界派生状态，原计数为权威，停止后须降到恢复值再放行；取消/冲突保持原失败语义。原tablet fence可能在后台落地后使等待写入REJECTED，保留冲突并由新事务重试，不偷偷重基或扩大冲突粒度。新增批自身达到/超过硬限时明确拒绝，避免等待自身未提交数据；默认256MiB私有载荷小于1GiB硬限。先无硬等待运行RED，再精确边界/低于硬值但仍高于恢复、取消/回调、后台进展及原WAL/跨scope等相邻。节点/内存/磁盘/文件数、软减速和综合T7仍开放，维护膨胀原问题待答，不重复提问。

2026-12-11 新RG目录容量切片通过、维护准入仍待确认：原4MiB内，writer按Page向量真实capacity在reserve前计入旧/新两份峰值及编码暂存，reader沿原目录遍历按认证页数预分配，显式计入原始元数据与排序范围；CanStartRowGroup共用容量/暂存预测，旧512字节粗页计量已删除。原Base2、4MiB/读取子范围上限、RG/ordinal/事务不变，未另建格式/权威或增加目录预扫。原64列128,000行处RED现可写261,120行并全列读取；256KiB全投影拒绝且释放，单列成功，8KiB微例合法文件由3降2；bitmap524,288行域交错262,144位及原catalog merge/重开通过，64KiB债务触发保持。真实完整RG重写已预备525,334记录/26,434,728字节，按原式733,869,696字节（约700MiB）Native膨胀超128MiB，发布批在WAL前拒绝、旧RG/PK/数据完整；这是未完成容量适配的特征验证，不是新RG整体验收。此前每任务维护膨胀1GiB提议仍待原问题答复，未改准入或创建默认。审查FF合入b36227f08a1优化器改动，实际闭包构建成功，4项定向/32项相邻/6项整合通过；冻结6源码/六产物前后一致，一次全存储342项通过、0跳过、130秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_rg_geometry_capacity_checkpoint.json)。继续维护准入/新RG默认、自动债务选择、硬背压/恢复及规模工作，P0/P1未完成。

2026-12-11 目录适配验证范围重新评估：实际4MiB反例暴露旧页粒度512字节粗计量，当前已沿同StorageReservation按实际Page向量capacity计量扩容旧/新两份峰值，读侧按已认证目录页数预分配，编码/读取暂存和排序范围显式准入后申请；复用既有目录遍历，不新增全目录预扫。原4MiB、4MiB/4元数据读取上限、Base2编码/RG身份/事务和Native普通准入保持，CanStartRowGroup同步复用相同容量/暂存预测。宽表原128,000行RED现在达到原行/字节阈值并全64列读取，256KiB整投影拒绝/单列成功且失败释放、新bitmap域及Native拒绝安全性4项定向通过（7秒）。原8KiB小边界因实际owner计量能合法容纳两个RG，预期文件由3降2，固定预算与封口语义保持。此机制影响全部Base读写/投影/页目录/打包，审计超过存储领域10%；339项冻结在该机制前，不能据其省略当前资源/损坏回归。先相邻原语集合，代码/审查稳定后冻结一次全存储C++与rocksdb SQL（不扩CBO/Linux/性能），不用产物变化作为重跑理由；新RG整体/维护膨胀未确认，不能标为完成。

2026-12-11 新 RG 容量实证及待确认项：显式524,288行/128MiB，64次8192行小事务持久攒批并完成落地，完整RG重写已生成524,288输入/输出行、525,334条原子批记录、26,434,728序列化字节；Install按原公式需要733,869,696字节（约700MiB）膨胀准入，原普通批128MiB上限拒绝，该发布批尚未追加WAL。已单独询问用户：仅持有原merge lease的维护提交沿同NativeResources/宿主按原公式按需准入，建议可配置每任务膨胀上限1GiB；前台128MiB、原1GiB工作区/128MiB写批/WBM与原子事务保持。待答复前不修改此项，不能由此前输入/输出2GiB批准推定。此为新几何下的实际容量冲突，不重开已定资源复用边界；不重复提问，其他P0/P1继续。bitmap524,288行域交错删除262,144位、编码超过64KiB且原catalog merge/重开通过；原64KiB只是债务物化触发，保持原值。独立宽表目录在128,000行处耗尽原4MiB：继续以原预算按实际页容器容量预分配/计量，并显式计入编码暂存；原Base2和RG/ordinal不变，完成后才记验收。新RG创建默认继续保持旧值，不能将容量探测通过当整体适配完成。

2026-12-11 新 RG 几何容量核对启动：当前实际创建默认仍为65,536行/64MiB，先用显式524,288行/128MiB沿原小事务持久攒批、落地和完整RG重写验证原PK批、目录与bitmap能力。原bitmap_merge_max_bytes=64KiB是债务物化触发，不是最终bitmap大小上限；不因行数8倍机械放大它。核对原writer/reader4MiB目录预算、原Native普通批128MiB写膨胀准入与完整RG PK发布的冲突；先实际反例，原算法/数值/事务/RG身份不擅改，新未决容量策略先报用户确认。仅新几何定向及对应相邻原语，不因339项旧证据或测试产物变化重复全存储/全CBO长跑。

2026-12-11 T6 健康 L0 自动聚合切片通过：原 StageDueL0BaseRelocation 消费同表/tablet 的派生 scope/文件发现，以原 F、认证目录和当前 manifest 引用证明有界选择完整文件的有效 RG 集，至少两个 L0 文件；按已确认累计物理字节或首次发布时间两路触发，年龄不被新文件重置，年龄单独触发须实际选中到期文件。超预算文件可有界跳过，不能部分选择，也不使年轻文件提前整理；原 StageBaseRelocationData 保持 RG/ordinal/PK/Delta/bitmap/head。原 worker 同一 producer/节点单任务/merge lease 轮转 pending、碎片、L0，按 table/tablet 续扫，不留空闲快照；L0 job 128RG 上界容纳两个原64RG落地输出，并继续原2GiB输入/1GiB工作区/128MiB写批/2GiB输出，未增加资源、锁、线程或持久权威。原 WriteBaseGroups 复用已有 CanStartRowGroup 和页数计划，在目录预算不足时于完整 RG 间封口，旧两阶段分支与测试探针已删除。缺入口、后台未消费、首个超预算文件阻塞、年龄误触发和8KiB目录预算均真实 RED 后 GREEN；6项定向18秒、30项相邻15秒，含共享文件部分退役、Delta/bitmap、精确大小/年龄、预算/取消/陈旧提交、零async/只读/跨tablet及真实WAL两窗口。实际公开头依赖闭包构建成功，最终闭包仅 repository 目标，无旧依赖遗漏；冻结源码/六产物前后及闭包复核哈希一致，全存储一次339项通过、0跳过、120秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_l0_merge_background_checkpoint.json)。未冒称GiB/TB规模或吞吐验收；新RG默认及容量适配、自动Delta/bitmap债务选择/调度、硬背压/恢复及规模验收继续，P0/P1未完成。

2026-12-11 本切片回归范围预声明：新增 L0 选择入口及原 worker 三阶段轮转改变了所有注册存储域的维护顺序；目录预算修正复用原 CanStartRowGroup，覆盖 WriteBaseGroups 的落地/纯搬迁/大批 INSERT，审计影响超过存储领域 10%。此前 334 项在这些机制修改前冻结，不能证明当前消费者、取消/关闭/UNKNOWN 和目录预算仍正确。大小/年龄、共享 RG/Delta/bitmap、预算/陈旧提交及后台 6 项定向已 GREEN（18 秒）；先跑原落地/搬迁/共享退役、资源/水位与真实 WAL 相邻集合。审查稳定后冻结源码和原六产物，仅一次全存储 C++ 与 rocksdb SQL 收口，失败只补对应域；不扩到全 CBO/Linux/性能/复制。

2026-12-11 T6 L0 自动聚合切片启动：复用已落地 scope 候选/文件计量及原 F、认证目录和当前 manifest 引用证明，原 StageBaseRelocationData 生成任务独占 L1，原 Finish/Prepare/Commit 发布；大小按 scope 物理 L0 字节，年龄按文件首次发布时间且不被新文件重置。原 worker 同一 producer/merge lease 轮转 pending、碎片、L0 三类任务，不新增线程/调度或持久权威。完整文件的当前有效 RG 集先有界选择，至少两个 L0 文件，RG/PK/ordinal/Delta/bitmap/head 不变；所有选择控制、输入/页工作区/输出沿原预算计量。选择超出完整 RG/目录预算时不发布部分文件选择；独立任务不共用输出。先大小/年龄精确边界与旧快照/身份保持 RED，再范围/预算/共享文件/陈旧候选/真实 WAL、后台取消/只读/低并发/UNKNOWN 回归；不因上批全存储通过机械重复长跑。

2026-12-11 T6 L0 发现基础与已确认输入适配切片通过：原 F 更新入口同批维护按表/tablet 的 L0 有效物理文件索引、整文件字节/文件数及去重候选 scope，普通发布/落地/fold/rewrite/搬迁/有界 DROP 复用；部分 RG 退役不减整文件字节，最后引用退役才减，L1 排除。原 F/manifest/目录仍为证明，候选不代表达到大小/年龄阈值；原全局 F 和新增 scope 发现共享有界快照游标，逻辑 ID 续扫、EOF/取消释放、错误保持。内部 catalog 23 拒绝旧 22，Base/YHBU 不变。用户本次确认的维护输入默认已改 2 GiB、可配置，原页流式读取/IO、1 GiB 工作区/128 MiB 写批/2 GiB 输出/前台额度保持。缺失计量及 catalog 前缀冲突真实 RED 后 GREEN，跨表/tablet 255/256/最大合法值、1 KiB 快照元数据重开、共享文件部分退役/旧视图及真实 WAL 通过。审查 FF 合入 dae8781bdf7 的优化器 DISTINCT 改动，实际依赖闭包构建成功，相邻 15 项通过；冻结源码/六产物前后哈希一致，全存储一次 334 项通过、0 跳过、105 秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_l0_scope_discovery_checkpoint.json)。不冒称 2 GiB 文件规模验收；实际 L0 大小/年龄选择及后台消费者、新 RG 默认、自动债务选择/调度、硬背压/恢复继续，P0/P1 未完成。

2026-12-11 当前切片回归预声明：L0 派生索引/计量接入普通发布、落地、fold/rewrite、搬迁和有界 DROP 的同一 F 更新入口，并要求内部 catalog 23；原全局文件发现也复用有界游标实现。审计影响超过存储领域 10%，此前 332 项证据不包含这些原子批派生记录或新的输入默认值。先跑新增用例及发布/共享退役/发现/真实 WAL 相邻用例；代码及审查稳定后冻结源码和六个运行产物，仅执行一次全存储 C++ 与 rocksdb SQL 回归，不扩到 CBO/Linux/性能/复制。新增失败只重跑具体失败范围，机制实变才重评范围。

2026-12-11 用户确认维护输入预算适配建议：每任务 max_input_bytes 默认改为 2 GiB、保持可配置，继续原页流式读取与 IO 限流；原 1 GiB 工作区、128 MiB 元数据批、2 GiB 磁盘输出及前台容量不变。超限按完整 RG 预算选择或明确拒绝，不拆散原子任务、不按输入大小机械放大内存。原待确认输入问题关闭；默认值适配与边界验证继续实施，确认不等于验收。P0/P1 持续推进。

2026-12-10；依据用户已确认的[方案](storage_base_compaction.md)。本轮授权：保存任务及重排优先级，完成工作区遗留有界切片，提交并 push；不据此自动启动全部新方案施工。

2026-12-10 最新授权：用户设定并激活“推进 P0，P1”目标，开始按 T1—T8 顺序实施，覆盖上方旧暂停/未启动描述。配置作用域、大小批选择和 GC 有界证明均已获用户确认，按下列最新记录继续实施。

### 当前实施记录

- T6 L0作用域发现基础启动：全局F按object排序，反复全库筛同tablet会随tablet数放大扫描；原RG目录同样不能直接找同tablet的完整L0文件。沿F唯一事实增加派生L0(table,tablet,object)索引、每scope当前物理文件数/字节和文件数至少2的去重scope候选键；候选键只加速发现，不决定256MiB/10分钟资格，不限制文件数。首个正引用新增文件、最后引用归零移除，部分RG退役不减整文件物理字节；与F、manifest、DROP转换同原WriteBatch，0F与历史空间仍走原GC。Base2/F-YHBU2及RG/PK/Delta/bitmap模型不变；内部catalog23拒绝旧22并保留，不双读回填/全表重建。游标复用同一Native governed iterator/snapshot/64KiB控制/取消EOF错误原语，不建新缓存/事务/资源权威；显式scope文件和去重scope候选不加载整表schema/全部RG。先两个独立L0文件计量缺入口运行RED，再跨表/tablet/层级、部分退役、旧快照/重开、DROP、错误/预算/取消和WAL控制。本切片先完成可靠作用域事实与发现，自动大小/年龄选择/执行随后继续，不能据此关闭T6；128MiB输入等待原问题答复，未改。

- 2026-12-11 T5显式多输入RG合并切片通过：原StageCompaction新增RG列表重载，显式使用既有kRewriteRows；同表/tablet输入先统一预检，源数与累计输入/工作区/输出有界，原SelectAppendGroup跨输入继续同一个新RG，原PK/synopsis/全部输入fence、退役及共享文件一次原子发布。单RG自动fold/no-op/重写同步复用同一预检/页读取实现，旧内联重复路径已删除；输入控制/实际bitmap owner从唯一工作区扣除，返回后恢复原请求额度，无新持久格式/锁/资源/事务权威。外置+pending两个小RG变一个新RG、各源Delta/bitmap、部分共享文件/未选active、反向输入/空源、删除后重用PK、第二输入并发/取消、精确输入少1字节及两类真实WAL UNKNOWN均通过。实际闭包构建成功，相邻126项通过；审查FF合入仅优化器文档/证据的2b2b27fc9b7，冻结6源码/6产物前后哈希一致，全存储332项通过、0跳过、104秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_multi_rg_compaction_checkpoint.json)。输入默认128MiB及新RG默认尚未改，2GiB输入提议仍待原问题答复；自动债务选择/调度、L0聚合、硬背压/恢复和规模验证继续，P0/P1未完成。

- T5多输入提交前自审（用户要求不启子代理）：原单输入和新显式列表共用CompactionInput预检/页工作集/读取及同一重写/打包实现，无并行旧路径。每个输入控制元数据和实际decoded bitmap owner从唯一工作区扣除，原自动单RG无债务返回仍不设置维护写状态；输入owner在返回前销毁后恢复原请求工作区。跨输入只初始化一次新active RG，输入索引随最小原ordinal范围计划回放，各来源bitmap/Delta独立；全部所选输入用原fence/PK/退役/文件发布同一事务保护，未选共享兄弟RG、未选active和删除后重用PK均有控制。资源与格式默认不改、无新锁/版本/事务权威。远端至2b2b27fc9b7仅171个优化器文档/证据路径，已FF合入；6源码/6产物哈希前后一致，无运行时代码/规则变化，不额外重建或重复CBO。相邻126项已通过，当前冻结全存储执行中。

- T5多输入当前验证：旧入口缺失的临时测试探测真实运行RED后删除，直接调用生产重载；首轮9项通过，两个外置/pending小RG合并一个新RG且原64MiB/26MiB/32MiB工作区控制通过。新增部分共享来源、各输入Delta/bitmap、反向输入、空/全空、第二输入并发修改/取消、累计输入精确少1字节与任务准入及混合来源WAL故障控制；首轮4通过/1失败，仅空输入fixture同语句先UPDATE再DELETE同一行违反原规则，已拆成同事务两语句，生产规则不放宽。初次fixture把RowGroups的ID列表当结构体、首轮脚本声明空格断言/提取的租约类型名及codec using作用域导致编译失败，均单独记录，不计行为RED。输入默认保持128MiB，原2GiB输入问题仍等待答复。
- 本切片共享输入预检/页工作集/读合并并替换原单RG内联实现，影响全部fold/rewrite、PK/bitmap/来源发布/回收和恢复，超过存储10%；定向/相邻稳定后冻结源码/产物，执行一次cpp:yihudb_rocks_tests:*及test/sql/rocksdb/*。旧329没有多输入原子合并和所有者预算分摊，不能冒充当前版本；不跑完整CBO/性能/Linux/sanitizer，不机械重复全域。

- T5多输入统一重写启动：在原StageCompaction增加显式RG列表重载，调用方显式选择既有kRewriteRows、列表受max_groups/输入/工作区及原子批预算约束；原单RG自动fold/重写语义保持，不用循环独立单RG任务冒充合并。所有输入先同表/tablet原快照预检，复用原目录/Delta/bitmap解析及页工作集计量；输入owner租约从同一工作区扣除，当前RG/bitmap按原实际占用持有，不重复领预算。全任务只启动一次新RG生成/恢复原active head，原SelectAppendGroup可跨输入边界续写同一新RG；原PK/retirement/fence和一次文件发布保护全部所选输入，旧快照保持原来源。已有二阶段计划/多RG文件writer共用，不造第二套重写/资源/事务权威；原单RG路径同步改用同一生产实现，删除被替代内联预检/读路径。先显式多输入接口缺失运行RED，再两个小RG变一个新RG、pending/外置混合、Delta/bitmap、累计输入/工作区/输出/重复和不存在输入、取消/陈旧更新/旧视图/重开及WAL组合。输入默认128MiB仍未改，新2GiB输入提议等待原问题答复，不重复问、不暂停。

- 2026-12-11 T5行重写多RG共享文件切片通过：沿原SelectAppendGroup/StageGroupData生成新RG、PK与synopsis，只保留受原工作区计量的最小原ordinal范围和精确编码计划，再以同快照Base/Delta/bitmap回放写入任务独占L1文件；完整RG不跨文件，目标、硬上限、累计磁盘输出和原目录预算在RG间封口。writer容量查询复用原计量，旧每新RG强制Finish分支已删除，原格式/发布/UNKNOWN/资源权威不变。原3RG/3文件真实RED及8KiB目录预算RED均GREEN；变长Delta/bitmap洞、晚失败清理、取消/陈旧输入、共享文件部分退役/旧视图/重开和共享双RG两类真实WAL UNKNOWN通过。实际依赖闭包构建成功，相邻123项通过，冻结5源码/6产物前后哈希一致，全存储329项通过、0跳过、103秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_rewrite_file_packing_checkpoint.json)。当前增加一次有界读取/编码，不冒称吞吐收益；多输入RG统一重写、待确认输入额度/新RG默认、L0聚合、硬背压/恢复及S7仍开放，P0/P1继续。

- 2026-12-11 新输入容量决策已提出、尚未确认：现有维护max_input_bytes默认128MiB，约1GiB的L1有效数据或新128MiB RG加目录/Delta可能无法在该额度内作为完整输入处理。建议单独将每任务输入默认改2GiB并保持可配置，继续原页工作集/IO限流，1GiB工作区、128MiB元数据批、2GiB输出及前台原额度不变；超限按完整RG预算选择或明确拒绝，不拆散原子任务。此前用户确认的2GiB仅为磁盘输出，本项不得由其推定授权。已通过异步问题提出，未答复前不改原128MiB输入；当前行重写文件打包和其他独立P0/P1继续，不重复提问、不暂停目标。

- T5提交前自审（用户要求不启子代理）：新RG/PK/synopsis仅由原SelectAppendGroup/StageGroupData产生，回放只生成物理Base，不二次变更逻辑状态；原快照和bitmap稳定，prepared原输入fence与UNKNOWN未改。每输出RG的计划/批描述符计原工作区，页工作集与累计PK同时受原额度控制；活动计划指针在计划冻结后才使用。原writer内存计量常量共享给CanStartRowGroup，阈值、任务累计字节和目录预算均在完整RG间决策，owner按文件共享且只计一次磁盘字节。未保留旧每RG强制Finish分支，文件先持久化后一次原事务发布。额外一次有界读取/编码属于当前实现代价，未做吞吐/性能收益结论，S7仍需同口径验证；单输入RG入口、输入上限和新RG默认及T6/T7等仍开放。

- T5回放补查：每个批只记录其首尾可见原ordinal的最小覆盖范围和可见行数，回放不重读计划批之外的原范围；仍由原bitmap选择及同快照Base/Delta供数，逐RG核对回放后精确物理字节/行数与计划一致。writer容量查询复用原控制/schema/目录/page计量常量，避免按物理字节猜目录工作区。目录8KiB边界和共享双RG两类真实WAL故障已GREEN；源RG/PK发布及原资源限额保持。

- T5当前补查：首轮原3新RG/3文件真实RED已GREEN，原64MiB/26MiB/32MiB页/累计PK边界仍通过。变长列+非连续bitmap洞/Delta、目标/硬上限、晚输出失败/取消/陈旧输入、共享文件局部退役及重开控制已加入；硬上限fixture最初猜测3文件，实际完整RG只能装成4文件，改为检查严格大小、每RG一个完整引用及确需多文件，不按猜测固定文件数。另有8KiB目录预算真实RED：可容纳单RG却在连续第三RG目录准入失败。扩展原writer容量查询，复用同一组既有计量常量，在RG间按原元数据预算封口，不放大预算、不复制平行目录权威。共享双新RG的WAL追加前/持久同步后UNKNOWN扩展沿原测试；首轮fixture在新RG内仍读2行越界，按PK定位读取实际1行修正，不记生产RED。
- 新RG共享文件改变row rewrite/PK/bitmap/发布、F计量、退休与恢复的生产组合，实际writer元数据容量也新增消费者，影响超过存储10%；先定向/相邻稳定再冻结一次cpp:yihudb_rocks_tests:*与test/sql/rocksdb/*。上一轮328的row rewrite仍按每新RG独立文件，不能作为本轮新共享布局的验收；不跑完整CBO/性能/Linux/sanitizer，不机械重复全域。

- T5重写多RG打包启动：现有StageCompactionData在每个新RG边界Finish，已确认的任务内共享文件仍缺失。复用原BaseSegmentWriter/StartRowGroup和RowGroupMetadataBytes，沿原SelectAppendGroup/StageGroupData生成新RG、PK及synopsis；按原快照有界批记录重读位置和精确编码字节/目录开销，不保留DataChunk载荷，再按完整RG大小选择同任务L1文件、回放原快照批写出并同批发布。计划描述符继续计原transaction工作区，读取/编码复用原页租约与IO限流，不新建临时文件/缓存/事务权威；代价是有界额外读取/编码，不能冒称性能收益。两阶段保证在RG首字节写出前知道整个RG能否容纳；超硬上限整任务失败而不跨文件，达到目标在RG间封口。先原rollover3新RG仍3文件的真实RED，再目标/硬限额/晚失败/取消/陈旧输入、bitmap/Delta/PK/旧视图和重开；原128MiB输入、1GiB工作区及新2GiB磁盘分额不变。多输入RG同任务接口、较大输入和新RG默认仍后续，不把本切片当完整T5完成。

- 2026-12-11 维护磁盘分额远端集成完成：审查并无冲突合并origin/cbo_20261204至6f3041ae7ef（优化器group metadata/有界压缩搜索，无规范/存储交集），合并后实际host/扩展/测试/program闭包构建成功；冻结5存储源码/6产物前后哈希一致，定向预算/后台/原统计callback/default+CBO及真实DML、新增分组metadata SQL共12项通过、0跳过、10秒。见[同一证据的独立integration阶段](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_maintenance_output_budget_checkpoint.json)。不将合并前全存储328项合计或冒称合并后全域运行；P0/P1与剩余输入、打包、L0治理继续。

- 集成定向补充rocks_scan_analyzed_statistics与rocks_scan_source_statistics：远端增加聚合输出原生统计传播，Rocks原统计callback是真实直接消费者，需在合并后闭包产物验证这两个原Native/default+CBO控制；仍只做已述有界集成范围，不扩展完整CBO/全存储复跑。

- 远端集成预定：已审查origin/cbo_20261204至6f3041ae7ef的优化器group metadata/有界压缩搜索及TopKey改动，无AGENTS/存储源码/本专项文档交集；先完成当前冻结328项，提交本切片后正常merge，再构建实际host/扩展/测试/program依赖闭包。合并后仅定向预算/后台/纯搬迁及真实rocksdb scan/dml/upsert/transactions与新增native_group_metadata.test，单独记录集成阶段；不重复328全存储或完整CBO，不把合并前产物结论冒充合并后运行。

- 2026-12-11 维护磁盘分额切片通过：原CompactionOptions新增max_output_bytes默认每任务2GiB，flush/纯搬迁/fold/rewrite和prepare共用累计私有文件计量，文件不再混算到原Rocks原子批；原128MiB写批、1GiB工作区、前台16MiB元数据及256MiB私有Base/pending容量保持。原env.GetFreeSpace在写文件前保守检查文件硬容量+写批上限，prepare再核对实际原子批空间，不新增预留权威或替代T7水位治理。四条路径旧限制真实RED后GREEN，精确输出边界/元数据批独立拒绝/两阶段空间不足及清理通过；实际依赖闭包构建成功，相邻119项通过，冻结5源码/6产物前后哈希一致，一次全存储328项通过、0跳过、103秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_maintenance_output_budget_checkpoint.json)。输入128MiB适配、重写多RG打包、新RG默认、L0聚合及硬背压/恢复仍开放，未以小边界反例冒称2GiB文件规模验收，P0/P1继续。

- 维护磁盘分额提交前自审（用户要求不启子代理）：同一任务private_base_bytes只计文件一次，文件容量与累积输出各自受限，普通PrivateBaseBytes仍将私有文件与pending合计；前台direct模式始终沿原私有额度，未设置compaction_options。维护prepare的payload限额为0，原metadata/PK/bitmap/事务批不扩容，外置文件不再计入其DataSize。原fold页膨胀转rewrite的清理/计数重置、取消/UNKNOWN及原manifest/F/GC发布路径保持；磁盘预检使用文件硬容量+原写批上限，属于保守可用空间检查，不保证并发磁盘空间或T7水位治理。输入适配、真实大文件及新RG默认与完整P0/P1继续。

- 维护磁盘预算当前RED/GREEN：4条路径在旧前台1KiB/原子批8KiB限额下真实运行失败，分离磁盘输出后全部通过；新增精确输出上限、少1字节、0/越界、原子批32字节独立拒绝、写文件前空间少1字节和文件生成后prepare无空间，失败不送写且私有文件清理控制通过。原4处以max_write_batch_bytes测试物理输出不足的fixture改为max_output_bytes，保留相同拒绝/清理断言，并新增独立真实元数据批拒绝；不删除有效反例。初始fixture误用RowLocation.row_ordinal的编译错误已改为原ordinal，不记行为RED。
- 本切片改变所有维护入口、后台flush/整理及PreparedCommit共同容量核对，影响存储超过10%；先定向及相邻验证，稳定后冻结源码/产物执行一次cpp:yihudb_rocks_tests:*和test/sql/rocksdb/*。上轮326未覆盖磁盘分额/空间拒绝和不再混算文件+Rocks批，不作新验收；不重复全CBO/性能/Linux/sanitizer，不机械重跑全域。

- 已确认维护磁盘预算实施启动：审计WriteBaseGroups(flush/relocation及前台direct insert)、原fold/rewrite、TransactionCore::PrivateBaseBytes及PreparedCommit，现将文件字节混入max_write_batch_bytes并受前台256MiB限制。沿原CompactionOptions增加独立每任务磁盘输出限额默认2GiB，PrivateBase容量按是否维护选择原额度，原BatchLimit/工作区不变，前台direct insert不领取维护分额；prepare不将文件再算入Rocks批。复用原env/GetFreeSpace检查本次文件容量和原写批上限所需余量，prepare再查实际原子批字节；这是本任务容量前置检查，不冒充完整T7磁盘百分比/并发预留治理。先用同一持久来源、重开后前台1KiB/原子批8KiB而输出更大的flush/fold/rewrite/relocation运行RED，再精确磁盘输出/元数据批/取消/空间不足反例。较大输入及新RG默认与重写多RG打包仍后续，不机械放大输入/内存。

- 2026-12-11 T6自动碎片整理有界切片通过：原节点worker交替执行pending与文件阶段，按有效policy同时满足失效比例和最小字节阈值（默认50%且64MiB）选完整当前有效RG集合，经原纯搬迁/原子发布入口生成L1；保持RG/ordinal/PK、Delta/bitmap及tablet head。0引用交原Reclaim(1)，旧快照保留源文件，释放后回收；只读、低并发、merge lease、注销等待及UNKNOWN停止送写保持。输入合计及选择/writer工作区共预算，合法256KiB工作区真实RED已修，不扩大原限额；废弃pending重复发布块已删除。实际依赖闭包构建成功，定向5项/相邻101项分别通过；冻结前后6源码/6产物哈希一致，一次全存储326项通过、0跳过、100秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_fragment_background_checkpoint.json)。L0累计大小/年龄整理、已确认2GiB维护磁盘分额实施、数据重写多RG打包及新RG默认、硬背压/恢复和T8/T9仍开放；P0/P1继续。

- T6自动消费者提交前独立自审（遵循用户不启子代理要求）：核对完整文件选择/两阈值AND、原F/current manifest同快照证明、无Delta/bitmap吸收与head/PK不变、发布fence/UNKNOWN、只读/merge lane/关闭及旧快照GC；已修scratch与保留选择租约的累计工作区计算。既有pending送写逻辑提取为同一Publish，旧重复块删除。每任务当前仍受原128MiB输入/写批及256MiB私有容量；已确认2GiB维护磁盘分额尚未接代码，超限保留旧来源并明确失败，不擅自拆任务或全T6打勾。

- T6自动碎片整理补查：首个低并发自动搬迁/旧快照/GC控制已GREEN。新增阈值AND、精确失效字节/百分比、完整有效RG集合、累积输入、prepared取消与陈旧引用控制；小工作区真实RED为按domain元数据上限整体预留导致合法256KiB请求失败。改为在请求工作区内划分选择scratch，选择结束释放scratch，保留RG选择租约从writer工作区扣除，不增预算。首轮新增测试还发现私有BaseFiles返回旧+新列表，fixture改用back取得输出（非生产缺陷）；首次缺domain_detail命名空间属编译错误，不记行为RED。生产文件worker的实际WAL追加前/同步后UNKNOWN、定向/相邻及一次预定全存储验证继续。

- 2026-12-11 用户确认维护磁盘输出预算适配建议：维护任务的临时 Base 磁盘输出单独计量，每任务默认上限 2 GiB，并检查本次输出所需磁盘余量及必要保留空间；前台外置私有 Base 与待落地载荷共用的原 256 MiB 容量不变，原元数据、PK/Delta/bitmap 原子批及内存/工作区限制不变，不按文件大小机械放大。继续复用原 NativeResources、文件 owner 和提交/回收边界，不新增资源或事务权威。此项不再待确认；配置、流式输入/输出及失败清理仍须实施和验证，确认不等于验收。P0/P1 持续推进。

- T6自动碎片整理消费者启动：按原F文件流/物理字节计量和有效表/节点policy，50%且至少64MiB（可配置）的碎片文件选择其完整当前有效RG集合，接原纯搬迁writer/事务fence，不吸收Delta/bitmap或改RG/ordinal/PK；0引用交原有界GC，旧快照保留空间不反复重写。节点仍一个原TaskScheduler任务/merge lane，pending与文件阶段有界交替，仅保留逻辑续扫ID、不跨空闲保留snapshot；只读不执行，提交/取消/关闭/UNKNOWN沿原发布入口。每轮F候选数及累积元数据/数据输入受原限额约束，不增资源权威/预算；L0聚合大小/年龄和大文件预算适配仍后续，不把碎片路径当全T6完成。先真实旧worker8秒不搬迁RED，再Native阈值AND/字节/取消/冲突、低并发自动执行/旧视图/有界GC及WAL故障；新生产worker行为覆盖所有SQL消费者，先定向/相邻稳定，再冻结执行一次全存储cpp:yihudb_rocks_tests:*与test/sql/rocksdb/*，旧323未启用自动文件消费者不能冒充；不跑全CBO/性能/Linux/sanitizer，不机械重跑。P0/P1继续。

- 2026-12-11 T6物理碎片计量通过：GetBaseFileFragmentation结合认证footer/列目录与同快照逐物理RG定点manifest/F校验，按实际stored区间并集计有效/失效字节，不用RG数量或bitmap比例推算。原reader共享同一目录/页元数据解码，逻辑scope/coverage/范围校验保留，旧重复内联路径已删除；无新持久统计键/格式或预算变更。3RG中仅退役一个2MiB大RG即可超过50%失效，bitmap逻辑删除仍为0物理失效；旧快照/重开、4KiB snapshot、精确输入少1字节、组数/工作区/取消及损坏一致性控制通过。实际依赖闭包构建成功，相邻93项通过；冻结源码/产物一致，全存储323项通过、0跳过、93秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_fragmentation_checkpoint.json)。计量不是载荷健康或安全删除证明，0引用仍走原GC。自动整理、数据重写多RG打包、大文件预算确认及新RG默认、硬背压/恢复和T8/T9继续，P0/P1未完成。

- T6物理碎片计量启动：以认证footer/列目录的实际stored范围及同快照、按文件物理RG定点读取的manifest判断整个物理RG是否仍引用本文件，区间并集计有效字节，保留固定公共元数据；逻辑bitmap洞及尚未整体替换的RG不算物理失效。原footer/manifest/F为持久事实来源，重开重建，不增每RG统计键或扫描整表RG。复用原元数据codec/IO限流/Host和StatsOptions输入、组数、工作区、取消边界；0F引用仍走原GC，统计不能替代删除证明。为避免另造列页目录解析器，抽取原reader同一目录/页元数据解码供读取及计量共享，保持原reader scope/范围/校验语义。先缺API RED，再3RG变长物理大小、bitmap不计失效、退役1个大RG却占大多数字节、旧快照/重开及精确预算/损坏/取消控制。该共享codec进入全部Base读取，影响超过存储10%；先直接/相邻稳定，再冻结源码/产物执行一次全存储cpp:yihudb_rocks_tests:*及test/sql/rocksdb/*，旧85/316不覆盖当前codec消费者；不跑全CBO/性能/Linux/sanitizer，不机械重复全域。不变更既有预算/逻辑身份，自动选择/执行、大文件预算待确认及P0/P1继续。

- 2026-12-11 T6文件/物理RG有界候选发现通过：OpenBaseFileScan复用原F/YHBU2、governed Native iterator/snapshot和64KiB控制租约，object_id续扫，不加载表/RG全目录；OpenBaseFileRowGroups复用认证BaseFileMetadata和原Base IO，点查表存在性及原72字节head，不解码整表schema，只读header/footer/root，不读列目录/页载荷。文件RG是物理候选，可已退役；F可含0引用或待DROP转换，不证明健康/当前映射/可发布/可回收，后续仍须原manifest、维护发布及GC校验。EOF/取消/错误归还，失败粘住，私有overlay拒绝；游标独立保留域、原快照阻止文件回收，EOF后原GC可删除。32文件与单文件根目录均在1KiB snapshot元数据额度下通过，源表整schema解码导致的真实小额度RED已修为点查；损坏F/错key、root checksum、载荷损坏候选不认证、缺文件及工作区拒绝均覆盖。实际公共头host/扩展/program目标闭包构建成功，冻结前后源码/产物一致，相邻85项通过、0跳过、14秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_file_discovery_checkpoint.json)。格式仍catalog22，原预算及既有生产写路径不改；不重复全存储316。自动层级/年龄/碎片选择执行、物理有效范围、数据重写多RG打包、大文件预算确认、新RG默认、硬背压/恢复及T8/T9继续，P0/P1未完成。

- T6文件/RG候选发现启动：流式读取原F键的YHBU2事实，逻辑object_id续扫，原Native governed iterator/snapshot与64KiB控制租约，不加载表/RG全目录；文件RG候选从原BaseFileMetadata认证header/footer/root目录有界读取，复用原Base IO限流/元数据预算，不读取列目录或页载荷。物理RG可能已退役，调用方仍须同快照/current manifest验证；候选不证明健康/可发布/可回收。复用原快照owner保留源文件生命周期，EOF/取消/错误归还并粘住失败，私有视图拒绝。先API缺失RED，再32文件在1KiB snapshot元数据限额下恒定状态续扫、共享文件局部搬迁后的物理候选、取消/损坏/旧视图/关闭控制及相邻验证；无持久格式/既有生产写路径改变，不重复316全存储，公共头真实依赖闭包仍构建。不等待大文件预算答复、不放大原限额；自动调度/物理碎片与T5/T7等保持活跃。

- 2026-12-11 T6文件层级/首次发布时间持久事实通过：原F记录扩为YHBU2，PreparedBaseFile owner携带生成层级，普通/攒批落地L0、原列折叠/行重写/纯搬迁输出L1；首次F的commit_ms复用原PreparedWriteBatch送写盖章，与manifest/引用/收据同一WAL批。共享文件只盖一个时间，部分/全部退役、DROP转换不重置年龄或层级；GetBaseFileState消费同一已提交快照，私有/错namespace/身份或损坏拒绝，未知合法对象无值。Prepare后推进时钟、时钟0在送写前失败且同prepared可校正后重试、部分/全部退役、旧快照/重开、fold来源、两类真实WAL UNKNOWN恢复及codec边界均通过。内部catalog22拒绝旧21并保留，Base2/YHM1v5/pending/原72字节head及所有预算不变；删除临时L0/0缺省适配，不双读回填。实际公共头扩展/host/program目标依赖闭包构建成功，相邻92项通过、0跳过、19秒；冻结源码/产物前后一致，全存储316项通过、0跳过、88秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_file_state_checkpoint.json)。F仅为治理候选，不代替当前table/manifest、旧快照/pin/恢复及安全回收证明，引用数不能推算碎片物理字节。自动层级/年龄/碎片选择、物理有效范围、数据重写多RG打包、大文件预算确认、新RG默认、硬背压/恢复及T8/T9仍开放，整体P0/P1继续。

- T6文件层级/年龄持久事实启动：原F记录仅refcount，无法重开恢复L0十分钟候选；扩展原F而不新建调度/配置权威，文件创建层级随原PreparedBaseFile owner传递，F首次引用的commit_ms沿原PreparedWriteBatch送写盖章，与引用/manifest同批。部分/全部退役保留原时间和层级，旧快照/重开一致；Native快照getter消费F，不从文件mtime、进程时钟或refcount猜碎片物理字节。内部catalog22/YHBU2拒绝旧21且保留；Base2/YHM1v5/pending原格式不变。先API缺失RED，再真实时间/层级发布及私有/旧视图/部分退役/重开、codec损坏与WAL反例。影响全部外置来源发布、DROP/GC和开库超过存储10%；先定向/相邻稳定，再冻结源码/产物执行一次全存储cpp:yihudb_rocks_tests:*及test/sql/rocksdb/*，旧89/311不覆盖新F格式，不跑全CBO/性能/Linux/sanitizer，不机械重跑。自动L0/L1/碎片选择、碎片物理范围及大文件预算确认继续，不因本切片关闭T6或目标。

- 2026-12-11 T6有界纯搬迁Native入口通过：StageBaseRelocation复用原WriteBaseGroups/BaseSegmentWriter多RG输出和base-only来源替换、F引用及GC证明；同表同tablet已sealed完整外置RG按L1目标/硬上限打包，不吸收Delta/bitmap，不改变原RG/ordinal/PK、原页目录或72字节tablet head。未选中兄弟RG继续使用旧共享文件，pending/不存在/重复/混合来源、输入/工作区/任务额度与初始取消拒绝；并发修改或prepare后取消整任务REJECTED并清私有文件。已有列折叠Base与较新Delta及删除物理槽共存控制通过，原始新Base值与逻辑更新/删除分开验证；真实WAL追加前及durable sync后UNKNOWN重开分别保留旧/新引用，Delta语义与行重写区分。真实运行RED为旧pending-only转发对四种外置搬迁场景返回0而非2。实际公共头相关扩展/host/program目标闭包构建成功，冻结前后源码与产物一致，相邻89项通过、0跳过、18秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_relocation_checkpoint.json)。原128MiB维护输入/写批及256MiB私有预算未扩大，当前仅显式Native入口；自动层级/碎片元数据与选择、数据重写多RG打包、较大RG/文件默认、硬背压/恢复及T8/T9仍未完成。1GiB/2GiB L1与原预算冲突已提出具体维护磁盘输出分额建议待用户确认，不能把未答复当批准；独立有界搬迁不依赖该答复，P0/P1继续。

- T6有界纯搬迁入口启动：复用WriteBaseGroups、BaseSegmentWriter多RG目录及base-only原子来源替换；仅选择同表同tablet已sealed且无pending的完整外置RG，用L1目标/上限写出，复制Base层不吸收Delta/bitmap、不改RG/ordinal/PK、原head或行目录。私有/输入/任务预算保持，旧共享文件未选中兄弟RG继续有效，取消/并发冲突整任务不发布；先Native API缺失RED，再真实多文件并为一文件、原始Base值与Delta/bitmap独立、旧快照/重开/共享引用/回收及边界反例。新L1大文件预算与原256MiB私有/128MiB维护写批冲突已提出具体边界待用户确认，未答复前不放大；自动层级/碎片选择及数据重写多RG打包仍继续。本切片先定向与相邻，不重复全存储。

- 2026-12-11 T5完整新RG文件切片通过：原row rewrite的物理批改为向同一BaseSegmentWriter连续Append，仅在新RG边界或任务结束Finish，删除旧compaction每批生成部分RG文件分支；原有界读取、bitmap/Delta吸收、原新RG选择/ordinal/PK重定位、synopsis、原子发布/退役和列折叠语义不变。完整新RG超过原文件/私有/任务上限则整任务失败，不能拆到另一个文件，也未扩大任何预算。真实RED为rewrite_batch_rows=2时5行新RG生成3文件而非1；现单RG跨批、多个新RG分别完整封口、硬上限拒绝、旧快照/重开及26/32MiB累计晚失败/取消均通过。未封口writer异常立即清理，晚失败控制验证已处理多个批次的PK字节且0残留，覆盖此前历史“生成私有文件后再rollback清理”的具体形态。实际扩展/测试依赖闭包构建完成，冻结源码/产物前后一致，相邻76项通过、0跳过、15秒，含事务/WAL/共享引用/回收/SQL，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_rewrite_complete_rg_checkpoint.json)。本切片每个完整新RG一个文件仍是中间态，多RG共文件/1GiB输出预算适配及新RG默认尚未完成；T4/T7硬背压/恢复等与T6—T9继续，整体P0/P1未完成。

- T5完整RG输出前置切片启动：检查硬背压入口时确认Commit已持有私有输出及事务预算，不能在那里无条件等待；等待仍须接原写入准入并给维护保留空间，当前不伪称完成。原row rewrite每个物理batch均Finish文件，违反已确认RG不可跨文件；先复用同一BaseSegmentWriter逐批Append，完整新RG才Finish，保持原物理读取批、bitmap吸收、PK及目录原子发布和原预算。多RG文件打包及1GiB文件与私有预算冲突仍需后续整体适配，不扩大预算。先原跨批删除/重写例断言新RG只有一个文件的真实RED，随后覆盖原维护宽表/累计晚失败/取消、PK/bitmap/旧快照/GC/SQL相邻；本切片不预定全存储重复。

- 2026-12-11 T4/T7待落地计量与软水位切片通过：catalog/table/tablet原页字节计量与来源发布/退役/DROP同一原子批，catalog总数在原提交门内取最新值盖章，避免不同表并发prepare覆盖；原tablet/RG/ordinal/PK/Delta/bitmap及预算不改。内部catalog21，旧20开库前拒绝保留；缺失/截断/越界计量拒绝，私有快照不可读。原后台worker消费tablet512MiB/node4GiB软阈值，可提前封口年轻active RG；节点观察含只读库，只读无维护写入且仅首次可写注册启动线程。跨tablet/独立表同快照prepare、flush/行重写退役/DROP、旧快照/重开、陈旧prepare和UNKNOWN均覆盖。真实运行RED保留；相邻29项通过、0跳过，实际host/扩展/program闭包构建成功，冻结前后源码与产物一致，全存储311项通过、0跳过、87秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_pressure_checkpoint.json)。硬等待/恢复水位、内存/磁盘/文件数与SQL动态配置仍未完成；T5多RG输出聚合/文件预算和新RG默认、T6—T9及整体P0/P1继续。此记录覆盖历史只读不注册描述：现在只注册观察，绝不执行只读写入。

- 本轮计量/软触发当前控制8项通过：跨tablet、不同表同快照prepare后顺序提交不丢catalog总数；flush/drop/行重写退役、旧快照/重开、缺失/截断/越界计量、陈旧prepare拒绝和两类UNKNOWN均覆盖。初始DDL计量初始化插在Table字段AddStamp前，实际运行暴露Publication stamp out of bounds，已保持原Table字段盖章紧邻Table Put后修复；不当作原生产RED。软触发真实运行RED为年轻146字节活动RG在旧worker中8秒仍未落地；现table/node已接入原writer，节点汇总包含只读观察，但只读不执行维护任务，仅首次可写注册启动唤醒线程。只读尾部不造成轮询空转；注销沿原stop/实际任务等待。硬等待/恢复水位、内存/磁盘/文件数及SQL动态配置仍未完成，不据此关闭T7。

- 本轮内部catalog21及同批计量进入所有来源发布/退役/DDL、原提交字段盖章、开库和worker消费者，影响超过存储领域10%；先计量/软水位/格式/事务/WAL/维护/GC/SQL相邻稳定，再冻结源码与产物执行一次cpp:yihudb_rocks_tests:*及test/sql/rocksdb/*。旧305项没有新计量与软触发，不能冒充本轮验收；不跑全DuckDB/CBO、性能、Linux/sanitizer，不因中间失败机械重复全域。

- T4/T7积压计量与软触发切片启动：复用现有来源发布/退役、PreparedWriteBatch固定字段盖章和原提交门，在同一WAL原子域记录catalog/table/tablet派生pending原页字节数；原72字节tablet head与RG/ordinal/PK/Delta/bitmap身份不改。创建初始化0，追加/全来源替换/退役/DROP同批增减；catalog汇总按提交门内最新值盖章，不能把不同表准备时的旧总数覆盖回去。新计量不代替manifest/页的读取与发布校验；内部catalog升21、旧20开库前拒绝保留，不做双读回填。先API RED，再跨tablet/独立表同时prepare、flush/drop/旧快照/重开和UNKNOWN反例；随后原node worker消费tablet512MiB/node4GiB软水位，硬等待与其余T7水位继续，不放大原资源预算、不重开已登记资源边界。

- 2026-12-11 T5按页工作集切片通过：删除原整RG rows×all-columns×2048、全部Base bytes×64及Delta累计×64预估；复用ReadPageWorkspaceBound按当前投影/原页、相交Delta的encoded/decoded长度及固定元数据容量准入，Delta用PinnableSlice借用，同快照touched事实跳过无Delta列。临时固定/页租约计入原transaction.reservation.used，后续PK/目录Charge须与活动工作区同时容纳；释放只扣自身临时字节。行重写按有界物理批推进原ordinal/bitmap/PK，原自动折叠和页面膨胀fallback语义保持，资源不足不改选维护模式。真实RED中的64列×8192行在fold64MiB/rewrite128MiB下通过；8192行单原页以257行批在64MiB通过，26/32MiB保留为生成私有文件后的真实晚失败，rollback后文件/内存归还且无持久送写，prepare后取消同样通过。相邻60项通过、0跳过、13秒；实际host/扩展/program闭包构建成功，冻结后全存储305项通过、0跳过、86秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_maintenance_page_workspace_checkpoint.json)。原输入/工作区/批/私有Base默认限额未扩大，RG新默认未启用；T5多RG输出聚合/文件预算适配、T4/T7压力背压、T6—T8及其余P0/P1仍未完成。

- 工作集控制首轮宽表64/128MiB两种模式已通过；8192行单原页/257行批的32MiB正例仍被累计PK+活动页占用拒绝，保留26/32MiB为真实晚失败反例（均已生成私有文件，rollback后0文件、内存归还、无持久送写），正例改64MiB并保留prepare后取消。修正使用原transaction.reservation.used临时租约，后续Charge必须同时容纳活动工作区；释放只扣临时部分，不抹去新增PK/目录状态。相交Delta使用PinnableSlice借用并按encoded及decoded长度准入；同快照touched事实跳过无Delta列。保持原自动列折叠/页面膨胀fallback语义，资源不足明确拒绝，不擅自按资源改选维护模式。

- 本切片修改原维护预检、列折叠和行重写/PK路径，影响维护、bitmap、旧视图、发布、GC等超过存储领域10%；先定向及相邻稳定，再冻结源码/产物，执行一次cpp:yihudb_rocks_tests:*与test/sql/rocksdb/*。旧303项未覆盖当前按页预算与累积资源控制，不能当作本轮验收；不跑全DuckDB/CBO、性能、Linux/sanitizer，不机械重复全域。

- T5工作集预算切片启动：当前StageCompactionData按whole-RG rows×all-columns×2048、全部Base bytes×64及Delta累计值×64预检，阻挡按页/投影可完成的合法维护。先64 BIGINT列×8192行、原1024行页的真实列折叠64MiB/行重写128MiB反例；随后以原页/当前投影及相交Delta解码载荷估算同时存活工作集，复用原宿主Reservation、ReadPageWorkspaceBound和原Native事务/写入上限。行重写逐有界批推进PK/可见性/输出，持久批仍整体发布；不放大输入/工作区/私有Base默认限额、不启用新RG默认，不改原维护模式/统计/身份语义。T4压力背压、T5多RG输出聚合及T6—T8仍活跃。

- 2026-12-11 T4生产自动worker切片通过：可写SQL ATTACH接入节点原StorageExtensionInfo owner，原TaskScheduler producer/ASYNC队列承载维护，节点一个唤醒线程、至多一个维护任务；只读不注册。唤醒线程仅协助本producer，threads=1/async_threads=0仍可进展；取原merge lane非阻塞，不新增调度/事务/资源权威。全局pending续扫只保留原逻辑身份，新快照按64候选前缀推进，不在空闲期保留snapshot；原选择/writer处理sealed及按有效配置到期的active，原RG/ordinal/PK/Delta/bitmap不变。注销先取消并等待实际任务，原生送写已开始时等待结果且不提前归还lane；UNKNOWN沿原恢复栅栏停止送写，日志含原事务ID，重开分别恢复pending或已提交Base。69个年轻tablet后到期表、只读/重开、低并发、lane占用取消、内存归还和WAL故障均有控制。正常快进合入远端77f20cf3674（无本次路径交集），重建真实host/扩展/program闭包；相邻75项通过、0跳过、20秒，冻结后全存储303项通过、0跳过、83秒。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_background_checkpoint.json)。T4压力触发/积压背压、T5维护预算/新RG默认、T6—T8及其余P0/P1仍未完成；不把时间worker验收当整个专项完成。

- 自动worker最终验证范围预告：生产ATTACH现将启用后台提交，影响全部SQL Rocks消费者和原调度器导出/producer生命周期，超过存储领域10%；最终先定向/相邻稳定，再冻结源码与产物，一次执行cpp:yihudb_rocks_tests:*及test/sql/rocksdb/*。旧61项只证明手动入口，不覆盖生产自动worker；旧294项未启用worker，不能冒充当前证据。不跑全DuckDB/CBO、性能、Linux或sanitizer，不因中间构建/测试失败机械重跑全域。

- T4自动worker切片启动：检索原TaskScheduler/producer、StorageExtensionInfo节点owner、AttachedDatabase关闭顺序和NativeResources原merge lease。复用原生任务队列和现有维护事务/选择/writer/资源权威；节点仅一个唤醒线程及至多一个排队/运行维护任务，catalog注销先取消并等待任务实际结束，任务不跨空闲期持有snapshot。原线程设置允许threads=1/async_threads=0，需由唤醒线程协助执行本producer任务保证低并发进展，不借机改用户线程配置；已登记资源边界不重开。全局候选续扫只保留原逻辑身份并在新快照中Seek，避免前64个未到期tablet使后续候选饥饿。先真实SQL低流量无查询驱动到期落地RED，再接生产attach，验证重开/只读/关闭/merge占用和旧视图；不新建独立调度框架或持久元数据。

- 2026-12-11 T4时间触发维护入口通过：StageDueBaseFlush复用原有界选择/writer；sealed立即可落地，active按有效表/节点flush_wait_ms与当前来源min(commit_ms)判断，默认30秒。后续追加/重开不重置，回拨不提前触发，差值比较避免溢出；未到期RG仅推进本轮游标，后台下轮须以新快照重扫，不能永久跳过。原显式sealed-only/强制入口、输入/工作区/取消/发布fence均保留，无新格式。API编译RED及sealed-only转发真实运行2失败后修复；最终相邻61项通过、0跳过、11秒，含Delta/bitmap/PK/旧快照保留、取消与并发追加旧准备拒绝及原事务/WAL/SQL。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_flush_due_checkpoint.json)。自动worker、压力准入及取消关闭恢复仍未完成，T4/T7与P0/P1继续。

- T4最老时间消费切片启动：沿用原有界pending选择和同一StageBaseFlushData，为已封口RG立即落地、活动RG达到有效表/节点flush_wait_ms后提前封口落地提供维护入口。取既有Env/SystemClock的当前毫秒值，与当前来源min(commit_ms)比较；回拨时不提前触发，减法比较避免溢出。不改变原显式sealed-only/强制落地入口，仍受原输入/工作区/取消/发布fence约束。本轮先API编译RED，再以sealed-only转发观察时间到期仍不落地的运行RED，随后实现并验证；相邻覆盖原落地/事务/时间/SQL，不重复全存储。自动worker/压力准入/关闭恢复仍在T4/T7后续，不能把新入口当作后台已启用。

- 2026-12-11 T4待落地提交时间持久化切片通过：复用原PreparedWriteBatch盖章，在Native准入后的原送写回调中取同一Env/SystemClock毫秒值，与COMMIT版本及来源/PK/Delta/bitmap/收据同一原子批发布；时间语义沿用提交版本的送写盖章点。旧来源保留时间，新追加仅给新来源盖章，GetPendingBaseStats按当前已提交来源返回原页字节数/来源数/min时间，私有及不存在范围拒绝。Prepare后推进时钟、追加不重置、旧快照/重开、落地后当前清零均验证；时钟0在Native送写前失败，不消费prepared/不进入UNKNOWN，低层API校正后可再提交。内部catalog20、YHP1v2在页目录后追加u64 BE commit_ms；已提交必须正值，旧19开库前拒绝保留，YHM1v5/Base2/原列页和键不变。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_commit_age_checkpoint.json)。实际头依赖host/扩展/program闭包及最终冻结存储领域294项通过、0跳过、76秒。自动worker仍未启用，下一步消费最老时间并接后台触发/取消关闭恢复；T5—T8与P0/P1继续。

- 提交前fetch无新远端，最终源码SHA与冻结相符，时间/旧格式/预算/故障及全域结果按独立纪元保存。没有修改RG/ordinal或新建时间/事务/资源权威；不把本切片当30秒后台执行已验收。最老时间、后续worker与关闭恢复按T4继续，已登记资源边界不重做。

- 当前格式20/时间盖章相邻67项通过、0跳过、17秒，含真实WAL故障/重开和全部rocksdb SQL。时钟0在送写前失败、prepared未消费/写尝试数不变/无UNKNOWN，校正后同prepared按新时间提交；旧目录19拒绝且保留。生产/测试已格式化并完成当前实际闭包，源码SHA已冻结，按前述论证现在执行一次全存储功能门，不并行构建或其他测试，不扩大到全DuckDB/CBO。

- 提交时间首轮5项通过、0跳过、1秒：时钟在Prepare后推进，结果按送写时刻记录；后续追加不重置min，重开保留，落地清pending当前统计且旧快照保留。补时钟0在送写前失败不消耗prepared/不进入UNKNOWN且可校正时钟后按新时刻提交、私有/不存在范围拒绝、YHP1旧版本/0及溢出时间拒绝。GetPendingBaseStats复用原RowGroup/Bases先验证存在性，不能把不存在RG当零积压。
- 本次内部源格式/强制提交盖章进入所有pending生产者/重开消费者，影响超过存储领域10%；最终验证预定先时间/格式/事务/原子WAL/发现/落地/维护/SQL相邻，稳定后冻结源码和二进制，执行一次cpp:yihudb_rocks_tests:*及test/sql/rocksdb/*。旧72项/285项不同源码、格式且不覆盖新增提交时刻，不能冒充当前验收；新完整门只在稳定后一次，不因试跑失败或二进制更新机械重复，不跑全DuckDB/CBO/性能/Linux/sanitizer。

- T4提交时间切片启动：现有Prepare批按原COMMIT/SCHEMA/MANIFEST盖章；待落地尚无可跨重开保留的提交时间。复用原AddStamp/Freeze/PublishVersions及送写前回调，为新pending来源增加提交毫秒时间；与版本/载荷/PK/Delta/bitmap同一原子批，不从Stage或Prepare计时，不以新提交重置旧来源。时间来自既有Native Env/SystemClock，测试用现有NativeDeltaOptions.env注入确定时钟，无新增SQL设置/计时权威。YHP1 pending引用更新为v2、catalog标记20，旧19在Native open前拒绝保留，不回填/双读。补committed-only PendingBaseStats按当前来源求bytes/count/min时间；自动worker仍待接线。先缺统计API编译RED，再真实publication/append/reopen/flush/损坏/失败控制。

- 2026-12-11 T4有界维护选择/执行Native入口通过：StageBaseFlush新增按原CompactionOptions的groups/examined/input/after/through/stop选择重载，复用同表同tablet pending cursor及同一writer；默认只选sealed，显式提前落地包括active并封口。选择/写出共用原encoded scope输入、coverage/目录和reader+writer元数据workspace校验；仅容纳完整RG前缀时保留续扫位置，首个RG本身超限明确失败，续扫字段仅由该重载填充。一任务原子发布，独立任务不共文件，PK/RG/ordinal及Delta/bitmap保留。实际公共头/返回结构消费者与host/扩展/program闭包构建成功，最终相邻72项通过、0跳过、19秒；跨表/tablet、输入/examined/through、取消/旧准备拒绝、私有混写、旧快照和提前封口后RG4/ordinal0有控制。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_flush_selection_checkpoint.json)。该入口尚未由自动定时/压力worker调用，T4最老已提交时间/后台生命周期/关闭恢复及T5—T8继续，P0/P1保持活跃。

- 提交前fetch无新远端，最终源码/对象/二进制及完整原始构建/测试日志已归档。保留原work/private/native预算与65536行RG生产默认；不把接口验证当自动后台验收，不机械重跑整个领域。下一切片优先接最老已提交数据计时及后台执行/取消关闭，已登记资源边界不重开讨论。

- 选择/输入边界/guard及原发现/聚合9项通过、0跳过、3秒；新增跨表/tablet真实pending隔离、同RG Delta+bitmap保留、提前落地后新写入RG4/ordinal0，selector校验scoped候选身份。最终相邻预定：新增selection/budget/guards、discovery四项、base_flush_groups/live_policy、pending source/private/owner/生产insert三路、snapshot/transaction、compaction、WAL、drop/reclamation、游标owner/retention/private及全部rocksdb SQL。共用preflight helper为原校验下沉，持久格式/默认算法不变，公开结构及头依赖全闭包重建；范围覆盖共享输入/发布/生命周期消费者，不重复全存储/全CBO/性能，不扩大Native限额或改RG默认。

- 缺选择重载及进度字段的API编译RED已确认；初版生产/发现/聚合7项通过、0跳过、2秒。补精确完整RG输入边界/首个超限、examined/through续扫、取消/prepare后取消/并发旧准备拒绝/私有混写/无效限额，并将原reader+writer元数据workspace检查下沉共享，在选择探查前执行，防止小workspace请求先探查过大文件元数据。默认参数和资源上限不扩大。

- T4有界维护消费者切片启动：扩展同一StageBaseFlush入口，复用CompactionOptions的examined/groups/input/after/through/stop，按同表同tablet pending目录选择完整RG，默认只选sealed；已确认的时间/压力提前落地可显式包括active。选择与写出共用原scope输入计量及coverage/page directory校验，输入预算只容纳前缀时发布该前缀并保留未选择RG的续扫位置，首个完整RG本身超限则明确失败。仍由原维护事务一次发布，不新建队列/事务/版本权威。先真实缺重载/进度字段的编译RED；再补字节边界、examined续扫、through、取消/冲突/私有混写和Delta/bitmap/ordinal/旧快照控制。自动定时/压力worker尚未启用，T4后续继续。

- 2026-12-11 T4待落地候选发现前置切片通过：复用PENDING_BASE目录、原Native snapshot/治理iterator和WorkspaceLimit，不取应用载荷值、不遍历整表RG目录；每次返回原table/tablet/RG身份后Seek跳过同RG全部page set/列，状态及64 KiB控制租约不随RG数增长。旧快照跨落地/DROP保持；当前DROP仍原子DeleteRange删除pending；私有overlay拒绝，候选不代替当前manifest/页/发布验证。EOF/取消/错误释放租约，失败重复调用仍失败。实际公共头host/扩展/program闭包构建成功，相邻40项通过、0跳过、12秒；32RG在原1 KiB snapshot元数据额度下流式遍历，domain handle销毁后cursor持有Native生命周期。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_discovery_checkpoint.json)。后台时间/压力触发、实际执行与关闭恢复消费者仍待T4继续，不能据此宣称后台已启用；其余T5—T8/P0/P1保持活跃。

- 提交前fetch无新远端，源码/对象/二进制及各轮诊断已记录；未机械重复上一轮285项领域。下一切片将发现cursor接入有界维护选择与原StageBaseFlush消费者，再接时间/压力/关闭恢复；不重新处理已登记的节点资源复用边界，不改变既有原子发布/计时阈值。

- 新发现API定向3项通过、0跳过、1秒。补DROP快照边界（旧cursor仍见7组，当前DeleteRange后只剩3组）、原1024字节snapshot元数据额度下流式32RG和原domain handle销毁后保持Native snapshot/DB生命周期、EOF最后lease释放。最终相邻范围预定rocks_pending_discovery/owner/keys/lifetime、rocks_pending_source、rocks_pending_private_source、rocks_pending_insert及routing/stream、rocks_base_flush_groups/live_policy、rocks_snapshot、rocks_scan_cursor/owner/retention/private、rocks_scan_late_budget、rocks_drop_reclamation、rocks_wal_fault及SQL scan/transactions/ddl；公共头虽全闭包重建，但新增独立API不改变默认生产写/读/规划，影响未超领域10%，旧285项无须机械重复，按此范围验证共享snapshot、治理iterator和待落地生命周期消费者。

- 首轮控制构建仅新测试使用REQUIRE_THROWS_AS(DuckDB异常)被仓库既有Catch约束拒绝，已改沿用test_exception_matcher的ExceptionMatches(INTERRUPT,"cancelled")，不改生产异常/取消语义；保留该编译错误，不计产品行为RED。

- 缺OpenPendingBaseScan的编译RED已确认。首份实现构建错误为NewIterator原本返回unique_ptr而误用reset，已改直接移动赋值，不计行为RED；取消/EOF复用原WorkspaceLimit租约，失败后重复Next仍重抛且释放cursor资源。补坏键与坏payload区分：发现只核对固定目录key和catalog范围，真实Read/StageBaseFlush仍必须拒绝坏payload，不能将候选当健康数据证明。检索确认DROP当前版本已DeleteRange清pending，文档相反假设已纠正，不改变现有删除设计。

- T4后台发现前置切片启动：当前只有显式StageBaseFlush，后台不能通过Tables/RowGroups全量枚举定位少量pending。复用现有PENDING_BASE目录和CatalogDomainRange、原Rocks snapshot/治理iterator、WorkspaceLimit及取消；新增流式cursor只返回旧table/tablet/RG候选，每次Seek越过该RG所有page set/列，不取payload值、不缓存整表元数据，不新增持久索引/格式或事务权威。候选只表示该快照存在pending键，旧快照可能仍保留已在当前版本DROP/落地的候选（当前DROP已原子DeleteRange删除pending），实际维护必须再按当前表/RG/manifest验证，不能把候选当当前可发布证明。先真实缺API编译RED，再覆盖多表/tablet/多page set去重、旧快照/落地/EOF、预算/取消/坏键/私有来源；该切片不是后台调度已启用，T4定时/压力/生命周期继续。

- 2026-12-11 P0共享事务并发写绑定顺序已修复：在原生pre_bind入口取得原Rocks写lease后再冻结scan/catalog/统计事实，执行阶段才BeginStatement；PREPARE/EXPLAIN/绑定失败只释放规划permit，沿用Native失效策略。预备写EXECUTE通过原回调请求Native重新绑定，不运行时替换来源。普通/预备UPDATE、DELETE、INSERT SELECT、CTE、scalar subquery和冲突MERGE、空表新行与CBO空表预备输入、取消/嵌套拒绝/共享旧读视图均通过。正常合入远端d470679b443并重建实际依赖闭包，最终预定存储领域285项通过、0跳过、74秒，消除上一轮唯一失败；见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_shared_write_admission_checkpoint.json)。没有改变tablet/RG/ordinal、PK/Delta/bitmap、事务或资源权威；临时Native iterator扩展已撤销。T3生产持久攒批/大小批分流已有Windows功能证据，下一优先T4后台时间/压力/关闭恢复落地与T5维护预算适配，再推进T6—T8；RG新默认尚未启用，P0/P1目标持续。

- 提交前fetch无新远端；最终源码SHA与冻结一致。实际公共头消费者rocks_transaction/catalog/dml及host/扩展/program闭包构建和最终对象/二进制SHA已记录，未以no-work证明ABI。该P0问题可关闭，T3五项按累积原始证据标记完成；T4—T8和其余原设计迁移项保持活跃，不以领域全绿替代尚未实现的功能。

- 合入后最终源码稳定：普通空表新行与CBO空表预备UPDATE两份控制均通过，身份/准入5项通过、0跳过、3秒。production三份源码SHA与56项切片一致，测试仅补两section及正确oracle；当前merge93986df4a2a及源码SHA已冻结。现在执行此前登记的一次285项存储领域门，不并行构建/其他测试，结果与旧56项/初始失败纪元独立记录。

- 新空表控制首次4通过/1失败来自新增oracle替换未匹配已格式化的多行条件：两份新section实际均得到正确11（INSERT10再UPDATE+1），旧非空表oracle仍要求12。明确expected_rows/expected_sum并按fresh_target选择11；不改生产代码、不当行为RED。待重新运行后再冻结领域门。

- 合入后复核补强最后两份同族控制：前一写在原空表INSERT、后一普通UPDATE应看到新行；在空表预备的CBO UPDATE也必须重新绑定到该新行。既有非空表值11/12反例不足以单独证明此前被规划为空的输入会恢复；只扩展原确定性并发用例section，不改生产代码或扩大最终285项范围。重建测试bundle后运行身份/准入控制，再冻结执行原已预定一次领域门。

- P0共享写绑定顺序修复相邻56项通过、0跳过、12秒；原确定性并发用例现包括合法CTE/UPDATE/预备执行/DELETE/INSERT SELECT/scalar subquery/冲突MERGE/DDL/取消全部通过，Native两种失效策略和规划不执行控制通过。旧读视图/frozen work/staged/事务与全部存储SQL同批通过。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_shared_write_admission_checkpoint.json)。已审查远端69f751c92bf/d470679b443为volatile aggregate occurrence/alias绑定修复，无规范或存储冲突；先提交有界已验证切片，再正常合入、实际闭包构建后执行已预定285项领域最终门，不在合入前重复全清单。

- 精简后并发身份组合4通过/1失败：并发原用例含全部新增合法section已通过（CTE已改无RETURNING），唯一失败是新增生命周期fixture假设Native默认BinderError不使事务失效。现有Native STANDARD_POLICY明确所有错误使事务失效，诊断实际Current transaction is aborted，不能改生产语义迎合夹具。拆成原默认失效/ROLLBACK控制与显式原生SYNTACTIC_ERRORS_DO_NOT_INVALIDATE控制，后者验证adapter未提前Begin/Rollback；生产代码保持。

- 本P0修复最终验证预定：先运行原rocks_dml_identity与新增rocks_dml_admission，确认原有UPDATE11/12与其他真实RED转GREEN，新增绑定失败/PREPARE/EXPLAIN不改数据且释放租约、Native只读AST控制通过。随后相邻原transaction/snapshot/prepare、pending三路、frozen bound/work/staged source/identity、catalog lifetime/readonly和全部rocksdb SQL。该pre-bind注册和原写lease生命周期改变所有SQL写入及预备执行，影响存储领域超过10%，初始仅4项或上轮旧源码283通过/1失败不能证明当前边界正确；相邻稳定后冻结当前源码/二进制，执行一次原领域cpp:yihudb_rocks_tests:*与test/sql/rocksdb/*（预计新增用例后285项），消除仍开放的并发UPDATE并检查其他消费者。不跑全DuckDB/CBO/性能/Linux/sanitizers，失败先定向处理，不因二进制变化或失败机械重跑全清单。

- 原并发扩展用例运行RED：普通/预备UPDATE、DELETE及INSERT SELECT/scalar subquery均观察旧值；CTE首份夹具误用后端原不支持的RETURNING，不能算CTE行为RED。首次接入后其余全部section通过，组合3通过/1失败仅剩该夹具。修正CTE为原支持的无RETURNING计数输出，不增加RETURNING能力。代码复核发现Native BindNode已明确DML CTE只能在顶层，现直接复用QueryNode.cte_map及既有语句wrapper；撤销本轮临时Native iterator扩展（精确恢复HEAD，未提交），不为该修复扩展原生AST API或对普通SELECT全树再遍历。COPY FROM沿同写入口，绑定失败/EXPLAIN/PREPARE不启动后端语句。

- P0共享写语句冻结顺序修复启动：已复现第二条UPDATE在BuildPipelines取得原写lease之前绑定旧ReadView，等待后仍按10计算得到11。检索原生PlannerExtension.pre_bind、ParsedExpressionIterator、RocksStatementState及AcquireWrite；拟在原pre-bind入口对写目标取得同一既有lease，再冻结catalog/scan事实，执行时才BeginStatement，绑定失败只释放permit。复用原AST遍历并补可选QueryNode回调以覆盖DML CTE，不解析SQL文本、不运行时换源、不新建版本/锁/资源权威；PREPARE/EXECUTE、INSERT SELECT、DELETE、scalar subquery及原cancel/nested/shared-reader需要相邻控制。先扩展原确定性gate用例观察RED，再改生产代码。

- 生产INSERT切片6f201c0c611正常合入远端至93f342e46db后，实际host/扩展/program闭包构建成功；生产小/大批及压力、原事务、冻结扫描work/bound view/staged source/identity/filter、共享读视图和SQL scan/transactions/dml/upsert独立集成36项通过、0跳过、8秒，不与前284领域结果相加。证据补入同一checkpoint；既有并发UPDATE仍P0开放，下一切片处理。首次stage命令因PowerShell输入未设UTF8导致中文pathspec失败，未提交/合并；随后外层仍调用的一次no-work构建不当集成证据，已改为UTF8及Python成功路径内串行commit/merge/build；本记录仅认merged_build_01与merged_integration_01。

- 2026-12-11 T3 生产 INSERT 分流已接通：同语句同 tablet 原列页累计不足128 MiB在原Rocks原子域持久pending，达到阈值复用T4完整RG/多RG文件生成；超过原private256 MiB暂存容量前有界生成私有文件，单个原批自身达到128 MiB沿原writer直接生成新RG并封口。RG/ordinal/PK/Delta/bitmap不变，来源替换与退役同批发布，失败无前缀提交；普通metadata16 MiB及组合private256 MiB未扩大。定向19项通过，最终存储领域284项为283通过/1失败/0跳过、74秒；唯一失败为旧producer基线已复现的共享事务并发UPDATE11而非12，保持P0活跃，不能宣称全绿。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_insert_checkpoint.json)。下一切片先修原写gate准入与冻结规划视图顺序；后台触发/背压、维护预算与新RG默认等T4—T8继续，P0/P1未完成。以下“未启动生产INSERT”仅为历史前置阶段。

- 已审查远端aacb00e435c、312a90fd4b3、e34abdaf40b，变更为CBO HAVING消费传播/投影裁剪及其证据，无规范或存储冲突。当前切片先独立提交，再正常合入并重建实际依赖闭包；仅补生产写入、原事务/冻结输入和真实SQL集成，不重跑整个领域或全CBO。

- 默认生产写入切片最终领域复核预定：当前已稳定的新 producer/streaming及16份旧文件夹具完成定向19项，前述27项独立控制通过；最终只执行原预定 `cpp:yihudb_rocks_tests:*` 与 `test/sql/rocksdb/*`，新增stream用例使清单284项。初始283项包含17失败，不能代表当前修正后来源/计数/GC/config夹具；新源码按changed ranges格式化并完成实际host/扩展/program闭包构建，冻结后串行复核，不扩至全DuckDB/CBO/性能。既有共享事务UPDATE基线11/12差异仍P0开放，预期单列失败，禁止以其余通过宣称领域全绿。无效deferred probe不重做，不作为容量RED证据；4090字符串首轮只证明原预算拒绝，4000修正数据的GREEN与私有来源可见性真实RED分别保留，不混为同数据容量RED→GREEN。

- deferred probe01在 git apply 后遇原工作区换行差异导致4份原epoch字节SHA校验未通过，异常保护已恢复全部当前源码并核对 restore SHA；随后启动的构建属于当前producer，不能算旧deferred基线。该诊断标 INVALID，不算RED/验收，不覆盖已通过19项。回放若重做，仅允许在 LF/CRLF 候选中找到原已归档SHA的精确字节，不能忽略校验继续；当前源码未丢失。

- 当前剩余项第二轮18通过/1失败，唯一失败是65536行 pending原页已在首批late selected完整解码并缓存，后续selected slice解码应0（原文件物理页路径每slice会新解码2页）。纠正实际工作计数，不新增解码、不改缓存预算；metadata/GC动态未来版本/文件政策及来源容量控制均已定向通过。其余既有并发 UPDATE 已有旧producer基线失败证明，单列P0继续，未算通过。

- 其余领域失败定向首轮16通过/3失败（另原有并发 UPDATE 已独立基线确认）。余项为 lookup 后续 late slice 仍按外置物理页计数、40 RG 元数据夹具需仅显式 flush 要删除的目标文件，以及 GC 伪造“未来版本”硬编码4在新增真实 flush 后变成当前版本。修正实际 pending 页计数、只 flush RG1以保留8192字节快照元数据目的、伪造版本改由当前 descriptor+1 派生；不修改 GC 判定或扩大预算。SQL 节点夹具包含4个旧小 INSERT 文件失败断言，前次编辑脚本计数断言发现此差异后停止该文件写入，现4项均按小批成功后 rollback 验证，实际文件限制仍由 Native flush/大型 INSERT 覆盖。

- 基线对照已完成：4份 producer 实际恢复至 HEAD9006f3e8a9b、完整闭包构建后，未修改的 inherited-connections 用例仍失败（UPDATE 11而非12），确认并非本次 pending producer 新引入。基线源码/测试/二进制校验和及原始结果已保存；已按校验和恢复当前4份源码，后续必须重建当前二进制。此既有共享事务准入/冻结顺序问题保持 P0 活跃，不能关闭或记为通过；本 producer 切片仍须完成其余16个领域失败的定向定位和当前源码验证。

- 最新 producer/streaming/私有冻结/原事务定向27项通过、0跳过、6秒。为定位 inherited UPDATE 结果11/12差异，已完整保存并校验当前4份 producer 源码到 ignored 私有备份，仅临时恢复这4份到 HEAD9006f3e8a9b，实际重建闭包后只运行未改动的 inherited-connections 原用例；这是旧 producer 基线诊断，不作当前代码验收，不换分支/工作树、不提交临时源码。完成后按校验和还原当前源码并重建，不能把基线二进制误用于最终验证。

- 可压缩容量夹具补上真实可见性 RED：压力处理先移除 finished 的旧私有来源，导致同一活动语句期间读取前一 finished 语句报缺 Base；还因重复选择“已生成私有文件但旧 committed pending 尚待提交退役”的 RG，重写第一 RG。修正交接：旧 finished 视图保留到 FinishStatement 的原 Merge 边界，替换标记只区分当前输出与已受宿主租约保护的历史输入；Merge 时删除已替代私有来源，Finalize 只选仍有新私有 pending 页的 RG，避免重复重写。无需新可见性版本、锁或持久格式。

- 首轮 streaming 组合2通过/1失败：容量夹具4090字节字符串使原页接近4MiB，原 LZ4 compressBound 超过页限额而按原规则不压缩，因此物理输出确实超限，不能当作“压缩后可容纳”的证据。保留原 codec/限额，夹具改4000字节并用66列保证单批仍超过256MiB、实际压缩文件小于128MiB；另补前一已完成但未提交语句在压力落地期间仍可读的反例，检查私有旧输入交接不能先从 finished 视图移走。

- 导入容量反例已观察真实运行 RED：中批累计超过256MiB与单个约260MiB原批均被旧延迟全量暂存的 Private Base payload budget exhausted 拒绝。实施有界推进：累计已确定大批路径且下一批将超过私有暂存容量时，先复用完整 RG 写文件释放输入 owner；单个原批自身达到128MiB时沿用原 writer直接生成完整新 RG，已有活动 RG 在落地/工作区资源压力下提前封口，不将巨批复制到 pending。输出文件、剩余 pending 和原 headroom/metadata 仍分别受原组合限额；后续错误回滚所有未发布文件，不提交前缀。另已识别领域失败中 inherited connection UPDATE 得11而非12，不能归作文件fixture，须独立定位原语句gate/冻结输入顺序后验证。

- 首次冻结领域283项结果266通过/17失败、0跳过、70秒，保留完整日志，不当作通过。待修主要为旧 file/页计数/策略fixture，另须逐项检查。代码复核发现真正导入容量风险：将整个语句原页延迟到 FinishStatement，会使原本压缩文件可容纳的大批先撞 private256MiB；新增真实生产反例覆盖9×约32MiB中批、单个约260MiB宽表原批及生成私有文件后的末批重复PK回滚，先观察运行失败。按已确认大批路径与资源压力提前落地/封口修正，不增加限额、不降低128MiB分界；最终领域复核待这类代码和全部失败稳定后另行登记，不因首次失败自动重跑领域清单。

- 第二轮相邻 72 通过/1 失败，唯一失败是已 flush 封口的 RG 不再接收并发新行，旧 compaction fixture 仍期待该 RG 行数从6变7。改为校验原 RG 保持6行/5条可见，新行在新 RG 且值70，过期维护仍被原 fence 拒绝。其余72项（含真正生产路由、混合文件/pending提交、故障和保留输出）通过；阶段不合计。
- 本切片必要全存储验证预定：原 runner 精确范围 `cpp:yihudb_rocks_tests:*` 与 `test/sql/rocksdb/*`，当前 list-only 为283项。普通 INSERT 默认来源改变覆盖存储领域超过10%，73项相邻不覆盖全部 file metadata/GC/config/typed lookup/统计冻结/SQL fallback消费者，旧71项只证明手工私有来源，不足作为默认生产写入验收。先稳定上述定向，再冻结源码/二进制，串行执行此一次领域功能清单，保留原始日志及跳过/失败；不跑全 DuckDB、全 CBO、性能、sanitizer 或 Linux。若出现失败先定位原范围，不因失败自动重复全清单。

- 准入复核：共享写文件逻辑分别累计实际全部输入和冷输入；生产 direct 的已持有私有原页继续受原 private256MiB/宿主预算约束，冷来源保持原128MiB输入上限，不使用无限输入豁免。维护任务仍对全部输入应用原128MiB上限，临时解码沿用既有 Base 落地工作区上限且逐原页准入，普通 metadata16MiB不扩大。夹具批量替换误改 old_file 的编译失败已修复并单独记录，未当作行为 RED。

- 第一轮较宽相邻 62 通过/11 失败：来源/事务/SQL 读取保持，失败为尚未 flush 的 file 专用 DROP/compaction/native fixture、pending 无 base 目录、真实 late 页数从24变3，以及大批失败清理夹具要求不存在目录能 ListFiles。保留文件专用检查的原目的：显式真实 flush seed，Native 私有文件拒绝改由原 rewrite 产生；DROP 私有新增来源改检 pending owner/新 RG，bounded cleanup 仍生成三个完整 RG 的独立文件，不再造同一 RG 跨三文件的旧 fixture。继续定向复核，不将失败计为通过。

- 生产小批反例已真实 RED→GREEN，首轮 transaction/snapshot/SQL scan/transactions 29 通过/3 失败均为旧的小 INSERT 必产文件假设：普通读/事务已通过。真实阈值 2 项（含 4 个 section）通过、0 跳过、1 秒，验证同语句/tablet大批、跨 tablet/跨语句小批、旧 pending/Delta/快照与文件失败不发布。继续补大批之后同事务小批留在新 RG，及文件/载荷混合 PrepareCommit；文件专用 fixture 显式调用原 StageBaseFlush，pending/WAL 测试直接覆盖新持久路径，不通过开关回退生产分流。

- T3 生产分流切片开始：StageGroupData 普通 INSERT 先持有原列页，按同语句同 tablet 原页总字节在 FinishStatement 选择；小批发布 pending，大批复用 T4 完整 RG/多 RG 文件生成，覆盖该 RG 的已提交与私有来源，封口后原子切换，不改 RG/ordinal/Delta/bitmap。沿用原 private256MiB 组合限额、普通 metadata16MiB、已有 Base 落地工作区/IO 准入，维护任务原限额不扩大。先用生产小批无 Base 的真实反例，随后用真实128MiB阈值的有界容量用例（17×250 行×两 VARCHAR16KiB，压缩输出很小）验证累计分界、不同 tablet/不同语句不合并判定、旧 active RG/Delta/旧快照及失败清理；这是阈值功能验证，不作规模/性能验收。现有仅文件能力 fixture 需显式真实 flush 后再检验文件，不用测试开关保持旧写入路线。

- 2026-12-11 T3 私有 pending owner/序列化前置切片通过：BaseEntry 共享不可变原列页数据，复制前由原宿主 StorageReservation 准入，最后 owner 释放归还；私有 reader 直接消费受控页，committed reader 沿用原 Rocks snapshot/Get，共享原 codec/目录/行覆盖校验。内存来源仅报告实际解码工作，不伪报物理 Base IO。BuildPreparedBatch 将载荷与 PK/Delta/bitmap/事务状态同批编码，PrepareCommit 载荷额度扣除原私有外置文件占用，共用原 256 MiB；删除无条件文件 Retain 假设，overlay 副本补计 pending 目录。真实缺页 RED→GREEN；旧向量、重排选择/NULL、后续 UPDATE/DELETE、缺 owner/长度错/载荷超额拒绝、原子发布/重开与源 owner 释放均有控制。最终相邻 71 项通过、0 跳过、14 秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_private_source_checkpoint.json)。测试在原 StageData 元数据中替换未提交来源，未启动生产 INSERT 持久攒批；按语句/tablet 的 128 MiB 路由、后台触发及 T5—T8 继续，P0/P1 未完成。
- 提交前 fetch 无新远端；最终实际闭包及预定范围已经验证，不重复全领域。下一切片接 StageGroupData 的原页编码/同语句同 tablet 累计决策和 FinishStatement 边界，使小批只发布 pending、大批落不可变 Base；须处理原 active RG 已有来源与 RG 不跨文件的约束，不用每 chunk 临时决策或测试开关替代方案。

- 私有来源补齐选择/失败控制后 9 项通过、0 跳过、1 秒；再补同事务后续 UPDATE 和 DELETE 叠加 private Base、旧输出保持及同一原子批将 PK/Delta/bitmap/载荷一起持久化/重开。最终相邻预定 `rocks_pending_private_owner`、`rocks_pending_private_source`、`rocks_pending_source`、`rocks_pending_batch_budget`、`rocks_pending_native_capacity`、`rocks_pending_native_admission`、`rocks_native_resources_migration`、`rocks_native_consumers`、`rocks_transaction`、`rocks_snapshot`、`rocks_compaction`、`rocks_wal_fault`、`rocks_base_flush_groups`、`rocks_base_flush_live_policy`、`rocks_drop_reclamation`、`rocks_scan_cursor_owner`、`rocks_scan_cursor_retention`、`rocks_scan_cursor_private`、`rocks_scan_late_budget`、`rocks_scan_late_private`、`rocks_tablet_stats_private`、`rocks_synopsis_private`，以及实际 SQL scan/transactions/dml/rowgroups。新增 owner/shared metadata、Reader、PrepareCommit/Retain 和序列化影响这些冻结私有视图/保留向量与提交消费者；原 66 项不覆盖该私有来源，按 runner 去重，不跑全领域、CBO 或性能。

- 私有来源缺 owner API 的编译 RED 已记录；补齐 owner 后，2 项运行中 owner 控制通过、真实 private read 因原 reader 只查 committed snapshot 报缺页而失败。接入私有读/序列化后，owner/source 与原 payload/native 控制 9 项通过、0 跳过、1 秒。继续补 reordered selected 读取、内存来源不伪报 Base IO、缺 owner/目录长度错/载荷 quota 失败不发布及保留输出；普通生产 INSERT 仍使用原路径，未宣称本切片完成路由。

- T3 私有 pending owner/发布前置切片开始：复用 BaseEntry 的来源合同、原列页 codec、StorageReservation、原 MetadataChanges overlay 和 BuildPreparedBatch；缺口是当前待落地 reader 只能从 committed Rocks snapshot 获取，不能消费私有页，真实 Commit 又假定每项均有 prepared 文件 owner。先补宿主有界不可变页 owner、private overlay/保留输出、原 prepared 同批载荷序列化与外置/载荷组合额度，并删除无条件文件 Retain 假设；再接生产按语句/tablet累计大小分流，不引入临时默认开关或新来源格式。测试构造原 StageData 元数据后在未提交阶段替换该私有来源，是前置所有权/序列化检查，不当生产 INSERT 已启用的验收。首先记录缺 API 编译 RED，随后真实 private read/序列化反例；定向 owner/source/payload/native 准入后按实际内部头消费者预定相邻，不全领域或性能。

- 2026-12-11 Native 新载荷准入切片通过当前 Windows 验证：冻结 PreparedWriteBatch 的精确载荷字节自动传递到原 NativeResources，普通部分仍按原 arena/16 倍/每记录 512 字节占原 128 MiB headroom，载荷保留原 16 倍估算、向同一宿主权威按需非阻塞取得租约，不新增固定预留。WriteLease 覆盖整个提交，原 WBM/gate 保持；host/WBM 拒绝、发布前取消、并发与 owner 生命周期均归还租约。8 MiB 载荷真实提交/同步 WAL 只读重开通过，同尺寸普通批仍拒绝。最终预定相邻 66 项通过、0 跳过、12 秒；并发准入精确 0 的独立进程控制 1 项通过、0 跳过，不与前批相加。真实 RED、两份夹具失败、实际依赖闭包及源码/产物身份见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_native_admission_checkpoint.json)。普通 INSERT 私有 pending owner/大小批分流、后台触发及维护预算适配仍待实施，不能据此声称持久攒批或 P0/P1 完成。
- 提交前 fetch 未见新远端提交；本切片原计划范围已验证，不机械重跑。同一用户目标保持 active，下一步优先接通 T3 私有待落地来源与生产 INSERT 分流，再与已有 T4 多 RG 文件落地操作衔接。

- Native 载荷准入最终相邻范围预定：`rocks_pending_batch_budget`、`rocks_pending_native_capacity`、`rocks_pending_native_admission`、`rocks_native_resources_migration`、`rocks_native_consumers`、`rocks_native_base_io`、`rocks_bitmap_namespace`、`rocks_bitmap_merge_migration`、`rocks_transaction`、`rocks_snapshot`、`rocks_compaction`、`rocks_wal_fault`、`rocks_pending_source`、`rocks_base_flush_groups`、`rocks_base_flush_live_policy`、`rocks_drop_reclamation`，加实际 SQL scan/transactions/dml/rowgroups；独立进程以 `YIHUDB_ROCKS_CONCURRENT_NATIVE_WRITES=0` 运行 8 MiB 载荷提交/普通拒绝/WAL 重开控制。原已通过的文件聚合证据不覆盖新 Native 双租约/Prepared 分派；上述组合覆盖真实提交、UNKNOWN、维护和 DROP，按 runner 去重，不全领域或全 CBO/性能。公共内部头修改已构建实际 host/扩展/program 依赖闭包；各阶段结果独立记录。

- 首轮扩展控制 9 通过/1 失败：8 MiB 提交/WAL 重开、普通容量、并发/host/WBM/owner 全部通过；失败是两个 Catch section 共用目录，前一 section 的最终重试提交影响后一 section 的无发布断言。调整 section 选择后使用独立目录，生产代码不变。后续最终结果独立记录，不合计试跑。

- Native 8 MiB 成功提交测试已观察原容量真实 RED；接入后首轮 7 通过/1 失败发生在测试使用仅限 4 MiB 元数据的 GetRequired 读取 8 MiB 载荷，提交和准入已成功。改用既有 governed reads 的 native PinnableSlice 验证载荷，不扩大生产元数据上限；记录该夹具错误，不将其当生产读取缺陷。补原宿主租约拒绝、WBM、三个并发 payload 租约/第四个普通 gate 拒绝、保留 owner、溢出与发布前取消重试控制。

- Native 载荷准入切片开始：复用原 PreparedWriteBatch 精确载荷计量、NativeResources WriteLease 与宿主 WorkspaceMemoryAdmission，不增固定预留。原 arena、16 倍字节和每记录 512 字节估算保留；普通部分受原 headroom，载荷膨胀按需向同一宿主权威取得租约，WBM/并发 gate 继续。首先将原 8 MiB 拒绝控制改为已确认的成功提交/同步 WAL 重开和普通同尺寸仍拒绝，观察真实 RED；随后补宿主拒绝/发布异常释放/并发/WBM。验证限上述 Native/Prepared 直接消费者及相邻事务、WAL、pending source/flush 和真实 SQL 事务，不做全领域或性能验收。

- 2026-12-11 用户已确认 Native 新增 Base 载荷准入适配建议：普通记录的原准入算法、默认 write_headroom_bytes=128 MiB 及其容量合同保持不变；新增 Base 载荷在同一 NativeResources 内按需扩展准入，继续受既有宿主内存、共享 WBM 和已确认载荷上限约束，不新增固定预留或资源权威。外置私有 Base 与待落地载荷共用原 256 MiB 容量，普通事务默认 16 MiB、大小批路径分界 128 MiB 均保持。本项从待确认转为实施，不以确认代替实现或验收，以下相反等待记录仅为历史。P0/P1 持续推进。
- T3 下一实施切片：复用 PreparedWriteBatch 已有普通/载荷精确计量，将载荷分类传递给原 NativeResources 准入；普通调用维持原算法，含载荷调用在同一权威内取得按需租约。先验证 8 MiB 真实载荷可在足额资源下提交及同步 WAL 重开，再验证普通容量拒绝、宿主/WBM 背压、并发准入、取消/失败和租约释放；计量与载荷边界不可绕过。通过后再接普通 INSERT 私有 owner 与大小批分流，不把测试安装 pending 来源当生产启用。后台触发、T5 维护预算及其他 T1—T8 任务继续。

- 多RG聚合合入远端后的实际host/扩展/program闭包构建完成，size/packing/live节点配置、原pending来源/共享退役及SQL scan/transactions独立集成8项通过、0跳过、4秒，与前批94项按不同源码/二进制阶段记录、不相加。此切片可提交push；该阶段Native新载荷准入尚待答复，现已获顶部记录确认；后台触发、生产INSERT及其他P0/P1任务继续，目标不暂停。
- T4 多RG任务输出最新预定相邻94项通过、0跳过、19秒；[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_flush_packing_checkpoint.json)固定API缺失编译RED、live配置真实RED→GREEN、原92项与新94项独立纪元、实际依赖闭包及源码/二进制。已审查远端1736408100b为Native unused aggregate候选、共享pruner默认空checkpoint及优化器证据，无存储/规范冲突；正常合入后重建实际闭包，并补size/packing/live节点配置、原pending source/共享退役和SQL scan/transactions独立集成，不重复94项或全CBO。
- 首轮预定相邻92项通过、0跳过、18秒后，核对到新文件的live节点默认消费遗漏：任务只在开始读取一次配置，后续文件未刷新。新增真实运行RED为应生成2文件却生成3文件；改为每次启动新文件读取同一既有来源/表覆盖，已打开文件保留其捕获的target/hard cap，未增缓存、锁或版本协议。最终在原预定集合增加rocks_base_flush_live_policy及rocks_base_node_policy直接消费者，重建实际闭包并仅补测试格式化后bundle，不将前批92项当作新修复已验证。
- T4 多RG任务输出切片：复用现有BaseSegmentWriter::StartRowGroup、原目录serializer、原维护事务/原子批及F引用计数；StageBaseFlush增加同表同tablet的RG选择span，单RG入口委托同一实现。整个选择先作有界元数据/输入校验，按原页写出，多RG可共用本任务文件；达到L0目标在RG边界封口，严格硬上限/原私有及维护输出额度继续叠加，后续任务独立新文件。无新schema同版约束/格式/事务或资源权威。
- 文件大小预判复用原目录编码测量固定元数据长度，SizeIfFinished包含活动目录/root/footer且不写IO；按原未压缩页几何计算可容纳上界，仅上界不能证明可放下时，用同一Native页codec分块预览编码长度（preview_rows记录额外解码行），压缩后能容纳的RG仍可进入当前文件。预览不保存整个RG或写临时Base，大小方法只访问活动目录及常量尺寸样本，不反复序列化全部封口目录。
- 新API/size统计缺失编译RED已观察，接入后3项定向通过；补目标/硬上限封口、压缩实际大小、重复/缺失RG拒绝、后续RG超限整任务不发布、并发修改整任务REJECTED/私有文件清理、独立任务不共享文件、共享文件仅RG1 rewrite后持久F计数仍1且RG2可读/不入退役队列，8项定向通过、0跳过、5秒。测试原pending安装段提取为同一有界helper供旧/新用例复用；普通生产INSERT仍未分流，后台触发与Native新增载荷准入依赖保持开放。
- 本切片最终预定：base size/flush groups/pending source/format，Base文件与groups/shared metadata/admission/group admission/directory proof/missing/original directory，transaction/snapshot/WAL，compaction/column base/reclamation/drop/shared retirement/reference records，lookup/cursor/private/tablet stats private、base policy、native pending capacity/base IO，以及原9项Rocks SQL。公共writer尺寸API、共享root编码、任务文件共享/引用与旧单RG委托影响这些直接/相邻消费者；8项定向不覆盖旧codec/IO/读取/UNKNOWN/回收，不足以证明新共享输出的消费者一致性，因此补该去重集合，不全领域/性能/全CBO/未授权平台。最新尺寸实现已重建实际host/扩展/program依赖闭包，最终测试不沿用前次二进制结果。
- 合入远端后实际host/扩展/program闭包构建完成，pending/native容量、compaction/WAL/私有游标和SQL scan/transactions独立集成14项通过、0跳过、5秒，与前批89项按不同源码/二进制阶段记录、不合计。单RG原始Base落地切片可提交push；Native新增载荷准入确认、生产INSERT/后台多RG聚合和P0/P1其余任务继续，未暂停目标。
- T4 原始Base落地操作最终预定相邻89项通过、0跳过、41秒；[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_flush_checkpoint.json)绑定API缺失编译RED、两份真实行为RED→GREEN、原Native8 MiB容量拒绝控制、实际依赖闭包及源码/二进制。fetch审查远端22e9fc1e82a：Native统计传播递归checkpoint修复、其共享头/实现及优化器测试证据，无存储/规范冲突；正常合入后重建实际闭包，并独立补pending/native容量、compaction/WAL/私有游标及SQL scan/transactions集成，不重复89项或全CBO。Native新增载荷准入仍待用户确认，单RG落地能力不代表生产持久攒批/后台任务整体完成。
- T4 定向与真实反例：原Native准入对8 MiB payload在submit前返回容量错误，write_attempts/UNKNOWN/租约均未改变。StageBaseFlush API缺失编译RED→接入后普通读取、私有视图/Delta统计、未吸收的raw Base值、UPDATE/bitmap、封口与PK定位、旧快照以及pending范围当前键删除控制通过；输入/输出/workspace超限、初始取消和并发更新REJECTED/私有文件清理、已落地后no-op均已覆盖。
- 两个新增真实行为RED已修复：合法原81字节页（含64字节头）误按文件17字节值区上限拒绝，pending reader恢复原封装上限；同RG多个原page set聚合成整RG Base后旧校验仍要求一个Base项严格等于一个page set，导致私有读拒绝。Base覆盖改为包含完整原页范围并逐原页校验长度/身份、连续性和最新覆盖，原页边界/行位置不变；输出按原page set边界追加以保持物理页对齐，不放宽坏目录校验。最终前定向8项通过、0跳过、4秒，与此前阶段不合计。
- 本切片最终预定范围：pending source/format/native capacity/batch budget，base directory missing/proof/original group directory，transaction/snapshot/metadata，compaction/column base/reclamation/drop/shared retirement/WAL，lookup/scan cursor/private/retention/late/page cache，tablet stats/private、base policy/catalog，以及原9项Rocks SQL。公共Native StageBaseFlush、ReadData内部raw模式、原目录覆盖/读取及维护私有stats会影响这些直接及相邻消费者；8项定向不足以证明既有外置来源/bitmap/UNKNOWN/查询路径，因此执行上述去重组合，不全存储/全CBO/性能/未授权平台。实际host/扩展/program依赖闭包已重建。单RG落地操作不等于后台调度/多RG装文件完成，普通INSERT/Native新载荷准入依赖仍开放。
- T3 发现新增实际 Native 准入容量冲突：默认128 MiB写入扩展容量，固定40 MiB arena+整个批16倍+每记录512字节，原子批上限略低于5.5 MiB。8 MiB载荷在原PreparedWriteBatch分额内仍应在native submission前被拒绝的控制已编写。新增载荷在原NativeResources按需准入的建议已异步提出，等待答复；不改已确认普通16 MiB/私有256 MiB/128 MiB分界，也不重复讨论已确认资源复用边界。普通 INSERT 分流的该依赖先保留，继续独立T4切片。
- T4 单 RG 原始 Base 落地操作开始：复用原事务、CompactionOptions预算/停止信号、Base writer、manifest/generation/table fence和原提交批；新增StageBaseFlush，读取合成的原始Base列，显式不吸收Delta/bitmap，不改PK/RG/ordinal。复用ReadData的Base合成及投影逻辑，仅内部物理读取可指定base_only；原查询默认路径不变。维护私有视图和stats不能因base_only维护标记屏蔽原Delta。输出完整同步后原子切换来源，删除已完全覆盖的pending范围，提前落地封口RG并清原active_group。新API缺失编译RED已确认；不是后台调度、多RG装文件或整个T4完成。
- 待落地来源读取/维护切片最终预定相邻 97 项通过、0 跳过、46 秒；[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_source_checkpoint.json)固定 API 缺失编译 RED/夹具修正、四次实际闭包构建、独立定向/最终运行及源码/二进制身份。已具备已提交 pending 来源的读取、普通更新删除、原维护及历史快照消费；下一步接入原事务私有 payload owner/计量与 128 MiB 同语句同 tablet 生产分流，不能以这份真实来源安装夹具冒充普通 INSERT/后台攒批完成。fetch 远端仍为已合入的 61ecb61dada，无需重复集成构建/全 CBO。
- 待落地来源初步 6 项通过后，补 duplicate lookup、原延迟取列游标、确认实际 fold/rewrite 模式、缺页/截断/错身份、编码全长度截断、未知 kind/旧 manifest、互斥来源及最高列 ID/对象 ID 范围边界。格式/来源/旧目录拒绝定向 15 项通过、0 跳过、2 秒；随后补强 pending 与外置 owner 互斥、列 ID 保留值拒绝，实际闭包重建后执行最终验证，不能沿用前次二进制冒充新守卫已测试。
- 本切片最终预定范围：rocks_pending_source、rocks_pending_source_format、rocks_contracts、rocks_catalog_format、rocks_metadata、rocks_transaction、rocks_snapshot、rocks_wal_fault、rocks_compaction、rocks_column_base、rocks_reclamation、rocks_drop_reclamation、rocks_shared_base_retirement、rocks_base_reference_records、rocks_lookup_columns、rocks_scan_cursor、rocks_scan_cursor_owner、rocks_scan_cursor_retention、rocks_scan_cursor_late、rocks_scan_page_cache、rocks_analyzed_statistics、rocks_tablet_stats、rocks_base_policy、rocks_catalog、rocks_pending_batch_budget，以及原 9 项 Rocks SQL attach/ddl/dml/predicates/readonly/rowgroups/scan/transactions/upsert。新增 namespace/manifest kind/当前标记和统一 reader 分派影响元数据、整个来源生命周期及其 SQL 消费者；6/15 项定向不足以覆盖原外置路径的快照/UNKNOWN/回收和 retained 输出，因此补上述去重直接/相邻集合，不重复全部 Base codec/bitmap/性能/CBO 或未授权平台。
- T3 待落地来源读取/维护切片进行中：检索确认已有 WriteOriginalColumnPage/ReadOriginalColumnPage 64 字节原列页封装，可供待落地 Base 复用，无需新增 payload serializer。在原 RG manifest 增加显式 pending source kind 与逻辑身份/原列页目录，namespace PENDING_BASE 按原 catalog/table/tablet 加 group/object/column 定位；它不伪造 BaseFileRef 或文件 pin。YHM1 v5/catalog 标记 v19，旧开发目录拒绝并保留。现有 Base reader 外围仅统一来源分派，外置文件路径委托原 BaseSegmentReader；pending 页通过原 Rocks snapshot/列页 codec 读，原 owner/窗口/列页目录及损坏失败语义保持。维护吸收完整来源时在原提交批删除其 pending 范围，DROP 同原表域删除，旧快照保留历史值。普通 INSERT 暂未切换，这是先接通真实数据消费者的有界步骤，不改变最终大小批路径目标。
- 新测试先编译 RED：PendingBaseRef/PendingBaseKey/manifest pending 成员缺失；夹具另误漏 migration 命名空间、猜测了不存在的 kColumnFold，已改用实际 ForegroundReadOptions/kAutomatic（无 bitmap 变化时原自动模式选择 column fold），不把这些夹具错误记作产品行为 RED。测试在进程关闭期间以真实原列页载荷+manifest 原子安装 pending 来源并移除旧外置文件，验证重开/lookup/UPDATE/DELETE/原 fold/rewrite/DROP、旧快照，而不是只测序列化；该夹具不是生产 INSERT 或后台 flush 验收。实际公开头/manifest 直接依赖闭包正在构建，定向通过后再预定相邻范围。
- 合入远端后的实际依赖闭包构建完成，独立预算/native commit 准入/WAL 与两项真实 SQL 集成 13 项通过、0 跳过、2 秒；与前批 71 项按不同源码/二进制纪元记录，不相加。T3 原子批预算前置切片可以提交 push，持久待落地数据来源接线继续，不关闭 T3 或 P0/P1。
- 原子批预算前置切片最终预定相邻 71 项通过、0 跳过、37 秒；[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_batch_budget_checkpoint.json)固定 API 缺失编译 RED、夹具修正、实际闭包及独立运行/二进制身份。普通生产调用默认零载荷额度，尚不改变 INSERT 数据来源。fetch 发现远端 1ce3257a348，已审查新增 Native COUNT 统计候选及优化器文档/测试，无存储或规范冲突；正常合入后重建 host/扩展实际闭包，并以预算/native write consumer/WAL 与 SQL scan/transactions 做独立集成控制，不重复前批 71 项或全 CBO。
- 原子批预算定向 4 项通过（含 exact native framed-size oracle、双向禁止借额、默认零载荷、宿主 OOM 前置失败后可重试，以及真实 DomainCore 原节点准入拒绝/原批重试、提交盖章、旧 Rocks 快照和同步 WAL 只读重开）。扩展夹具一度用 REQUIRE_THROWS_AS 匹配 DuckDB 异常，违反现有测试静态断言，改用原 ExceptionMatches；不计作产品失败。最终预定相邻：rocks_pending_batch_budget、rocks_transaction、rocks_snapshot、rocks_native_consumers、rocks_wal_fault、rocks_compaction、rocks_column_base、rocks_drop_reclamation、rocks_reclamation、rocks_base_reference_records、rocks_shared_base_retirement、rocks_base_policy、rocks_catalog，以及实际 SQL transactions/dml/upsert/scan。PreparedWriteBatch 的共用 ReserveRecord 影响所有提交及维护/回收批；4 项新控制不足以证明原普通记录、故障窗口与 DROP 路径，因此补上述直接/相邻去重集合，不重复全领域/codec/性能，也不宣称 T3 持久数据来源已接通。
- T3 原子批预算前置切片：检索 PreparedWriteBatch、TransactionCore::BatchLimit/Charge、私有 Base 计量、NativeResources::TryAdmitWriteBatch 及 RocksDB WriteBatch::SetMaxBytes/LocalSavePoint。现有原子批只支持一个额度；复用 Native SetMaxBytes 和失败回退精确计原生记录占用，不复制 framing/serializer，不新增节点资源权威。PreparedWriteBatch 增加可选的待落地载荷额度及 PutPayloadRecord，默认 0；普通记录含批头继续受原额度，载荷含原生 key/记录开销单独计量，不能双向借用。生产事务尚不领取载荷额度，后续必须从原私有 Base 剩余额度供给，不能仅扩大 BatchLimit。
- 新预算 API 缺失编译 RED 已实际观察（5 参数构造与 PutPayloadRecord 不存在）；夹具还误写 Metrics 的 encoded_bytes 字段，已按原 serialized_bytes 纠正，不将夹具编译错误当产品行为 RED。下一步用精确原生编码 oracle 验证两种写入顺序、四类普通记录与载荷分别超限后批内容不变、默认无载荷额度、组合溢出、Freeze 和原宿主 reservation 释放。尚未切换 INSERT；持久待落地 manifest/读写/回收/恢复必须一起接线，不能伪装成已落盘文件或用测试开关永久保留相反默认行为。
- T5 输入占用切片最终预定相邻 46 项通过、0 跳过、9 秒；[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_scope_input_checkpoint.json)固定真实 RED、命令选项错误、实际闭包构建、独立定向/最终运行及源码/二进制身份。只修复共享文件单 RG 输入计量，不代表大 RG 流式维护、多 RG compaction 或整个 T5/P0/P1 完成。
- T5 共享文件输入预算适配：真实反例证明原 StageCompactionData 按整个共享文件计入单 RG 输入预算，导致与本 RG 无关的载荷/目录阻止合并。改用 reader 已认证根索引、所选 RG/列目录与编码页长度计算冷输入占用，不读 payload、不修改预算数值；完整单 RG/全列文件仍等于原文件大小，共享元数据 owner 的实际复用 IO 与冷占用分开。原文件身份/目录验证、metadata/workspace 限额保持。真实 RED 与 6 项定向 GREEN 已记录；第一次 GREEN 命令将多个 tag 误拼为一个 pattern，实际未选中测试，属于命令错误，不计产品失败或通过。
- 本切片最终预定范围：rocks_base_scope_input、rocks_base、rocks_base_groups、rocks_base_shared_metadata、rocks_base_directory_proof、rocks_base_admission、rocks_base_group_admission、rocks_base_codec、rocks_shared_base_retirement、rocks_compaction、rocks_column_base、rocks_reclamation、rocks_wal_fault、rocks_snapshot，及实际 SQL scan/transactions/rowgroups。公共 Base reader API 的直接消费者及 RG 维护/回收/UNKNOWN 受到影响；前批节点配置或 6 项定向不覆盖 codec/损坏拒绝、投影/目录、实际事务读取，因此补此去重相邻组合，不运行全领域/性能/未授权平台。实际 host/扩展/服务依赖闭包已构建。RG 新默认及大 RG 流式维护、生产多 RG 输出仍未完成。
- T1 节点配置入口：复用 DBConfig ExtensionOption/GlobalUserSettings，增加 GLOBAL-only `rocksdb_base_policy` MAP(VARCHAR, UBIGINT)，一次替换该 map 的稀疏覆盖，未指定字段继承已确认默认值，RESET 恢复默认；相关 target/max 可同次设置并统一验证，不造第二份节点配置缓存、锁或版本协议。原 10 项注册表同时供节点和表选项查找，删除 catalog 私有重复查找函数。StorageOptions 可带线程安全的运行时默认值来源，SQL attach 仅捕获 DBConfig（不捕获连接），生成新文件/表配置验证时读取当前全局 map，表覆盖优先；旧文件 reader 不读取生成策略。该来源非持久身份，DB/节点生命周期仍须覆盖 domain/FS/BufferManager。真实 SQL 新设置缺失 RED 已记录，接入后验证既有 attachment 动态生效，不以重新 attach 代替运行时生效。
- 节点配置先验：SQL/Native 6 项通过；补创建连接销毁、跨连接生效及 64 次全局切换/至少 2,000 次默认值读取的一致性控制，2 项通过；真实 MySQL DuckDbSession 双客户端入口控制 1 项通过（不是 TCP/分布式验收）。再补动态 L1 限额下 column fold/rewrite 拒绝但旧数据仍可读，夹具误将 RowGroups 返回 ID 当作结构体，实际编译失败后按现有签名纠正；不计作产品行为 RED。
- 节点配置最终预定相邻：`rocks_base_node_policy`、`rocks_base_policy`、`rocks_base_policy_sql`、`rocks_catalog`、`rocks_schema_match`、`rocks_original_primary_schema`、`rocks_native_transaction`、`rocks_transaction`、`rocks_snapshot`、`rocks_wal_fault`、`rocks_compaction`，全部 11 个 Rocks SQL（原 9 个及两份配置 SQL），原 Native alter_table_set_table_options/create_as_partition_sorted_options，另 `mysql_rocks_node_policy`、`mysql_session`。新运行时来源进入 domain 创建、配置校验及所有 writer，影响公共 StorageOptions 布局、全局设置/节点跨客户端与服务后端；原 52/62 项不覆盖新来源及并发读取。定向控制不足以证明原静态 Native/事务/WAL/DDL fallback，因此按上述直接及相邻去重组合执行，不全存储/全 CBO/性能，也不重复 TCP 全集。
- 该节点切片最终预定 81 项通过、0 跳过、35 秒，[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_node_policy_checkpoint.json)记录独立阶段，不与先验相加。提交前 fetch 发现远端 8e2c121fbf8，已审查为原 common aggregate 去重接回 CBO、AVG/SUM 共享成本测试及证据，未改存储/通用规范；正常合入后重建实际 host/扩展闭包，再补节点/表配置 Native 控制、两份配置 SQL 与 scan 和服务后端控制，单独绑定新源码/二进制阶段，不重复前批 81 项或全 CBO。
- 合入远端后实际闭包构建及节点/表配置、scan、服务后端集成 9 项通过、0 跳过、1 秒，与前批 81 项按独立源码/二进制阶段记录，不合计。节点配置切片可提交 push；T3 新容量确认如下。
- T3 容量适配已获用户确认：原元数据/PK/Delta/bitmap 继续使用 max_transaction_bytes 默认 16 MiB；待落地 Base 载荷与外置私有 Base 共用 max_private_base_bytes 默认 256 MiB 容量另行计量，RocksDB 原子批按受控组合准入，不能双领容量，继续受原节点内存/WBM 等限额约束。128 MiB 大小批分界不变，不另造资源权威。实施先验证分别超限、组合溢出/额度释放、提交失败/UNKNOWN/重开与各读取消费者，不以只增大 BatchLimit 冒充完成持久攒批。
- T1 SQL 表配置入口：检索确认 Native 已有 CREATE WITH、ALTER SET/RESET 解析及 catalog SupportsCreateTable/Schema::Alter 回调，不改语法、不支持无关 ALTER。新真实 SQL 反例已 RED：原 catalog 拒绝 WITH。按单一 constexpr 参数注册表复用原 10 个 presence bit/字段，SQL 仅绑定整数常量表达式并将结果交给既有表覆盖事务；原 YHT1 v2 是配置唯一持久权威，SQL CreateInfo 的持久副本不重复保存配置表达式，重开不重新求值。GetInfo 从已捕获的物理覆盖生成 WITH；修改后使当前事务的 entry cache 失效，按原 EntryBudget 保留旧 entry owner 到事务结束，防止已绑定计划/旧输出悬空。原 schema、PK 约束与其他 ALTER 拒绝边界保持。
- 初步 SQL/Native 配置 4 项通过后补只读、多选项失败原子性和 SQL→物理唯一权威/旧 entry 稳定控制；新 C++ 夹具误用 QueryResult::GetValue，实际构建失败，改用既有 Fetch/DataChunk 接口后实际闭包构建及 5 项控制通过，不计作产品行为 RED。最终预定相邻范围：`rocks_catalog`、`rocks_schema_match`、`rocks_original_primary_schema`、`rocks_native_transaction`、`rocks_base_policy`、`rocks_base_policy_sql`、`rocks_catalog_names`、`rocks_snapshot`、`rocks_wal_fault`，实际 Rocks SQL attach/ddl/dml/predicates/readonly/rowgroups/scan/transactions/upsert 与新增 base_policy，再加原 Native alter_table_set_table_options/create_as_partition_sorted_options。DDL callback、entry owner/cache 和共用 registry 影响这些实际 schema/读取/持久化消费者；前批 62 项不覆盖新 SQL 与 cache 失效。按 runner 去重，不全领域或全 CBO/性能；公共 extension 头的实际闭包已构建。
- 2026-12-11 SQL 表配置切片最终预定 52 项通过、0 跳过、31 秒；[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_policy_sql_checkpoint.json)固定源码、实际闭包构建、真实 SQL RED、夹具编译失败及各运行结果，阶段不相加。表级 SQL API 可单独提交 push；节点 SQL/server 默认设置入口、时间/目标大小/整理触发及 T3—T8 继续，不以此关闭整个 T1/P0/P1。
- T1 配置切片开始：检索现有 StorageOptions、StorageTableDefinition、YHT1 表元数据、CreateTable/PrepareCommit 的 table fence 和两处 Base writer。复用这些入口增加节点默认及按字段可选的表级覆盖，运行时以同一表元数据事务修改/清空覆盖，不复制到 tablet head，不增加配置/事务权威。未覆盖字段在生成新文件时继承当前节点默认，已发布 Base 的 reader 不受后来生成策略影响。L0/L1 目标/硬上限、落地时间、小文件整理和碎片阈值及可选文件数使用同一配置对象，后续 T4/T6/T7 接入对应触发行为；当前先将新文件硬上限接入普通与维护 writer。RG 新默认及其维护预算尚未适配，不靠改大小常量假完成。
- 新配置 API 缺失的编译 RED 已记录；首份测试另误写既有 TabletHead 方法名，纠正后第二份 API RED 仍明确缺 StorageOptions/表覆盖成员及修改入口。不会将其称作已运行的行为 RED；接入后须用旧文件读取/新文件拒绝的行为反例验证实际消费者。表编码 YHT1 升 v2（原固定字段/盖章偏移不变，末尾覆盖 presence mask 和有序 u64 值），内部 catalog 标记 v18；旧开发目录在 native open 前拒绝并保留，不兼容回填旧格式。
- 配置/格式初步 2 项通过后补 writer 消费控制；为证明反例有效，保存精确生产恢复副本，仅临时移除普通/rewrite/fold 的新 policy 硬上限，构建并运行新行为测试观察 RED，再恢复并重建。临时去守卫版本不提交。最终验证范围预定：`rocks_base_policy`、`rocks_catalog_format`、`rocks_metadata`、`rocks_metadata_scale`、`rocks_catalog_names`、`rocks_transaction`、`rocks_snapshot`、`rocks_compaction`、`rocks_column_base`、`rocks_reclamation`、`rocks_drop_reclamation`、`rocks_wal_fault`、`rocks_tablet_stats`、`rocks_tablet_head_reopen`、`rocks_native_transaction` 与五项真实 SQL attach/scan/rowgroups/transactions/dml。公共表定义、元数据成本、表编码/盖章和 writer 准入影响这些直接消费者，前批 GC/T1 文件模块证据不覆盖新布局与策略；按 runner 去重，不跑全存储、全 CBO、性能或未授权平台。
- 本配置切片结果：移除 guard 的运行是 2 通过/1 失败，失败测试的 INSERT/rewrite/fold 三个 section 均未按新硬上限拒绝，真实行为 RED 成立。恢复两处完整原 guard、实际闭包重建后，最终相邻 62 项通过、0 跳过、11 秒；[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_policy_checkpoint.json)记录编译 RED、行为 RED 与最终源码/二进制身份，阶段不相加。Native 配置 API、覆盖持久化及 writer 硬上限可单独提交；SQL/server 配置入口、目标大小封口/触发策略与 RG 新默认及其预算继续实施，不据此勾选整个 T1 完成。
- 用户确认后推进 T2 有界回收：先将“无关当前 Base 缺失阻止回收”反例改为已确认行为，实际 RED 为旧代码仍打开该无关文件而失败；runner 打印遇 Windows GBK 字符编码错误，但已保存的原始运行结果 exit=1 与日志明确证明行为失败，不重复运行冒充第二份 RED。实现复用 `F` 零引用证明、`R` 退役记录、原快照/pin/恢复边界及物理 reader 校验，相关表/目标 scope 的 manifest/generation 仅定点检查；删除旧全表 iterator 与无关文件打开路径。新增无关坏 manifest 由读报错、目标 scope 坏 manifest 拒绝回收，以及伪造零引用仍不能删除当前 scope 引用文件的控制。
- 本切片验证范围预定：`rocks_reclamation`、`rocks_reclamation_tablet_proof`、`rocks_base_reference_records`、`rocks_shared_base_retirement`、`rocks_drop_reclamation`、`rocks_wal_fault`、`rocks_compaction`、`rocks_snapshot`，加实际 SQL attach/transactions/rowgroups。这次只改变回收校验范围，原 56 项不能证明新反例/目标 scope 有界检查，采用上述直接 GC、并发/快照、DROP/UNKNOWN/重开相邻去重组合，不重复全事务、Base codec、性能或全领域清单。
- 本切片预定范围已通过：33 项、0 跳过、9 秒，[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_bounded_gc_checkpoint.json)。提交前 fetch 发现远端 22ab958ad67，已审查为 Native aggregate 输入上下文候选及优化器测试/证据，未改存储/通用规范。正常合入后重建所用 host/扩展闭包，补 GC/reference/shared-retirement 与三项 SQL 集成控制；此为另一源码/二进制阶段，单独记结果，不重复前批 33 项或全 CBO/性能。
- 合入远端后的实际闭包构建完成；集成控制 10 项通过、0 跳过、4 秒，与此前 33 项按独立源码/二进制阶段记录，不合计。T2 有界回收切片可提交 push，配置和持久攒批继续；P0/P1 尚未完成。
- 2026-12-10 用户已确认此前三项建议：新增文件/落地配置采用节点默认、表覆盖、tablet 沿用所属表，节点背压保持节点统一控制；同语句同 tablet 未压缩用户列页字节（含页头）达到 128 MiB 时大批直落 Base，否则持久攒批，两路共用原事务/RG/ordinal 规则；GC 采用目标文件的持久引用、退役、快照水位、pin、完整身份作有界安全证明，不逐候选全表检查，无关文件损坏仍由读取及恢复检查报告。三项不再待确认，继续推进 P0/P1；未决的新设计仍须先提出。
- T2 共享退役切片：真实双 RG 共享文件 fixture 的逐 RG rewrite 和分批 DROP 均已 RED（仍有另一 manifest 引用却已入整文件退休队列）。在现有 catalog 原子域增加按文件对象的持久引用状态，随 manifest 同批增减，只有最终引用归零才入原退休队列；回收同时校验零引用并清理该状态，既有全表检查暂保持。复用文件 ID/manifest/版本 stamp，不新增 rowset/生命周期身份或事务权威。内部 catalog 标记从 v16 升 v17，旧开发目录在 native open 前拒绝且保留，不为缺失引用记录静默回填或全表重建。fixture 同步安装文件引用状态以保持新格式一致性；文件内容/定位/原快照和 DROP 控制不变。
- T2 最终相邻验证预定：本切片改 prepared manifest/退休发布、分批 DROP、GC 和必需内部格式，因此验证 `[rocks_base_reference_records]`、`[rocks_shared_base_retirement]`、`[rocks_catalog_format]`、`[rocks_transaction]`、`[rocks_snapshot]`、`[rocks_compaction]`、`[rocks_reclamation]`、`[rocks_reclamation_tablet_proof]`、`[rocks_drop_reclamation]`、`[rocks_wal_fault]`、`[rocks_native_transaction]`，以及实际 SQL attach/scan/rowgroups/transactions/dml 五项，按 runner 去重。T1 旧 63 项不能证明新增持久记录在拒绝、UNKNOWN、DROP 和重开后的完整性；本轮不改 Base codec/查询算子，不重复文件模块全组合或全存储/全 CBO/性能清单。先验 10 项通过后补坏引用记录与共享文件并发拒绝控制，最终结果另记，不能合计阶段运行数量。
- T2 此切片最终结果：完整实际闭包构建后，新增坏记录/并发控制的首轮 3 通过/1 失败，原因是并发 section 与普通退役 section 共用目录，已使用独立目录；生产代码未变。最终预定相邻 56 项通过、0 跳过、11 秒，先验/失败/最终不相加；[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_reference_retirement_checkpoint.json)记录源码/二进制身份、真实 RED、构建和运行日志摘要。仅该引用发布/退役切片收敛；有界 GC 检查和完整 T1—T8 仍活跃。

- T1 共享文件元数据切片开始：沿用现有文件 header/footer 校验、FileSystem 句柄与 StorageReservation，将已校验的根目录/物理范围作为不可变 owner 共享，RG scope、投影、页目录和输出仍独立。共享 owner 只计一次文件元数据，首个 reader 的文件+scope 总准入不扩大原 max_metadata_bytes，后续 scope 只取得剩余有界工作区。不新增全局缓存、rowset 或独立元数据权威。先用共享读取的元数据 IO/准入、原 reader 销毁后继续读取、错误 scope/类型及输出 owner 反例验证；配置未决项仍保持等待。
- 共享入口真实 RED 后实现，首轮范围校验因构造参数遮蔽已移入成员的 owner 出现访问违规，记录为实现失败，未提交；重命名参数后 15 项定向通过。再补元数据 owner 单独存活仍计费/最后释放归还、两个独立 scope 并发读同一 positional handle，2 项通过；本地 FS Windows 使用带 offset 的 ReadFile，POSIX 使用 pread，无新增锁或并发协议。
- 共享元数据最终相邻预定：前批 50 项、`rocks_base_shared_metadata` 两项、cursor owner/retention/late_budget/late_private、lookup_columns、reclamation/tablet_proof。原构造入口和共享 owner/工作区划分影响这些保留输出、低预算、lookup 和 GC 直接消费者，新增两项不足；此去重组合验证后才提交，不自动全领域或性能/暂停平台。filesystem/DB 必须覆盖元数据 owner 及全部 scope 的生命周期；不得用缓存 owner 绕过 snapshot/file pin 发布回收证明。

- T1 文件基础切片：现有 v2 footer 已有 RG/列物理类型及独立目录校验，可扩展原 writer/reader；不先增加格式、rowset 或平行元数据框架。先用同文件多 RG、非顺序 RG ID、非零 ordinal、不同 RG 物理列类型、投影/选择/错误 scope 的真实反例，再增加显式切换 RG 的 writer 入口。所有目录/页继续受既有元数据及文件上限约束。
- 初始 RED 测试使用临时测试侧入口探测，在 API 不存在时明确运行失败；生产实现接入后删除探测，不留兼容包装。首次定向仅 `[rocks_base_groups]`，GREEN 后按 Base/目录/codec/资源及实际 SQL 消费的影响面预定相邻范围；不自动跑全领域、性能或暂停平台。
- T1 尚未完成配置/目录规模、全消费与 T2 生命周期；单文件模块通过不能标记 T1—T8 或 P0/P1 完成。每个切片同步记录证据与提交，持续推进剩余事项。
- 多 RG 定向已从真实缺入口 RED 转 GREEN，临时测试探测已删除，新增转组失败/私有清理/文件硬限额及未选中 RG 目录损坏隔离均有控制。最终相邻预定：`rocks_base`、`rocks_base_groups`、`rocks_base_admission`、`rocks_base_directory_proof`、`rocks_compaction`、`rocks_column_base`、`rocks_durability`、`rocks_base_parent_sync`、`rocks_chunk`、`rocks_contracts`，加实际 `test/sql/rocksdb/{scan,dml,upsert,transactions,rowgroups}.test`。公共 Base 头及根目录筛选影响这些读取/维护/文件持久化直接消费者；两项新测试不足，按此去重组合验证，不跑完整存储/CBO/性能。
- T1 目录规模继续：64 KiB 元数据预算、32 RG×16 小 Append 的真实预算超限 RED，改为每 RG/列一个物理目录、封口时写出并释放页元数据，根只留有界摘要；目录可与后续 RG 页交错，reader 继续验证所有目录不重叠，并验证选中页不与任何目录重叠。不增加格式或元数据权威；原目录/校验字段及原逻辑页长度证明不变。首轮 11 项定向已通过。
- 临界准入补查：123 页接近 64 KiB 时，先申请下一 schema 再释放旧页会无谓失败。单独准入反例已真实 RED；先释放旧组再准入新组。初始范围测试误将两个近满 RG 都要求放入同一预算，已拆分为明确的“旧组近满、下一组小批”准入反例，原 32 组规模验证仍保留；测试 const hash 不能传给 FileSystem::Write 的编译问题单独记录，不计行为 RED。最终范围为前批 47 项加 `rocks_base_group_scale`、`rocks_base_group_admission` 及新交错范围控制，先明确范围再执行，不重复全领域。
- 目录规模最终 50 项通过、0 跳过、7 秒；提交前审查并 FF 合入远端 7485ab9199d（Native aggregate alternatives 和共享 scalar/CTE 捕获及优化器证据，无存储冲突），重建公共依赖实际闭包后补上述多 RG/scale/admission、staged Filter 及四 SQL 共 10 项，通过、0 跳过、1 秒。两批分别绑定二进制，不重复前批 50 项，也不将两批相加冒充一次 60 项。

执行方式：逐任务使用 executing-plans；不启动子代理或另建 worktree。每项先写实际失败反例，再做最小生产改造、定向验证及必要相邻回归，更新证据后单独英文 commit/push。不得提交永久失败的半成品测试，也不通过删除有效断言制造通过。

目标：同表同 tablet 的 L0/L1 多 RG 不可变文件，RG 数据合并与文件整理分离，现有 RocksDB 原子域持久攒批，快照与恢复一致。技术沿用 C++/Native DataChunk、RocksDB WriteBatch/WAL、现有 FileSystem/manifest/准入；没有新 rowset、事务或资源权威。

## 全局约束与优先级

RG 封口阈值 524,288 行/128 MiB，保留原整批追加/换组、空组容许完整合法批超阈值后封口，字节为原未压缩用户列页含页头；不静默改为严格拆批上限。L0 目标 256 MiB/硬上限 512 MiB，L1 目标 1 GiB/硬上限 2 GiB，文件按含元数据的编码后字节计量，文件数默认不限，RG 不跨文件，Delta 范围保持 4096 行。其余原模型与用户确认边界不变，replication 不做。

最终 review 已确认：独立 compaction 任务不共享输出文件，任务内多 RG/多文件，按任务原子发布；提前落地同时封口活动 RG；保留大批直落 Base，小批持久攒批；混合 schema 仅沿用原既定安全转换。L0/L1 配置修改只影响新生成文件，不强制重写旧文件。碎片 50% 且至少可回收 64 MiB；最老未落地数据 30 秒；L0 小文件累计 256 MiB 或最老等待 10 分钟。背压全部水位及计量/恢复语义以[方案第 6 节](storage_base_compaction.md)为唯一数值入口，禁止重新填默认值。

配置采用节点默认、表覆盖，tablet 沿用表；大小批按同语句同 tablet 的 128 MiB 未压缩用户列页分界。新出现的未决接口语义或真实容量冲突实施前先提出。预算/取消/背压/恢复在 T1—T6 对应切片同步接入，T7/T8 仅综合收口。并发校验沿用现有机制，有持续冲突先报告，不能擅自增锁、版本或新协议。

P0 为正确性/恢复基础，P1 为规模与生产治理，P2 为完整迁移收口。下表是任务的依赖顺序；旧 C3—C8/S6/S7 保持活跃，交叉项并入对应任务，不重复造实现或重复验收。先收尾遗留 T0，再做已授权的新施工时从 T1 起；不得在现有单 RG 文件假设上先扩展调度或完成最终 S6/S7 验收。

| 顺序/优先级 | 任务 | 依赖 | 可独立 review 的完成边界 |
| --- | --- | --- | --- |
| T0 / 当前切片完成 | Native 已分析列统计消费 | 已提交 Analyze API | 接回已有统计 callback，SQL/物理列映射、快照缓存、owner、过期未知和默认/CBO 消费有证据；仅关闭此切片，SQL ANALYZE/完整 facts 归档仍开放 |
| T1 / P0 | 多 RG 定位与不可变文件基础 | 无 | writer/reader/目录支持多 RG，RG 身份与物理位置分离，准确校验范围/格式/容量，持久配置及引用可重开；不提前切所有写入 |
| T2 / P0 | 多 RG 引用发布及安全回收 | T1 | 一个 RG 退役不删共享文件，映射切换/并发校验/快照 pin/DROP/回收证明一致，先持久文件再原子发布 |
| T3 / P0 | 未落 Base 的已提交数据持久化 | T1、T2 | 批载荷及 PK/Delta/bitmap/事务状态共原子域，查询/lookup/DML/私有视图全消费，重开与 UNKNOWN 可恢复 |
| T4 / P0 | 后台攒批落 Base 与原子来源切换 | T3 | 多事务聚合、多 RG 装文件，保持定位和快照可见性，失败无漏重；队列、输出与取消有界 |
| T5 / P0 | RG 数据 compaction | T2、T4 | Base+Delta+bitmap 生成新 RG，原子 PK 重定位、旧输入退役，其他 RG 不变；并发新更新不丢失 |
| T6 / P1 | 文件搬迁与 L0/L1 小文件整理 | T2、T5 | 纯搬迁保持 RG/ordinal/PK/Delta/bitmap，按字节碎片选文件、多 RG 输出、原子换引用，L1 可再次整理 |
| T7 / P1 | 维护调度与长期资源边界 | T4—T6 | 复用 C5/C6/S6 治理；待落地积压、Delta 债务、失效/历史字节分别有界，持续写入、背压、关闭可进展 |
| T8 / P0贯穿、P1收口 | 故障恢复与并发验收 | 各任务逐步覆盖，T7 后综合 | 确定性进程退出、UNKNOWN、旧快照、重开/回收、并发写入及缺失文件 fail-closed；不以普通注入冒充崩溃验收 |
| T9 / P2 | 迁移剩余消费审计及规模验收 | T8 | C3/C4/C7/C8 其余缺口、facts/SQL ANALYZE 等真实消费、旧实现清理及 S7 规模证据；未测平台仍保留 |

## 各任务的文件、步骤与验证

### T0：遗留 Native 列统计接线

- 文件：`extension/rocksdb/execution/rocks_scan.cpp`、`test/rocksdb/test_catalog_scan.cpp`，复用 `StorageSnapshot::GetColumnStatistics` 与 `BoundScanStatistics`。
- [x] 确认工作区 `[rocks_scan_analyzed_statistics]` 缺 callback 的真实 RED，保留运行身份。
- [x] 在冻结 scan view 内捕获原已发布统计，按 SQL column ID 映射物理列；Copy 共享不可变持有者，虚拟列/过期/无法可靠覆盖的多 tablet 返回未知。
- [x] 验证 NULL/NDV/数值和长字符串端点、更新后旧绑定稳定/新绑定未知、默认与 CBO 实际查询；保留错误/OOM，不能把损坏当未知。
- [x] 定向及相邻验证完成，切片记录见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_native_analyzed_consumer_checkpoint.json)，随代码单独提交 push。不能声称 Native 已消费 null fraction/平均宽度等未映射字段。

### T1：多 RG 文件及配置

- 文件：`include/duckdb/rocksdb/base_file.hpp`、`storage_contracts.hpp`、`storage_domain.hpp`（均在 `extension/rocksdb` 下）、`io/base_file.cpp`、`storage/storage_contracts.cpp`、`storage/storage_domain_internal.hpp`；对应 `test/rocksdb` Base/rowgroups 用例。
- [ ] 先写多 RG 文件、单 RG 定位、边界/尾部/损坏/目录预算 RED。
- [ ] 扩展现有 writer/reader 及 manifest 定位，分离共享文件元数据与 RG read scope；新签名/格式在此任务固定到合同，不保留相反双轨格式。
- [ ] RG 原有持久策略沿用；L0/L1 大小变更仅影响新生成文件，不强制重写旧文件。按已确认节点默认、表覆盖作用域实现，不全持久到 per-tablet；核对完整 RG/footer 硬上限与整批追加的配合。
- [ ] 各 RG 按自身 schema 读取，新 RG 仅沿用原既定安全转换，无规则即拒绝合并；未知格式拒绝并保留原数据。
- [ ] 验证普通/投影/lookup、重开、共享 owner 和目录有界；独立提交。

### T2：引用、原子发布与回收

- 文件：`storage/storage_domain_internal.hpp`、`storage/storage_data.cpp`、`storage/manifest_retirement.hpp`、`storage/reclamation.hpp`、`storage/dropped_table_reclamation.hpp`；对应事务/GC/DROP 测试。
- [ ] RED 覆盖 A 含 RG1—RG3，仅 RG1 退役、旧快照 pin、DROP 同文件去重及发布前后失败。
- [ ] 共用现有提交 gate/manifest generation/文件 pin，持久维护共享文件有效范围与删除证明；回收不靠每对象全表扫描。
- [ ] 先同步新文件/目录再一次 WriteBatch 切引用，维持 UNKNOWN；旧快照释放前不删旧对象。
- [ ] 验证并发搬迁/退役/DROP 不复活、不误删，坏当前引用 fail-closed；提交。

### T3：持久待落地数据

初始历史接线核对（2026-12-11，已由顶部T3生产切片及证据覆盖，下述仅保留当时差距）：`BaseEntry`/YHM1 目前只有外置文件引用，SnapshotCore::RowGroup 会打开/校验文件并取得 pin；`ReadData` 的普通/selected/缓存读取和 StageCompactionData 均直接构造 BaseSegmentReader；PreparedWriteBatch 的版本盖章偏移、BaseReferenceUpdates、DROP 有界队列以及 BaseFiles API 也都假定外置来源。后续必须在同一切片区分真实待落地来源并接通上述消费者，不能伪造文件引用绕过原证明。复用原 ColumnPage codec、Rocks snapshot、既有私有 overlay/读取 owner、RG 页目录、提交 fence 和 native Write 入口；待落地记录随原子发布/吸收/DROP 处理，旧 Rocks 快照保留历史值。普通 Charge/Budget 保持原元数据额度，载荷编码 owner/原子批复制按既有宿主 reservation 准入，原私有 Base 与待落地载荷共用原容量。按同语句同 tablet 选择路径时必须在上层完整语句边界判定，不能擅改成每个 DataChunk 128 MiB；新默认 RG 大小待维护预算适配后启用。

- 文件：现有 `storage/storage_data.cpp`、`storage/storage_domain.cpp`、`storage/storage_domain_internal.hpp`、`execution/rocks_scan.cpp` 及 PK/bitmap 现有消费者；测试事务/WAL/私有视图/真实 SQL。
- [x] RED：提交后没有 Base 仍可重开读、lookup、UPDATE/DELETE；回滚不可见、旧快照稳定。
- [x] 在既有原子域增加待落地载荷编码/namespace，提交一次持久化完整数据与关联状态，稳定 RG/ordinal；不另建 WAL 或恢复权威。
- [x] 接通全部读取、更新、删除、统计与规划消费者；明确资源计量、损坏和编码版本。
- [x] 保留大批直落 Base，与小批持久攒批共享事务/定位/发布；按已确认 128 MiB 分界，不擅自强制全量先暂存。
- [x] 验证默认同步提交、UNKNOWN/收据核实、跨本机 tablet 原子性及边界失败不部分发布；提交。

当前T3验收入口：[Native载荷准入](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_native_admission_checkpoint.json)、[私有页owner/序列化](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_private_source_checkpoint.json)、[生产分流/真实WAL/跨表tablet原子性领域](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_insert_checkpoint.json)、[最终全存储285项及并发修复](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_shared_write_admission_checkpoint.json)。后台落地与治理仍属T4/T7，进程崩溃组合属T8；不宣称这些后续功能已完成。

### T4：后台生成不可变 Base

- [x] 持久catalog/table/tablet原页字节计量，接原worker的tablet/node软水位提前封口；只读只观察。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_pressure_checkpoint.json)。硬等待/恢复及其他压力仍按T7继续。

- [x] 将sealed/时间到期入口接生产可写ATTACH与节点原生任务队列；有界续扫、低并发、只读/重开、lane占用取消、实际送写注销、UNKNOWN停止送写及归还租约控制通过，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_background_checkpoint.json)。压力触发/积压水位及综合饱和仍按以下任务继续。

- [x] 消费原持久提交时间，实现sealed立即/active到期的有界维护入口；有效表/节点配置、边界/回拨/追加/重开及原事务发布保护通过，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_flush_due_checkpoint.json)。自动worker/压力/关闭仍在以下任务，不据此打勾。

- [x] 复用持久pending目录增加恒定状态、受控Native snapshot生命周期的流式候选发现；候选不是当前发布/健康证明。已完成范围见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_discovery_checkpoint.json)，后台消费者与以下任务仍未完成。

- [x] 将发现接入同表同tablet有界选择与原维护执行，完整RG输入前缀、after/through/examined进度、sealed/显式提前封口及原原子发布验证；[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_flush_selection_checkpoint.json)。自动触发/后台生命周期仍未完成。

- [x] 新pending提交时间与原COMMIT版本同批盖章，保留旧来源时间并提供受原快照/元数据预算控制的min/bytes/count；重开及落地退役验证，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_commit_age_checkpoint.json)。最老时间的自动调度消费者仍未完成。

- 文件：沿用 T1/T3 文件及现有维护生命周期/资源入口，不新增独立调度框架；测试落地、快照、取消与持久窗口。
- [ ] RED：跨小事务聚合、低流量提前落地、落地前后 UPDATE/DELETE、重开无漏重。
- [ ] 将事务提交、RG 封口、文件封口分离，按预算聚合页/目录并生成多 RG 文件；只在持久完成后原子切来源。最老未落地数据 30 秒计时不被新提交重置；压力提前触发时一并封口活动 RG，后续用新 RG。
- [ ] 保持已使用 RG/ordinal；旧快照保留原来源，待落地积压受控，取消/关闭不提前释放仍被引用的租约。
- [ ] 验证文件同步、引用提交、待落地来源退役每个故障窗口及队列饱和；提交。

### T5/T6：两种 compaction

- [x] T5显式多输入同表/tablet统一行重写Native入口，跨输入生成同一新RG、单任务共享输出/原子PK和退役、累计预算/取消/并发/旧视图/真实WAL及全存储332项通过，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_multi_rg_compaction_checkpoint.json)。自动债务选择/调度、大RG预算与新默认仍未完成。

- [x] T5单输入任务产生的完整新RG按目标/硬上限/目录预算共享L1文件，原PK/bitmap与共享文件发布、故障、回收及全存储329项通过，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_rewrite_file_packing_checkpoint.json)。多输入RG统一规划/合并入口仍未完成，不能关闭完整T5。

- [x] 已确认2GiB维护磁盘输出分额与原子批/工作区分离、四维护入口/prepare及空间拒绝/清理通过，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_maintenance_output_budget_checkpoint.json)。完整输入与大文件/RG默认适配仍未完成。

- [x] T6原worker自动消费碎片阈值、完整有效RG搬迁与原GC，取消/陈旧引用、只读/低并发/UNKNOWN及全存储326项通过，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_fragment_background_checkpoint.json)。L0无碎片小文件大小/年龄聚合、较大预算和完整T6仍未完成。

- [x] T6按认证物理区间/当前manifest核验文件有效/失效字节，bitmap洞不混算，旧快照/重开/预算/损坏及全存储323项通过，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_fragmentation_checkpoint.json)。50%且64MiB等自动阈值消费、选择执行仍开放。

- [x] T6原F流式发现/逻辑续扫与认证文件物理RG发现，1KiB snapshot下有界、取消/损坏/域及GC生命周期和相邻85项通过，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_file_discovery_checkpoint.json)。候选不替代当前manifest，自动选择/执行及物理范围计量仍开放。

- [x] T6原F记录持久L0/L1与首次发布毫秒时间，同批盖章、保留年龄及旧快照/重开/WAL控制，全存储316项通过，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_file_state_checkpoint.json)。流式文件/到RG发现、自动整理及物理碎片范围仍未完成。

- [x] T6显式有界纯搬迁、多RG文件输出、原逻辑身份/head/Delta/bitmap保持，已有fold来源、局部共享引用、WAL/重开与相邻89项通过，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_relocation_checkpoint.json)。自动层级/碎片元数据与选择和大文件预算仍开放。

- [x] 行重写跨物理批连续写出完整新RG，原每批部分RG文件分支删除；硬上限/失败清理/重开和相邻76项通过，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_rewrite_complete_rg_checkpoint.json)。多个完整RG共文件及大文件预算仍未完成。

- [x] 修正原维护整RG预估，按投影/原页及相交Delta准入，临时与累计PK状态共享原额度，行重写有界推进；宽表、单大原页、累计晚失败/取消和全存储305项通过，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_maintenance_page_workspace_checkpoint.json)。以下多RG输出聚合、完整文件/目录预算与新默认仍未完成。

- 文件：`storage/storage_data.cpp`、`include/duckdb/rocksdb/compaction.hpp`、既有 manifest/回收/维护入口；测试 RG 合并与文件搬迁。
- [ ] T5 RED：只合并 RG1 后 RG2/RG3 有效，bitmap 和 Delta 正确吸收，并发修改不得覆盖；生成新 RG 和 PK 原子重定位。
- [ ] 在任务开始前按预算选择多个 RG，独占本任务输出文件并原子发布；两个独立任务不拼接输出，验证失败/取消无跨任务等待或引用混淆。
- [ ] 核对当前 128 MiB 输入/1 GiB workspace 预估及随 rows×columns 放大的路径，用流式处理和准入适配新 RG；不能简单放大全部预算。
- [ ] 继续维护容量适配：2GiB磁盘分额接线及边界检查已完成；核对当前输入128MiB与完整RG/更大L0/L1的真实配合，再启用新RG默认并做相应大文件验证，不机械扩大全部资源上限。
- [ ] T6 RED：纯搬迁后 RG/ordinal/PK/Delta/bitmap 不变，旧快照仍读旧文件；高碎片和无碎片 L0 小文件均能整理。
- [ ] 有效/失效物理字节统计、阈值和输出聚合共用现有元数据；验证碎片 50% 且可回收至少 64 MiB、零有效 RG 直接安全回收、旧快照空间不反复重写，以及 L0 小文件 256 MiB/10 分钟两路触发；bitmap 逻辑删除不算已可回收范围；两项各自验证并提交。

### T7/T8/T9：治理、恢复及收口

- 文件：沿用 C5/C6 现有资源与维护入口、事务/GC/进程恢复测试，以及 `storage_s6.md`、`storage_planning_facts.md` 和 acceptance 证据；按实际改动定位文件，不先造框架。
- [ ] T7 验证多 tablet/前后台争用、持续写入超过合并吞吐、长快照历史和磁盘积压、低并发进展、背压唤醒与 shutdown。
- [ ] 软/硬/恢复水位逐项边界及组合验证：单 tablet 待落地 512 MiB/1 GiB/256 MiB，节点 4 GiB/8 GiB/2 GiB，聚合内存 70%/90%/50%，磁盘可用低于 20%/10%、恢复至 25%，可选文件数 80%/100%/60%。硬水位在提交前等待，维护保留进展空间，恢复不绕过其他压力；原有超时/取消/UNKNOWN 不变。
- [ ] T8 每个发布任务先覆盖局部故障，最终在确定性进程退出下组合验证待落地数据、文件、引用、退役与回收；区分普通错误/崩溃/真实断电证据。
- [ ] T9 恢复完整原 facts 归档/重放及原列统计消费；原显式Analyze/Native消费者发布边界已补验，SQL新入口不是原功能，不自行扩展；原 C3/C7 全消费者及原 C8 清理跟随每任务，而非末尾一次补救。
- [ ] S7 用同口径规模数据验证文件数、元数据量、写放大、查询/更新成本及资源边界；不机械跑全套，范围按变更影响预先记录，未授权 Linux/sanitizer/分布式不执行。

## Review 必查

1. 大 RG 的行数×列数预算、长字符串及 PK 更新批次不能造成无界内存或拆散原子提交。
2. 部分 RG 退役后共享文件仍有效，纯搬迁不改变逻辑身份，历史映射和 DROP 去重正确。
3. 待落地数据必须进入全部消费者，恢复后不能依赖已丢失内存，切换不能漏重。
4. 暂存逻辑字节与 Base 物理字节分别计量；目录/checksum/footer 和 RG 不跨文件条件不能漏算。
5. 每任务替代后同切片删除废弃路径/注册/配置，保留有效反例；历史证据不改写为新方案通过。

- [x] T6 scoped L0 持久物理计量及有界候选/文件发现基础；验收见顶部 2026-12-11 与 storage_l0_scope_discovery_checkpoint.json。
- [x] T6 原下一切片（现已完成，见顶部与 storage_l0_merge_background_checkpoint.json）：消费上述同表/tablet 候选，按已确认 256 MiB/10 分钟两路条件选择完整有效 RG 集，复用原纯搬迁、任务文件打包和原维护 worker；原身份、Delta/bitmap/head 保持，输入/工作区/输出独立有界，真实 WAL/旧快照/陈旧候选同步验证。

- [ ] 下一步先核对新 RG 几何下目录/bitmap/PK 与原维护准入的真实容量，保留所有已确认预算和原模型；完成有界适配与规模证据后才启用 524,288 行/128 MiB 创建默认，遇未决容量冲突先提出确认。自动债务选择、硬背压与恢复综合验收仍继续，不以 T6 功能检查点关闭 P0/P1。

- [x] 原4MiB目录内支持已验证新几何点，按capacity/编码暂存/排序范围计量，保持原Base2与投影失败释放；见storage_rg_geometry_capacity_checkpoint.json。
- [ ] 用户已确认每任务维护写膨胀默认1GiB、可配置，沿原NativeResources/宿主及原公式按需准入，原Native普通128MiB不改；先核对原merge lease/bitmap回调/WBM低并发生命周期，再实施及验证精确上限、宿主拒绝与释放、普通写隔离和真实WAL两窗口。完整524,288行RG重写真实反例必须转为持久发布/重开GREEN，创建默认及其他容量/故障覆盖仍未完成。P0/P1继续，不重复资源复用选型。

- [ ] T7租约进展修正：原生边界探针已复现merge lease→bitmap flush→WBM同步写入等待链，见storage_merge_lane_progress_checkpoint.json；具体专用租约使用范围修正已提出待确认，原自动后台端到端反例与修复、取消/关闭和新维护准入联验仍须完成，不将特征验证视为修复通过。

2026-12-11 全领域本次实际结果346项通过/1项失败/0跳过（129秒），冻结源码与六产物核对一致。唯一失败为旧私有pending测试手工构造PreparedWriteBatch，未像生产PrepareCommit一样预留新增准入scope向量；审计BuildPreparedBatch仅生产入口和该手工夹具两处调用，生产已正确传入原tablet_heads数量。现夹具补同生产容量与计费，不修改生产代码或放宽校验；按预声明只重跑失败夹具、簿记及硬水位相邻。其他346项生产源码/输入证据继续有效，不因测试bundle重链接机械重跑全域；不得将本次原full记作347全绿。

- [x] T7单tablet已确认硬/恢复水位、原提交锁外可取消等待、原后台低软水位进展与真实UNKNOWN唤醒；仅该子项完成，证据见storage_pending_tablet_hard_checkpoint.json。
- [ ] T7继续节点硬/恢复及其他压力合并、软准入减速、持续超吞吐/长快照、WBM/bitmap与维护租约交织、shutdown和综合恢复；保持原资源与事务权威。前台SQL真实等待/取消当前微水位切片已完成，见storage_pending_sql_wait_checkpoint.json，不代表规模或T7综合验收。

- [x] T7前台SQL真实硬等待、隐式/显式手动取消和deadline、跨catalog/多语句/旧deadline隔离及重试重开；仅完成本子项，证据见storage_pending_sql_wait_checkpoint.json。

- [x] 原维护每步单RG的有界目录选择、干净跳过、累计输入与冻结上界续扫、Native单iterator进展；见storage_compaction_selection_checkpoint.json。后台债务消费者及T7/T8综合仍开放。

- [x] T8当前Windows已确认COMMIT后进程kill及已执行未提交尾部恢复：pending/混合来源四场景，见storage_process_recovery_checkpoint.json；发布与回收临界点、UNKNOWN/压力综合仍开放。

复现该切片（Python 3.9+，指定当前构建及新建输出目录）：

```text
python scripts/ci/run_rocksdb_process_recovery.py --duckdb build/yihudb-migration-release/duckdb.exe --extension build/yihudb-migration-release/extension/rocksdb/rocksdb.duckdb_extension --output-dir <new-run-directory>
```

使用`--case pending`、`pending_private_tail`、`mixed`、`mixed_private_tail`选择定向场景；默认依次运行四项，超时有界，已有目录明确拒绝且不自动清理数据。当前仅验证Windows；脚本的POSIX路径不视为Linux验收。

- [x] T8当前Windows Native WAL临界点六场景：mutation/flush/rewrite各在Append前与成功Sync后真实进程kill并新进程恢复；见storage_wal_process_checkpoint.json，仅该切片完成。
- [ ] P0-2/C8/T8：实施已确认的未发布 Base 持久归属证明与有界回收；登记/原子处置与归属回收消费者已接入，未知文件继续保留；新登记内部故障窗、缺目录/OS错误及组合故障收口未完成。

在上述恢复驱动命令增加 `--wal-checkpoints` 可运行全部10场景（Python 3.10+，需要当前test扩展及yihudb_rocks_tests bundle）；`--case wal_rewrite_before_append` 等可单独定位，默认仍仅原四场景。

- [x] T8当前Windows旧Base删除及目录同步完成后，GC清理批Append前/成功Sync后真实进程kill恢复与幂等回收；见storage_gc_process_checkpoint.json。`--wal-checkpoints`现含8个Native WAL场景，加默认4场景共12个；可用`--case wal_reclaim_before_append`或`--case wal_reclaim_after_sync`定向。未发布孤儿及删除/同步内部窗口继续开放。

- [x] T7节点待落地4/8/2GiB软/硬/恢复：原NativeResources统一在途净增长准入、跨域迟滞/取消、减量维护进展、WAL前失败归还与UNKNOWN保守计量/重开；见storage_pending_node_hard_checkpoint.json。已完成当前Windows功能检查点；软减速和其他组合压力/规模仍开放，上方历史“节点硬/恢复继续”以本条为准。

- [x] T7/T8节点硬等待+另一域减量UNKNOWN+旧snapshot owner生命周期组合（实际WAL两错误窗口）：无提前放行/无WAL、取消、原收据恢复和后续新事务进展，见storage_pending_node_unknown_flush_checkpoint.json。仅该组合功能检查点完成，持续超吞吐、长期历史计费、其他压力与真实崩溃组合继续开放。

- [x] T7磁盘总量/可用/空闲同次查询基础及旧helper复用，当前Windows检查点见storage_disk_space_query_checkpoint.json；仅查询能力完成。
- [ ] T7磁盘20%/10%/25%策略：按卷共享或全节点统一停止、容量查询失败处理新边界待确认；确认后再接共享迟滞、前台等待/取消、维护进展及其他压力叠加，不以查询能力替代该验收。

## 已确认待实施：未发布 Base 的持久归属证明

2026-12-11；**用户已确认；创建登记/原子处置与归属回收消费已接入，异常恢复综合仍待完成**。实际反例见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_orphan_ownership_audit_checkpoint.json)：有效文件头、已分配 object ID 与缺失 F 并不能区分未发布输出、外来文件和已发布文件的派生记录损坏。不能按这些条件扫描删除，也不能从现有目录反向补造可信归属。

建议在现有 RocksDB catalog 内增加文件生命周期记录，继续使用原事务收据、原子发布、pin 和资源入口，不另建业务事务、rowset、独立日志或资源池：

1. **先确立创建归属，再写载荷。** 仅生产存储域在独占创建新文件、写完并同步原 64 字节文件头后，沿原 Native 写准入同步登记 object、原 transaction ID、table/tablet/schema、原文件定位、层级和预期文件头身份/摘要。登记成功前不写用户页；登记 WAL 不确定则按原故障域规则停止，不进入业务发布。独立 Base writer 产生的无登记文件仍是未知来源。
2. **活跃输出继续受 pin 保护。** 将生产文件 owner 的整个可发布生命周期接入原 pin 机制；准备、私有快照、取消、UNKNOWN 等仍持 owner 时不得提前释放。记录/描述符和游标计入原元数据/宿主额度，不能新增无界队列或扩大限额。
3. **发布与归属转换同一原子批。** 真正采用该输出时，与原 F/manifest/PK/Delta/bitmap/pending/收据在同一业务 WriteBatch 内移除待发布归属。事务中生成但最终未采用的文件，须有同批明确的文件放弃处置，不能把“整个事务 COMMITTED”误当成“每个私有文件都发布”。创建后又 DROP、失败语句回退、多个输出只采用部分、私有视图保留均必须覆盖。
4. **恢复只消费有证明的记录。** 按归属记录有界发现候选，复用原收据核实：已明确 REJECTED 的创建事务，或有持久明确放弃处置的文件，才进入回收证明；UNKNOWN、当前仍可能发布、活跃 pin、F/当前引用、身份矛盾及只读/故障域均不得删除。已发布文件继续原退役/零引用/快照/物理验证路径。不得通过新增 abort 收据或推断失败来改变原事务权威。
5. **部分文件与已完成文件都验证身份。** 对确认归属但尚未完成 footer 的输出，须验证登记的原文件头和原 scope 后才能按未发布文件处理；完整文件仍验证已有物理身份。缺失文件的记录清理、文件删除/目录同步与归属记录清理的崩溃窗口须幂等重放。当前 epoch 回滚仍沿原私有 owner 最佳努力清理；无充分证明的失败残留等到原恢复栅栏核实，不能增加同步回滚 WAL 或降低取消/UNKNOWN 约束。
6. **登记前窗口保持未知。** 独占创建到头同步/登记确认之间可能留下 0—64 字节文件。没有持久归属证明就继续保留，不能把这部分冒充已可自动清理；同样不回填旧的无登记文件或外来文件。新协议不授权清理未知目录。
7. **成本与不变项。** 每个实际生成的 Base 文件新增一次文件头同步及一次 Native WAL 同步，发布时增加少量原子元数据操作；不是每个 RG 或每次小事务都加日志。小批持久 pending 路径保持，tablet/RG/ordinal、文件不可变性、RG 不跨文件、L0/L1、原文件/目录最终同步及全部既有资源限额保持。不为此增加复制或改写已发布文件。
8. **实施门。** 用户已确认上述新持久归属与额外 IO 边界；按登记失败、发布/未采用、原 WAL 两窗口、部分输出、旧视图/pin、取消/关闭、预算与 UNKNOWN/重开分别实施验证，最后按真实影响面安排一次必要整体回归。原磁盘和 merge lease 未决项不由本稿推定解决。

- [x] T8当前Windows Base文件同步前/成功后、Base目录同步后/catalog目录同步后实际进程kill恢复，见storage_base_sync_process_checkpoint.json；不等于断电或所有T8收口。原驱动增加`--base-checkpoints`含四场景，与`--wal-checkpoints`组合运行全部16场景，默认仍原四场景；可用`--case base_after_catalog_directory_sync`等定向。

- [x] T8当前Windows已退役Base真实RemoveFile前/成功后进程kill、目录及元数据清理重放/幂等，见storage_gc_remove_process_checkpoint.json。驱动新增`--gc-checkpoints`，与`--wal-checkpoints --base-checkpoints`一起运行全部18场景，默认仍原四场景；可`--case gc_before_remove`或`--case gc_after_remove`定向。其他压力/长快照/关闭组合及断电边界仍开放。

- [x] T7实际后台Base IO挂起时，普通注销及最终owner关闭等待、工作信用/原Native资源释放与旧snapshot一致性；见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_background_io_shutdown_checkpoint.json)。只完成本生命周期检查点，长期过载/历史空间/组合压力仍待验收。

## P0-2/C8 创建归属与原子发布实施步骤（2026-12-11）

沿用已确认八项协议，使用 executing-plans 与 test-driven-development 执行，不新增设计确认项。

- [x] 第一切片：四处生产 writer（直接 INSERT、pending flush/纯搬迁、列折叠、行重写）复用一个文件创建回调；仅生产回调启用头同步与原 Native 同步登记。PreparedBaseFile 持现有 pin 至真实 owner 销毁。原 TransactionCore 有界保留全部创建记录，含后来被覆盖/丢弃的输出；BuildPreparedBatch 按最终原引用变更，已发布删除登记，未采用原子标记明确放弃。内部 catalog 格式升版拒绝未知旧开发产物，不双读。先生产 pending flush 的 producer pin、发布/创建后 DROP/rollback 的持久归属 RED；再实现及验证四入口、失败准入、生命周期/预算。
- [x] 第二切片（当前Windows功能检查点，归属消费/命名空间与OS错误证据见文末）：原 ReclaimFiles 以同一 metadata 预算有界消费登记；仅原收据已拒绝或明确放弃且无 pin/引用/身份矛盾时删除，部分输出头与完整输出身份按原协议验证；文件缺失和删除/目录同步/清理 WAL 幂等。不扫描文件名或旧未知目录推断归属。
- [ ] 第三切片：沿现有 WalFault/LocalFS 观察器与单一进程驱动验证新头同步/登记/发布/放弃/回收的故障窗、UNKNOWN、私有视图和取消关闭；更新旧恢复 oracle 使其区分有证明输出与未知文件，而不放宽原收据/数据校验。

当前仅启动第一切片的定向 RED/实现；公开 BaseFileOptions 与内部公共头影响真实 reader/writer/域闭包，按实际依赖重建。稳定后先直接/相邻，若定向不足以覆盖四个生产入口和公共 header 的未知影响，再预声明必要一次存储领域回归；无 CBO/性能/Linux/sanitizer 自动扩围。每个物理文件一次额外头同步/登记 WAL 是用户已确认成本，小批 pending 提交不增加这项 IO。第二/三切片未通过前不宣称孤儿回收完成；merge lease 与磁盘策略仍独立待确认。

- [x] P0-2/C8创建归属生产接入/原子处置与当前Windows基本控制，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_creation_ownership_checkpoint.json)。独立登记准入拒绝、私有视图/部分采用与原ReclaimFiles消费本轮已补，见storage_unpublished_reclamation_checkpoint.json；不据此关闭完整归属/GC恢复任务。

## P0-2/C8 归属回收消费切片启动（2026-12-11）

上一轮 c559e29e2bc 为已验证进展，本轮继续原已确认协议。先复用 CheckpointLocalFileSystem 增加仅针对目标 Base 的私有 TryRemoveFile 拒绝控制（真实 GC RemoveFile 仍执行），验证原 Native 三个40MiB lease占满后登记在头同步后/Native送写前被拒绝，数据/收据/计量不变且释放后新事务可进展。再用普通语句两表大批各生成一物理多RG文件，同事务只DROP其中一表并保留DROP前私有视图：一个输出明确放弃、另一个正常发布；producer/私有视图 pin 保留至最后 owner 销毁，最佳努力清理失败后原Reclaim应安全回收已放弃文件而保留已发布文件，先观察真实RED。

随后原ReclaimFiles共享同一max_records/metadata预算消费I/object，不增加资源池、业务状态权威或目录扫描推断。按原收据拒绝或明确放弃、无pin/F/身份矛盾证明，先验证原64字节头；完整文件复用原Base目录/范围校验，部分文件只凭可信创建头与原scope处理。缺失文件、删除/目录同步/清理WAL重放需幂等；UNKNOWN/活跃/只读/故障域与未知文件继续保留。候选有界续扫，不能因低object的阻塞记录让后续候选饥饿；已退役文件沿原证明不变。先定向、原GC/快照/多RG/预算及WAL相邻，再按真实改动更新原18进程oracle并验证；新登记内部kill仍第三切片，不自动全领域/CBO/规模/Linux/sanitizer。若复用现有Base校验存在真实缺口，先审计同族原语，按已批准身份/预算合同扩展，不擅改设计。

回收消费实现依据：仅F缺失不证明未发布；可信创建登记、原收据/同批明确放弃与F/退役均不存在，合起来证明该独占object从未发布。该证明复用已确认的原子域及不复用对象ID合同，不逐候选扫描整表/所有tablet。处理前在原gate内复核登记仍为同一值，避免将捕获候选后已正常发布/放弃的陈旧I当成矛盾。两个候选前缀共用单次max_records并交替先后，防止被pin/UNKNOWN的低ID记录饿死另一类；iterator均先释放后进入文件IO。完整文件只复用原目录/范围验证，不读取用户页；无footer输出只按可信64字节创建身份处理，未登记0—64字节及旧未知文件始终不消费。

归属消费提交前审查修正：LocalFileSystem::FileExists 在stat失败时也返回false，不能作为缺失证明。目标文件存在但exists探针返回false的真实控制已RED（正常文件残留却清掉I；损坏头未拒绝），现沿现有NULL_IF_NOT_EXISTS严格OpenFile，仅明确缺失返回false，其他打开错误保留归属；验证返回实际存在状态，删除不再重复依赖exists探针。缺失父目录/实际OS删除或目录同步报错仍需第三切片控制，不以当前父目录存在的缺失文件用例替代。

- [x] P0-2/C8原ReclaimFiles归属消费、共享有界候选/原收据/严格文件身份与当前Windows恢复检查点；见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_unpublished_reclamation_checkpoint.json)。第二/三切片的缺目录、实际OS删除/同步错误、新登记内部kill和综合关闭仍未完成；下一步优先这些明确故障窗，不再重复已完成资源复用选型。

## P0-2/C8 命名空间与 OS 错误恢复切片（2026-12-12）

上一轮02823a933ad为真实已提交进展，当前工作树干净。本轮沿原八项协议执行，不改回收资格、原收据/pin/F与不可变身份。复用SeedWalProcess(flush)、原WalFault及CheckpointLocalFileSystem，以原业务WAL前拒绝留下已登记未发布文件：先只在已验证空且位于本测试根内的base目录做SINGLE删除，验证缺失父目录恢复；另两分支在真正RemoveFile前暂存目标文件并在原路径建立空目录、在真正DirectorySync前将已验证空的base目录移到同根受控名称，使底层实际OS调用失败。所有移动均在已知测试根内，恢复后重开核对I保留、原收据、PK/RG/ordinal、Delta/bitmap/pending/catalog及幂等进展，不用NoOp或伪造成功。

先观察缺失父目录RED。若证实缺口，原回收路径只在已取得可信归属与原拒绝/明确放弃证明后，沿现有CreateDirectoryExtended恢复原base命名空间；严格打开验证仍为唯一文件存在/身份依据，其他IO错误不得清I。缺失文件的目录/父目录同步须完成后才清理原Native记录，不能在目录同步失败后丢失下次恢复证明。不新增磁盘格式/事务日志/资源池或配置、不修改原已发布退休文件路径。先三分支及归属/严格打开/清理WAL/预算相邻；共享测试文件系统被改动时仅复核受影响Base/GC六进程检查点，不自动重跑18全矩阵/存储全域/CBO/规模。新登记内部kill仍是接下来的独立故障窗。

命名空间恢复补充控制：在真实缺父目录RED及两种实际OS错误保留控制之外，增加修复目录后父目录同步注入失败、关闭/重开后再试仍必须同步父目录的控制；Windows再用原FileLockType::WRITE_LOCK制造真实共享冲突，证明已有目录的其他打开错误不会被误转为文件缺失。测试观察器在生产输出生成前启用，父目录同步以处理前后计数差验证，不能用已有同步次数冒充新同步。原回收证明不变，未发布文件缺失路径才补父目录同步；已发布退休路径及正常完整文件删除开销不改。

## P0-2/C8 创建登记内部进程退出控制启动（2026-12-12）

命名空间/OS错误五分支已GREEN，生产代码冻结，仅扩现有测试观察器与单一进程驱动。六点：原64字节头同步前/后、登记WAL Append前/成功Sync后、首段用户载荷Write前/实际写入后。前三点无持久I，恢复必须保留未知文件且不补造归属；后三点I已同步，恢复用原REJECTED收据与已存在证明收掉64字节/部分载荷。所有点保留同一pending/PK/RG/ordinal/Delta/bitmap/catalog原子事实，不能将已执行NativeSync与业务COMMITTED混同。

复用WalFault（登记前/后用原Native暂停）、LocalFS真正FileSync/Write观察和原CLI父进程kill/wait，不加生产钩子。原Base恢复验证函数泛化为同一个未发布来源验证器，删除旧专用名字；查询原I证明实际存在/缺失，不由文件名/分配counter推断。父进程核对header/首段载荷/最终同步计数与真实长度，未知文件的哈希必须原样保留，已登记输出清空。普通C++模式六点真正暂停后由主线程先解除故障模式再Release，并完成原业务提交，避免把第二次Native写误当成登记点。新--creation-checkpoints仅扩原driver，默认仍原四场景；当前只新六及受同观察器影响的Base/GC六检查点，不重跑原18全矩阵/全存储/CBO。

- [x] 2026-12-12 P0-2/C8命名空间与创建内部恢复检查点通过：缺失base父目录真实RED已修复；仅对有可信归属且原收据允许回收的未发布输出恢复原目录，缺失文件重试在base及父目录同步成功后才删除I。实际OS删除失败、目录同步失败、Windows共享冲突及修复父目录同步注入失败/重开五分支通过，错误保留归属与原数据。新增头同步前/后、登记Append前/Sync后、首段载荷写前/后六个实际进程kill点全部通过；前三点无I的未知文件哈希原样保留，后三点已登记输出按原REJECTED收据回收。受共享观察器影响的原Base/GC六进程点亦通过，共12场景；普通暂停/释放控制4项及相邻30项通过、0跳过，115源码/输入/产物冻结不变。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_unpublished_namespace_creation_checkpoint.json)。原已发布回收路径、tablet/RG/ordinal、事务与资源限额不变；旧专用恢复验证函数已合并删除，复用原驱动。本故障窗完成，组合压力/取消关闭/长历史及P0/P1继续，未知窗口不冒称已自动清理，merge lease及磁盘策略保持独立待确认。

## P0-2/C8 载荷期间取消与旧 owner 恢复组合（2026-12-12）

上一轮ae578de9740已提交推送且工作树干净。复用原CompactionOptions.stop_token、WalFault/CheckpointLocalFileSystem与SeedWalProcess(flush)，在首段用户载荷真实Write前/后暂停，主线程明确request_stop后释放；分别允许/拒绝原私有TryRemoveFile，共四分支。验证暂停时原pin/计费/Native pending不提前释放，取消返回INTERRUPT且不发布业务原子批，原pending/PK/RG/ordinal/Delta/bitmap/catalog及收据保持；Rollback后本epoch原收据UNKNOWN仍不得回收I。关闭facade/事务时旧snapshot继续保留原domain与节点pending计费；最后owner释放后才可重开，原恢复栅栏得REJECTED，已删除/仍部分存在的有归属输出均幂等回收I，新显式落地事务继续进展。沿原失效事务只能Rollback，不为取消新增abort收据或同步日志。只增加测试和证据，已有后台真实IO注销/最终关闭等待证据不重复替代；先四分支及原取消/归属/GC/WAL相邻，不全存储/CBO/进程矩阵/规模。若发现生产缺陷先真实RED再按原合同修复，不新增设计。

- [x] 2026-12-12 P0-2/C8载荷期间取消/旧owner恢复组合通过：首段真实载荷Write前/后明确request_stop，分别允许/拒绝原私有TryRemoveFile，1个Catch用例内四分支全部通过。暂停时原pin/宿主计费保留，只有一次创建登记，无最终文件同步或业务发布；取消返回INTERRUPT，原失效事务Rollback后收据仍UNKNOWN，原Reclaim不删除I。关闭事务/facade后旧snapshot继续拥有原domain并保持节点pending计量，最后owner释放才归零；重开原恢复栅栏核实REJECTED，有归属的缺失/部分文件均1/0幂等回收，新显式flush提交成功，原PK/RG/ordinal/Delta/bitmap/pending/catalog不变。生产代码未改；沿既有测试观察器与stop token，未新增日志、资源或abort收据。定向1项及包含它的去重相邻28项通过、0跳过、13秒，115源码/输入/产物冻结不变。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_payload_cancel_checkpoint.json)。这是明确前台取消+最后owner关闭组合，与既有实际后台注销/最终停机等待证据分别保留，不当进程kill/断电/长期历史验收；P0/P1、持续过载/历史与其他组合压力仍活跃，merge lease和磁盘边界独立待确认。

## P0-2/C8 已发布退役文件严格缺失证明（2026-12-12）

上一轮25d79d4bc53已提交推送。审计原ReclaimRetiredFiles仍以FileExists=false跳过物理验证/删除后清理F/R，与已实证的stat失败误判同族；本轮优先修复这一正确性缺口，而不凭更多历史循环掩盖它。复用SeedWalProcess(rewrite)、CheckpointLocalFileSystem的目标exists隐藏、真实rewrite/收据与原F0/R证明，先正常旧文件及损坏旧头两分支RED：目标FileExists=false而实际文件存在，正常输出应真实删除，损坏则拒绝并保留F/R。若实证，原证明/水位/pin/引用资格完全保持，只用现有READ|NULL_IF_NOT_EXISTS严格OpenFile判定缺失，存在文件继续原BaseSegmentReader完整身份校验、RemoveFile/DirectorySync/Native清理；其他打开错误必须保留证明。局部GC可多持一个短生命周期FileHandle，不新增格式/日志/资源池/扫描权威，不改读路径或公共reader合同；原有不存在但父目录存在的幂等路径保持。先定向、GC/WAL/快照/共享引用相邻；修复影响原GC六个WAL/Remove临界点，仅定向这些进程点，不重复全18/24矩阵或全存储/CBO。实际底层打开错误和缺失控制可沿同夹具扩展，Windows证据不代替Linux/断电。

- [x] 2026-12-12 P0-2/C8已发布退役文件缺失误判修复：原ReclaimRetiredFiles以FileExists=false跳过物理验证/删除却清理F/R，正常文件漏删、损坏文件未拒绝两分支运行时RED均已实证。现沿已有READ|NULL_IF_NOT_EXISTS严格打开，仅明确不存在跳过；存在文件仍用原完整BaseSegmentReader身份校验/RemoveFile/DirectorySync，再原Native清理。打开冲突和损坏均无Native写、保留F/R；正常删除、真实缺失及Windows共享冲突释放后重开重试四分支通过。原快照水位/pin/当前引用/退役资格及格式、reader API、资源限额不变；每合格GC候选以短生命周期严格read open/close替代stat，保留原校验打开，不额外同步/读用户页。最终相邻44项通过、0跳过、17秒，受影响rewrite/清理WAL/实际Remove六个进程点全部通过，115源码/输入/产物冻结不变。首次夹具缺codec头编译错误已单列，不当行为RED；运行时两反例及GREEN见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_retired_strict_open_checkpoint.json)。P0/P1与持续过载/长历史/其他组合压力继续，未决merge lease及磁盘策略不由本轮推定解决。

## T7/T8 多代历史文件与分阶段快照水位功能检查（2026-12-12）

上一轮909ed142a33已提交推送且树干净。本轮复用StorageDomain/原Lookup目标/原UPDATE和DELETE/纯搬迁及强制行重写，单表单tablet交替32轮，每轮真实提交且一次Reclaim(1)；最早快照保留初始3行，中间快照保留第16轮2行，当前值每轮变化。只通过公开入口生产F/R和创建登记，不伪造元数据、不添加生产钩子。核对纯搬迁保留RG/ordinal/Delta/bitmap、行重写新RG并吸收债务；最早快照保留时33个物理文件及其字节与32个F0均可精确解释，任何候选不得提前删除。释放最早快照后原水位只允许前16代退役文件安全清理，中间及后续保留；再释放中间快照，在每次max_records=1且最多2N+4次调用内清理剩余16代，仅当前文件保留。各阶段实际文件数/长度总和与原F扫描的零/正引用一致，旧/中/当前PK与值及删除可见性稳定；重开不复活历史、回收幂等并可继续显式写入/维护。仅功能规模32轮，不宣称长期过载、实际磁盘空间水位或TB级RSS/空间上界，独立merge lease与磁盘未决项不变。只新增测试与证据，先定向及历史/GC/共享引用/compaction相邻，不重跑全领域或已不受影响的进程矩阵；若实证缺陷再记录RED按原规则修复。

- [x] 2026-12-12 T7/T8多代历史功能检查点通过：单表/tablet交替32轮真实纯搬迁/行重写与UPDATE，首轮DELETE，分别保留初始和第16轮原快照。最早快照保留时33个物理文件/32个F0且每轮Reclaim(1)=0；释放最早后前16代回收，保留17文件/16个F0；释放中间后再回收16代，仅当前1文件。每次最多消费1候选，每阶段在2N+4调用内进展；各阶段实际文件集合和长度总和逐一对齐不可变引用及F扫描。旧/中/当前值10/116/132及删除可见性一致，纯搬迁保留RG/ordinal/Delta，行重写换RG并吸收债务；重开无历史复活，继续显式UPDATE至133/行重写提交及1/0回收通过。生产代码未改，原水位/pin/收据/资源合同保持。最终去重相邻34项通过、0跳过、14秒，115源码/输入/产物冻结不变，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_history_generations_checkpoint.json)。仅32轮3初始行的功能证据，不代表长期过载、GiB/TB/RSS或磁盘水位验收；P0/P1、长历史资源上界和其他组合压力继续，独立merge lease/磁盘未决项不变。

## T7 连续生产者与硬背压进展功能控制（2026-12-12）

上一轮53252356d92已推送且树干净。软水位延迟算法未有明确已确认合同，本轮已一次提出复用25ms周期的具体建议，未答前不施工该行为；原merge lease与磁盘边界仍独立待确认。继续不依赖该选择的硬背压功能验证：复用原NativeResources、BaseMaintenance、原提交回调/stop及宿主threads=1/async=0，分别tablet/node微水位438/584/146，单RG一行146字节。连续生产者提交24个单行事务；先持原merge lease限制后台吞吐，第四批必须经过至少两轮原等待且无WAL/PK发布，当前计438。保留此时前三行旧snapshot后释放lease，原worker自动落地并继续多轮背压；REJECTED仅丢弃旧准备并创建新事务，UNKNOWN明确失败不自动重试，单key重试和总时限有界。监测原pending始终小于584，最终24批完成、pending排空、每个原RG/ordinal与值无漏重；旧pending快照继续读前三行，注销/最终关闭后原Native工作资源归零，重开仍完整。仅24批微水位的连续功能进展，不宣称生产吞吐/长期过载/GiB/TB/RSS边界，原水位/迟滞/事务/资源设计不改。测试先定向两分支，再原硬水位/节点/后台/取消/WAL相邻；如源码不改，不重跑全存储/CBO/既有进程矩阵。

- [x] 2026-12-12 T7连续生产者硬背压功能控制通过：threads=1/async=0，tablet/node分别用438/584/146字节微水位，单RG一行146字节，两分支各连续提交24事务。先持原merge lease限制维护，前三行438已提交，第四批多轮原取消检查仍在WAL前等待且PK不可见/write_attempts不增；释放lease后原worker反复落地并让生产者完成，只对明确REJECTED新建事务，UNKNOWN直接失败且每key/总时限有界。20ms观察窗口内pending始终小于584，最终排空；旧快照继续读初始三行/无Base且不见第四行，注销/最终关闭工作额度归零，重开24行值与提交时原RG/ordinal全部一致。生产代码未改。新定向1项含两分支通过、31秒；独立相邻9项通过、0跳过、2秒，不机械重跑新31秒控制，115源码/输入/产物冻结不变。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_continuous_checkpoint.json)。本次为可控微水位的连续功能进展，采样检查不是完整事件轨迹，不代表生产吞吐/长期过载/GiB/TB/RSS验收。软水位具体算法本轮一次提出每增长提交复用25ms可取消周期的建议，未确认不改行为；原merge lease/磁盘未决项仍独立，P0/P1及长期资源/组合治理继续。

## P0-2/C8 明确放弃输出与业务收据原子批进程控制（2026-12-12）

上一轮990bfc3ca0b已推送且树干净。沿已确认原协议复用SeedWalProcess(flush)小pending夹具、AbortStatement恢复普通准入和原SetCatalogRecord：创建并同步登记完整Base，拒绝原私有TryRemoveFile使其保留，成功Abort该维护语句，再同一原事务修改catalog并准备提交。仅扩原WalFault/CheckpointLocalFileSystem与单一process driver，不以两表128MiB大批替代同一持久处置语义。最终业务WAL Append前、成功Sync后两进程点：前者恢复原REJECTED/I非discard/catalog baseline，后者恢复COMMITTED/I明确discard/catalog committed-discard；两个状态都无F发布，原pending/PK/RG/ordinal/Delta/bitmap保留，沿原Reclaim清理有证明文件1/0而不新造abort收据。先普通暂停/释放控制两路成功提交，再实际kill/wait/新进程核对原I、收据、物理哈希集合与数据。泛化现有未发布验证器消费明确discard，不复制新oracle；因此新两点及受该验证器影响的Base四点/创建内部六点需要定向复核，不重跑其余WAL/GC/full存储/CBO。driver新增可选--discard-checkpoints，默认仍原四场景；不增加生产钩子/格式/资源权威。软减速具体算法及原merge lease、磁盘范围三项未决保持，不推定批准。

- [x] 2026-12-12 P0-2/C8明确放弃输出的业务原子批进程控制通过：沿原小pending flush生成完整有登记文件，原私有清理拒绝后Abort维护语句，同一事务SetCatalogRecord并准备提交；最终WAL Append前/成功Sync后真实kill/wait及新进程恢复，分别核实原REJECTED+I非discard+catalog baseline、原COMMITTED+I明确discard+catalog committed-discard，后者收据版本等于原snapshot版本。两路都未发布F，原pending/PK/RG/ordinal/Delta/bitmap保持，原Reclaim仅据可信归属及原收据/明确处置回收1/0。复用同一未发布验证器，受影响Base四点/创建内部六点也通过，共12进程点；普通3项暂停释放控制及独立7项相邻通过、0跳过，115源码/输入/产物冻结不变，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_discard_process_checkpoint.json)。生产代码/设计未改，driver仅加可选--discard-checkpoints，默认仍原四场景；全flags现26场景不等于本轮跑全矩阵。已完成本原子处置恢复窗口，P0/P1、长期资源与其他组合压力/恢复继续，三项独立未决不推定批准。

## 新目标执行：大RG、自动债务、联合硬治理与综合验收（2026-12-12）

用户要求继续2/3/4/5、加快且不重复，前台软减速继续后置。先完成第2项必要的已授权前置：Base不持bitmap专用merge lease；维护写膨胀按真实core.compaction_options及finished.compactions识别，不接受普通INSERT/手工Base安装伪装。新增NativeResourceOptions维护上限默认1GiB、原128MiB普通子额度保持，沿原公式估算；原固定子账本承接min(估算,普通上限)，超出部分与现有payload扩展合并向原宿主按需计费，不新增固定预留/池。原WBM/IO/gate/UNKNOWN和取消契约保持。

先将既有524288行反例改为真实提交/旧快照/重开GREEN合同，并新增自动Base在bitmap lease占用时仍能落地的运行RED；然后实施Native资格/有界计费和Base租约修正。原“用bitmap lane冻结Base”的测试仅替换该失效前提，保留背压/取消/发现与生命周期断言；连续生产者改为原有延迟注册后台的受控吞吐入口，不造新生产钩子。补原Native入口精确上限/超限、普通写隔离、宿主/WBM拒绝归还与真实WAL；实际依赖闭包构建，直接/相邻验证一次，不因每次链接重复进程矩阵。完成完整大RG持久能力后接创建默认与自动StageNextCompaction消费者，再联合硬治理和必要综合/规模；跨切片复用已证输入与结果，整体目标不缩小。

## 维护准入与bitmap租约分离实现检查点（2026-12-12）

- [x] 两项运行时RED已复现：占用bitmap lease阻塞自动Base落地；完整524288行RG重写准备成功但原128MiB Native膨胀拒绝。现Base沿原节点单任务调度、不持bitmap lease；真实维护提交由compaction_options及非空finished.compactions共同识别，默认维护膨胀1GiB可配置。原128MiB固定子账本承接min(估算,普通额度)，超出部分与pending载荷沿原宿主按需计费，不新增固定预留或资源权威；普通写、WBM/IO、同批sync WAL、UNKNOWN保持。
- [x] 完整RG重写真实COMMITTED、旧snapshot读取及重开定位/值通过；bitmap lease占用时原自动worker落地成功。维护精确1GiB/超限、普通隔离、宿主和WBM拒绝归还通过。5项定向通过、0跳过、38秒；独立37项Native/维护/取消关闭/真实WAL/SQL相邻通过、0跳过、31秒，实际宿主/扩展/程序闭包构建成功。原用bitmap lease冻结Base的测试改为延迟注册后台；原关闭测试保留等待已提交WAL及写准入断言，bitmap lease为零。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_maintenance_admission_checkpoint.json)。

当前队列第1项核心生产修正与定向证据落地；继续第2项创建默认与宽列/目录/多RG边界、第3项自动债务消费者，随后第4/5项联合硬治理及综合规模。未以本检查点关闭整体P0/P1；前台软减速仍后置，无Linux/断电/规模或完整领域验收声明。

格式固定点复核后实际闭包重建成功；仅格式变化对应5项Native/原WBM等待链/后台关闭控制再核对通过，0跳过、1秒，不重复完整RG或连续31秒控制。

## 新RG创建默认切换（2026-12-12，施工）

维护准入51ac144ef64已推送。已观察默认检查和真实新tablet持久头两项运行RED；现只将新创建默认改为524288行/128MiB，原Delta4096、page4MiB及bitmap触发保持。持久head解码继续以磁盘值为准，不迁移已有tablet；旧head golden显式保留65536/64MiB。完整RG重写用例改为实际默认入口，原65536配置回归明确固定旧策略；SQL跨组用例扩到257个2048行事务，继续验证新默认边界两侧的更新/删除重插，避免名称跨组而实际仅一个RG。先定向默认/重开/完整RG/宽目录/bitmap/多RG/字符串及SQL；该默认覆盖全新表，待自动债务等生产机制稳定后按综合影响面一次领域收口，不因该公共头重链重复旧进程矩阵。

- [x] 2026-12-12 新RG创建默认已完成Windows定向检查点：两个运行时RED后，StorageOptions与新head默认切为524288行/128MiB；原持久头继续解码原行/字节策略，已有65536/64MiB与新tablets并存重开通过。原Delta4096/page4MiB/bitmap触发65536和编码格式保持，旧golden显式保留原策略。完整524288行重写改走实际默认，COMMITTED/旧快照/重开通过；目录、bitmap、字符串统计、完整RG打包与原65536配置回归、11个SQL共28项通过、0跳过、16秒。SQL跨组覆盖526336行并在0/524288两侧UPDATE、DELETE/重插核对精确总和。实际宿主/扩展/程序闭包构建成功，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_rg_creation_defaults_checkpoint.json)。默认切换不强制重写已有tablet、不变更持久格式；自动债务消费者、联合硬治理及综合规模仍开放，继续推进，不重跑无关进程矩阵。

## 自动Delta/bitmap债务消费者（2026-12-12，施工）

沿原DiscoveryScan新增只读全域RG发现游标，直接扫描原ROW_GROUP_INDEX、解码原namespace/逻辑RG身份，不建持久候选索引/缓存/线程/资源池。游标只发现候选，不证明债务；原StageNextCompaction负责最新事务快照下的存在性、预算及原fold/rewrite决策。worker增加第四phase，按(table,tablet,RG)有界续扫，每轮最多64候选、累计原2GiB输入，每任务只选固定RG上界、原1GiB工作区/128MiB批/2GiB输出保持；快照/iterator在开始维护前释放，低iterator额度不自持等待。每轮扫过的高水位只在本地用于续扫，EOF重置，不持空闲snapshot，不把新RG无限吸入同轮。未知/失败保持原Report/恢复栅栏，原Publish不新增重试协议。先70RG的干净前缀后UPDATE/DELETE两分支运行RED，再原worker自动吸收；旧快照/干净RG/PK位置与资源释放保留。随后补发现边界/预算/取消/跨scope和原提交/WAL/关闭相邻，综合全域留待生产机制稳定后一轮。

自动发现按原ROW_GROUP_INDEX固定逻辑顺序；每个tablet首次发现时从原持久head冻结next_group_id-1，之后新RG超出该界则用原保留RG上界续扫到下个tablet，下一完整轮再接新RG。只保留标量逻辑位置及冻结上界，不保留空闲snapshot，也不新增持久索引。

- [x] 2026-12-12 自动债务消费者生产切片通过：原worker增加第四phase，复用原ROW_GROUP_INDEX/DiscoveryScan/StageNextCompaction/Publish，不新增候选持久化、线程、资源池或提交协议。原64KiB发现预算、每轮64候选、累计2GiB输入与原工作区/写批/输出保持；每tablet固定原head上界，新RG下一轮再处理，维护前释放发现snapshot/iterator。70RG中前69干净、末RG有UPDATE或UPDATE+DELETE，两个运行RED后自动fold/rewrite均GREEN；最终只有1个iterator额度，干净RG引用、旧快照、PK位置规则及重开持久性保持。发现跨2表/4tablet含255/256/最大合法ID、续扫/EOF/取消/预算和无效请求控制通过。初次发现夹具同表跨tablet重复PK被原唯一约束拒绝，已只修夹具、未改生产唯一性，不计生产RED。

沿原WAL夹具泛化pending/debt各两错误窗，共1个Catch用例四分支：创建登记后业务Append前/成功Sync后报错，原UNKNOWN栅栏停止后续写，重开值和Delta吸收范围匹配真实持久结果。控制集合2项（含发现重叠）通过、0跳过、12秒；最终去重27项自动维护/发现/原选择/提交WAL/关闭取消/连续生产者/11 SQL通过、0跳过、89秒，实际宿主/扩展/程序闭包及最终改动行格式通过，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_debt_background_checkpoint.json)。只完成该生产切片，联合硬治理、持续过载/历史空间与综合规模仍开放，不将局部小数据功能检查冒充整体资源验收。

远端同步预声明：fetch实际完成后远端612cfc85bca新增CBO应用完成预检查与根类型筛选，4个优化器生产路径、1个测试路径及其专项证据，无存储/AGENTS交集。正常合并保留双方；集成后实际依赖闭包重建及11存储SQL验证原生规划消费者，不因重链重复上述存储API/故障/连续生产者，也不扩全CBO或进程矩阵。

2026-12-12 自动债务切片af286d53522正常合入远端612cfc85bca，合并6e3a575023a；存储生产/测试/SQL/进程driver与原切片逐字保持，源码哈希复核不变。Windows实际依赖闭包重建成功，11个存储SQL全部通过、0跳过、5秒，见同一自动债务证据的remote_integration。未机械重跑原27项API/相邻、WAL错误窗或连续生产者；当前下一生产重点为内存、实际卷磁盘及可选文件数联合硬治理，前台软减速仍后置，综合压力/规模继续活跃。

## 联合内存硬水位接入（2026-12-12，施工）

复用原NativeResources节点owner保存70/90/50配置及迟滞状态，宿主BufferManager已记账使用量/现有上限为比例事实，不另建内存预算或固定预留。原Native写膨胀公式提取单一估算入口供原admit与提交前预测共同使用；前台持久提交沿原25ms可取消等待、gate释放及fence重验，与tablet/node pending联合判断，软减速仍不实现。取得Native膨胀租约后，在原before_write/PublishVersions之前复核实际已记账使用量，若跨硬线则释放该租约、归还暂准入pending计数后回原等待循环，不能带租约等自己；内部ID/创建登记/GC与真实维护沿原准入，不新增提交协议。节点原固定provision、当前事务/快照/准备批/私有pending和Delta已持内存若本身不能降到恢复水位，或该批最低保留加原Native膨胀已达硬限，应按原容量失败明确拒绝，不无限自等。背景内存软/硬压力只提前触发原pending维护，实际工作区仍按原页预算申请，读取/安全回收/必要维护保持进展。先真实宿主预留90→70仍等、45恢复及取消运行RED，再精确百分比/溢出/原写膨胀隔离、跨domain/联合pending、低并发维护和不可能恢复控制。磁盘/文件数随后接同一等待循环，不将该切片冒称全部联合治理完成。

- [x] 2026-12-12 内存硬水位生产切片通过：真实BufferManager预留到90%仍直接提交的两分支运行RED后，原Native节点owner加入可配置70/90/50迟滞，原提交按实际宿主已记账预算及原Native膨胀预测联合pending等待，保留原25ms取消检查/释放gate/fence重验。Native膨胀公式单一估算入口复用，原128MiB普通/1GiB维护及实际计费保持；取得真实Native租约后在原PublishVersions/WAL之前重验实际占用，竞态跨硬线释放租约与临时pending准入后再等待。已持Native固定provision、事务/快照/准备批/私有pending/Delta形成的最低保留不能恢复到50%，或最低保留加该批膨胀已到90%，按容量错误明确拒绝，不无限自等。

最终5项直接控制通过、0跳过、1秒：90→70仍等、45恢复/取消，两domain共享迟滞；精确70/90/50、非整百分比/UINT64溢出及无效配置；自身保留不可恢复；Native实际膨胀后注入90%且无WAL、无残留租约/临时pending，重试成功或schema变化后原REJECTED；75/91%下年轻未封口pending由原零async后台落地且旧快照/位置保持。此处压力为宿主预算预留，不冒称相应物理RSS。实际宿主/扩展/program闭包构建与改动行格式通过；独立58项事务/快照/Native/原pending硬水位/维护取消/真实WAL/11 SQL通过、0跳过、25秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_memory_hard_checkpoint.json)。前台软减速仍不做；读取/内部登记/ID/安全回收和真正维护沿原治理继续，不新增池/日志/事务权威。磁盘实际卷/可选文件数联合条件、持续过载/历史空间及综合规模仍开放，稳定后再按预声明影响面一次综合领域收口，不因本公共提交入口重链机械重复旧进程/全CBO。

## 实际卷磁盘硬水位（2026-12-12，施工）

复用已有GetLocalDiskSpace容量/可用/空闲事实，扩展BaseFileSystem/FileSystem的受访问检查的可覆盖只读查询，不新建文件系统或磁盘权威。DiskSpaceInfo补本机运行时volume_id：Windows沿GetVolumePathNameW识别最终卷挂载点，再GetVolumeNameForVolumeMountPointW取得实际卷GUID；POSIX沿stat.st_dev，身份不持久化/不跨节点使用。查询可用空间继续调用方/配额口径，不用路径盘符或表/tablet代替卷；缺身份/容量/可用信息或错误，拒绝相关前台，不猜成功。旧GetAvailableDiskSpace行为保持。Windows API依据：[挂载点](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-getvolumepathnamew)、[卷GUID](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-getvolumenameforvolumemountpointw)。

节点原NativeResources保存每实际卷20/10/25迟滞；域持有卷account，最后真实owner关闭后清理该状态，共享状态及控制字节沿原宿主按需计费一次，不留无界历史卷map、不建固定预留/池。域初次绑定在原domain.gate外完成，后续采样复核卷身份，变更须重开，不能静默把已打开DB换卷。前台提交与memory/pending联合原等待/取消/fence，每次WAL前复核，竞态释放原Native租约和临时pending再回循环；普通私有Base创建前也检查硬水位避免新增载荷。后台软/硬压力只提前调度原pending，真正维护仍须原绝对输出+原子批空间证明，安全GC/读取保持进展；前台软减速后置。先公共查询与受控事实夹具，再同卷跨domain9→15仍等、25恢复/取消、其他健康卷继续以及查询失败运行RED；然后实施压力消费者、精确百分比/计费生命周期/维护/联合水位和WAL相邻。公共FS头变化核对实际依赖闭包，不因重链重复全CBO/旧进程矩阵，综合领域收口留待组合治理稳定。

2026-12-12 可选文件数上限新增待确认项：现有配置继承已确认，max_files的计数范围（每tablet/整表/节点）尚无明确记录，已一次询问用户，建议每tablet统计有效、退役未删及已登记未发布的受管理Base物理文件。等待该范围答复，不擅自施工文件数消费者；独立磁盘硬水位继续，不重开已确认的资源复用/软减速边界。

- [x] 2026-12-12 实际卷磁盘硬水位生产切片通过：复用原磁盘容量/调用方可用/空闲事实，公共FS增加受访问检查的可覆盖只读查询及本机volume_id；Windows实际挂载卷GUID、POSIX设备ID（未做POSIX运行验收），不按路径/表/tablet分裂卷状态。原NativeResources按真实卷保存可配置20/10/25迟滞，域account及弱registry在最后真实owner释放后清理，控制元数据沿原宿主按需计费、同卷共享一次，无固定新增池/预算。初次绑定在domain.gate外，后续采样复核身份；缺失、无效或改变的容量/身份拒绝相关前台，读取与原安全维护保留。前台提交联合memory/pending原等待/取消/fence，WAL前复核磁盘竞态，退回时归还Native租约和临时pending；前台私有Base输出在创建前检查。原真正维护继续绝对输出+原子批空间证明，软/硬/未知相对容量可提前调度年轻pending，不绕过原绝对空间。

真实无硬等待/容量未知仍提交的两分支及一个查询失败运行RED后，9项直接/组合控制通过、0跳过、3秒：真实UTF8父子目录同卷事实；同卷跨domain9→15仍等、25恢复/取消、另一受控健康卷继续；内存与磁盘分别恢复均不能绕过另一项；实际Native准入后注入磁盘/内存硬压，WAL前退回且租约/临时pending归还，再成功或按原schema fence拒绝；六类容量/身份错误拒绝且无WAL；卷状态计费、共享、宿主拒绝和最后owner生命周期；15%/9%可用及相对查询未知时，原零async后台仍在绝对空间证明下落地，旧快照/位置保持。受控事实不冒称真实磁盘耗尽或两块硬件卷验收。实际公共头/宿主/扩展/program依赖闭包构建成功；首次生产编译的move-only Result取值错误已修正，不计行为RED。

相邻首次65通过/1旧准备夹具失败/0跳过、26秒。该夹具首次业务提交新增域级卷状态1220字节，旧断言误当准备批泄漏；现提前初始化域级状态并证明Native sequence不增，再记录准备批基线，原精确释放/no-WAL断言保持。修正后3项准备控制通过、0跳过，不重跑未受影响65项。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_disk_hard_checkpoint.json)。文件数计数范围仍待用户答复，其他资源复用/软减速边界不重问；综合过载/历史空间/规模与恢复继续，不据此关闭整体P0/P1。

远端同步预声明：实际fetch到d06fa9d6c88，新增join输出统计保持及精确fragment坐标复用，2个优化器生产文件、3个测试文件，无存储/AGENTS交集。正常合并保留双方后实际闭包构建及11存储SQL验证原生规划/统计消费者；无存储改动不重跑9项/65项/准备控制或旧进程矩阵，不扩全CBO。

2026-12-12 磁盘切片8b53629ef92正常合入远端d06fa9d6c88，合并56d211fcf3b；本切片存储/公共FS/测试源码与原提交逐字一致，哈希复核不变。Windows实际依赖闭包重建成功，11个存储SQL全部通过、0跳过、6秒，见同一磁盘证据的remote_integration。不因重链重复已证直接控制/65项相邻/准备控制或旧进程矩阵。下一步继续可独立的组合资源/恢复与规模，文件数计数范围仅待已发出的用户确认，不据时间流逝推定批准；整体目标保持活跃。

## T8 本机GiB级Base/长快照组合验证（2026-12-12，施工）

文件数范围确认仍待答，继续不依赖它的规模工作。原Catch bundle新增独立[.][rocks_base_scale]慢用例，约1572864行BIGINT+1024字节确定性VARCHAR、192个8192行事务，每个事务继续原2048行DataChunk输入。RG创建/文件大小/维护预算全部采用已确认默认，仅关闭既有页压缩以确定实际物理字节，不能据此宣称默认压缩吞吐。复用原worker（threads=1/async=0）承接攒批与自动落地/L0，真实REJECTED只重建事务重试，UNKNOWN失败，输入/重试/全程时限有界，原WAL默认sync保持。

约1.5GiB用户载荷实际落地后停止原worker、显式落地最后年轻pending；保留最初pending快照和完整Base旧快照，原UPDATE/DELETE制造Delta/bitmap。原纯搬迁合并同tablet完整RG，要求实际L1文件超过1GiB目标且不超过2GiB硬限，多个RG同文件、每RG只有一个物理文件，RG/ordinal保持，逐行验证全量原生向量输出（非metadata count）；随后只重写共享大文件中的首RG，要求新RG/PK、Delta/bitmap吸收，而其他RG仍引用共享大文件，避免整文件写放大。释放旧快照后以原Reclaim(1)有界回收完整退役文件，实际目录文件数/字节对齐原F，重开复核数据与定位。原宿主记账采样/Native宿主峰值及实际文件字节归档，不冒称RSS硬上界、真实磁盘耗尽、TB或百亿行验收。

单独构建该bundle并显式选择慢tag，运行前冻结源码/二进制、无其他本代理构建/测试；预留本次约10GiB工作盘（已核对D盘约613GiB可用），单用例批超时600秒、摄入内部时限8分钟，保留句柄及阶段CSV、不以观察超时重启。测试专用DUCKDB_ROCKS_BASE_SCALE_PROOF仅指定阶段证据文件，不影响产品配置，未设置则不写该外部证据；固定数据规模，不隐式降级为小数据PASS。先本用例，若暴露生产缺口按真实RED修复及相邻，不机械重跑旧微水位/进程矩阵/全CBO；无缺陷时作为必要容量证据保留，后续组合/文件数/持续过载仍按缺口继续。

规模夹具收紧：除明确REJECTED外，仅对原Native resource backpressure且域不需恢复的送写前资源拒绝重建事务、10ms有界让出；UNKNOWN及其他错误均失败，分别归档冲突与Native拒绝次数，不重基旧事务。Native merge计数在DB真正关闭、原Rocks后台已join后核对，不能用Base worker停止冒充全部Native后台停止。首编缺NativeDeltaOptions定义头和const文本写入接口已定位，只修测试，不计运行RED或生产缺陷。

规模首次启动未进入测试：新配置生成的test扩展版本0e4ba13452与实际duckdb.exe的879a7ff580不一致，scan_tests加载被拒绝，0条执行。60项源码/输入/产物哈希前后保持；这不是数据规模失败。按实际依赖补建host/shell/test/rocks/program闭包，之后重新冻结再启动同一固定规模，不缩小载荷、不调整生产资源上限。

- [x] 2026-12-12 T8本机GiB组合检查点通过：实际host闭包补建后，固定1572864行、192个8192行事务、1024字节VARCHAR，原threads=1/async=0与RG/文件/维护默认，页压缩关闭；1项慢用例通过、0跳过、314秒，60项源码/输入/产物哈希前后不变。全部落地5文件1630138352字节、pending归零；纯搬迁实际L1超过1GiB且不超过2GiB，多RG同文件及RG身份/Delta/bitmap保持。原UPDATE/DELETE后仅重写首RG，旧共享大文件的其他RG继续有效；旧pending与完整Base快照、三轮全量原生向量逐行payload/唯一性/PK验证及重开均通过。旧快照持有时退役文件不删，释放后Reclaim(1)安全回收，最终3个有效文件1763858314字节、完整退役文件0、实际目录与F一致；共享有效文件内仍有局部失效RG字节，不能宣称零碎片。一次REJECTED重建事务后进展，无Native拒绝/UNKNOWN；最后DB关闭后merge/iterator/write额度归零，Native宿主workspace归零。宿主预算离散采样峰值1465081202、Native宿主预留峰值1494794756字节，不冒称RSS。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_gib_scale_checkpoint.json)。仅新增测试/CMake及文档，无生产/上限改动；持续超吞吐、多域/多tablet联合压力、完整T7/T8和更大规模继续，文件数范围仍等待原问题答复，不重复旧进程/全CBO。

GiB检查点远端集成预声明：fetch实际更新至b7cad3c73d1，新增两个CBO生产文件及三个优化器测试路径，无AGENTS/存储交集；已审读自映射/未变输入绑定优化及对应控制。正常合并保留双方后只重建实际依赖闭包并验证受规划消费者影响的11个存储SQL；本规模测试不调用优化器且源逐字保持，不因重链重跑314秒用例、旧进程或全CBO。

2026-12-12 GiB检查点34db9fe9de3正常合入远端b7cad3c73d1，合并c8e971070cc；存储生产/测试/SQL逐字保持。实际Windows主程序/扩展/program依赖闭包构建成功，11个存储SQL通过、0跳过、6秒，73项源码/输入/产物冻结不变，见同一规模证据的remote_integration。未重跑314秒规模用例/旧进程/全CBO，P0/P1持续过载、多域/多tablet及综合资源恢复仍开放。

## T7 两域多tablet持续生产与联合压力控制（2026-12-12，施工）

复用现有ControlledDiskFileSystem、原NativeResources/BaseMaintenance/宿主预算及Catch线程停止夹具；两个域各三个tablet、各一持续生产者，原threads=1/async=0。测试配置缩小pending节点软/硬/恢复至4/8/2MiB、tablet至2/4/1MiB，原共享IO限流配置8MiB/s，RG与文件默认及生产实现不变。每域预置三个1024行/256字节VARCHAR批并保留旧快照，两个生产者随后各提交96个1024行批（约48MiB新增用户值）。先实际观测磁盘硬水位下前台提交继续等待，后台仍在绝对空间证明下落地所有预置pending；叠加宿主90%预算压力后仅恢复磁盘，提交须继续等待，最后释放内存才可推进。继续写入期间采样共享pending硬边界并观测重复等待，禁止UNKNOWN重试；原worker必须使两域多tablet持续提交并最终清空pending，旧快照/逐行读取/重开及Native资源释放正确。摄入有界90秒，尾部另按原flush_wait_ms+30秒有界观察，runner180秒，不冒称默认节点8GiB容量/物理RSS或TB验收。先本控制，若仅测试新增且未暴露生产缺陷，不重复GiB/旧进程/全CBO；源码/运行输入/产物运行前后冻结，实际失败按证据处理。

联合压力夹具与时限校正：首次因表仅声明tablet1却写tablet2/3被原Unknown storage tablet拒绝，现声明{1,2,3}，不计生产RED。第二次两域各96批全部COMMITTED，41次明确REJECTED、42次持续等待、共享pending峰值8244600<8388608字节；90秒总期限时尾部3847480字节尚未归零。原StageDueBaseFlush按每RG最早pending提交时间等待默认30000ms，且两域四phase轮转，因此摄入截止与尾部年龄/调度观察应分开；新增原GetPendingBaseStats年龄及摄入完成耗时诊断，摄入仍90秒，尾部额外默认flush_wait_ms+30秒，runner改180秒。不改落地阈值、生产调度、IO或载荷；本次失败暂只证明旧观察期限不足以验收归零，不能据此宣称已排除生产问题，继续真实复核。

- [x] 2026-12-12 两域六tablet联合压力/持续生产控制通过：原共享Native/worker、threads=1/async=0，两个并发生产者共192个1024行批、约48MiB新增用户值；在受控实际卷9%可用时，前台不发布而后台按原绝对空间证明清空六scope预置pending。叠加宿主90%预算压力后仅恢复磁盘25%仍等待，释放内存才恢复；持续写入中至少4次重复等待，共享pending采样始终低于测试8MiB硬线。原30秒低流量落地规则不改，尾部另给年龄/调度有界窗口后自动归零。旧快照值/新行不可见、重开全量原生向量payload/正键唯一性/归属tablet/精确总行数及DB关闭后Native全部额度归零通过。1项、0跳过、127秒，73源码/输入/产物冻结不变，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_multidomain_overload_checkpoint.json)。此前90秒失败只涉及合并摄入与尾部观察期限，不计生产RED；新增GetPendingBaseStats年龄和摄入耗时诊断。最终只增加[.]慢标签，逐字还原该标签后测试源码哈希等于通过版本，重建bundle并验证默认无选择器列表排除、显式选择包含且标为慢；原scan_tests任意非空选择器可包含慢用例，首次列表脚本的相反假设已纠正，无产品改动，不重跑127秒测试体。未改生产默认/调度/事务/模型，尚非默认8GiB节点容量、物理RSS/磁盘耗尽或整体T7/T8收口；其余综合恢复/更大规模与待确认文件数范围继续。

## T8 跨域节点硬等待与维护发布进程退出组合（2026-12-12，施工）

复用原WalFault暂停、SeedWalProcess(flush)、VerifyPublicationProcess和单一run_rocksdb_process_recovery.py，不新增生产钩子/日志/权威。两个域共原NativeResources，测试节点软/硬/恢复292/584/146字节；主域原pending308字节并有UPDATE Delta/DELETE bitmap及独立RG，另一域已提交146字节且准备增长146字节，实际进入原节点硬等待。原维护事务只落地主域RG1，登记/完整Base先完成，再分别暂停在业务WAL Append前和成功Sync后；暂停后还须观察另一域继续至少两轮等待、无送写、节点计量仍保守持有、原快照值/位置不变及Native写额度持有，再写证据、父进程核实存活后kill/wait。此处维护任务由测试显式调用原StageBaseFlush；自动worker错误/负载证据保留独立范围，不冒称本kill发生在自动worker。

新进程复用原收据/文件/引用/Delta/bitmap校验，主域分别REJECTED/COMMITTED，另一域等待事务始终REJECTED、其已提交pending/value保持；两个域同时打开时共享pending重新计量正确。原安全GC清理有证明未发布输出后，原flush清空剩余主域pending，再重建另一域前台事务成功，输出完整当前引用清单，父进程核对保留原Base哈希和当前文件集合。普通无环境模式两窗口真实暂停/释放/提交，另一域显式取消不送WAL，无NoOp。先普通控制和两新kill点，因共用原发布验证函数再复核受影响旧flush/rewrite/reclaim/GC八点；不重复其他创建/放弃矩阵、GiB/持续负载/全CBO。源码/输入/产物冻结且无并行构建/测试，进程窗口单次超时不超过60秒，不冒称断电或重启后保留内存迟滞状态。

- [x] 2026-12-12 跨域节点硬等待与维护WAL进程退出组合通过：主域pending308字节、另一域146且欲增146，原节点292/584/146使前台真实等待；显式原StageBaseFlush只落地主域162字节RG1，业务Append前和真实Sync后分别暂停，另一域继续至少两轮等待且送写计数保持、节点仍454、Native写额度持有、旧快照值/原RG1 ordinal0保持。父进程读取证明后确认存活并kill/wait，新进程主域收据分别REJECTED/COMMITTED、等待域均REJECTED，两个域同时打开重建共享pending计量正确。原有证明GC清理未发布输出，显式原flush清空主域余债，再重建另一域事务提交成功；父进程核对保留Base哈希及完整当前引用清单，另一域仍pending。普通两暂停/释放/提交与显式取消1项通过，2新进程点及受共享验证器影响的旧flush/rewrite/reclaim/GC八点均PASS，75源码/输入/产物最终纪元冻结不变，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pressure_process_checkpoint.json)。首次恢复后的146!=0是夹具误用max_groups默认1，现显式64，不计生产RED；路径清单沿原Path归一。仅测试/驱动改动，未改生产或自动worker，不能据此宣称自动worker kill/断电或整体T7/T8结束。

## 当前启用生产机制的存储领域组合回归预声明（2026-12-12）

维护准入、新RG几何、自动债务及内存/实际卷磁盘硬治理均已落地并完成各自定向/组合，默认关闭的可选文件数范围仍待用户确认。本次公共提交、Native资源/FS查询及四phase后台入口跨越所有表/schema/类型和事务/回收消费者；旧catalog24创建归属full处于这些后续机制尚未接入、RG默认仍65536的纪元，不能证明当前全消费者组合。现有定向/相邻、1.5GiB长快照和两域持续压力已证明局部机制，但不能替代全部存储消费者。因此本次代码稳定、格式通过后只安排一次当前存储Catch bundle非慢用例+11存储SQL的领域组合回归；列出实际测试清单，已单独通过的两个慢负载用例保留各自生产源码/运行纪元和限制，不因新bundle重链重复。若失败，按根因修复并只跑失败及必要相邻；不自动重跑整域。

先提交当前有界进程控制、fetch并审读远端，若仅CBO变动则正常合并后重建真实主程序/扩展/program闭包，再冻结本次全部存储源码/SQL/runner/依赖产物，独占该build与数据运行上述一次组合。该回归不扩CBO全域、旧26进程全矩阵、GiB/持续负载重复、Linux/sanitizer或未授权分布式；通过只证明当前默认启用机制在Windows的领域组合，不关闭待确认文件数、自动worker组合进程退出或TB/百亿行规模缺口。

本次实际清单已核对：原bundle共385个Catch用例，其中383个非慢用例进入本次领域组合，另加11个存储SQL，共394项；两个[.]慢用例恰为已通过的GiB及两域持续负载，不重复。实际主程序/扩展/program闭包构建成功；fetch后远端仍b958a8d5504，无新代码需要合并。源码基于3bc257dd58e，所有存储生产代码与0e4ba13452d（两个慢负载通过时）逐字一致，运行时只允许当前测试清单及产物，不并行其他构建/测试；一次组合后仅针对失败处理，不自动再跑全量。

- [x] 2026-12-12 当前默认启用生产机制的Windows领域组合检查点完成：唯一一次383非慢Catch+11SQL共394项运行，390通过/4旧夹具失败/0跳过、213秒，168源码/输入/产物冻结不变。两项INSERT布局断言原隐含64MiB RG而当前默认为128MiB，现显式固定原受支持65536行/64MiB测试几何，文件共享/定位/失败回滚原断言保持；目录容量夹具1360/1536MiB普通启动上限不能满足已确认50%恢复线下原Native最低保留，现两处正常启动4096MiB，16MB拒绝/无目录/无泄漏和baseline+44MiB计划保留预算不变。前三项修正后定向3通过，SQL原失败流诊断确认PK已合法转至RG2，原RG1被自动债务rewrite退役；现先无债务证明纯pending自动落地、原PK定位及下一RG2 ordinal0，再UPDATE/DELETE按真实PK所在RG验证当前数据，并继续读旧pending/已落地快照。不关闭/回退自动维护。

最终四失败项与两个相邻后台/只读重开/自动债务控制共6项通过、0跳过、22秒，168项最终纪元冻结不变；与full只差两个夹具源文件及其bundle，其余165项含所有生产源码/SQL/主程序保持。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_combined_checkpoint.json)。保留原full的4失败及各次源码/运行纪元，不宣称原full全绿，不再重跑整个领域；GiB314秒与持续负载127秒证据保留原范围，当前存储生产代码与其0e4ba13452d纪元逐字一致。默认启用机制已完成本Windows组合检查点，文件数范围及其他完整专项/更大规模缺口仍开放，不冒充整体P0/P1结束。

组合检查点远端同步：fetch实际更新至0d8b5553fb3，远端只增改优化器专项文档/证据，src/extension/test/scripts与AGENTS均无变化；审查后正常合并，不因文档合并重建、重跑SQL/领域/进程或慢负载。

## P0审计新发现：列fold与RG不跨文件冲突（2026-12-12，用户已确认纠正方案）

已确认方案明确“RG不跨文件”，原列fold语义则保留RG/ordinal/PK、只吸收选中列的Delta。当前实现沿原列fold逻辑，但把每个更新列页各写一个外置Base：`storage_data.cpp`的write_fold逐页构造BaseSegmentWriter，只声明一个logical column，以page.first_row_ordinal作为文件scope起点；随后BaseEntry.columns只含该列，原PK/未改列仍引用旧文件。至少一个原Base+一个fold页文件同时服务同一RG，多页/多列时可更多，并产生绕过L1目标聚合的小文件。这是当前实现漏掉的新文件硬约束，不能以“迁移原fold”或“以后搬迁再合并”当作已满足。

现有明确反例：`test_delta_transaction.cpp`的“Original column folds retain PK files and rewrites retire sources behind lazy snapshots”要求fold后BaseFiles.size()==2且第一个仍为原文件；“Pure relocation preserves a folded column alongside newer Delta and deleted physical slots”要求fold后2文件，后续显式纯搬迁才变1文件。这些测试在当前领域组合通过，反而证明既有oracle没有验证新硬约束。此前领域/债务检查点只证明其记录的功能、原身份与恢复，不能据此关闭T1/T5/T7的单RG单文件合同。原文件/快照/事务与资源权威保持；本次只读审计和登记，不修改生产或通过测试来锁定错误设计。

建议供确认（尚未批准实施）：

1. 保留原列fold资格、逻辑页/列范围、RG ID/ordinal和PK定位，不改成自动新RG行重写。
2. 一次fold任务把该RG的完整当前Base组装到一个新不可变文件：选中列吸收原snapshot内的Delta，未选中列复制其当前Base内容、保留未吸收Delta；原bitmap为空才走本fold路径，其他分支继续原行rewrite。物理打包共用现有多RG writer/reader与原有界页流，必要时扩展原writer接口，不新建持久层或另一提交协议。
3. 同一原子批切换该RG全部Base引用并退役被替换源/已吸收Delta，旧snapshot仍读旧文件及旧Delta；共享旧文件的其他RG继续有效。一个fold任务独占其输出，不能拼接独立任务，不能跨文件存同一个RG。
4. 工作区、原子批、Native写膨胀和2GiB输出预算不放大；完整RG/目录装不下按原容量错误拒绝，不静默退回跨文件。物理未更新列也需复制，单列更新会增加整RG级读写放大；这项取舍必须由用户确认，不假称与原列级写入成本相同。不能未经确认把列fold载荷塞回新的RocksDB“Base/Delta基准层”以规避。
5. 确认后先补“多逻辑页更新、至少三列、fold完成后恰一个完整Base文件”的真实RED，继续证明未选中列/未吸收新Delta、PK/ordinal、旧快照、共享源RG、原子冲突、WAL UNKNOWN、清理和预算；更新所有要求分文件的旧oracle，及时删除被替换逐页文件路径。只针对受影响范围验证，不机械重复领域/规模。

本待确认项优先级高于可选文件数；已发出的文件数范围问题保持独立，不重复询问。当前不能声称2/3/4/5及整体P0/P1已经完成。

## P1审计新发现：健康L1小文件缺少自动聚合（2026-12-12，用户已确认最小规则）

当前RunFiles只调用StageFragmentedBaseRelocation，该入口先过滤小于fragmentation_min_bytes的文件，再要求dead_bytes>0、至少64MiB且至少50%；零失效范围的健康文件始终跳过。另一个RunL0只发现L0并消费StageDueL0BaseRelocation。原行rewrite和列fold都会输出L1，独立任务不足目标大小的健康L1文件没有后续自动聚合消费者；手工StageBaseRelocation可聚合，但不能据此称生产自动整理已经覆盖。这与方案“独立任务不共用输出，不足目标大小的输出允许存在、后续由文件整理处理”的目标存在缺口。原L1碎片整理已完成的判断仍限于碎片，不撤销其证据。

最小建议供确认：复用已确认L1目标大小（默认1GiB）作为体积触发；同表、同tablet内至少两个各自小于L1目标的健康L1文件，累计物理字节达到该目标后，沿原有界发现、完整RG纯搬迁与原子发布聚合。达到目标的L1不因健康小文件整理被重复选入；不增加层级、不跨tablet、不共享独立任务输出，不吸收Delta/bitmap或改变RG/ordinal/PK，不扩大2GiB输入/输出、1GiB工作区等原预算；旧快照及GC继续原保护。暂不新增L1时间/文件数触发，低流量不足目标尾部允许暂留，避免未经确认套用L0的10分钟规则而反复重写增长尾部。是否接受这条触发规则须用户确认，不能靠将L1假标为L0来复用入口。

确认后扩展原文件发现/选择消费者，补健康L1聚合RED、目标/硬限/预算、部分共享引用、并发Delta保持、旧快照/取消/UNKNOWN/重开证明；只在这个范围施工。此项依赖列fold单RG单文件布局收敛，未确认前不修改生产。

## P0 列fold完整RG单文件检查点（2026-12-12）

用户三项确认后先纠正此P0：原fold仍保留RG/ordinal/PK、页目录及synopsis和Delta吸收语义，沿原CompactionInput按有界批读取完整RG所有列，复用原BaseSegmentWriter输出一个L1文件；删除逐列页创建物理文件路径。引用切换、源退役、pending清理、原表/manifest栅栏、UNKNOWN、pin/GC和预算均沿原生产入口，不新增持久层或提交协议。原超大列页退回行rewrite规则保持；完整RG装不下文件/工作区/输出预算时拒绝，不拆RG。

真实RED在多页三列场景显示同RG3/5文件；并发Delta在原栅栏下应REJECTED，最初夹具错误预期已纠正，不改生产并发语义。最终32项定向/相邻通过、0跳过、16秒；新增用例覆盖普通fold、并发拒绝后重做、后提交Delta、完整三列/两逻辑页、共享源另RG、原PK/ordinal、旧快照及重开。另原自动债务worker1项通过13秒。SQL十一文件与原页工作区共12项初跑11通过/rowgroups.test在后台维护交错下DELETE冲突；原表写版本栅栏保留，将该布局用例UPDATE/DELETE/再INSERT改为一个显式事务，数值/总量断言不变，修正后该SQL及原事务/冲突SQL两项通过4秒。两个原GC断言随完整文件生命周期修正：老快照释放后更早源可回收，已拒绝私有输出允许回收，不能错误断言所有无关对象都不可回收。

55生产/头/测试/运行产物冻结输入前后逐字一致。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_fold_single_file_checkpoint.json)，保留所有失败及各次运行纪元，不合计成领域全绿。远端60d8e83808e仅三个优化器专项文档，无源码/规范/存储交集；正常合并不因此重建或重测。本切片完成，继续健康L1自动聚合及每tablet可选文件数；不重复已定资源边界或已通过GiB/旧进程矩阵。

## 健康L1聚合施工与远端集成（2026-12-12）

fold切片71ee62b7e79已提交，首次push因远端推进被拒绝；审读新远端c381003c744仅CBO memo_search/其测试和专项证据，正常合并a07a626dba8并push成功。它包含生产代码变化，下一真实host/扩展/program闭包重建后验证受其影响的11个存储SQL，不重复与CBO无关的32项fold控制/慢规模。

健康L1先补自动worker控制：同表两tablet的健康L1独立任务输出达到目标才聚合，低于目标、单tablet不足两个、各文件已达到目标均保持；旧快照/行值/PK定位及Native资源释放不变。沿原文件引用与发现元数据扩展按level索引及原有界纯搬迁，避免跨全catalog扫描导致后方tablet饥饿；不建另一个候选权威/线程/资源池，不改变L0年龄规则或给L1新增年龄规则。先运行实际RED再接生产消费者。

## P1 健康L1自动聚合检查点（2026-12-12）

已实现用户确认的最小规则：同表同tablet至少两个各自低于L1目标、无失效范围的健康文件，选中物理总字节达到现有目标才搬迁。沿原BaseReferenceUpdates将原按level文件索引/usage/候选记录扩展到L1，与F引用同批更新；原DiscoveryScan/选择器共用level参数，原RunFiles在碎片整理无输出后消费健康L1候选，按当前文件ID向后续扫，避免全catalog无界发现或后方scope饥饿。原L0年龄规则、四phase调度、完整RG纯搬迁、任务独占输出、Delta/bitmap/PK/ordinal和事务/资源权威保持。选到目标即结束选择，已达到目标或有碎片文件不选；不新增年龄/数量阈值，不为达到目标放大原候选/RG/字节/工作区/原子批预算，预算不能容纳完整候选任务时不强行拆RG或低于触发值合并。旧L1内部产物缺必要level元数据时fail-closed，不自动回填/解释或清库。

初始夹具L0目标高于微型L1目标被原配置校验拒绝，只改测试L0目标112字节；真实RED为达到目标的同tablet健康文件在原worker下8秒仍不聚合。实现后自动worker/L0/碎片/fold相邻6项通过20秒；补齐L1三RG共享输入、原Delta/bitmap保留、组/输入/输出/工作区预算、取消、并发原栅栏拒绝、部分失效文件跳过、旧快照及重开，连同L0选择/回收/compaction及11存储SQL共33项通过、0跳过、30秒。最后冻结57项生产/头/测试/产物，L1保护及原WAL故障22项通过、0跳过、8秒，输入哈希不变。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_l1_aggregation_checkpoint.json)。c381003c744远端CBO集成后实际host/扩展/program闭包已重建，11存储SQL包含在上述33项中，不重复与CBO无关的fold规模/旧进程矩阵。

本切片完成，继续每tablet可选文件数限制；前台软延迟/复制/冷数据层仍按原决定后置。最终公共引用元数据与可选治理全部稳定后再按实际影响预声明必要领域组合，不每切片重复整域。

## 每tablet可选文件数施工（2026-12-12）

L1切片3b99902aa39已提交push。先补真实文件准入RED：单文件多RG只计一次、两个tablet独立、硬线拒绝新增Base但小批pending及维护继续；表覆盖5文件上限、完整纯搬迁后老快照占用保留、逐步GC至4仍拒绝/降至3恢复（60%）。生产实现沿原I创建登记及安全删除的Native原子批增减每tablet物理拥有计数，I→F及退役不减，安全删除成功并同步命名空间后才减；不以live引用数代替物理文件数，不新增WAL或资源池。计数元数据需覆盖默认关闭期间，旧无计数格式内部产物fail-closed、不自动猜测/回填。沿原共享宿主治理计费运行时迟滞，原有前台私有Base资源拒绝路径明确报错，避免持有自身输出等配额；普通pending提交不受文件数直接拒绝，必要维护保留原绝对空间及资源检查。软80%仅用于后台文件整理优先，不增加前台软延迟。

## 三项纠正稳定后的必要一次领域组合预声明（2026-12-12）

当前fold单RG单文件、健康L1聚合、每tablet可选文件数均已实现并经过定向/相邻；最新文件数/生命周期/WAL/后台/配置SQL29项通过26秒，前轮文件数及L1/pending/回收20项通过20秒。文件数新增I登记同批计数、原安全删除同批减计数和格式标记，L1扩展所有F引用的按level元数据，影响创建/打开/提交/回收与四phase后台，明确超过存储领域10%。旧组合纪元没有这些元数据和治理，不能替代当前全消费者验证；定向也未覆盖所有catalog/类型/统计/准备批精确容量夹具。因此三项代码稳定、格式/真实host闭包通过后，仅一次当前Rocks Catch bundle非慢用例+11存储SQL组合，显式列清单、排除已单独验证的GiB和两域持续负载；冻结全部存储源码/头/测试/SQL/runner/实际运行产物，不并行构建或其他测试。失败只按根因修复及必要相邻，不自动重复整域。不扩全CBO/Linux/sanitizer/旧26进程矩阵。

另因I与安全清理批新增同域计数，复用原进程驱动定向六个实际kill点：登记Append前/Sync后、物理删除前/后及GC Native WAL前/后，核对原收据、文件保留与安全重试，恢复中的真实GC会消费计数减量；不把普通内进程故障冒充kill或断电。没有新的WAL/日志/副本实现。代码结构复核明确：文件数软80%只给原worker额外有界文件整理轮次、原四phase仍轮流进展；硬100%只拒绝新增私有Base，pending可提交，必要维护仍按原空间/Native预算；恢复60%与原pending共用既有宿主元数据计费，不新增池。计数降零删除计数键并释放scope迟滞，避免新历史泄漏。

当前一次组合结果：400项中399通过/1失败/0跳过、253秒，143冻结输入前后一致。失败是旧Shared Base测试直接用BaseSegmentWriter和原生安装批制造共享F，绕过生产I创建登记，少计了手工新文件；两个原源被GC后物理计数已归零，DROP最后共享文件时触发正确的计数下溢拒绝。修正仅测试手工安装批同批补一次物理拥有计数，并新增两源回收后计1、最终DROP为0/重写为2的精确断言；生产不放宽下溢或删除校验，不把此次FAIL记作通过。随后只跑该失败及共享/文件数/回收必要相邻，不重复400项组合。

共享夹具新增精确断言继续校正：原有界预览回滚及并发拒绝分支各有一个已登记I，原协议在本进程仍UNKNOWN，不能凭payload析构删除便释放计数；因此这两分支结束时是2个有效文件+1个未获安全证明I，共3。新增重开后原收据确认为REJECTED、原Reclaim恰清1个I、计数归2的断言。上一轮相邻19通过/该新增计数断言失败（两个分支），不改生产UNKNOWN/收据或放宽计数。普通退役为2、DROP为0保持精确验证。

## P1 每tablet可选物理文件数检查点（2026-12-12）

已实现确认的80/100/60和默认关闭、节点默认/表覆盖。原I创建登记同一Native原子批增加一次物理拥有计数；同文件多RG不重复计，I→F和退役不减，原安全删除/命名空间同步后清理批才减，保留旧快照/UNKNOWN和原回收权威。普通新增私有Base沿原错误路径拒绝，pending小批仍可提交；必要维护沿原空间/Native预算继续。80%只插入原worker的有界文件整理轮次，原四phase仍轮转，不做前台软延迟；运行时迟滞共用原宿主元数据计费，归零删除计数键并释放scope状态。默认关闭期间仍正确维护计数，新内部格式有明确标记，旧/未知格式拒绝打开且原文件保留，不猜测/回填/清库。

20项定向/相邻、29项生命周期/WAL/后台/配置SQL通过，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_file_count_checkpoint.json)。必要一次当前领域组合389非慢C+++11SQL：399通过/1旧手工共享安装夹具失败/0跳过、253秒，143冻结输入不变。夹具同批补手工拥有计数；邻域19通过/新增精确断言忘记UNKNOWN登记输出1失败，校正为预览/冲突分支当前3、重开后安全回收1再归2，最终原失败项全部分支通过1秒。只有该测试源和bundle与full不同，其他141输入含全部已冻结生产和SQL保持；未重新跑整域，不宣称原full400项全绿。原实际创建登记Append前/Sync后、物理GC删除前/后及清理WAL前/后6个真实进程kill/wait/恢复全部PASS，驱动实际exit0，最终143输入前后一致。PE导入表核对主程序和Rocks扩展不依赖src/duckdb.dll，主运行二进制已冻结。

三项审计生产纠正及2/3/4/5现已完成当前Windows功能检查点；整体专项还须推进第6项的长期/更大规模、持续超维护吞吐及最终资源/恢复综合验收。此前GiB/两域持续负载/进程矩阵保持各自范围，不因新提交重链机械重复。没有新的待用户确认设计，不重新处理已确定资源边界；继续任务。

最终同步遇远端并发推进：审读df475546619含428dad29745的原生函数统计元数据接口调整及其CBO测试/证据，无存储或规范交集；正常合并后重建实际host/扩展/program依赖闭包，仅验证受统计/规划消费者影响的11存储SQL。存储生产源码保持2b24264ae34，不因该外域整合重跑400项、GiB或6进程。

远端df475546619正常合并497dda39183后，真实Windows host/扩展/测试/program闭包构建exit0；11存储SQL通过、0跳过、9秒，存储源码/测试/SQL与文件数最终纪元逐字保持，整合运行输入哈希前后一致，见同一文件数证据remote_integration。不因外域统计接口重链重复存储领域/慢规模/6进程检查点，当前三项生产纠正已可review并推送，剩余第6项继续。

## T7/T8 维护容量拒绝后的重复进展控制（2026-12-12）

上一轮三项纠正与集成5d90aded15e已push且树干净，当前无构建/测试存活。本轮不重复400项或旧进程矩阵，针对资源失败路径检查：完整列fold在创建writer后才检查所有列的批工作区，若资格/单列检查成功但完整RG读不进现有预算，可能已经登记I并消耗文件配额；原UNKNOWN/回收语义下重复尝试不能凭析构便清I。先用原public StorageDomain/StageCompaction与已有64MiB可选任务工作区构造32列、单行约3MiB逻辑值的控制，真实flush得到不可变Base、只更新一列；连续4次容量拒绝应无新I计数/Native登记写入、源/Delta不变，随后原默认预算仍能完成原身份fold。该测试不改变生产工作区/默认/身份/事务/收据，也不新增钩子或另一个恢复路径。先实际RED定位，确认后才修原路径，超限继续明确拒绝；验证相邻预算/取消/共享源/UNKNOWN，只有真实影响才扩范围。

该故障已真实复现：首轮64MiB容量拒绝后受管理文件1→2；原UNKNOWN保守持有导致重复任务可能持续积累I。将最小完整列工作区检查移到writer创建前后，首/后逻辑页及原fold/页工作区/流式相邻4项通过2秒。进一步增加一个原逻辑页4097行、Delta位于第二个4096行范围且值增长512KiB的控制，发现仅检查各逻辑页首行仍会漏掉后续Delta范围，同样真实RED为1→2。最终按原逻辑页与原Delta范围交集逐个验证至少一行可进预算，再创建输出；保持实际copy自适应批、原预算/异常/取消、身份和UNKNOWN不变，不删除已登记未知对象。测试同时覆盖首逻辑页、后续逻辑页和同页后续Delta范围，均要求4次拒绝不新增登记/配额，之后原默认预算仍可完成fold。

- [x] 2026-12-12 T7/T8 fold容量拒绝重复进展检查点通过：生产仅新增11行，在writer创建前复用原PageWorkspace验证每个原逻辑页/Delta范围至少一行能进现有预算；实际copy仍按原自适应批推进。未改默认/预算、RG/ordinal/PK、事务或UNKNOWN/安全回收合同，未删除已登记未知对象。首页、后续逻辑页、单逻辑页4097行内第二Delta范围512KiB增长三场景各4次拒绝，文件配额不增、无Native登记写入、旧Base及Delta保持，随后原默认预算成功完成单文件fold且旧快照可读。最初首场景及页首单点中间方案的后范围均真实RED（计数1→2），最终定向/compaction/共享源/页流/原WAL与11SQL共40项通过、0跳过、19秒，149源码/头/测试/SQL/运行输入冻结前后不变。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_fold_capacity_retry_checkpoint.json)。本次是失败前置进展保证，不冒称长期过载/物理RSS/断电验收；未变的400项组合、GiB、旧进程矩阵及全CBO不重复。

## T7 文件数/卷磁盘/宿主内存三条件联合控制（2026-12-12）

上一轮容量拒绝修复cdba3fb691a已push，当前无构建/测试存活。本轮复用原ControlledDiskFileSystem、NativeResources、BaseMaintenance、宿主StorageReservation及已有线程停止/等待夹具，threads=1/async=0。真实5个L0文件与max_files=5，旧快照保留；卷可用9%并把原宿主预算使用率提升至90%，原后台仍须沿绝对空间/按需资源证明将5个L0纯搬迁为一个L1（物理计数6，旧5个未退役删除，RG/PK位置不变）。随后基于最新快照准备一个小批pending提交，三轮真实等待且无前台WAL；先恢复磁盘25%仍须被内存硬线阻塞。正常分支释放内存后pending允许提交并由原worker落地，即使文件数仍硬；取消分支原stop必须在WAL前退出。最终释放旧快照，原GC回收5个旧文件、计数归正常1/2，重开原值/新行与Native额度释放正确。先让后台发布完成再准备前台，避免把原表写版本冲突误当压力错误；不改变生产冲突协议。

此控制只证明不同准入条件适用范围及组合恢复/取消、维护进展，不代替长期过载、真实磁盘耗尽或物理RSS验收。只新增测试，先本用例再按暴露缺陷决定相邻；生产未变时不重复400项、GiB/两域长负载或进程矩阵，不新增生产钩子/线程/资源池/阈值。

首次三条件控制的正常/取消分支均已通过压力等待、后台L0纯搬迁、恢复/取消及旧快照保护，失败仅在释放旧快照后假定单次Reclaim必扫全部5个R。原后台Reclaim(1)已合法把持久域游标推进到中途，单次分别只返回2/4个；原协议要求续扫到EOF再回绕，现用最多3次、每次64候选累计恰5个并核对最终物理计数，不改生产游标或放大单次预算。此次夹具失败不记生产RED。

- [x] 2026-12-12 T7文件数/卷磁盘/宿主内存三条件联合功能检查点通过：真实5个L0文件，max_files=5、旧快照保留、卷9%与原宿主90%压力时，原零async后台仍把5个L0纯搬迁成1个L1，物理拥有计数6、RG/ordinal/PK保持。基于最新快照的小批pending提交真实等待且无WAL；先恢复卷25%仍被内存阻塞。正常分支释放内存后即使文件数仍硬也可提交pending并由原worker落地，计数7；取消分支明确INTERRUPT且无前台WAL，计数6。释放旧快照后最多3次原有界GC累计恰删5文件，计数正常2/取消1；重开逐一读取原5个RG完整行值以及新增60/不存在，pending归零，最后真实owner关闭后Native活动merge/iterator/写额度及node pending全归零。最终1个Catch用例两分支、0失败/跳过、10秒，149源码/头/测试/SQL/运行产物冻结不变，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_file_disk_memory_checkpoint.json)。只新增测试；原单次GC游标夹具错误保留，生产不改。专项方案正文同步已有前台软减速后置与文件数硬线适用范围，不新增设计。此证据只关闭三条件联合功能/取消/维护进展缺口；长期过载、物理RSS和更大规模仍按第6项保留，不机械重跑旧组合/规模/进程矩阵。

远端61dd36cdc59含CBO Memo组属性生命周期实现、公共头及其证据，无存储生产/测试或规范交集；正常合并62fa3318ac6后真实host/扩展/测试/program闭包构建exit0，受规划器影响的11存储SQL通过、0跳过、9秒，149运行输入冻结前后不变，详见同一联合证据remote_integration。此前三条件功能证据保持其原纪元，不因外域重链重复慢规模或进程矩阵；继续第6项综合资源/规模收口。

## T8 实际进程内存与GiB历史空间测量（2026-12-12，施工）

此前GiB检查点只测原宿主记账及Native预留，不能支持物理内存结论。本轮不改生产/测试/资源默认，复用原1,572,864行、192批、约1.5GiB Base、长快照/纯搬迁/单RG重写/有界GC/重开的一个慢用例，唯一必要重跑理由是补此前缺失的实际进程内存观测。使用一次性本地诊断脚本包裹原runner，通过Windows原生Toolhelp父子关系确认真实duckdb.exe PID/映像路径，每0.5秒读取GetProcessMemoryInfo工作集、进程累计峰值、私有提交字节及累计峰值；同步保存原用例阶段proof，区分运行器/实际数据库子进程及预算记账。枚举/计数API已在当前进程自检通过，无安装依赖。原runner单worker/600秒，独占构建/测试，冻结149项源码/头/SQL/运行产物；保存原始阶段与内存时间序列，不新增生产钩子或任意RSS通过阈值，不宣称预算即RSS、不用进程结束归零代替owner释放证据。保留原逐行数据/旧快照/文件GC/重开与Native释放断言，旧领域/进程/两域压力不重复；运行前D卷可用约612GiB，未执行真实磁盘填满。

- [x] 2026-12-12 T8 GiB实际进程内存/历史空间检查点通过：原慢用例未改，1项通过、0跳过、321秒；149冻结源码/头/测试/SQL/产物前后不变。确认真实数据库PID423888及当前构建映像，554次采样，要求0.5秒间隔、实际最大间隔0.649秒。Windows累计工作集峰值233193472字节（约222.4MiB），当前工作集离散采样峰值223318016；私有提交离散采样峰值219443200、OS累计私有提交峰值226877440字节（约216.4MiB）。这些是整个host/test进程观测，不是预算硬RSS合同；原宿主记账峰值1465885651和Native预留峰值1494794756字节单列。1572864行全部落地5文件1630138352字节，纯搬迁后旧快照保留时7文件3260276368字节，其中5个完整退役文件；单RG重写/释放快照/原Reclaim(1)后3有效文件1763858314字节、完整退役文件0，目录文件数/字节与F精确一致，仍有共享文件内局部无效RG字节。全量原生向量逐行payload/唯一性/PK、旧pending/Base快照、单RG吸收Delta/bitmap、重开及owner关闭后Native/宿主workspace归零全部通过；一次原事务REJECTED重建后继续，0 Native拒绝、无UNKNOWN。见[证据与原始压缩采样](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_physical_memory_checkpoint.json)。

复用检查补充：已有scripts/ci/run_tests.py的Windows RSS getter和50毫秒峰值摘要（acceptance/windows_rss.json）可提供现驻留工作集；本次一次性外置诊断补其缺少的按原proof阶段对齐、私有提交/OS累计峰值及实际PID映像证明，仍运行原runner，不写产品采样/资源框架、不安装依赖。短暂reopened阶段可能落在两次外采样之间，其正确性由原测试断言证明，不能声称每阶段有精确同步RSS。实际进程内存观测缺口已在本GiB范围关闭；更长期超维护吞吐、默认节点容量/更大规模及整体专项验收继续，不能把一个约五分钟用例改称长期/TB完成。

## T7 两域持续过载八阶段扩展（2026-12-12，施工）

原两域六tablet用例只验证每writer96批、约48MiB新增值和4次以上重复等待；不足以证明较后阶段仍反复背压并推进。本轮复用该唯一夹具，增加测试专用DUCKDB_ROCKS_OVERLOAD_LONG=1选择每writer768批（共1536事务/1572864新增行/384MiB用户值），默认原96批不变；原水位4/8/2MiB节点与2/4/1MiB tablet、共享8MiB/s IO、1线程/零async、原生产RG/Base/调度保持。八个96批阶段各须有真实Commit循环至少4次检查（即至少3次等待），并完整推进两域；主监控保存各阶段pending/宿主记账离散峰值及进展时间。继续原磁盘9%/内存90%先后恢复、旧pending快照、尾部自动归零、重开逐行payload/唯一性/tablet归属和最后Native/宿主释放断言，不新增产品队列/资源/事务权威。仅扩现有测试，无生产变更；先短模式核对扩展夹具，再长模式，只有暴露生产故障才扩相邻。

长模式摄入观察上限720秒，原30秒落地年龄另加30秒有界尾部，runner960秒且单worker；实际进程/句柄确认存活后续等，不因观测超时重启。复用已有runner --track-rss-memory 0（50毫秒驻留采样），不另造监控工具；冻结当前149输入及runner源码，独占构建/测试。此为八阶段/数分钟持续压力控制，仍不冒称TB/百亿行、默认8GiB节点容量或真实磁盘耗尽。无需重跑无影响的400项、GiB和旧进程矩阵。

- [x] 2026-12-12 T7两域六tablet八阶段持续过载检查点通过：复用原唯一慢夹具，短96批/writer模式1项通过、0跳过、127秒，42次持续等待、RSS摘要147MiB；长768批/writer模式1项通过、0跳过、634秒，1536事务、1572864新增行/384MiB用户值。八个96批/writer阶段持续等待次数分别42/41/47/44/44/48/42/48，共356次，两writer每阶段均实际等待且全部完成；摄入543401毫秒，后段继续进展。共享pending离散峰值8244600字节（约7.86MiB）且全过程监控低于测试8MiB硬线；原宿主记账阶段峰值约1.428—1.429GB，原runner 50毫秒RSS采样摘要峰值169MiB（整个host/test进程、取整，不能与预算等同）。302次原表版本REJECTED重建后进展，无UNKNOWN重试；磁盘/内存组合阻塞与分步恢复、自动清空pending、旧pending快照、重开逐行值/唯一性/精确总量/六tablet归属及最后Native/宿主workspace释放全部通过。见[证据及原始阶段CSV/日志](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_multidomain_overload_epochs_checkpoint.json)。

两次运行149冻结输入前后保持。首次格式dry-run报一处epoch选择器对齐，PowerShell后续仍启动long；运行中没有修改源/产物，终态后仅修该空白，逐字移除空白对照相同，最终变更行格式通过、实际bundle/repository重建exit0。仅该测试源与bundle哈希不同，其他147输入保持，不为纯格式重跑634秒体。本轮无生产/预算/身份/调度更改，不冒充默认8GiB节点容量、小时/天级或TB收口，不重复400项/GiB/旧进程矩阵。

远端9b606cb3aab含214ee48f2b6的CBO统计源注册原子发布及其证据，审读仅statistics_provider公共头/实现，无存储/规范交集；正常合并198080ef2e3。真实host/扩展/测试/program闭包构建exit0，受影响11存储SQL通过、0跳过、9秒，151输入（含两CBO源码）冻结前后不变，见同一八阶段证据remote_integration。短/长压力证据维持其原运行纪元；不为外域重链重复634秒体或GiB/旧进程/领域组合。两域八阶段持续背压与实际RSS现有具体证据，整体更大容量/规模收口仍保持原范围。

## 健康L1小RG计数上限审计（2026-12-12，施工）

前述规模及八阶段检查点通过后，只读核对发现原RunFiles将任务max_groups固定64；健康L1要求选中完整文件累计达到目标，若需超过64RG，可能一直返回无输出，不能把总体已有目标字节当作选中任务已达标。先复用原Native/StorageDomain/FlushBase/StageBaseRelocation/worker与Catch夹具做缩比诊断：同表同tablet256个单行1KiB值RG，原路径制造8个健康L1文件、各含32RG，总量超过测试256KiB目标而单文件低于目标；当前worker5秒内应有输出作为期望，另一分支仅显式将已有CompactionOptions.max_groups设256（其余2GiB输入/输出、1GiB workspace、128MiB批、64发现等不变）作可行性对照，验证全部RG/PK/ordinal和值。测试只临时追加隐藏诊断，不修改生产；若默认worker确实失败而显式计数对照通过，保存原始FAIL/对照和诊断源后移除临时失败用例、恢复原bundle，登记未决预算边界并先请用户确认，不擅自提高已确认计数预算或降低L1触发目标。不是扩整域/慢规模，原运行输入冻结，不并行构建/测试。

第一组真实worker无输出/显式max_groups256可行已复现：8×32RG健康文件共358272字节，worker5秒后仍8文件；显式选192RG、按原预算输入1459914字节、输出后4文件，256行定位/值正确。首轮夹具单批256行按原整批规则仅得到1RG，已改256个单行事务，不算生产RED；最初诊断构建const string不能传FileSystem::Write，只修诊断mutable缓冲。另发现max_groups_examined同时作为文件候选轮次与单文件物理RG检查上限，第二组保持256总RG但2文件各128RG，两分支均max_groups256，比较原检查64与显式检查256，原字节/工作区/原子批/发布不变；先明确关联边界再形成一次完整确认建议。

## 新待确认：L1/文件整理RG计数预算（2026-12-12，P1优先于继续扩规模）

两组已实测，不是推测：[原始失败、显式对照及诊断源](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_l1_group_capacity_audit.json)。第一组8个各32RG的健康L1共358272字节、目标256KiB，原worker5秒后仍8个有效文件；max_groups仅显式设256即选192RG、按原字节/工作区/批预算成功，文件8→4，256个PK/ordinal和值保持。第二组2个各128RG健康文件共357600字节，即使max_groups=256，原max_groups_examined=64仍在StageDueBaseRelocation报Base fragmentation group budget exceeded；仅显式把检查上限设256便成功选择全部256RG、原输入5876462字节，逐行/定位正确。第一组不是整体任务装不下原字节预算，第二组说明不能只提高选择数量而继续用64检查单个多RG文件。

原因：RunFiles固定max_groups64；完整文件选择受到该RG数限制，凑不够目标便返回无输出。另max_groups_examined同时用于候选文件轮次、单文件物理RG遍历和StatsOptions检查，混合了不同计数维度。候选发现64可继续保持有界，但单文件128RG已由原公开维护入口合法生成，不能把它误当64个候选文件。本问题不涉及Native资源复用选型，原资源/事务权威不重开讨论。

建议（待用户确认，不是已改设计）：只对Base文件整理/L1消费者分开任务RG选择、单文件物理RG检查与候选文件发现。前两项采用既有节点配置归属下可配置的计数硬上限，建议默认4096；原候选文件64及游标续扫保持，L0任务128、落地/债务等原计数策略不随此扩大。4096只是额外计数保险，不保证自动接纳；2GiB输入/输出、1GiB工作区、128MiB原子批、原元数据/目录/Native预算及stop检查逐项保持，仍须整个任务实际可容纳。1GiB目标下该计数可覆盖平均物理RG至少256KiB的任务，计数选择预留约0.5MiB仍计入同一工作区；其他预算不够继续明确拒绝/有界跳过。仍同表同tablet、完整RG、目标大小触发、任务独占输出，不拆RG、不降低触发目标、不吸收原纯搬迁不该吸收的Delta/bitmap或改变身份。

需要确认的依据是此前已确认段落明确“不为达到目标放大原候选/RG/字节/工作区/原子批预算”，以及用户“禁止擅自更改设计”；本建议调整其中RG计数边界，不能以测试可行便自行扩大。确认前不改生产。临时隐藏失败诊断已移除，原test_native_resources.cpp逐字恢复并重建bundle/repository exit0；原L1后台/预算/事务保护2项通过、0跳过、9秒，151冻结输入保持。诊断FAIL与成功对照保留原运行纪元，不写成整体全绿，既有规模/压力证据亦不因此作废。本轮只保存审计/待办，不重复整域/GiB/进程矩阵。

## 独立推进：自动Base/bitmap flush/真实WBM联合进展（2026-12-12，施工）

L1计数调整等待用户，不先实施。要求/证据核对发现原lease占用自动Base进展与原生WBM阻塞探针分别通过，仍不能合称自动后台端到端WBM组合通过。本轮复用原WalFault的PAUSE_AFTER_DURABLE_SYNC与原ObservedMerge观察器（提取为仅两个测试消费者共享的小头，不建新框架/生产钩子）：同一Native资源、WBM、单flush线程与单bitmap lane，真实bitmap Merge+1MiB payload后Flush进入原回调并等待已占用lease；先以原显式FlushBase预热对象ID号段，再让自动Baseworker在新I登记WAL同步后暂停，随后仅降低共享WBM运行水位，再释放原暂停，让后续真实Native写进入IsStallActive且保留写准入/pending。只释放bitmap lease，保持低WBM阈值，要求原flush与自动Base发布均进展；旧pending/Base、PK/ordinal/值、bitmap精确值、重开及活动额度归零验证。单query线程/零async、原所有生产默认/预算不变。退出守卫总先释放暂停/lane/恢复测试WBM再join/注销，断言放在恢复后，避免失败夹具自锁。只改测试，先本控制和共享观察器原探针，再按暴露缺陷扩相邻；不重复400项/GiB/八阶段或旧进程矩阵。

- [x] 2026-12-12 自动Base/bitmap flush/真实WBM联合进展检查点通过：测试host单线程/零async、原单Native flush线程与单bitmap lane，共享同一Native/WBM/Env；辅助真实RocksDB用原bitmap codec/operator制造回调flush等待，生产StorageDomain仍走原自动worker。原显式FlushBase预热号段后，在新后台WAL同步暂停，再只降低同WBM运行阈值并释放暂停；实际IsStallActive、正Native写准入、pending保持和bitmap flush未完成连续三次25毫秒观测成立，Base不占bitmap lease。仅释放bitmap lease，保持低WBM阈值，真实flush与自动pending→Base发布均完成；原bitmap精确2位、PK/ordinal/value10、旧pending快照、重开pending0及active merge/iterator/write额度0通过。最终本控制/原原生探针/自动lane、发现、UNKNOWN、关闭相邻共6项通过、0跳过、15秒。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_wbm_progress_checkpoint.json)。这是自动Base资源链与原生bitmap flush组合，不冒称SQL DELETE全链或容量性能证据。

最初两项控制已通过，但第一同步可能是ID号段预留且未连续观测；最终夹具用原落地入口预热并加三轮观测，无生产修复或产品RED。152测试运行输入冻结；末次格式检查发现最后一行超出之前格式范围，终态后仅空白换行、移除空白序列逐字相同，实际bundle/repository重建exit0，其他150输入保持，不为纯格式重跑测试体。观察器从原探针提取为仅两个测试消费者共享小头，原WalFault控制不改，未新增产品钩子、池、线程、WAL或扩大任何生产预算；未重复400项/GiB/634秒/旧进程矩阵。

## 当前2/3/4/5要求—实现—证据核对（2026-12-12）

[逐项核对及原报告日志哈希](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_2345_requirements_audit.json)对应当前源码入口和既有运行命令，属于证据清点，不冒充新一次全领域通过。

| 项目 | 已有具体证据 | 尚未证明/下一步 |
| --- | --- | --- |
| 2 新RG默认及原持久几何 | 默认524288行/128MiB、原head保留、整输入批/原bitmap与Delta范围；28项原控制、完整RG与列fold容量/原身份、GiB重开与实际工作集记录 | 百亿/TB或默认节点8GiB待落地容量不能由GiB证明；不再重复切常量或原默认控制 |
| 3 自动Delta/bitmap债务 | RunDebt原索引64发现续扫/逐tablet冻结上界、原StageNextCompaction；最终27项与fold单文件/原WAL、容量拒绝进展记录 | 最新634秒是INSERT/pending负载，不能改称持续Delta/bitmap债务吞吐比较；S7须按最终行为收口 |
| 4 pending/内存联合治理 | 原tablet/node原子准入、70/90/50/WAL前复核/self-wait/cancel；5项控制/58相邻、三条件与八阶段356次等待、进程恢复及本轮真实WBM链 | 测试8MiB硬线不是生产默认8GiB容量证明；前台软延迟是用户后置，不是本轮遗漏实现 |
| 5 实际卷/可选物理文件数 | 20/10/25及未知容量拒绝、80/100/60物理拥有计数、I/退役/UNKNOWN/安全GC；原磁盘65通过/1失败后3项修正控制、文件数399/1后修正及6实际进程窗、联合压力与物理空间回收 | L1计数边界已随后获用户确认并完成定向验证，见文末检查点；更大容量及同口径文件/元数据/写放大/查询更新成本比较仍开放 |

本次清理方案正文三条过时描述：已确定配置不再写成待明确；维护输入128MiB旧值改为已确认2GiB，原输出/工作区/原子批不变；大小批128MiB选择边界引用既定规则。既有FAIL与历史检查点原样保留，不合并计数或把辅助资源链、实际驻留、预算预留混为同一结论。本核对后的L1计数调整已获用户确认并完成定向验证，见文末；其余独立WBM验证已完成。后续S7按最终L1行为集中安排，避免因布局变化重复。资源复用、前台软延迟、replication及两层Base既定决定均不重开。

最终正常同步远端5eb8c6112a4（bda6033a71a的CBO统计依赖/快照来源校验，七个CBO源码/公共头，无存储或AGENTS交集），合并368b3c8a687后实际host/扩展/测试/program闭包构建exit0；受影响11存储SQL通过、0跳过、9秒，157输入冻结前后不变。见本WBM证据remote_integration；2/3/4/5审计引用哈希同步更新，源入口不变。六项WBM/后台/UNKNOWN/关闭证据保留前一运行纪元，不因外域重链重复；L1计数新预算仍待确认、生产未调整。

## 已确认并实现：文件整理RG计数预算分离（2026-12-12）

用户明确同意：只在Base文件整理/L1消费路径分离任务选择RG数、单文件物理RG检查数与候选文件发现数。前两项节点级可配置、默认4096；候选发现64及游标续扫、原2GiB输入/输出、1GiB工作区、128MiB原子批、元数据/目录/Native/IO预算保持。L0任务128、pending落地64、债务任务1及其原发现策略不扩大。此前“不为目标放大RG预算”规则仅在本确认范围内更新，其余边界继续生效。

复用审计：既有rocksdb_base_policy是GLOBAL节点MAP配置，base_policy_options.hpp是表级持久字段表；只扩展前者的节点专属键，不改变表级presence mask或持久格式。CompactionOptions新增可选max_file_groups_examined，未设置时沿用原max_groups_examined，保持原调用者行为；RunFiles每次任务读取并固定两项节点有效值。复用原选择、纯搬迁、发布、收据、快照和回收链，不新增资源权威或调度器，不改变RG/ordinal/PK/Delta/bitmap语义。

| 节点专属键 | 默认 | 含义 |
| --- | --- | --- |
| base_maintenance_max_groups | 4096 | 文件整理任务选择RG数硬上限 |
| base_maintenance_max_file_groups | 4096 | 单源文件物理RG检查数硬上限 |

沿用 `SET GLOBAL rocksdb_base_policy = MAP {...}`，两项合法值1..UINT32_MAX；0、溢出、NULL、大小写重复键和SESSION设置拒绝。MAP保持原替换语义，省略项和RESET恢复默认；已有附件后续RunFiles任务读取同一节点权威。两项不提供表级覆盖，不参与查询计划，不写已发布文件格式。回退可将两项显式设64；候选发现64及原资源预算一直保持。

实施验证先后：原两组32RG/128RG源文件布局转为自动worker回归，原代码均在changed()断言失败；实现配置和检查维度分离后，验证独立选择/检查拒绝、配置作用域/RESET、候选发现、原字节预算、原身份/旧快照和相邻L1/L0/碎片/UNKNOWN/关闭保护。未重复全存储、GiB、634秒或进程故障矩阵。

4096RG容量控制使用64源文件×64RG。实测原SnapshotCore独立4MiB元数据预算先于4096计数触顶：RowGroup对原RG/manifest/目录缓存逐项计费，不能因1GiB任务工作区有余量就绕过该子预算。公共RowGroup逐项加载在64<loaded<4096时复现同一拒绝；显式选择/检查4096的StageDueBaseRelocation也拒绝，原引用、PK/ordinal和值保持。逐行oracle每64RG重取快照，保持自身元数据有界。自动成功正控制是256RG的两组布局，不宣称4096RG自动完成；4096只是计数上限，实际任务仍须满足全部原预算。MiB单行RG夹具不证明默认1GiB目标、默认节点8GiB待落地容量或TB规模。

夹具与诊断历史保留：首批12相邻通过/新用例失败，32RG布局已通过；128RG恢复默认后需要原发现游标回绕，原5秒断言过短，改为20秒测试观察窗口，不改生产调度。4096RG最初一次性落地超过原准备预算，改为64RG批次；表策略整体替换时须重带l0_target112，保持小L1目标合法。其后任务及一次性逐行oracle的Storage resource budget exceeded定位为原4MiB快照子预算，以独立加载控制证实后作为明确预算拒绝用例。此前FAIL日志原样保留，未扩大生产预算。

检查点：[实现、原RED/诊断及最终原始日志](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_l1_group_budget_checkpoint.json)。终态新用例1项通过、0跳过、28秒，含两组自动正控制、四个独立限制分支和4096RG元数据拒绝控制；前一相邻批次12通过/新用例失败，55秒，此后生产完全未改，仅修正扩展本新测试。152冻结输入终态保持；与相邻批次相比仅测试cpp及bundle变化，不合计成新一次13项或全领域全绿。实际host/扩展/test/program闭包构建exit0，Ninja真实对象依赖含node_base_policy.hpp/compaction.hpp；changed-hunk格式dry-run与diff检查通过。按用户不启子代理要求，本切片由作者独立复核计数消费者、表持久mask、所有原预算和游标行为。

正常审查并合入远端9b80d010d1c，生产交集仅CBO统计身份校验（search_engine.cpp），另有对应CBO测试/文档，无存储或AGENTS交集；合并e81a2df90b1后实际host/扩展/test/program闭包构建exit0，11存储SQL通过、0跳过、12秒，154输入冻结不变。原28秒计数用例保留前一运行纪元，不为外域重链机械重跑。L1计数不再待用户确认；下一步集中S7同口径文件/元数据/写放大/查询更新/资源对照，原GiB/634秒/进程矩阵保留，不重复施工或重开已确认边界。

## S7同口径Base布局/维护成本取证（2026-12-12，施工）

复用test_base_scale.cpp、原test bundle/runner、StorageDomain原公开落地/fold/rewrite/读/回收入口与原Native owner；小型LocalFileSystem计数器沿用test_wal_faults现有Write/Read覆盖模式，只统计成功Base读写请求，不冒称设备IO。测试内部短暂重开原DomainCore有界迭代原Rocks键值，统计记录数与编码键值字节，不把GetStats.input_bytes重复读取量冒称存储量。无需新产品钩子、配置、池或调度。

单一隐藏定向用例rocks_base_layout_comparison：相同2097152行、64字节VARCHAR、8192行提交、默认524288行/128MiB RG几何，两个独立目录依次比较每RG显式独立落地与四RG一次打包落地，压缩均关闭、单host线程/零async、同原Native默认预算。原自动后台另有已验证证据，本例显式维护用于固定比较窗口，不宣称自动吞吐。记录初始文件/实际字节、原Rocks记录/编码字节，预热扫描及重复扫描的Base请求/字节和payload/codec工作、UPDATE+DELETE后的扫描、完整RG列fold、单RG新RG重写、原快照持有和释放后的回收及共享文件失效区间。

原2GiB输入/输出、1GiB工作区、128MiB原子批、4MiB元数据/页及Native/IO限制均保持。资源报告区分宿主阶段占用/Native预留峰值与runner真实RSS。墙钟只留诊断值，本轮主张基于精确文件/字节/工作计数，不按未经ABBA的时间差宣布性能收益。Base写字节不包含Rocks WAL/SST或设备写放大；API扫描/更新成本也不冒充完整SQL端到端吞吐。初步量级约两份各144MiB用户数据，单用例600秒有界；不重复旧GiB/634秒/进程矩阵或全领域。该比较补S7的Base布局代价，默认节点8GiB待落地容量、TB规模及最终完整SQL成本仍须独立证明，当前不关闭总体S7。

S7夹具核对：原StageCompaction只要存在delete bitmap就走RG重写，首轮把UPDATE/DELETE合在fold前，错误期待column_folds1，两布局均失败；按原规则改为UPDATE→fold→DELETE→rewrite，不改生产。扫描取证改用原ColumnScanCursor、collect_metrics及逐键唯一性/精确字符串oracle，替代反复点Read来模拟整表扫描。第一次游标版1项通过、0跳过、74秒，runner合计进程峰值RSS402MiB；不与点读版合并。计数器原覆盖所有宿主FS读写，混入14字节目录格式标记；最终限定/base/路径，增加建表后Base写0、落地Base累计写字节等于实际文件大小且有正写调用的控制，再冻结取证。探针初次编译还需沿原BoundFileSystem绑定LocalFileSystem与host Context，均为测试设施接线修正，不是产品缺陷。

### S7 Base布局成本检查点通过（2026-12-12）

[原始三轮日志/CSV、终态冻结及派生指标](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_base_layout_comparison_checkpoint.json)。终态原列扫描游标用例1项通过（两个布局）、0跳过、74秒，154源/运行输入冻结保持；两个重复扫描的读调用/字节计数在各布局内完全一致。无生产代码/默认/预算变更，未跑全域或重复旧规模/故障矩阵。

| 指标 | 每RG独立落地 | 四RG打包落地 |
| --- | ---: | ---: |
| 初始Base文件数 | 4 | 1 |
| 初始Base物理字节 | 160249024 | 160248688 |
| 每次完整游标扫描Base读请求 | 5376 | 5376 |
| 每次扫描Base实际请求字节 | 181227520 | 181350400 |
| 每次扫描payload字节 / 解码页 | 159916032 / 4096 | 159916032 / 4096 |
| 单行UPDATE后完整RG fold新增Base字节 | 40062206 | 40062206 |
| 单行DELETE后RG重写新增Base字节 | 40062130 | 40062130 |
| 原快照释放并安全GC后文件数 | 4 | 2 |
| GC后Base物理字节 | 160248898 | 200310818 |
| 初始Rocks当前记录数 / 编码键值字节 | 2097965 / 98723127 | 2097955 / 98722188 |
| GC后Rocks当前记录数 / 编码键值字节 | 2098865 / 98966058 | 2098857 / 98965366 |

本例打包初始减少75%文件，但只省336字节文件信封；原RG/PK/Delta/bitmap模型未改变，Rocks记录量基本相同。两布局的单RG fold/rewrite写入量完全相同，总Base写入约原144MiB用户键值输入的1.592倍；这不是包含DML Delta/bitmap、Rocks WAL/SST或设备的全引擎写放大。完整游标扫描解码工作一致，打包多120KiB元数据读请求字节（总读量约+0.0678%），不以本轮未ABBA的时间比较声明速度收益。

单RG退役后源打包文件仍有三RG有效，原64MiB/50%碎片条件未满足；安全GC后虽然文件数少一半，物理占用反而多40061920字节，约38.206MiB。此为已确认局部RG退役策略的实际空间代价，保持原阈值，不新增整理触发或擅改为整文件重写。旧快照期间保留原历史，释放后只删除原安全证明允许的文件；原数据及更新/删除键的PK定位、fold保留身份、rewrite换RG、删除吸收、精确全量唯一键及值、重开和所有Native活动额度释放均通过。

两布局Native宿主容量准入峰值均1959627588字节，写膨胀峰值134217728字节，属于原预算内预留，不是RSS；runner50ms采样的整体进程峰值报告401MiB（取整），包含两分支和验证oracle，不作分布局RSS对比。本切片不关闭总体S7：完整SQL端到端成本、持续自动Delta/bitmap债务吞吐/资源以及更大/default8GiB待落地容量继续保留；已有GiB/634秒/进程恢复证据不重跑、不冒充TB验收。

本对照独立落地包含四次维护发布、打包包含一次发布，少量Rocks键值差额同时包含收据、引用和索引记录，不全归为文件信封；逐键PK点查只覆盖变更键0/1，全量游标则验证所有存储键和值，未冒充全PK点查负载。

## S7完整SQL布局成本对照（2026-12-12，施工）

复用test_catalog_scan.cpp现有自定义测试附件（原rocks_pressure_test attach模式）、原RunQuery/Execute/RocksProfile/RocksCounter与原RocksCatalog/原存储扩展；测试附件仅不注册自动Base worker，以固定显式维护比较窗口，不改产品附件或调度。两目录共享同一原Native节点owner，单host线程/零async、原默认RG和预算、压缩均关闭。每目录相同2097152行×BIGINT+64字节VARCHAR，通过原SQL每8192行一事务INSERT SELECT range/rpad生成；独立四次显式RG落地对比四RG一次打包落地。不是重复前一游标字节探针：补完整解析/绑定/规划/Native执行/SQL DML/事务提交和SQL旧快照/重开链。

查询覆盖强制读取id/value的全表count/sum/length聚合、跨RG边界16行范围聚合、Base原范围外的更新字符串等值过滤。每阶段每查询预热两布局，固定ABBA+BAAB共四样本/布局，保留原SQL profiler精确累计计数与完整Query完成耗时（微秒）。两布局使用相同会话有效优化设置，不新增/强选计划；统计当前debug_enable_cbo，不跑整域CBO。UPDATE同一行先预热后相同顺序多次真实提交，DELETE一次仅诊断不作稳定吞吐比较。依次观察原始、Delta更新、原完整RG fold、bitmap删除、原新RG重写；长SQL读事务预先读两附件，之后验证完整旧聚合仍成立，提交后原安全GC、DETACH/重开完整新聚合再验证。

该单一隐藏定向用例rocks_sql_layout_cost设600秒有界，RSS复用runner50ms采样；原输入/输出/工作区/元数据/批/Native预算不改。记录前后实际Base文件与原定位、SQL source计数及样本，不能把微秒样本自动当成显著性能结论，也不把固定维护窗口当自动债务吞吐。后者与默认8GiB pending容量仍开放；不重复旧GiB、634秒、进程矩阵或全域。

完整SQL首轮1项通过、0跳过、287秒，130样本，154输入冻结保持，runner50ms整体采样峰值437MiB。两布局各阶段读取payload/解码量相同；原始全表查询中位数约2.07/2.09秒，重写后约2.79/2.81秒。该增加同时出现在独立/打包布局，不能归为打包回退，也不能未定位便忽略。下一步只增加定向几何诊断：同524288行数值RG，比较不重写、原1024行rewrite_batch_rows与显式2048控制；用原RowGroup目录、ColumnScanCursor pages/output_batches、Base路径读请求及平衡样本定位，不重复287秒SQL矩阵，不改生产默认或逻辑页/文件设计。

### S7代表性完整SQL成本与重写几何检查点（2026-12-12）

[130条原始SQL样本、12条几何控制及源/运行纪元](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_sql_layout_cost_checkpoint.json)。完整SQL用例1项通过、0跳过、287秒，包含每布局2097152行SQL分批INSERT、五阶段×三查询×ABBA/BAAB四样本/布局、真实提交UPDATE/DELETE、旧SQL读事务、回收和DETACH/重开完整聚合；初始全表中位数独立2.066秒/打包2.093秒，重写后2.794/2.806秒。各阶段同查询的Base payload/解码和Delta工作量在两布局完全相同。当前debug_enable_cbo=0，BETWEEN仍是Native残余过滤：初始存储交付2097152行，Native输出16行，不写成存储只读16行。Base原范围外的更新字符串在Delta存在时可查，fold/rewrite后Delta解码为0。437MiB是runner50ms整体采样峰值取整，不是分布局RSS或精确OS峰值。

几何诊断另1项通过、0跳过、33秒：同524288行两BIGINT RG，原2048行输入形成256个主列逻辑页；原默认1024行重写后512页、游标输出批次256→512。payload同为8519680字节，默认重写与原始同解码1024个物理页，但Base读请求2304→3584，字节29831168→51142656。平衡四样本的游标中位数约0.294→0.523秒。原公开CompactionOptions显式2048控制为256逻辑页、256输出批、512物理解码页、1792读请求/19214336字节，中位数约0.216秒。该数值型控制证明一个可复现的批/页工作量因素，不把全部VARCHAR SQL时间增加唯一归因于它；生产1024默认、页/文件模型和所有预算保持，2048只是诊断控制，不是新设计决定或当前阻塞确认项。

SQL终态与几何终态各154输入冻结；后者仅新增独立诊断，SQL测试cpp逐字相同、生产runtime/host逐字保持，仅test_base_scale.cpp及bundle变化，未重复287秒矩阵。两文件改动范围格式dry-run通过，未跑全域/CBO整域、旧GiB/634秒或进程矩阵。本轮不做批参数调优或BETWEEN优化；下一优先级转持续自动Delta/bitmap债务的前台并发与尾部进展、默认容量证据，不再把已完成代表性SQL对照列为未实施。

2026-12-12 SQL成本远端整合：审查合入422e559a312，实际交集是五个CBO源码/公共头及两CBO测试（局部探索完成状态依赖group属性版本），无存储/AGENTS交集。合并f2458145f85后实际host/扩展/test/program闭包构建exit0，11存储SQL及两profiling控制共13项通过、0跳过、13秒；161输入冻结保持。287秒SQL和33秒几何证据各保留原纪元，不为外域重链重跑。

### 下一优先级：扫描元数据生命周期与默认容量（先RED核对）

源码核对发现ColumnScanCursor::Advance虽释放当前group_charge/group_metadata，但snapshot.RowGroup仍缓存到SnapshotCore.row_groups/bases，4MiB metadata.used累计；4096RG任务拒绝控制已验证累计缓存边界，但未验证完整列游标是否也因此在大量合法RG时拒绝。先用4096个合法单行RG、分64RG落地复现完整游标，兼测共享旧快照的两个游标、保留输出及并发UPDATE/DELETE后旧/新视图；不要先把疑点写成已修复。

若确认读流式容量缺口，优先沿原快照和原资源owner在游标完成/关闭时释放不再需要的缓存，保持原4MiB/任务/写入预算；禁止全局放宽快照缓存来绕过已确认4096RG写任务拒绝。必须审计并保持PrepareCommit的原fence：当前finished.row_groups通过snapshot.row_groups缓存存在性决定group_fences，不能清缓存后漏校验；需要以同一原Native快照证明原RG存在，并补冲突回归。Bases/RowGroup返回值、文件pin/输出owner、overlay、同快照多游标/旧值及元数据实际计费均需核对。此为现有资源生命周期的实现验证，不新建缓存池、持久格式或改原tablet/RG/ordinal设计；真正超出已确认设计才提未决项。确认并修复必要读容量后，再推进持续前台更新下自动Delta/bitmap债务与实际默认8GiB pending容量，不用小RG/微水位控制冒称默认规模。

## P0流式扫描RG缓存生命周期修复（2026-12-12，当前Windows组合通过）

新回归已精确RED：4096个合法单行VARCHAR RG分64RG落地后，旧共享快照右游标读到1684行即Storage resource budget exceeded；输入数据很小、单RG可读，失败来自4MiB快照缓存累计，不能当成大表正常容量拒绝。复用原SnapshotCore缓存/metadata Reservation，在列游标推进完成组、失败和析构时释放当前RG缓存；按RG记录实际既有计费差额，额外账目节点保守计入同一4MiB预算，不加池、不放宽配额。不对维护任务全局自动逐出缓存，已确认4096RG写任务原预算拒绝继续保留。

原RowGroup/Bases均返回副本，游标group_charge及输出owner继续覆盖持有数据；释放缓存不换Native快照、不改原表/RG/ordinal/PK/Delta/bitmap或持久格式。PrepareCommit的组fence原用缓存存在性推断原RG，增加同一原Native快照的RowGroupKey存在性回退，禁止因缓存已释放而漏校验；保持原表/manifest/组冲突、UNKNOWN及提交原子域。先新RED→GREEN、旧快照双游标/保留字符串、终止/取消/overlay和写冲突定向，再评估必要一次稳定广域。

### 当前P0组合验证预声明（2026-12-12）

新SQL/overlay/统计及预算负控制3项通过、0跳过、62秒；追加真实事务共享原快照的定向用例，覆盖扫描完成、提前关闭和取消后原RG被原rewrite退役，提交均以原`rowgroup was retired`拒绝；无竞争控制提交成功，保留输出仍是旧值，1项四分支通过、0跳过、1秒。源码审查确认缓存返回副本、原metadata_gate保护、原Native快照及PreparedCommit组存在性回退，未新增公开诊断或改提交合同。

本次必要一次广域范围为当前bundle非慢速Rocks C++与11个存储SQL：SnapshotCore为各读入口及事务共享，组fence又影响DML/维护发布，影响超过存储领域10%；双游标、SQL和定向冲突不能覆盖全部取消/所有权/WAL UNKNOWN/预算与维护组合。之前400项纪元早于本次缓存释放和fence改动，不能替代当前生产验证。沿原scan_tests/runner发现当前非慢速集合，不含既有GiB、634秒持续过载、Base布局74秒、SQL布局287秒及几何33秒等隐藏慢例，不重跑CBO整域/旧进程矩阵/Linux/sanitizer。源码/输入/真实产物冻结，单worker、批超时120秒；验证期间不改C++或并行构建/测试。旧长规模证据保留原纪元；本组合只覆盖当前功能，不冒充默认8GiB或持续前台更新下自动债务的容量验收。

### P0当前组合结果与下一步（2026-12-12）

[本次RED、四分支组fence、407项组合及164冻结输入证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_scan_cache_lifecycle_checkpoint.json)。完整当前非慢速存储组合396个C+++11个SQL，共407项通过、0跳过、383秒；164个源码/输入/实际产物哈希全部保持。原双游标/SQL/Stats和4096RG写任务预算拒绝控制通过，扫描完成/关闭/取消后退役fence均按原`rowgroup was retired`拒绝，无竞争则正常提交。GetStats原本直接流式读元数据，本轮只补大RG数正控制，没有虚构统计实现修复。作者自审原owner/副本、metadata_gate、异常插入回滚和同原Native快照fence；改动范围格式dry-run及diff检查通过。初次列表生成遇隐藏慢例触发assert而未生成清单，随后的runner0项执行即拒绝缺文件；原配置失败单列保留，按真实slow标记筛除后冻结396CPP清单，不混称产品失败或重复全域。

当前P0读流式容量切片已通过并进入提交；专项继续。下一项优先级为默认RG几何、共享原Native资源下持续前台UPDATE/DELETE与自动Delta/bitmap维护的并发进展和有界尾部清空；再实际默认8GiB pending容量。不把当前非慢速组合、已有微水位或GiB局部证据替代二者，不新增软延迟/第三层/replication，也不重开已确认设计。

### 下一切片执行范围：连续自动债务，不改原发布设计

复用test_base_scale现有默认RG/完整游标oracle、原BaseMaintenance注册、共享Native owner、真实StorageTransaction/PreparedCommit及原runner，不另建维护框架或产品测试钩子。计划两个domain各两个tablet，每scope一个默认524288行数值RG；数据生成、初始落地和oracle准备在负载窗口外。每domain一个前台生产者持续交替tablet，固定约200ms提交节奏，包含热点多次UPDATE与递增key DELETE；约60秒负载分四个观察窗口，同时观察真实Base引用发布进展、拒绝及共享资源占用，保留负载前旧快照。这里只对明确REJECTED重建事务，UNKNOWN立即保留收据并终止测试，禁止自动重放。

窗口内原后台worker真实运行，不插前台屏障或暂停来冒充连续进展，不降低默认RG/原子冲突或资源预算。停止生产后另设有界尾部清空阶段，分别报告“持续写入期间发布”和“静默后清空”，核对热点值、删除集合、完整游标/PK、Delta归零及bitmap被新Base吸收、旧快照、回收/重开和Native归还。若持续写入导致原table/group/manifest fence反复拒绝，先保存真实结果并核对原设计；不得为做绿测试而放宽fence或自行加前台软减速。此测试不声称8GiB容量或TB验收；实际默认pending容量是随后独立切片。

2026-12-12 P0缓存修复远端整合：修复提交abb71a56167，正常合并0ce7b0c9586，合并身份f8c759f45cd；实际审查七个CBO生产/头/CMake路径及一个优化器测试，无存储/规范交集，存储源码与测试逐字保持。实际host/扩展/测试/program闭包重建exit0，11存储SQL+2profiling共13项通过、0跳过、12秒，169源码/输入/实际产物冻结保持；Ninja确认storage_domain.cpp对内部头依赖有效。407项缓存/fence组合保留刚完成的原纪元，不为外域重链重复非SQL或慢规模。下一持续自动债务/默认容量切片继续，专项未关闭。

### 连续自动债务用例施工记录（2026-12-13）

初次用例77秒FAIL发生在夹具：同一statement连续三次Stage同一热点行，违反原“A storage statement targeted the same row more than once”合同，四scope均0提交，不能算维护并发或产品RED。保持原重复目标保护，修正为同一原事务中的三条UPDATE statement和一条DELETE statement，仍一次原子提交；错误后终止观察并请求其他生产者停止，不空等60秒。生产代码/默认值/预算均未改。每scope一默认524288行RG、两域四tablet，数据准备不计60秒负载；前台约200ms节奏、四个15秒窗口，1秒采样只计实际Base引用变化的发布下界，不能当精确后台提交次数。停止写入后最多120秒尾部清空，原完整游标/Stats/PK、旧快照与重开独立检查，再校验各scope持续窗口内至少观测一次真实发布；若最后一门失败，须保留前面通过的正确性/清空结果和该负载下进展缺口，不为通过而改生产栅栏或放慢前台。

复用已有Windows sample_scale_memory本地诊断，仅允许传既有runner selector、输入哈希基线和proof文件后缀；原进程枚举/GetProcessMemoryInfo、0.5秒采样、真实CLI路径/进程句柄与冻结前后校验保持，不新增入库测试框架。Native容量/宿主reservation与实际进程working set/private bytes分列，不以预留冒称RSS。此为单一新隐藏规模用例与原小控制必要相邻，不重复刚完成407项整域或旧长规模/进程矩阵。

### 新发现的维护并发迁移偏差与已确认纠正方向（2026-12-13）

连续负载最终119秒FAIL仅在持续发布门：60秒内四scope提交150/149/150/149，共598次、前台明确拒绝0次；四个15秒窗口均未采到任何新Base引用。停止写入后约36.27秒完成四scope物理行数/Delta清空；随后完整新/旧游标、Stats物理/可见行数、全部删除PK、重开及Native/宿主归还检查均已通过，最后observed_publications>0才失败。1秒采样是观测下界，零变化证明本次采样未见发布，不冒充精确后台拒绝计数。

小型真实两分支控制已核对：先准备tablet1行重写，再提交同tablet或同表另一tablet的UPDATE，维护均明确REJECTED，RejectionReason为table write version changed；原Base/旧值保持。加原自动债务与WAL UNKNOWN共3项通过、0跳过、25秒。源码指向PrepareCommit为全部compactions追加表级write_version fence，以及Commit的整表版本拒绝；这是本次持续负载失败的具体候选机制，未记录实际自动worker每次拒绝原因，不能伪造精确归因或次数。

进一步只读核对原仓库E:/mywork/projects/cpp/yihudb，HEAD=a81b9c3987193bceab22da8cbc02a3735b1caa6d。原storage/src/column_page_tablet.cpp::Tablet::Compact在3908行先持impl_->writer，从读取head/PrepareCompaction直至Install；前台写也持同一tablet的writer。原设计是tablet内写/维护串行，其他tablet不因这个writer互斥；当前迁移实现则锁外生成Base、遇整表写版本变化后拒绝，二者不等价。此处须作为迁移偏差处理，不能用旧短测试或停止写入后成功冒充原并发合同。

建议纠正方向：恢复tablet级维护/写发布互斥与隔离，其他tablet的普通DML不使本tablet已生成的Base无条件重做；同tablet写提交可能等待原维护边界。复用原事务/原子批/Native/取消与快照，不创建第二提交域、不引入前台软减速或弱化PK/布局/删除冲突。实现前明确多tablet事务按稳定坐标取锁、等待期间不持全域提交锁/Native写headroom等会阻塞维护的资源、维护捕获与发布的同一tablet保护、原prepared重验、取消/shutdown和UNKNOWN；优先复用既有tablet metadata/revision及schema/manifest事实，不自行新增持久版本格式。原独立Tablet同步API需适配拆分Stage/Commit的Native SQL事务；用户已确认继续恢复原隔离语义，当前实现和GREEN见下方，不再作为待确认项。

### Tablet维护隔离纠正实施计划（2026-12-13，用户已要求按建议继续）

**目标/依据**：恢复原a81b9c39871的Tablet writer隔离；上方“待确认”状态已被用户“按你的建议继续”及原先纠偏授权覆盖，不再请求确认。使用writing-plans/既有TDD及systematic-debugging流程，当前分支内联施工，不启用subagent/worktree。

**架构/技术**：沿现有DomainCore::gate/pending_changed治理短期tablet维护占用，以原宿主每操作Reservation单独计费，不引入节点新资源池或持久版本；原Native SQL Stage/Prepare/Commit原子域、C++20/Windows MSVC Release保持。后台事务在取得tablet占用后捕获原Native新快照，在发布/失败/取消/无工作结束后归还；前台发布对所有触及scope一次检查，等待释放原domain gate，不持Native写准入。无需多个mutex嵌套，因此多tablet事务不形成逐锁循环。原显式未受保护prepared维护仍保留原冲突拒绝，只有已证明持有单tablet保护的后台事务可避免无关tablet普通DML导致的整表重做。

**实现边界**：后台仍同表同tablet建Base、RG不可跨文件、原RG/ordinal/PK/Delta/bitmap语义和全部预算保持；schema变化保留原全局校验，表policy/结构变化须等待相关tablet维护释放，不能以跳过write_version覆盖新policy。原prepared普通DML继续重验，已退役目标拒绝，不静默重放UNKNOWN；取消关闭不得依赖全域锁/Native headroom或自己的占用进展。

- [x] 在test_wal_faults复用CheckpointLocalFileSystem/WalFault暂停自动重写输出：同tablet准备好的前台写必须等待且无Native WAL；其他tablet可提交，恢复后维护发布的必须是暂停的同一个输出对象，不能丢弃重做。先原生产RED。
- [x] 修改storage_domain_internal.hpp/storage_domain.hpp/storage_domain.cpp：原gate下有界、计费、可取消的活跃维护scope；单tablet后台事务入口在占用之后建快照；Commit等待冲突scope时释放gate，结构/policy排他事实计入原准备预算；仅受保护维护跳过普通表写版本变化，schema/manifest/RG/PK/UNKNOWN和跨tablet原子发布仍校验。成功、拒绝、异常、rollback、FinishRead、析构都归还并唤醒。
- [x] 修改base_maintenance.cpp四个原phase：同一后台任务在明确候选tablet后使用受保护事务，无新worker/复制维护框架。取消和相邻域仍沿原owner。
- [x] 完整公共头实际依赖闭包构建，先新RED→GREEN、同/异tablet及原显式prepared冲突、policy/DDL、无工作/取消/UNKNOWN；再原硬背压、关闭/保留输出及必要SQL相邻。
- [x] 生产稳定后重跑一次刚失败的60秒连续用例（此次生产机制已改变，原119秒FAIL不能替代GREEN），同170输入冻结与真实Windows内存采样，保持持续窗口与尾部清空分别报告。
- [ ] 最终按Commit和所有四phase实际影响预声明必要一次非慢速存储组合；不机械重跑旧GiB/TB/进程或CBO整域。保存原FAIL和新GREEN各自源码/产物，更新本主文档/审计并提交push，再继续默认8GiB pending容量。

2026-12-13隔离纠正中间结果：自动输出暂停用例在原生产两分支真实RED（同tablet前台未等待；另一tablet提交后原维护未及时发布）。受保护事务/四phase接入后首批3项通过、0跳过、19秒；再以保留事务/Prepared句柄的七种退出补回归，Stage失败和Prepare失败两分支RED，取消准入及policy/DROP两项通过。将原19处invalid赋值接入同一Invalidate，立即归还仅序列化占用，不提前归还保留数据/输出的预算；最新6项通过、0跳过、19秒，覆盖七退出、准入取消/十次构造失败计费、policy/DROP、同/异tablet暂停、未受保护显式prepared原fence及真实WAL UNKNOWN。新增多tablet前台必须等待所有scope、释放一个仍无任何PK/Native发布、全部释放后同一WAL一次发布的控制，test-only重建；生产闭包最后一次build exit0、91.7秒，未重跑旧全域或长规模。当前尚未宣称60秒持续门已GREEN。

2026-12-13最终定向5项通过、0跳过、8秒：同/异tablet暂停、七种退出、取消/构造失败计费、policy/DROP和多tablet原子等待；只有test_wal_faults增补最后一个原子控制，生产字节不再改。开始同一默认RG/两域四tablet/60秒持续窗口的必要GREEN复验，沿原Windows采样器冻结170输入，独占build/数据/测试。当前互斥会使前台存在等待中的提交，窗口结束对生产者请求取消，仅正常处理明确请求的Interrupt；追加writers_stopped阶段时间，尾部清空从实际生产者退出起单算，不把在途等待隐藏进“已停止”。保留原四窗口、每scope至少20提交及至少一次可见Base发布门，不降低门槛，不以静默清空替代持续发布；完整旧/新/重开和资源归还合同保持。无新Node配置/持久格式/全域或旧规模重复。

2026-12-13补充资源边界RED：直接占满原pressure_memory的4MiB组件预算时，维护guard的256字节计费也落入该组件，会在真实宿主仍有余量时被同一压力登记额度拒绝，形成依赖正在维护清理的登记空间的问题。小型容量注入用例已实际RED（0.096秒，不冒称制造了海量真实tablet）；改为每个活跃维护guard复用原BufferManager/Reservation的固定256字节控制预留，归还时随guard析构，原4MiB压力组件和快照子预算不扩容，没有新节点池/配置。等待scope时仍为0控制预留、未取Native快照；入域后的控制节点与后续原快照均受原宿主绝对容量限制，生命周期/构造失败计费与预算满占用进展都需GREEN后再长跑。

同60秒复验第一次在约8秒因原Native写门明确WAL前backpressure退出（完整用例23秒），不算60秒或持续门通过；170输入冻结保持，单列保存。复用本文件原GiB用例既有做法：仅匹配Rocks native resource backpressure且本域NeedsRecovery=false的明确未提交拒绝，回滚/重建并单计native_refusals，按原200ms输入节奏继续；UNKNOWN与其他错误仍致命。只改夹具，未改Native准入、Commit返回合同、预算或生产重试策略。

### Tablet隔离纠正：持续门GREEN及最终组合预声明（2026-12-13）

原119秒持续门FAIL及首轮8秒明确Native准入拒绝均保留独立纪元。纠正后的完整用例1项通过、0跳过、105秒；默认524288行RG，两域四tablet，共407次真实提交（102/103/100/102），负载期间每scope观测2次Base引用发布。旧/新全量数据、删除PK、Delta/bitmap吸收、实际停止后尾部清空、GC/重开及资源归还断言通过。170输入前后冻结保持；Windows 0.5秒181次采样，working set峰值433725440字节、OS记录峰值468893696字节、private bytes峰值436146176字节，分别报告，不冒称容量预留是RSS。生产者在60183ms全部退出，84157ms已清空，实际尾部不超过23.974秒。

此纪元诊断CSV表头14列而数据13列，遗漏native_refusals输出；原文件和精确已编译测试源码保留，另存按实际源码13列顺序还原的normalized CSV，缺失计数不可推断。发布/提交门使用测试中的真实数组，与CSV无关。仅修正输出列，不更改负载或断言；不为诊断列重复105秒规模验证。

最后一次7项定向控制通过、0跳过、20秒，包括满压力登记组件、跨tablet原子等待、所有权七种退出、取消与构造失败计费、policy/DDL、真实暂停发布及WAL UNKNOWN。本次Commit/PreparedCommit和自动维护四phase均有变化，影响存储领域超过10%；定向不足以覆盖全部预算、硬背压、取消、catalog和WAL组合。旧407项早于本轮生产机制，不能替代。现预声明必要一次当前非隐藏慢速Rocks C++与11个存储SQL，沿原runner单worker、批大小5、批超时120秒、禁止require跳过；发现实际列表并排除6个隐藏规模用例（持续用例本轮已单跑）。源码/输入/实际产物冻结，独占构建与测试。禁止为外域或收尾重复旧GiB、634秒、SQL成本287秒、几何、进程、CBO整域或sanitizer。该组合及审查完成后提交push本纠正切片，随后继续默认8GiB容量。

### 下一切片：原默认8GiB pending容量实测计划（已确认合同内验证）

复用test_wal_faults的CheckpointLocalFileSystem/WalFault与原单BaseMaintenance，不新建测试框架。原默认pending tablet512MiB/1GiB/256MiB、节点4GiB/8GiB/2GiB、RG524288行/128MiB、压缩和Native预算保持。一个表10个tablet：tablet1只用于暂停自动Base payload；后台持其维护占用时，前台仅向另9个tablet轮询写入。禁止将暂停tablet也放入轮询，否则新恢复的原tablet隔离会先阻塞生产者，使容量验证无效。

先小型宽行合法性预检：单行1MiB、独立原子提交，累计形成字节封口RG，沿原预算落Base/完整值验证，不把该预检当容量证据。实际容量用同样合法小提交累计持久pending，而不是一个超大事务；9个生产tablet分担节点8GiB，避免先撞单tablet1GiB。原单worker在真实Base payload前暂停，待真实PendingNodeStalled且提交计数稳定后，记录当前持久pending接近8GiB、源值/旧快照及未提交下一行无可见性。解除暂停后由同一原worker完成发布和后续落地；首个恢复提交须满足原2GiB恢复迟滞（允许一行计量误差），UNKNOWN致命，只允许已明确WAL前Native拒绝回滚重建。

逐阶段记录实际持久pending、原宿主Reservation/Native容量及独立Windows进程内存、物理文件/WAL/SST占用，区分逻辑8GiB与压缩后物理字节。全值扫描用batch_rows=1以遵守宽行输出预算，保留峰值旧快照跨落地验证，再释放、GC及重开验证。全部等待有stop/deadline和故障解除后join清理，关闭后检查原owner/Native归还。仅新增一个隐藏容量用例及必要相邻，不重复已GREEN持续/整域或既有规模；此计划未声称已执行或通过。

2026-12-13本切片最终当前Windows组合414项通过、0跳过、347秒（403 C++＋11 SQL），排除的6个隐藏慢例原证据独立保持；173个源码/输入/实际产物冻结不变。改动6个C++文件全部通过改动行format dry-run，git diff --check通过。逐项复核单tablet占用→新快照、原gate下多tablet一次检查、等待期间无Native写额度、schema/definition/RG/manifest原fence及所有异常归还；未受保护的显式prepared维护仍保留原表版本拒绝。移除19处独立失效赋值并统一Invalidate，无新资源池/持久格式/软减速。[本轮原FAIL、GREEN和完整组合证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_debt_continuous_checkpoint.json)。当前纠偏功能检查点完成，远端整合后继续实际默认8GiB pending；专项不整体关闭。

2026-12-13隔离纠正远端整合：生产/证据提交9023b002a70，正常合并120768c3855，合并身份a9c70cdd01a4d74ec8ccb0444c45a527db22e3b2。四个CBO生产/公共头和两测试及文档无存储/规范交集，存储源码/测试逐字保持；实际host/扩展/test/program闭包构建exit0，11存储SQL＋2profiling共13项通过、0跳过、10秒，173输入冻结不变。414项与105秒证据各保留原纪元，不因外域重链重复全域/慢例。继续默认8GiB容量。

2026-12-13默认容量夹具落地：test_wal_faults复用原故障FS/暂停点，新增宽行预检与隐藏8GiB容量用例，共享同一夹具函数；生产源码/配置/预算未改。预检128次独立1MiB VARCHAR提交后沿原默认字节封口/落Base，未降低阈值。初次2秒失败为测试错误：ColumnScanCursor不承诺填StorageReadBatch.targets，却在夹具中访问空targets；默认宽行落地和pending归零已先通过。改为原PK查找后按原RG/ordinal点读，逐键/全值双重核对，保持完整有序扫描和准确行数。初次构建的日志缓冲const和Catch复合断言类型问题单列为夹具施工，不冒称产品RED。补充Base/WAL/SST目录文件大小采样，SST后台可能删换，逐文件严格打开不存在时跳过；它是非原子物理占用采样，不冒称全卷快照或逻辑pending。

宽行预检修正后1项通过、0跳过、3秒，原128次1MiB独立提交、默认字节封口/落地、旧/新全扫描及每行PK定位点读均通过。开始唯一隐藏实际8GiB验证：原配置、单线程宿主/零async、10tablet/9生产tablet、真实Base payload暂停，8分钟生产/恢复deadline加前置45秒暂停上限，runner600秒；复用Windows采样器冻结当前生产/测试/输入/产物，禁止并行构建/测试和C++修改。夹具退出审查将故障解除/join guard置于全部线程共享状态之后，保证失败析构先停线程再销毁捕获变量。物理CSV固定12列，Native明确拒绝与REJECTED独立，UNKNOWN致命；逻辑持久pending、非原子Base/WAL/SST文件采样和RSS单列。此为默认容量证据，不是TB验收，也不重复刚通过414项/持续负载。

### 默认8GiB实测发现P0：受保护维护的表级pending合计重验（2026-12-13）

首轮实际容量221秒FAIL，173输入冻结保持，365次Windows内存采样；8189次提交后持久pending8589033180字节，低于8GiB仅901412字节。硬等待150ms内提交数、pending及write_attempts保持，下一行PK不可见，实际硬水位已触达。解除Base payload暂停后第一个已生成维护输出发布，但随后准备写入报Pending tablet byte counter underflow；恢复/清空/旧快照全量/重开门未完成，不能计容量通过。工作集采样峰值196304896字节、OS峰值202817536字节，Native宿主容量峰值1375737028字节独立，不混同。

源码定位：原PendingByteUpdates将table/tablet合计按准备快照写绝对值；恢复tablet隔离允许无关tablet普通写在维护准备后提交，但受保护维护仍把旧表pending合计覆盖回去。节点合计已有原gate下WAL前动态重验，tablet内也已串行，遗漏的是同表跨tablet合计；数据payload/PK未据此截断。先小型原预算双tabletRED：准备tablet1受保护落地→提交tablet2新行→发布tablet1，要求table合计等于剩余tablet2而不是0，并要求第二次落地可继续。拟沿原PreparedWriteBatch固定宽度publication stamp和原gate，对受保护单表维护按当前持久table合计加减本批差额，同一原Native原子批发布；不放宽fence/预算或新增格式、计数权威、提交域。保持旧快照合计、原子WAL/UNKNOWN、取消和等待重验。此为迁移并发计量修复，无需新设计决策。

表级pending合计小型RED实际为0!=146（0.076秒）；沿原gate和PreparedWriteBatch固定8字节stamp修复后5项定向通过、0跳过、21秒，含其他tablet增量/减量两分支、宽行预检、暂停隔离、后台WAL UNKNOWN与多tablet等待。实际依赖闭包build exit0。生产仅扩展受保护单表维护的发布前表合计重验，原key/格式/计数权威/默认值/预算不改；额外一个stamp按实际计入原metadata预算。下一步只验证新计数路径的67项pending/WAL/隔离相邻控制（排除刚通过4个重叠）及11 SQL，冻结当前输入；不因本失败重跑全部414项或无关慢例。相邻通过后，原221秒FAIL不能代替本机制的真实8GiB GREEN，须一次原默认容量复验。

表级pending修复当前直接5项和去重相邻78项（67 C++＋11 SQL）全部通过、0跳过；相邻94秒、174输入冻结不变，实际依赖闭包56.97秒exit0。现开始一次原默认8GiB完整GREEN，沿原已声明负载与资源/旧快照/重开门，增加的仅发布前当前表合计stamp；第一轮221秒FAIL和硬等待证据不覆盖、不改写。夹具暂停前cleanup已就位，退出先解除故障和join后销毁共享状态。原414组合/60秒债务/进程矩阵保留原纪元，不重复。

默认容量GREEN第一轮在约6.18GB逻辑pending时因诊断SST文件打开被Windows拒绝而中断（160秒），未触达本轮硬等待/恢复门。错误来自report枚举后重新OpenFile正被Native后台删换的SST，不是业务读写或计数断言；173输入冻结保持，原日志/CSV/内存/精确测试源码已保留。按本仓库LocalFileSystem已有ListFilesExtended直接使用目录项file_size，避免打开SST，不捕获或忽略业务IO错误。宽行预检也调用同一目录采样以先验证其接口。容量用例进一步在峰值验证catalog/table/tablet三级合计一致，旧快照跨落地合计不变，重开后所有合计为0。生产修复逐字保持，5＋78结果不重复；诊断中断不能替代真实8GiB恢复GREEN，须继续同一必要规模复验。

实际容量最终前缀run364秒，8189提交/8589033180字节触硬，三级合计一致；257128ms已恢复并完成8192提交（8次明确REJECTED，Native拒绝0），297239ms已清空，后续完整峰值旧snapshot及当前全扫描、逐键PK点读、旧表合计不变均通过。最后Reclaim65536超过原4096上限而FAIL，保留原完整FAIL而不是改写PASS。检查进程时已结束，未执行终止；误设参数只在夹具，改回原默认64，不改产品预算。当前13个Base物理大小35836927字节与terminal proof完全一致，保留精确源码/冻结/原CSV/内存及文件哈希。从原保留目录用同一fixture helper显式续跑默认回收、重开完整数据/三级计数及Native/宿主归还；不用重灌8GiB或重复已通过前缀。续跑前冻结输入及保留Base哈希，生产源码/产物与前缀必须逐字一致，新增仅显式续跑参数入口和修正夹具回收参数。两个运行结果各保留真实状态，只有续跑通过才能计对应恢复/资源门完成。

2026-12-13默认容量续验闭合：原保留目录13个Base/35836927字节与前缀terminal proof逐项匹配，续验1项通过、0跳过、26秒。原默认批次回收、关闭再打开后全部8321行（8192生产行＋128预检＋1哨兵）完整扫描与每PK点读、catalog/table/10tablet待落地合计0、Native merge/iterator/headroom0、宿主计费回到基线均通过；保留Base文件哈希逐字保持。173输入冻结，前缀到续验仅test_wal_faults.cpp和测试bundle变化，生产源码/真实产物逐字一致。当前公共夹具默认分支和双向表合计2项再验通过、0跳过、3秒；3个改动C++文件改动行格式及diff检查通过。[原始失败、真实8GiB前缀和保留目录续验](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_default_capacity_checkpoint.json)分别报告，禁止将364秒完整FAIL改写为完整PASS或相加成新整域。默认8GiB容量阻塞解除，下一步核对总体迁移facts/ANALYZE/C3/C7现有消费者及验收映射，不从历史未勾选项直接推断未实施；不重开资源选型或重跑已证矩阵。

2026-12-13总体消费者核对：原显式Analyze发布API补验完成，见[发布边界证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_analyzed_publication_checkpoint.json)。pending/Base下Append前/Sync后错误均入恢复栅栏，重开精确旧/新统计单Put；读中取消、同表/同域其他表介入拒绝、Native准入前失败、私有overlay未知及旧owner稳定均有控制。11项相邻10通过/1夹具误用，失败项按原并发额度修正后通过；生产源码/设计不变，不重跑整域/规模。原Native统计回调已接且传统/CBO两消费入口可定位，不能再列为缺失。只读原translator源码未含SQL ANALYZE入口，历史计划将新增SQL命令列迁移必做的推断撤销，按用户只迁移边界不扩SQL。真实剩余是完整原facts Capture/Archive/import/replay及原C3/C7消费者验收，不用本地共享/Copy冒充归档。

2026-12-13原facts身份读取切片：StorageSnapshot::GetSourceIdentity复用Native DB lineage/固定snapshot sequence与现有descriptor，私有overlay未知，不新增持久字段或全局cluster声明。真实缺API编译RED后17项getter/快照/原统计消费者通过、0跳过、2秒；公共头实际依赖闭包、格式和冻结通过。此前外域Memo绑定历史变更正常合入、14 SQL相邻通过；未重复已验证规模或整域。完整归档模式/owned records/原子导入/无实时观察重放仍活跃，当前入口和后续任务见[事实迁移](storage_planning_facts.md)、[身份/集成证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_planning_source_identity_checkpoint.json)。
