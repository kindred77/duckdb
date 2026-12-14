# Base页输出复用与直接解码验收

2026-12-14，P1/T3局部切片。小证据见[检查点](Base页输出复用检查点.json)，原始数据保留在F:/db_test_data/storage_tuning_20261213。关键路径整体尚未对齐。

## 机制与边界

原ReadPage先解码成独立向量，ReadRange再Append到另一个结果缓冲。新实现复用现有codec注册表和原生DataChunk/Vector能力：

1. 请求精确覆盖一个完整物理列页时，转移解码DataChunk，通过Move/Fuse组合列；VectorCache一并转移，保留真实容量和owner。没有仅Reference后遗留空目标缓冲或伪造GetCapacity。
2. 请求跨多个完整物理页时，AppendColumnPageInto复用同一解压、长度、类型、NULL/padding/原始NULL位图和解码验证，原生Writer按目标offset直接写入已准入的私有单列缓冲。目标类型、flat状态、容量先核验；ValidityMask::SliceInPlace仅恢复新写范围的valid位，保持旧NULL前缀和字符串arena。
3. 部分页、跨页中的边缘片段、离散选择与共享解码缓存继续按原路径复制；各列可以混合。全部列成功后才替换调用者output。Append工作空间失败时可被部分修改，但它只属于私有staging，不能当作用户输出回滚；损坏/中断不发布半批。
4. 单次完整任务的既有cache.index_rows=false只在PrepareFullPageTask构造：预检只读Delta，Base随后消费一次，成功后sources.reset，失败cursor fenced。该模式保留原cache owner/准入、快照、文件目录和layout证明，取消无复用机会的解码值缓存。index_rows=true的重复选行、PK/late仍保持不可变解码缓存并复制到可变结果。

没有改table/tablet/RG/ordinal、不可变Base、PK/累计Delta/持久delete bitmap、磁盘格式/编码ID、逻辑分页/输出批次、提交/sync/UNKNOWN或资源权威。原SHA256、所有解码与错误检查保留，过滤职责未改。节点内转移运行时owner；未来多节点各自执行同一供数，不把指针当持久/跨节点身份。

## 工作量与资源

新增三个独立诊断计数：copied为完整Append/Scatter成功复制的单元，reused为完整解码列页转移的单元，decoded_direct为完整物理页直接写入目标的单元。它们不同于此前Base批到ReadData staging的base_cells_reused，不冒充最终输出、物理盘IO或唯一行数。base_copy_ns包括输出阶段的小量Move/Fuse时间，非纯memcpy CPU。

完整列页转移省去第二个目标向量；多页直接解码沿用原目标分配，省去每页临时解码向量及其后复制。所有payload/目标仍由原BufferAllocator与已准入页workspace承载；没有新队列、增长缓存、默认额度或更长的未返回行生命周期。结果保留VectorCache和字符串heap；部分/离散选择继续复制以满足原输出计费和生命周期。RSS采样混合准备/双方/oracle，不据此宣称单侧独占内存或固定峰值下降。

## 验证与正式比较

旧实现base_page_output_red_01和v2_red_01均真实失败于8192单元二次复制，值/容量等检查先通过。单页与65行物理分页的多页用例验证4096行结果、NULL、非内联字符串、真实容量/Reset、reader结束后仍有效及部分页复制。共享缓存用例修改非NULL输出-1为999再读，确认不会污染原页。codec独立检查NULL前缀、脏后缀恢复、容量上限。

v2_adjacent_01实际38项通过，覆盖4种类型、选择/私有/旧快照、损坏、budget、取消/输出owner、恢复WAL、行目标和SQL profile。性能结束后4项复核包含其中3项加强/重叠及1项新增公开PrepareFullPageTask保护：64行物理页、单逻辑页、127行输出批，检查完整值/NULL/EOF及零二次复制。不能说成42个不同用例；原实际RED不改写为该后加保护的新RED。未跑全领域、sanitizer或未启用核心C++套件。

正式A包含同一公共codec append能力但旧Base读取仍复制，B只改变Reader输出和单次任务解码值缓存消费。benchmark函数、诊断schema、数据/配置保持，完整源码/测试/六模块/配置重放期间不build；四run均33记录、4计划、4份source观测，schema与冻结通过，最终逐SHA恢复B。

| run | 数值Rocks/Native ms | 文本Rocks/Native ms | 完整供数 ms | 供数输出阶段诊断 ms |
| --- | --- | --- | --- | --- |
| A1 before_valid_01 | 55.775 / 15.800 | 102.045 / 26.729 | 65.111 | 6.881 |
| B1 after_valid_01 | 38.851 / 8.946 | 48.924 / 18.483 | 56.401 | 0.118 |
| B2 after_valid_02 | 38.624 / 8.986 | 50.068 / 18.854 | 57.147 | 0.112 |
| A2 before_valid_02 | 39.299 / 8.876 | 55.691 / 18.021 | 64.221 | 7.027 |

