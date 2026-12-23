2026-12-13 执行结果更新：此前三项已全部定案；原OperationId及显式维护入口当前Windows切片实现/控制均完成，并行SQL明确后置。当前没有这三项的待确认问题。具体状态和覆盖更正见[显式维护检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_explicit_maintenance_checkpoint.json)，后续为整体迁移综合核对。

2026-12-13 用户已确认此前全部建议，三项不再待确认：OperationId对应整个Native事务、同catalog唯一、最多256字节，保留内部transaction_id；ID/请求摘要/收据与数据同一Rocks原子批，重试先验摘要并同步确认收据、不重放数据，不新增SQL语法。显式Schedule/Wait/Stop按表/tablet复用现有维护owner：Stop只暂停Delta/bitmap债务维护并等待该类在途任务安全退出，持久攒批落地、文件整理和GC继续；Schedule恢复并请求一轮，Wait返回所请求工作的统计/错误，重复请求合并且在途参数固定。原未完成并行SQL另立后续待办，本轮完成原已实现能力迁移及受影响综合验收。下面“未答复/待确认”段落均为定案前历史。执行任务见[实施计划](storage_plan.md#已确认原接口迁移任务2026-12-13)。

2026-12-13当前待决入口已集中为原OperationId范围、原显式维护Schedule/Wait/Stop边界、是否补完原未完成并行SQL三项，均保留已发出的原问题，不重复询问。下方较早的磁盘/未发布归属/维护准入等待记录按各自后续确认与实现纪元读取，不代表重新待决；当前生产状态与顺序统一见[主跟踪当前面板](主跟踪文档.md)。本次只核对文档/源码/原始证据，没有新生产设计或配置变化。

2026-12-13 原显式维护入口的迁移边界待确认：冻结 Tablet::ScheduleMaintenance / WaitForMaintenance / StopMaintenance 已实现逐tablet请求合并、当前任务参数固定、完成统计/错误及停止等待；当前 BaseMaintenance 只有自动注册/循环与注销等待，没有对应显式入口。建议复用现有维护owner/Native调度，按表/tablet恢复：Stop只暂停该tablet的Delta/bitmap债务维护，WAL持久攒批落地、文件整理和GC继续；Schedule恢复该tablet并请求一轮；Wait等待当前请求并返回原统计或错误。由于旧单tablet Compact任务与当前综合后台阶段范围不同，已按用户“未决先确认”一次异步提出，不视为已批准，不改生产API/实现。原 OperationId 与未完成并行SQL范围待决保持，不重复询问资源复用/软延迟；独立默认GiB自动聚合验收继续。

2026-12-13新增范围待确认：冻结原项目的真实并行SQL source仍未完成，不能将其误报为已完成功能的迁移遗漏。原页范围/任务预付/共享workspace及single-local已有生产能力，当前已迁并保留Native实际任务控制。此前待办混入原未完成的页任务队列/阻塞唤醒施工，现已一次异步询问本轮是否补完；未回复不视为批准，未删除该待决项，也不据此关闭C6/S6/S7。其他已有能力迁移、原runtime bitmap阈值入口和整体消费者审计继续。原依据见[冻结源码映射](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_original_scan_consumer_audit.json)。

2026-12-13新增待确认：原OperationId映射范围。原Tablet接受调用方OperationId（最多256字节），用请求摘要判同请求幂等/不同请求冲突，同步重试仅确认收据不重放行；当前Native只有内部发号的transaction_id/ResolveCommit及UNKNOWN恢复，没有调用方请求ID API。建议将可选OperationId映射整个Native事务，在同一catalog内唯一；保留内部transaction_id，同原子批持久化ID/摘要/收据，不新增SQL语法，恢复原同步确认和UNKNOWN栅栏。原单tablet写命令到多语句/多表原子事务的范围是待决项，已异步提问，未回复不视为批准；不改相关API/格式/实现。此项来源于用户“迁移而非重构、未决先确认”的明确约束，不重开资源复用/软减速等已决边界。临时目标/重复PK及其他独立任务继续，证据见[本轮审计](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_private_target_lifetime_checkpoint.json)。

# 已定口径与剩余决策

2026-12-11 新待确认：未发布Base缺少持久创建归属，不能凭header/O上界/缺F删除；实际反例见storage_orphan_ownership_audit_checkpoint.json。建议协议与逐项成本/失败边界集中于[实施计划](storage_base_implementation_plan.md#待确认未发布-base-的持久归属证明)。仅建议，未新增生产记录/IO/删除路径；原磁盘/merge lease问题不重复提交，也未视作已解决。

2026-12-11 磁盘查询基础已通过Windows定向/相邻，见storage_disk_space_query_checkpoint.json；水位作用范围与查询失败策略原问题继续待确认。新查询透明保留调用者/配额口径，Windows具体含义核对[Microsoft原API文档](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-getdiskfreespaceexw)，不把caller capacity或free误当另一种总量。尚未启用磁盘水位，也未新增卷身份/配置注册。

2026-12-11 T7磁盘查询基础切片启动/策略边界待确认：现有FileSystem::GetAvailableDiskSpace仅返回可用字节，POSIX实现用f_bfree，Windows用调用者available；Native env.GetFreeSpace同样不提供总容量。不能由单个free值计算20/10/25百分比，也不能假定多catalog同卷或节点只有一块盘。新提出一次边界确认：建议同实际文件系统卷共享水位/迟滞、健康卷可写；容量查询失败前台明确报错、必要维护沿原绝对空间检查。等待答复不接入准入/迟滞/配置作用域。独立推进原通用OS查询扩展：同一次OS调用返回capacity/available/free，旧GetAvailableDiskSpace复用同实现且保留两平台原取值语义，不新增生产注入钩子/资源权威。轻量独立common头避免改动所有FileSystem头消费者，实现在既有base_file_system.cpp，测试复用Rocks bundle/原FS/独占UTF8与空格目录。先缺信息真实RED，再实际本机有效/无效/不存在路径、父子目录容量及旧helper相邻，按依赖闭包构建；不全存储/CBO/Linux/sanitizer，Windows证据不当Linux验收。该基础不等于磁盘水位或T7整体完成，P0/P1继续。

2026-12-11 有界RG选择入口远端整合通过：审查并无冲突合入origin/cbo_20261204的33717a1a402（CBO列生命周期局部探索及验证证据，无存储/规范交集），合并7c5a1168890后实际host/扩展/测试/program依赖闭包构建成功。存储6源码保持合入前一致；新六产物/源码前后哈希一致，选择/预算/单iterator/宽描述符/真实WAL、原已分析统计default+CBO、SQL硬等待及全部11个Rocks SQL文件共17项通过、0跳过、5秒。见storage_compaction_selection_checkpoint.json独立integration阶段；不与合入前1/42项合计，不重复全存储。P0/P1及后台债务消费者、原待确认租约范围、维护准入/新RG默认与综合治理继续。

2026-12-11 T5/T6原有界RG选择入口切片通过：对照原a81b9c3987193bceab22da8cbc02a3735b1caa6d的Tablet::Compact及ScheduleMaintenance每步max_groups=1，StageNextCompaction沿原RG目录按after/through续扫、冻结原pass上界，最多准备一个有债务RG；干净跳过，Delta列fold，bitmap或显式模式行rewrite，全部复用StageCompactionData，不另设比例阈值。检查数与累计输入有界，已检查干净RG后余量不足保留原下一候选续扫，首次超限仍拒绝；输入预检容量用原InvalidInput子类型与损坏区分，原子事务/fence/UNKNOWN不变。共用DiscoveryScan的Next/NextKey复用同一关闭/取消/错误路径，原Base fact值上限不变，key-only不复制RG描述符；Native iterator上限1的真实RED后改为每候选返回前释放目录iterator，compaction再取原资源，无扩大额度/新锁或资源权威。原缺入口RED与单iterator RED已GREEN，32列×32批/2048行的描述符超过16KiB仍正确检查；精确输入/续扫、取消/非法scope/陈旧提交、列值及PK、旧视图和选择路径WAL追加前/持久后UNKNOWN重开通过。实际公开/内部头依赖闭包构建成功，冻结6源码/六产物前后一致；最终宽描述符1项与去重相邻42项通过、0跳过，16秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_compaction_selection_checkpoint.json)。只完成原逐RG选择入口，后台自动债务消费者仍待原租约范围建议确认；维护膨胀1GiB/新RG默认、节点及其他水位/软减速、综合恢复/规模和原剩余P0/P1继续。远端新CBO列生命周期改动已审查，无存储/规范交集，另行合入后按实际闭包与针对性整合验证，不将两阶段结果相加冒称全域。

2026-12-11 T7前台SQL硬等待/取消切片通过：真实SQL先复现隐式提交前ClientContext清除deadline而硬等待超过max_execution_time的RED，再复现跨catalog只读参与者提前取走deadline的RED。原RocksStatementState沿成功语句结束保留同查询的隐式提交deadline（含尾部只读语句），仅原有写事务在WAL前既有回调取一次检查；只读参与者不取，显式COMMIT继续当前query deadline，旧语句deadline不影响后续显式提交。复用原锁、上下文时间源及事务/UNKNOWN语义，无新持久权威或版本，不延伸ClientContext整体生命周期、不在WAL后补取消判断。新测试复用原StorageExtension/RocksCatalog/事务管理入口，以微水位验证真实阻塞，覆盖隐式/显式手动取消与超时、跨catalog只读先提交、多语句尾部只读、等待时另一连接读取、取消无数据发布/无recovery/租约归零、恢复后重试与detach重开；五种生成路径作为1个Catch testcase通过。夹具初始同名类型/不完整类型编译失败及配置强持Native owner清理异常、缺活跃事务等已修正并保留失败记录，未当作产品RED。最终实际公开头依赖闭包构建成功；冻结5源码与六产物前后哈希一致，定向1项/相邻29项均通过、0跳过，含真实WAL及全部11个Rocks SQL文件；最终增加多语句控制后因生产条件修正重新验证该相邻范围，未重复全存储或全CBO。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_sql_wait_checkpoint.json)。仅该T7子项完成；原租约范围建议仍待确认、维护膨胀1GiB/新RG默认、节点/其他水位/软减速、持续超吞吐与长快照、综合恢复/规模及自动债务继续，P0/P1保持活跃。

