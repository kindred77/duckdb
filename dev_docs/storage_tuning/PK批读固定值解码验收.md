# PK 批读直接解码原生固定值

2026-12-15，P1/P2共用PK/变更读取，局部切片与共享分支集成验证通过。

已检索LookupRowLocations/ResolveRows、原primary batch及lookup测试、RocksDB db.h的vector包装和单CF MultiGet实现。现有包装已经调用同一底层批取，但随后把每个PinnableSlice复制到vector<string>，再返回给本层DecodeRowLocation；原位置记录固定8字节，解码结果是原标量RowLocation，不需要返回该字符串副本。PinnableSlice也已在本存储其他读取中使用，不新增缓存或原生接口。

候选直接使用现有单CF MultiGet的PinnableSlice/Status数组，保留相同ReadOptions、snapshot和sorted_input=false，以及输入顺序/重复项、NotFound和CheckRead/损坏解码错误。每个pin在当前helper内解码，返回值仅为原标量位置，RAII在返回或异常时释放；没有pin/借用视图逃逸。仍经过原私有overlay、RG/bitmap可见性、完整批预检、预算和sync/UNKNOWN流程。无需新增字段、持久格式、索引、产品参数或资源域。

原vector包装并非逐key Get，本优化不宣称把逐点读取改为批读。可归因的候选收益为每次实际native批取移除N个额外中间string对象，以及H个成功命中的H次8字节拷贝（NotFound原本不复制值）；单CF包装对小批使用栈上CF数组，大批仍可能分配相同CF数组，不夸大所有批次的分配消除。旧预算继续覆盖临时值/状态及pin，不调小限额；不宣称RSS下降。

先在原实现新增并验证空/1/4/32/33/64/129探测、乱序/重复/缺失、NULL投影、memtable与显式原生Flush后的SST门；连同现有损坏后部位置值、私有bitmap、原子批预检与预算门取证。纯优化不伪称行为缺陷RED。正常基线复用F盘原run_operations_baseline的PK/写入代表，不重跑读全清单或维护长窗；源码/驱动/模块冻结，数据与证据仅放F:/db_test_data/storage_tuning_20261213。未证明稳定墙钟收益前只报告复制/容器工作消除，原P0/P1/P2整体及待确认边界不关闭。

## 实现与验证

原8字节migration::codec::DecodeRowLocation接口从const string&改为string_view，并显式包含标准头。仍是原size==8检查与两个GetLE32，GetLE32逐字节读取，支持未对齐的pin地址；编码端和错误文本均不变，未新造第二个解码器。第一次候选构建因漏查旧参数类型而C2664失败，保留日志；随后扩大该只读参数并真实重建其依赖。pin仅存于LookupRowLocations的局部数组，解码结果只有两个uint32，返回前或异常展开时RAII释放，不在持pin时继续读取RG/bitmap或等待新的存储准入。

- 原实现contract_01：6项/10秒、0skip、冻结通过。新增门先将64个合法原索引值等值写入memtable并确认active entries>=64，SST分支显式Flush(wait=true)并确认SST bytes>0，再跑0/1/4/32/33/64/129探测，验证全部命中/缺失位置、乱序重复、NULL投影及后续请求后保留输出。原生multiget_read_bytes精确等于H*8；保留输出先销毁数据再释放其原额度。纯优化，不伪称生产缺陷RED。
- green_build_02：六目标依赖链真实重建通过，127.195秒、最终37步；原失败green_build_01保留。green_01：15项/23秒、0skip、冻结通过，包含新增门、原UPDATE/DELETE批取/严格INSERT/私有bitmap、后部7/9字节损坏值整批拒绝、原子预检、批读/字符串长度/原生准入、PK精确预算及多tablet。未改CheckRead、预算或输出合同。
- before_01 / after_01：原operations代表各474条/14组，通过且冻结有效，测试窗口20/19秒；两侧各536640行、bulk532480行、落Base后pending=0、worker关闭。正常单前台/默认压缩/手工落地，API与SQL职责分列，不能比较成同合同倍率，也不是冷态/超RAM或长期混合负载。

| 正常样本中位 | 原包装 μs | 直接解码 μs |
| --- | --- | --- |
| API单键，32样本 | 115.0 | 114.0 |
| API128键，32样本 | 357.5 | 331.5 |
| Native SQL点查控制，4样本 | 380.5 | 384.5 |

128键单轮少26μs（7.27%），单键少1μs（0.87%）；未做源码平衡ABBA，不宣称稳定端到端提速或SQL PK已对齐。接受依据为实际执行的容器/复制层删除及语义/预算门，不把SST pin自身或memtable fallback需要的string也算成消除。对所有成功位置读，原完整批仍返回相同标量；旧wrapper及CF数组构造已从本helper删除，大批的CF数组仍由库分配，小批复用库的32项栈数组。原保守预算保留，未声明RSS降低。

原始F盘runs/pk_pinned_*及构建日志保留；evidence/pk_pinned_20261215a包含旧合同源/模块、最终源/六模块/配置/两driver和summary。before六模块与既有selected_target_20261215a/aggregate_merged逐SHA一致，复用该归档不重复覆盖；[检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/storage_tuning/PK%E6%89%B9%E8%AF%BB%E5%9B%BA%E5%AE%9A%E5%80%BC%E8%A7%A3%E7%A0%81%E6%A3%80%E6%9F%A5%E7%82%B9.json)列全部14组和身份。回退为恢复LookupRowLocations的原vector<string>包装，string_view只读接口可保留；不需要格式转换。

推送前发现共享远端ac5d3745de5的新物化CTE非空统计映射，涉及核心公共头，需审查/合并和相应CTE/聚合/原目标门后单列集成身份；原前后性能身份保持。P0公平性/容量、其他P1供数与资格成本、P2维护及原待确认事项继续开放。

最终集成：671703b6be0为独立存储切片，dd36d4bcd7b合入ac5d3745de5的CTE别名/生产者非空证明及核心公共头。六目标实际13步/74.330秒构建通过；cte_merge_green_01为16项/16秒/0skip、冻结通过，含原PK/pin/批读与两优化器统计/目标/多tablet等实际路径。原F盘CLI runner新增可选cte_stats，17/22/26旧模式保留，追加11个RBO/CBO检查，37项完整结果/类型及冻结通过：直接/可空/LEFT JOIN/计算列/多消费者、全NULL组和关闭统计传播。没有新造测试框架，未将语义门当本地关闭的核心C++候选/预算测试。旧CLI源保留cli_before_cte.py，新源保留cli_cte_stats.py，最终六模块及相关公共头/核心源在merged子目录；存储生产源与独立B逐字相同，不重跑原operations/长窗或重贴原性能成绩。

再次正常push遇远端前进，已审查并合入db31ea42a89（投影函数内整批Reference/固定宽常量计价），HEAD b17246a8b2c。NativeScalarProperties公共字段增加，六目标依赖真实13步/76.353秒重建，projection_merge_green_01为7项/7秒/0skip/冻结通过，projection_merge_cli_01为原37项语义/类型/冻结通过。仅计价与候选选择变化，不改执行算法；存储两生产文件仍与独立B逐字相同。新核心源/公共头及六模块另存projection_merged，原A/B与CTE模块保留；没有重跑原performance/长窗或冒称核心候选单测。