A1后续查询与Native/preloaded控制共慢，保留原始样本，不报55→39或102→49的固定倍率。完整供数两侧均1040页/6807284B、532480行，二次复制1064960→0、direct=1064960；数值和文本各投影一个源列、各520页，复制均532480→0，direct=532480，完整值/类型和实际源行保持。数值墙钟改善小，文本和供数较稳定；接受真实复制/分配工作减少，不把计时波动归为额外CPU/IO原因。

默认八查询五状态base_page_output_five_states_01通过（97秒），545记录=500计时+45工作量、80计划，schema/冻结一致；完整值/类型、旧快照、Delta/bitmap、rewrite与回收门通过。

| 状态 | 完整聚合Rocks/Native ms | 供数copied / reused / direct |
| --- | --- | --- |
| clean | 71.342 / 24.514 | 0 / 0 / 1064960 |
| sparse | 70.925 / 24.256 | 0 / 0 / 1064960 |
| dense | 91.590 / 25.732 | 0 / 0 / 1064960 |
| hot_deleted | 106.044 / 26.406 | 532220 / 0 / 532480 |
| rewritten | 80.417 / 25.989 | 0 / 1064700 / 0 |

clean非PK文本范围59.444/Native7.283ms、低NDV分组78.723/34.886ms，仍明显落后。上述为本版本代表成绩，不能将跨版本差值单归本片；单线程热态/手工Base、无pending独立计时，不替代默认并发/冷态/超RAM/多tablet或发布稳定性门。

## 未接受原型与下一步

v1只有单物理页转移，35项功能虽过，真实查询仍全部复制，未验收。它促成当前多页直接解码与单次预备缓存修正。v2早期before/after报表漏了direct标题，保留为CSV_SCHEMA_DEFECT参考，不当正式三计数基线；修正后重取上述正式ABBA，并让原F driver校验列数/缺失字段，不覆盖旧raw。

下一步细分dense Delta约20–28ms中的取值、原格式解码、ordinal定位与散写；不能把整个阶段归给未经测量的Roaring.select。其余供数准备、字符串、非PK/聚合与DML扫描继续按绝对用户成本排序。P0持续负载/容量及P2 PK/写入维护保持活跃，T4过滤职责待确认、T6延期不变。


ac7efba68f4独立提交后正常合并远端b94855513d5。公共CBO头/实现和完整加载链重建通过；恢复formatter附带重排的旧hot Delta测试后再建bundle，base_page_output_merge_green_01实际26项/37秒通过（0skip、冻结一致），含新preflight/codec/owner、源/统计/归档/行目标、private与5项聚合集合/统计SQL。最终源/六模块/配置另存base_page_output_merged_modules_20261214a，生产/codec/benchmark相关源逐SHA仍与计时B一致；后加用例和CBO集成身份分开，不回填原ABBA或545记录，也不把未启用核心C++测试算通过。


再次正常合并远端64e82d12fb9的CBO语句检查/SelectPlan模板后完整加载链通过，base_page_output_statement_merge_01同组26项再次通过（37秒、0skip、冻结一致），不累计为新增26个不同测试。最新模块/源/配置另存base_page_output_statement_merged_20261214a，旧b948集成和性能原身份保留，Base/codec生产源码不变，整体目标active。

## 字符串页批量申请候选：未接受（2026-12-15）

复用原StringHeap/Writer的候选在遇到首长串时预检剩余offset/NULL，求长串总量后一次申请私有backing并复制；全inline/NULL保持单遍、不借用最终输出的输入所有权，无格式/模型/预算变更。原生allocator观察器先预物化值数组，隔离长串区增长，修正red_02确认4096行全长/混合页分别7/6次分配；候选降至最多1次（压缩另1次解压）。UTF8/NUL、short/NULL前缀、append、输入改写/临时chunk销毁后的值与分配归零均通过。

资源反例一：无guard候选对16781312B长串聚合申请出32MiB单块，超出原普通16MiB块边界；large_red_01真实FAIL。修正为payload≤原ArenaAllocator::ARENA_ALLOCATOR_MAX_CAPACITY才可批量申请，大页沿原逐串单遍。资源反例二：已有约2MiB数据留在4MiB块时，整批追加9MiB忽略余量，累计20MiB而原增长只需12MiB；append_red_01真实FAIL。最终只对空arena批量申请，已有/复用arena保持原路径。bounded_build_03六目标实际9步/20.882秒通过，bounded_green_01为17项11秒、0skip/冻结通过，包含两个资源门与原codec/Delta/Base输出/可见性/多tablet相邻。此为候选正确性/资源门，不能单独作为性能接受。