2026-12-11 T7租约进展实证：新增原Catch bundle定向探针，单merge lane下持有租约，真实bitmap memtable flush进入原merge回调后等待；Native写入先准入，随后仅调低同一WBM水位引入真实memtable压力，同步写入进入IsStallActive。释放租约后，不先恢复WBM水位，flush和写入均完成且bitmap/写入值核对通过。此为原生边界可解除等待链的特征验证，结合BaseMaintenance::Run整任务持租约跨Publish/DomainCore::Write的调用链证实进展风险；尚不是自动后台端到端复现或修复验收。已提出一次具体修正建议待用户确认：bitmap专用merge lease仅由原回调持有，Base复用既有节点单任务/工作区/Native写入准入，不新增资源池或提高并发；已批准维护膨胀1GiB保持，资格由真实维护提交识别。未答复前不擅改该边界，其他P0/P1继续。审查合入的优化器比较引用不存在的get_partition_stats_bounded导致真实构建失败；删除该失效比较（已有BaseTableFunction相等判断比较实际get_partition_stats），实际host/扩展/program闭包构建成功。探针1项、相邻13项均通过，0跳过，含bitmap/WAL持久化、普通准入、后台、已分析统计及实际SQL事务/DML；不重复全领域，不冒称维护准入或新RG默认已完成。见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_merge_lane_progress_checkpoint.json)。

