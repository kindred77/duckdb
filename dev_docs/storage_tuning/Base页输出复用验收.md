# Base页输出复用与直接解码验收

2026-12-14，P1/T3局部切片。小证据见[检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/storage_tuning/Base%E9%A1%B5%E8%BE%93%E5%87%BA%E5%A4%8D%E7%94%A8%E6%A3%80%E6%9F%A5%E7%82%B9.json)，原始数据保留在F:/db_test_data/storage_tuning_20261213。关键路径整体尚未对齐。

## 机制与边界

原ReadPage先解码成独立向量，ReadRange再Append到另一个结果缓冲。新实现复用现有codec注册表和原生DataChunk/Vector能力：

1. 请求精确覆盖一个完整物理列页时，转移解码DataChunk，通过Move/Fuse组合列；VectorCache一并转移，保留真实容量和owner。没有仅Reference后遗留空目标缓冲或伪造GetCapacity。
2. 请求跨多个完整物理页时，AppendColumnPageInto复用同一解压、长度、类型、NULL/padding/原始NULL位图和解码验证，原生Writer按目标offset直接写入已准入的私有单列缓冲。目标类型、flat状态、容量先核验；ValidityMask::SliceInPlace仅恢复新写范围的valid位，保持旧NULL前缀和字符串arena。
3. 12 月 14 日版本的部分页、跨页边缘片段、离散选择与共享解码缓存继续按原路径复制，后续更新见[连续部分页直接输出](#连续部分页直接输出)；各列可以混合。全部列成功后才替换调用者output。Append工作空间失败时可被部分修改，但它只属于私有staging，不能当作用户输出回滚；损坏/中断不发布半批。
4. 单次完整任务的既有cache.index_rows=false只在PrepareFullPageTask构造：预检只读Delta，Base随后消费一次，成功后sources.reset，失败cursor fenced。该模式保留原cache owner/准入、快照、文件目录和layout证明，取消无复用机会的解码值缓存。index_rows=true的重复选行、PK/late仍保持不可变解码缓存并复制到可变结果。

没有改table/tablet/RG/ordinal、不可变Base、PK/累计Delta/持久delete bitmap、磁盘格式/编码ID、逻辑分页/输出批次、提交/sync/UNKNOWN或资源权威。原SHA256、所有解码与错误检查保留，过滤职责未改。节点内转移运行时owner；未来多节点各自执行同一供数，不把指针当持久/跨节点身份。

## 连续部分页直接输出

2026-12-18，Windows MSVC Release，基于 0fa7000ca72。F:/db_test_data/storage_tuning_20261213 下 runs 保存隔离运行，evidence/pk_cost_pass_20261217a 保存镜像、源码、哈希与 CSV。partial123red 复现旧版从 4096 行页偏移 3 读取 133 行两列时复制 266 个单元。65 行页布局下两端共复制 136 个，中间 130 个直接解码。

私有 ReadRange 和连续 ReadSelected 将页内范围交给原 AppendColumnPageInto。可直接复制的数值仅复制所需字节，其余复用散写器，通过起点和长度计算目标位置，不分配逐行位置表。按页校验 SHA256、解压长度、有效位、未选行 NULL 载荷及字符串偏移，保留整页工作量计数。等长定宽压缩页临时区也可供首尾片段复用，仍限单列单次调用。缓存持有者继续走原路径。失败只影响私有暂存，全部列成功才发布。

临时测试逐列预读并校验，从行偏移 3开始取 7、133、2048、4090 行。每组 5 轮，每轮连续 100 次，取每轮单次均值的中位数。每 17 行一个 NULL，非空字符串长 80 字节。A/B 分别为 partial124a、partial125b。首组 partial124a 至 partial127a 的 4096 行页 BIGINT 取 133 行为 81.3、87.5、78.9、81.3 µs，且末轮 A 的 65 行页数字列时间突增，原样保留。用相同镜像补做 partial128a 至 partial131a，各组读取字节相同。下表为补测每次读取 133 行耗时，单位 µs。

| 页行数 | 类型 | A | B | B | A |
|---|---|---:|---:|---:|---:|
| 4096 | BIGINT | 81.8 | 78.7 | 78.8 | 81.4 |
| 4096 | VARCHAR | 102.8 | 86.3 | 86.6 | 102.3 |
| 65 | BIGINT | 15.3 | 11.9 | 12.1 | 15.0 |
| 65 | VARCHAR | 22.3 | 19.1 | 18.8 | 22.5 |

两种布局的 266 个单元均直接写入。65 行页取 4090 行时两列的时间差均不足 1%，不宣称大范围稳定提速。此处只验收局部工作量，整页扫描、共享缓存、非主键聚合及 PK 查询的端到端收益不能从本表推算。

移除临时探针后 partial132clean 六目标构建通过。Ninja 74 个依赖对象均有编译命令且时间戳晚于公共头。Base 范围、共享缓存、布局、数值、散写、SQL 条件扫描、主键查找等 32 项通过，零跳过。新增越界、容量、未选 NULL 非零载荷、非法字符串偏移测试。未跑全量及 Linux。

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


## 压缩字符串解压区所有权复用（2026-12-15）
接受当前格式内的局部切片：保留逐项offset/NULL和LZ4完整检查，首次长串时仅在解压区与结果allocator相同、原生arena没有分配块的情况下，把AllocatedData移交AuxiliaryDataHolder，再用原生WriteStringRef。全inline/NULL不保留解压区；原始页、不同allocator、已有arena容量均沿用复制。不借用输入文件payload，不增加offset预检/格式/缓存/配额，也不改变table/tablet/RG/ordinal、Delta/bitmap、原子提交及UNKNOWN。
非append私有scratch先取得其直接原生heap，额外auxiliary存在时清除owner/继承引用；单一heap保持原Reset。append保留前缀owner。该机制没有RTTI或自动COW假设；原私有scratch须在复用前复制值的合同不变。独立输出通过AddHeapReference持有旧auxiliary set，在scratch再次解码/释放及输入覆盖后仍有效。owner通过GetAllocationSize报告完整decoded bytes，底层仍由原BufferAllocator计费一次。
资源边界：长串之外额外保留的offset、bitmap及inline内容最多16.125B/行+4B终止offset，在原读取256B/行保守预留内，非新增限额。原arena已有块时复制回退，避免复用容量和完整解压区双重驻留；append的owner数受原目标行容量/页面数量约束。whole-run WS不声称下降。
成本RED owned_strings_red_01（冻结、1项FAIL）确认冷全长页payload allocator的7次申请（1解压+6 heap）不能满足1次；最终只保留解压分配，移除第二份长串payload复制。全短/NULL、混合UTF8/NUL、八次重用、追加、独立输出重用/释放、allocator不同、晚期offset/NULL错误不发布半批/释放owner均覆盖。最终owned_strings_resource_green_01为19项/11秒/0skip，owned_strings_base_lifetime_01为9项/5秒，operations_01为474条PK/写入记录；所有冻结及停止线通过。
新资源检查首版owned_strings_arena_green_01是18通过/1失败，原记录保留：ArenaAllocator::Reset保留8KiB块却把allocated_size清零，AllocationSize低报，真实live32768与预计24576相差8192。改用已有真实分配观察器与当前块链总容量交叉核验后通过；未修改原生arena生产代码。这是新增P1资源计数待办，需核对所有消费者后独立RED→GREEN；不能用低报值作优化资源证据。该首次失败后的bounded_narrow_01只作其对应身份的中间结果，未充最终验收。
最终正常证据：A1/B1/B2/A2四run各33记录/65字段/4源记录；全值/类型/schema/冻结通过，五条非时间工作记录完全一致；A/A2及B/B2完整inputs映射逐字一致。最终六模块/cache/两源码/driver归档owned_strings_accepted_candidate_20261215a，原A归档owned_strings_before_20261215a。
| 中位数ms | A1 | B1 | B2 | A2 | A同模块补测 |
| --- | ---: | ---: | ---: | ---: | ---: |
| Rocks数值 | 38.1775 | 38.6690 | 38.3455 | 45.6425 | 55.2010 |
| Native数值 | 9.1505 | 8.9865 | 9.1195 | 10.4095 | 9.3650 |
| Rocks文本 | 48.6030 | 45.0165 | 44.7575 | 58.8700 | 49.9710 |
| Native文本 | 19.3710 | 18.6025 | 18.8065 | 22.2445 | 20.6725 |
| API供数（两列） | 55.7930 | 53.7685 | 51.7905 | 65.8410 | 55.8655 |
| 预载数值 | 12.9210 | 12.9375 | 13.0000 | 14.8645 | 12.9710 |

A2原生/预载与Rocks共同慢化，不删除或改标INVALID；独立A补测完整身份与A1一致，供数回到55.8655ms、文本49.9710ms，支持正常B供数51.7905–53.7685ms/文本44.7575–45.0165ms的局部收益。B1数值有69.297ms离群，旧A补测也有72.897ms离群，均保留；不宣称数值固定收益或把A2整体慢化归给该实现。正常A1/A补测的供数与B区间分离，资源/实际工作量证明和相邻控制支持接受，不给固定整体倍率。四run整程WS峰值467.023–517.699MiB，补测480.281MiB，含准备/oracle/LSM，不能当查询RSS收益。
owned_strings_before_01因漏传narrow启动八查询五状态，确认runner491372/duckdb492232后主动停止；operator_stop.json和原非零结果保留，不作基线。早期after/final/bounded与全部编译/资源失败保持独立身份；最终源恢复B并逐SHA核验，不留下旧A二进制或未接受的批量backing原型。
共享远端新增faaf16e0ead、ed6e5cc00e2、6552d13e727：分别按allocator身份去重ColumnDataCollection共享分配、按批估算原生聚合投影、用有限完整Hive文件列表NDV估算partitioned聚合状态。已审查生产diff；不同于本次发现的ArenaAllocator Reset低报，后者未修。正常合并后实际重建六目标公共头闭包，补CBO实际source/统计/early-staged及小型物化/分组SQL；此前ABBA保留原b86cdae6b71+本切片身份，不冒充合并后性能，核心C++开关OFF不宣称相关core单测执行。合并验证待记。

合并验证完成：owned_strings_merge_build_01实际199.392秒，六目标通过；merge_green_01为13项/10秒/0skip/冻结通过（四项owner边界及九项CBO实际source/统计/early-staged）。merge_sql_01固定CTE为9/18、空CTE为0/0，Hive两组为1/2/3和2/2/7，标量与DISTINCT为10/14/2，stdout精确匹配且身份未变；此为接线/结果门，不宣称core共享allocator/成本单测或分区候选强选验证。core C++仍OFF。最新源/六模块/cache/driver及共享改动源归档owned_strings_merged_20261215a；codec两源码SHA等于最终B。

分配计数口径只包括现有观察器下的payload allocator申请，不包括auxiliary holder/控制对象的全部C++ new调用；后者按原metadata预留且数量有界，不声称进程总分配7→1。后续arena计数修复已检索StringHeap::AllocationSize、StringHeapHolder、ColumnDataCollectionSegment和radix_partitioned_hashtable的压力/存储状态计数消费者；保留块的实际Allocator计费仍存在，不以该低报值证明RSS或放宽任何额度。