前一无guard ABBA完整保留于string_arena_after_20261215a，不能冒充最终guard版本；最终有界版本另做A1/B1/B2/A2及一次矛盾复核，均33记录/65字段/4源、结果/类型/旧视图及冻结通过，A/A2和B/B2/复核输入精确相同，五条非时间work逐项相同。最终源/六模块/cache/driver及summary/decision在F盘string_arena_bounded_20261215a。

| 正常中位ms | A1 | B1 | B2 | A2 | 同B复核 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 数值SQL控制 | 38.4305 | 38.1755 | 45.7445 | 38.4320 | 38.2435 |
| Native数值 | 9.0505 | 8.9245 | 10.3000 | 9.0985 | 8.8860 |
| 文本SQL | 49.3405 | 49.1075 | 58.2440 | 49.0775 | 49.4125 |
| Native文本 | 18.7860 | 18.6390 | 21.5185 | 19.2835 | 18.4105 |
| API供数 | 55.2800 | 56.6500 | 66.6350 | 55.6320 | 57.2345 |
| 预载数值控制 | 12.9250 | 12.9285 | 14.7820 | 12.8525 | 12.9855 |

B2计算控制共同慢化保留、不删除或改标INVALID；补一次同源/同模块复核后，API仍稳定慢约1.0–2.0ms、约2–3%，不能只拿SQL中位重叠或分配次数下降接受。独立复核ReadData54.5112ms、decode13.764ms、auth22.0602ms；旧A2为53.7018/12.8189/21.9883ms，prepare/visibility基本同档，支持解码新增遍历有可归因成本。该实现拒绝落地，未宣称CPU/端到端收益；早期B SQL小幅改善也不代表最终接受。

当前base_codec.cpp和test_scan_predicates.cpp已逐SHA恢复原接受版本，移除未接受生产代码及其特定性能断言；候选源/测试/二进制与所有失败保存在F盘before/red/large_allocation_red/append_allocation_red/bounded归档。源使用新mtime触发真实重建以消除候选对象残留，回退验证待记录。接受的HashBuffer等旧切片保持。分配/复制减少方向仍活跃：原型失败只否定“额外suffix遍历换批量backing”这条实现，下一优先检索现有owned buffer/向量owner接口，评估把已解压内存安全交给结果，或其他无需额外offset遍历的机制；先证明生命周期、预算与故障边界，不擅改格式/逻辑设计。

回退构建前审查097ecd0f433/e59bbc75d74：CBO区分throwing规则局部限额与阶段预算，已完成探索闭包按原局部证明复用，无规则阶段保留原登记；throwing限额/全局依赖继续重新验证。正常合并后一次重建六目标，同时重编已恢复base_codec和test_scan_predicates以去除候选对象；定向覆盖原codec/Delta/输出/可见性、多tablet及CBO实际源/固定点/规划事实/early-staged。不重复被拒原型ABBA或旧长窗口；核心C++门关闭，不冒称195项远端单测本机已执行。

回退及合并验证已完成：restore_merge_build_01实际19步/77.449秒，日志确认恢复后的base_codec.cpp/test_scan_predicates.cpp均真实重编，不留下候选对象；restore_merge_green_01为22项17秒/0skip/冻结通过。两个源码逐SHA等于候选前接受版本，最新源/六模块/cache/两driver与调度公共头归档string_arena_restored_20261215a；本轮只提交评估和回退证据，未把候选留在生产代码或普通测试。

下一所有权检索已确认原Vector::AddAuxiliaryData/AuxiliaryDataHolder和VectorBufferHolder可承载已有owner；StringVector::AddHeapReference只保存另一向量的auxiliary set，并不自动保留其普通原始data buffer，因此不能直接借它宣称已解压buffer已获所有权。后续先验证压缩串页首次长串时的已有AllocatedData接管、GetAllocationSize/硬预算、失败路径、Reset/append/保留输出及取消边界，尤其避免scratch复用时累积历史owner；当前仅登记接口事实与评估任务，未新增holder或改存储模型。

再次推送前共享分支新增1f6944a0f0b，已审查CTE物化内存估计：从原BufferManager读取首块分配尺寸，非空固定物化纳入required，adaptive只计conditional，空输入保持0，执行器/存储未改。正常合并后重建六目标的cost_model公共头依赖，补CBO source/规划事实/early-staged和小型固定/空CTE SQL；回退源码保持原SHA，前次22项codec/SQL门不机械重复。原恢复归档及拒绝候选成绩保持各自身份，不宣称核心CTE单测本机已运行。

CTE后续合并验证：cte_merge_build_01六目标实际13步/73.653秒通过；cte_merge_green_01为9项9秒/0skip/冻结通过，原恢复codec源码两文件SHA不变。cte_sql_01显式debug_enable_cbo=true、max_execution_time=5000，固定物化三行两引用得到9/18、空物化得到0/0，输入身份引用前述gate并核验未变；此为接线/结果门，不证明262144B准入边界。最新源/六模块/cache/driver和cost_model头归档string_arena_restored_cte_20261215a；不重复原型性能或原22项codec门。