2026-12-11 用户确认维护写膨胀准入建议：仅持有原 merge lease 的维护提交，在同一 NativeResources/宿主权威下沿原公式按需准入，每任务膨胀上限默认 1 GiB、保持可配置；前台普通写膨胀 128 MiB、原维护工作区 1 GiB、原子写批 128 MiB、共享 WBM、原事务与 UNKNOWN 恢复语义保持。本项从待确认转为实施，覆盖以下相反等待记录；确认不等于代码已修改或验收通过。实施须先核对单 merge lane 下维护任务、bitmap 回调与 WBM flush 的租约生命周期，避免等待自身持有资源，当前仅有静态疑点、尚未复现，不能自行拆分资源池或扩大并发。完整 524,288 行 RG 重写须从当前 WAL 前容量拒绝转为持久发布及重开验证，随后再验证新 RG 创建默认；P0/P1 继续。

2026-12-11 T7单tablet硬/恢复切片通过：原512MiB软/1GiB硬/256MiB恢复可配置并校验次序，原PendingByteUpdates提取有界正净增长事实（全局净零的混合DDL/INSERT仍检查增长tablet），原Commit在同domain.gate/fence内判断，等待释放提交锁、不持Native写入/merge租约；原25ms检查、stop token和SQL InterruptCheck接通，回调在锁外。滞回为有界运行时派生状态，256字节/项按需计入既有宿主预算、原元数据上限控制，64项清理/恢复返还；不加持久权威/版本/事务协议，不刷新快照或改冲突粒度。自身批达到硬限明确拒绝以免等自己，默认256MiB私有容量低于1GiB硬限。原producer消费阻塞信号，使低于软水位的年轻已提交数据也可提前封口落地；旧fence变动仍REJECTED，由新事务重试。缺等待及后台不进展真实RED后GREEN，5项定向与26项相邻通过，覆盖跨请求滞回、取消/回调、无关表进展、多表净零、低async和真实WAL前/持久后UNKNOWN唤醒与重开。公开头实际依赖闭包构建成功。本次full347项实际346通过/1手工夹具失败/0跳过、129秒，冻结一致；唯一夹具漏传新增scope容量，按生产补齐后14项复测全通过，生产源码和其余五产物未变，保留346项证据、不机械重跑或篡改full为全绿，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_pending_tablet_hard_checkpoint.json)。节点/内存/磁盘/文件数、软减速、SQL真实等待及T7/T8综合/规模、原待确认维护准入、新RG默认和自动债务仍开放，P0/P1继续。

