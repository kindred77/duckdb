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