2026-12-11 新RG目录容量切片通过、维护准入仍待确认：原4MiB内，writer按Page向量真实capacity在reserve前计入旧/新两份峰值及编码暂存，reader沿原目录遍历按认证页数预分配，显式计入原始元数据与排序范围；CanStartRowGroup共用容量/暂存预测，旧512字节粗页计量已删除。原Base2、4MiB/读取子范围上限、RG/ordinal/事务不变，未另建格式/权威或增加目录预扫。原64列128,000行处RED现可写261,120行并全列读取；256KiB全投影拒绝且释放，单列成功，8KiB微例合法文件由3降2；bitmap524,288行域交错262,144位及原catalog merge/重开通过，64KiB债务触发保持。真实完整RG重写已预备525,334记录/26,434,728字节，按原式733,869,696字节（约700MiB）Native膨胀超128MiB，发布批在WAL前拒绝、旧RG/PK/数据完整；这是未完成容量适配的特征验证，不是新RG整体验收。此前每任务维护膨胀1GiB提议仍待原问题答复，未改准入或创建默认。审查FF合入b36227f08a1优化器改动，实际闭包构建成功，4项定向/32项相邻/6项整合通过；冻结6源码/六产物前后一致，一次全存储342项通过、0跳过、130秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_rg_geometry_capacity_checkpoint.json)。继续维护准入/新RG默认、自动债务选择、硬背压/恢复及规模工作，P0/P1未完成。

2026-12-11 新 RG 容量实证及待确认项：显式524,288行/128MiB，64次8192行小事务持久攒批并完成落地，完整RG重写已生成524,288输入/输出行、525,334条原子批记录、26,434,728序列化字节；Install按原公式需要733,869,696字节（约700MiB）膨胀准入，原普通批128MiB上限拒绝，该发布批尚未追加WAL。已单独询问用户：仅持有原merge lease的维护提交沿同NativeResources/宿主按原公式按需准入，建议可配置每任务膨胀上限1GiB；前台128MiB、原1GiB工作区/128MiB写批/WBM与原子事务保持。待答复前不修改此项，不能由此前输入/输出2GiB批准推定。此为新几何下的实际容量冲突，不重开已定资源复用边界；不重复提问，其他P0/P1继续。bitmap524,288行域交错删除262,144位、编码超过64KiB且原catalog merge/重开通过；原64KiB只是债务物化触发，保持原值。独立宽表目录在128,000行处耗尽原4MiB：继续以原预算按实际页容器容量预分配/计量，并显式计入编码暂存；原Base2和RG/ordinal不变，完成后才记验收。新RG创建默认继续保持旧值，不能将容量探测通过当整体适配完成。

2026-12-11 T6 健康 L0 自动聚合切片通过：原 StageDueL0BaseRelocation 消费同表/tablet 的派生 scope/文件发现，以原 F、认证目录和当前 manifest 引用证明有界选择完整文件的有效 RG 集，至少两个 L0 文件；按已确认累计物理字节或首次发布时间两路触发，年龄不被新文件重置，年龄单独触发须实际选中到期文件。超预算文件可有界跳过，不能部分选择，也不使年轻文件提前整理；原 StageBaseRelocationData 保持 RG/ordinal/PK/Delta/bitmap/head。原 worker 同一 producer/节点单任务/merge lease 轮转 pending、碎片、L0，按 table/tablet 续扫，不留空闲快照；L0 job 128RG 上界容纳两个原64RG落地输出，并继续原2GiB输入/1GiB工作区/128MiB写批/2GiB输出，未增加资源、锁、线程或持久权威。原 WriteBaseGroups 复用已有 CanStartRowGroup 和页数计划，在目录预算不足时于完整 RG 间封口，旧两阶段分支与测试探针已删除。缺入口、后台未消费、首个超预算文件阻塞、年龄误触发和8KiB目录预算均真实 RED 后 GREEN；6项定向18秒、30项相邻15秒，含共享文件部分退役、Delta/bitmap、精确大小/年龄、预算/取消/陈旧提交、零async/只读/跨tablet及真实WAL两窗口。实际公开头依赖闭包构建成功，最终闭包仅 repository 目标，无旧依赖遗漏；冻结源码/六产物前后及闭包复核哈希一致，全存储一次339项通过、0跳过、120秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_l0_merge_background_checkpoint.json)。未冒称GiB/TB规模或吞吐验收；新RG默认及容量适配、自动Delta/bitmap债务选择/调度、硬背压/恢复及规模验收继续，P0/P1未完成。

2026-12-11 T6 L0 发现基础与已确认输入适配切片通过：原 F 更新入口同批维护按表/tablet 的 L0 有效物理文件索引、整文件字节/文件数及去重候选 scope，普通发布/落地/fold/rewrite/搬迁/有界 DROP 复用；部分 RG 退役不减整文件字节，最后引用退役才减，L1 排除。原 F/manifest/目录仍为证明，候选不代表达到大小/年龄阈值；原全局 F 和新增 scope 发现共享有界快照游标，逻辑 ID 续扫、EOF/取消释放、错误保持。内部 catalog 23 拒绝旧 22，Base/YHBU 不变。用户本次确认的维护输入默认已改 2 GiB、可配置，原页流式读取/IO、1 GiB 工作区/128 MiB 写批/2 GiB 输出/前台额度保持。缺失计量及 catalog 前缀冲突真实 RED 后 GREEN，跨表/tablet 255/256/最大合法值、1 KiB 快照元数据重开、共享文件部分退役/旧视图及真实 WAL 通过。审查 FF 合入 dae8781bdf7 的优化器 DISTINCT 改动，实际依赖闭包构建成功，相邻 15 项通过；冻结源码/六产物前后哈希一致，全存储一次 334 项通过、0 跳过、105 秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_l0_scope_discovery_checkpoint.json)。不冒称 2 GiB 文件规模验收；实际 L0 大小/年龄选择及后台消费者、新 RG 默认、自动债务选择/调度、硬背压/恢复继续，P0/P1 未完成。

2026-12-11 用户确认维护输入预算适配建议：每任务 max_input_bytes 默认改为 2 GiB、保持可配置，继续原页流式读取与 IO 限流；原 1 GiB 工作区、128 MiB 元数据批、2 GiB 磁盘输出及前台容量不变。超限按完整 RG 预算选择或明确拒绝，不拆散原子任务、不按输入大小机械放大内存。原待确认输入问题关闭；默认值适配与边界验证继续实施，确认不等于验收。P0/P1 持续推进。

2026-12-11 新输入容量决策已提出、尚未确认：现有维护max_input_bytes默认128MiB，约1GiB的L1有效数据或新128MiB RG加目录/Delta可能无法在该额度内作为完整输入处理。建议单独将每任务输入默认改2GiB并保持可配置，继续原页工作集/IO限流，1GiB工作区、128MiB元数据批、2GiB输出及前台原额度不变；超限按完整RG预算选择或明确拒绝，不拆散原子任务。此前用户确认的2GiB仅为磁盘输出，本项不得由其推定授权。已通过异步问题提出，未答复前不改原128MiB输入；当前行重写文件打包和其他独立P0/P1继续，不重复提问、不暂停目标。

2026-12-11 维护磁盘分额切片通过：原CompactionOptions新增max_output_bytes默认每任务2GiB，flush/纯搬迁/fold/rewrite和prepare共用累计私有文件计量，文件不再混算到原Rocks原子批；原128MiB写批、1GiB工作区、前台16MiB元数据及256MiB私有Base/pending容量保持。原env.GetFreeSpace在写文件前保守检查文件硬容量+写批上限，prepare再核对实际原子批空间，不新增预留权威或替代T7水位治理。四条路径旧限制真实RED后GREEN，精确输出边界/元数据批独立拒绝/两阶段空间不足及清理通过；实际依赖闭包构建成功，相邻119项通过，冻结5源码/6产物前后哈希一致，一次全存储328项通过、0跳过、103秒，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_maintenance_output_budget_checkpoint.json)。输入128MiB适配、重写多RG打包、新RG默认、L0聚合及硬背压/恢复仍开放，未以小边界反例冒称2GiB文件规模验收，P0/P1继续。

2026-12-11 用户确认维护磁盘输出预算适配建议：维护任务的临时 Base 磁盘输出单独计量，每任务默认上限 2 GiB，并检查本次输出所需磁盘余量及必要保留空间；前台外置私有 Base 与待落地载荷共用的原 256 MiB 容量不变，原元数据、PK/Delta/bitmap 原子批及内存/工作区限制不变，不按文件大小机械放大。继续复用原 NativeResources、文件 owner 和提交/回收边界，不新增资源或事务权威。此项不再待确认；配置、流式输入/输出及失败清理仍须实施和验证，确认不等于验收。P0/P1 持续推进。

2026-12-11 用户已确认 Native 新增 Base 载荷准入适配建议：普通记录的原准入算法、默认 write_headroom_bytes=128 MiB 及其容量合同保持不变；新增 Base 载荷在同一 NativeResources 内按需扩展准入，继续受既有宿主内存、共享 WBM 和已确认载荷上限约束，不新增固定预留或资源权威。外置私有 Base 与待落地载荷共用原 256 MiB 容量，普通事务默认 16 MiB、大小批路径分界 128 MiB 均保持。本项从待确认转为实施，不以确认代替实现或验收，以下相反等待记录仅为历史。P0/P1 持续推进。

2026-12-11 历史提案（现已获上方用户确认）：原 NativeResources 默认 write_headroom_bytes=128 MiB；TryAdmitWriteBatch 始终按 5×2×4 MiB 固定 arena（40 MiB）+整个原子批字节数×16+每条记录512字节准入，因此可提交批实际略低于5.5 MiB。新增待落地载荷即使在已确认256 MiB私有容量内，仍会在原默认节点准入处被拒绝。已单独提出建议：原普通记录算法/额度保持，新增 Base 载荷在同一 NativeResources 内按需扩展准入，继续受既有宿主/WBM/载荷上限约束，不新增固定预留；当时等待用户确认；现按上方确认实施，不擅改原普通记录16倍/节点默认或128 MiB路径分界。已确认的资源复用边界和前一项普通/载荷分别计量不重开。等待期间推进不依赖该决定的 Base 落地操作。

2026-12-11 用户已确认待落地载荷预算适配建议：原元数据/PK/Delta/bitmap 保持 StorageOptions.max_transaction_bytes 默认 16 MiB；待落地 Base 载荷复用原 max_private_base_bytes 默认 256 MiB 容量另行计量，外置私有 Base 与待落地载荷共用该容量，不能各领一份。包含载荷的 RocksDB 原子批按受控组合准入，仍受节点内存/WBM 等既有资源限额约束；不新增资源权威，不降低已确认 128 MiB 大小批分界。该项不再待确认，实施及验证继续，详见[任务记录](storage_base_implementation_plan.md)。

2026-12-10 用户已确认此前三项建议：新增文件/落地配置采用节点默认、表覆盖、tablet 沿用所属表，节点背压保持节点统一控制；同语句同 tablet 未压缩用户列页字节（含页头）达到 128 MiB 时大批直落 Base，否则持久攒批，两路共用原事务/RG/ordinal 规则；GC 采用目标文件的持久引用、退役、快照水位、pin、完整身份作有界安全证明，不逐候选全表检查，无关文件损坏仍由读取及恢复检查报告。三项不再待确认，继续推进 P0/P1；未决的新设计仍须先提出。

2026-12-10 最终 review 与阈值已获用户确认，覆盖下方相反历史口径：RG 524,288 行/128 MiB 是原整批追加封口阈值，字节含原用户列页头，文件硬上限严格；提前落地同时封口 RG；保留大批直落 Base，小批持久攒批；schema 合并仅沿用原安全规则；独立任务不共享输出文件，任务内多 RG/多文件并原子发布；L0/L1 配置变更只影响新文件，不强制重写旧文件。碎片 50% 且至少 64 MiB、待落地 30 秒、L0 小文件 256 MiB 或 10 分钟，以及全部背压水位/恢复行为见[已确认方案](storage_base_compaction.md)第 3、5、6 节。新增配置作用域/修改接口、大小批路径选择条件尚未定案，实施前须提出；不是授权实施者自行补设计。本次仅更新文档，未启动新方案施工。

2026-12-10 用户已确认方案及默认值：RG 524,288 行或 128 MiB 未压缩逻辑载荷先到封口；L0 目标 256 MiB/硬上限 512 MiB，L1 目标 1 GiB/硬上限 2 GiB，文件按实际物理字节含目录/校验计量，文件数默认不限，均可配置。Delta 4096 行范围保持，相关预算必须验证。见[完整方案](storage_base_compaction.md)。下方“供 review/具体配置数值待收敛”中 RG/L0/L1 大小已由本项定案；碎片/落地阈值和混合 schema 输出规则仍未冻结。实施继续暂停。

2026-12-10 新确认方案已完整整理供 review，见[Base/compaction/持久攒批方案](storage_base_compaction.md)。仅 L0/L1、同表同 tablet 多 RG 共享不可变文件、RG 不跨文件；按 RG 做数据合并，按文件回收碎片，允许部分 RG 退役；纯搬迁不变 RG 身份和 PK。已提交未落 Base 数据与提交关联状态共 RocksDB 原子域持久化，后台生成 Base，replication 延后。该文覆盖以下相反历史口径，实施/验收仍待完成，具体配置数值与混合 schema 输出规则尚待收敛；不恢复已暂停实施任务。

最新状态（2026-12-09）：G1、P1—P4、S1—S5已完成当前Windows阶段验收；S6维护/资源/真实进程恢复尚待完成，S7后续推进。以下旧状态摘要仅保留历史上下文，当前阶段以主跟踪及storage_s4.json为准。sanitizer、Linux验证和分布式按用户最新指令暂不执行。

2026-12-08；状态：主要架构选择已由用户逐项确认；规范、MySQL程序及存储S1、S2已完成当前Windows检查点；S3推进中，S4—S7仍待实施，S2/S3组合独立review待结束后执行。本文件记录最新口径，覆盖旧设计和讨论中的相反提案。

## 已确认，不再反复讨论

2026-12-09纠正：用户最新要求是迁移原设计，禁止擅自重构，优先于下方实施者自行形成的设计。incarnation、每行operation及列0生命周期已从生产路径删除，INSERT恢复Base追加；RowIdentity/重复PK及额外Delta版本仍按主文档C7核对，不能将历史文档中的“继续保留”视作用户授权。已确认的外置Base、Delta RocksDB、共享catalog原子域及DuckDB事务接入保持不变。

- 2026-12-09用户确认沿用旧物理定位模型`tablet + rowgroup + ordinal`，不增加独立rowset层。group ID不复用、槽位不重新绑定；保持位置的列合并保留group，位置变化须分配新group并原子更新定位；manifest用于已确认的原子发布，新增身份/版本合同依主文档C7按原实现纠正。规则见[存储合同最新修订](storage_contracts.md)。当前Windows定位收敛切片已验证，见[证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_rowgroups_checkpoint.json)；S6维护/资源/恢复及P1仍活跃。
- 基于当前D盘DuckDB仓库二次开发；不迁旧GPORCA/Velox/执行桥，不改另一优化器主线的职责和状态。
- 迁移重构MySQL dbclient/dbserver、replxx/indicators源码及许可、通用开发规范；旧数据集和测试工具不搬。
- 原生存储保留，独立后端完整接入DDL/DML/事务和原生DataChunk；首批BIGINT/DOUBLE/BOOLEAN/VARCHAR，单列BIGINT/VARCHAR显式PK，Rocks CTAS暂拒绝，使用建表加INSERT SELECT。
- Base载荷存独立不可变列式文件，不存RocksDB value；文件内列page/索引按需访问，不一page一文件。
- Delta只存RocksDB，不设置额外封存Delta文件层；引擎逻辑compaction直接将Delta合并到新Base。RocksDB自身LSM compaction不是该逻辑合并。
- Delta与提交必需的本地状态处同一物理RocksDB原子域，包括PK定位/约束状态、行删除与版本、事务收据/提交generation、当前Base manifest及已吸收Delta范围等；不同职责可用CF/namespace隔离。不能把这些状态分到独立DB后仍声称单WriteBatch原子提交。
- Base文件先持久化/校验，再在本地原子域发布引用；旧Base和Delta按快照/租约/恢复安全边界回收，不覆盖并发新更新。该顺序与UNKNOWN恢复是正确性要求，不能当可选优化。
- 单机首版每attached Rocks catalog一个Delta DB，表/tablet按namespace隔离，提供该catalog内多表/本机多tablet原子事务。不是每tablet独立实例，也不是整个节点所有catalog强行共DB。
- 本轮不实现FE；只保持查询/catalog/存储职责分离、稳定逻辑ID和schema/快照/manifest版本、可扩展接口。无FE进程、元数据服务、RPC或选主/复制施工；不把本地指针/路径设计成未来节点间合同。
- 事务隔离为snapshot isolation+读己之写，默认持久提交，不承诺serializable；跨attached catalog写入遵循当前DuckDB限制。未来分布式原子性需独立协议。
- 分布式运行时、复制/2PC与未来行存不在当前已承诺实现范围；原E盘专项继续暂停。D盘当前SSD，环境路径按硬件重新探测。

## 本轮主要选择的确认记录

| 顺序 | 问题 | 用户已确认 | 影响边界 |
| --- | --- | --- | --- |
| 1 | Delta物理实例/本机事务域的粒度 | 每attached Rocks catalog一个Delta DB，表/tablet按namespace共享；同库多表和跨本机tablet原子事务 | 必须验证命名空间、shared owner、维护干扰和同库事务；不为跨DB事务作承诺 |
| 2 | 本轮FE | 现在不做，以后再说；结构上不能硬性妨碍未来落地 | 当前本地catalog事务所需状态与Delta共域；不做跨FE持久化副本双写，不预建空远程框架 |
| 3 | SQL事务隔离 | snapshot isolation+读己之写，默认持久提交，不承诺serializable | 验证写写冲突/快照稳定及读己之写；不能用同一“事务支持”标签掩盖允许的写偏差 |

以上三项已确认，不再反复请求相同批准。剩余文件布局、Delta粒度和维护策略由实施者审计收敛。外部载体当前按本地SSD实现作为实施选择，保留DuckDB FileSystem/对象句柄边界；用户未要求本轮远端存储产品交付，实际对象存储/HDFS支持仍列独立验收，不以抽象存在冒称通过。

## 技术上必须设计，但应由实施者先审计收敛

| 顺序 | 技术事项 | 要形成的具体结果 |
| --- | --- | --- |
| 1 | Base文件容器/布局与DuckDB复用边界 | S1已审计选定独立不可变列page容器v1、按列目录和分层SHA256，复用FileSystem/allocator/BufferManager/LZ4/mbedTLS；具体合同见storage_contracts.md。实际读写/持久化/DataChunk边界在S2验证，不直接把原生数据库文件当可搬运segment |
| 2 | Delta键值粒度与稳定行身份 | 每事务列批/行范围/提交次序及PK+创建事务/序号继续保留；物理定位已收敛为tablet/rowgroup/ordinal，旧rowset/epoch类型已删除。全消费者/格式改造的当前Windows切片见storage_rowgroups_checkpoint.json，S6后续维护/资源/恢复仍待完成 |
| 3 | Base/Delta/本地catalog快照与事务协议 | SnapshotId/SchemaVersion/manifest/Delta可见水位、私有写集、statement固定overlay、防Halloween、DDL rollback、commit收据/UNKNOWN；先形成状态机与故障窗口表，再写代码 |
| 4 | compaction与资源治理 | 按rowgroup/列债务与实际读合并成本调度，列段替换粒度、写放大、前后台份额、持续写入超过合并能力的背压、取消/关闭安全。目标有界债务，不每次Delta清零 |
| 5 | 长快照/历史回收与大事务 | 最新可读Delta和历史保留分别计费；默认保留所有活跃快照所需版本，不静默过期；写集/历史硬边界资源不足在发布前明确失败。若要自动终止老查询或持久历史保留SLA，另给用户具体策略确认 |
| 6 | 第三方与构建闭包 | S1已迁入固定RocksDB最小生产闭包及完整许可，目标级C++20/统一CRT，与原生Parquet共享LZ4，默认OFF无Rocks目标；CRoaring等仅在后续实际消费者出现时迁入所需原语。Linux和正式发布平台验收仍保留 |
| 7 | 接入与测试 | 原生Catalog/scan/sink/MERGE、统计及CBO可选路径、协议/取消/进度；现有DuckDB runner覆盖新边界，旧工具不迁、旧成绩不当新验收 |

这些事项多数影响正确性/性能，是本轮必须解决的活跃工作，不可仅登记遗留后关闭专项。各阈值和文件大小先由计数/实验校准，不向用户索要无证据常数。

## 后续独立范围

更多类型/复合PK/无PK表与CTAS、任意ALTER/外键/触发器、真实分布式事务/复制/在线迁移、行存及跨存储同步、对象存储平台与长期soak，分别保留验收边界。是否提升为当前范围须明确调整，不提前背负旧数据格式兼容。
