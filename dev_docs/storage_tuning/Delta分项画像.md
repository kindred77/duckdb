# Delta供数分项画像

## 直接散写批量读取位置

2026-12-17 Windows Release，4cb0ccbd4a7。ReadData 对 direct_slots 且没有保留记录的连续源区间，在原 seek 和 rank 定界后用 Roaring 的 roaring_uint32_iterator_read 每次最多读取 256 个绝对 ordinal，转为相对目标槽。固定栈缓冲 1024 B，目标数组仍按命中数分配，原准入不变。按实际读取量核对期望数量，短读报错。保留缺值标记、整页校验及范围外损坏检测。目标可不连续。重复、乱序选择和保留记录使用原路径。未改变存储格式、剪枝、限流、快照或缓存。

F:/db_test_data/storage_tuning_20261213 下 A 为 evidence/delta_iterator_20261217a/delta_iterator_01，B 为 evidence/delta_bulk_20261217a/delta_bulk_01，归档源码仅 storage_data.cpp 不同。B 的 runs/delta_bulk_01 定向 15 项通过，含范围、游标、未选中损坏、旧快照及 PK。首组调用 scan.py 时漏传 default，按未压缩诊断保留 runs/delta_bulk_{a1,b1,b2,a2}。另跑默认压缩 runs/delta_bulk_default_{a1,b1}。分别用 compare.py、default_compare.py 复核。每轮 545 条流水线记录、280 条分阶段计数，组内计划、阶段及非时间字段相同，冻结和内存检查通过，无跳过。均为手工落地、单前台线程的代表测量。

单位 ms。位置、散写和 Delta 阶段取八个查询各一次独立 rocks_work 诊断的中位数。SQL 为密集普通列范围聚合 query 3，排除 sample 0 后取三次中位数。

|组别|密集位置|密集散写|密集 Delta 阶段|热点删除位置|Rocks SQL|原生 SQL|
|---|---:|---:|---:|---:|---:|---:|
|未压缩 A1|1.640|4.456|9.906|2.156|256.054|20.815|
|未压缩 B1|0.374|4.485|8.705|1.495|257.511|20.568|
|未压缩 B2|0.369|4.467|8.710|1.517|257.521|22.073|
|未压缩 A2|1.627|4.454|9.783|2.127|256.721|21.905|
|默认压缩 A1|1.638|4.451|9.761|2.140|66.870|21.200|
|默认压缩 B1|0.371|4.453|8.556|1.462|64.392|20.625|

密集位置成本下降约 77%，稀疏默认压缩为 0.066→0.057 ms。密集范围两版仍检查 266240 个位置、读取 1040 个 Base 页及 260 个 Delta 页。未压缩 SQL 略慢，默认压缩仅一对，不能确认整句稳定改善。默认密集范围单次认证出现 22.07→39.37 ms 波动。后续聚焦 Delta 散写中的整页字符串检查和复制，保持区间外校验及结果所有权。

## 部分页索引命中复核

2026-12-17，55ca41af18f。F:/db_test_data/storage_tuning_20261213/evidence/delta_iterator_20261217a 的 index_audit.py 和 index_inputs.txt 记录历史 runs 下带 delta_index_build_ns 的 151 份 proof.csv.pipeline.csv。筛选 schema 校验通过、镜像稳定、未触发内存上限且退出码为零的 150 份，排除 owned_strings_before_01。delta_record_decode_ns 正值共 1483 条，其中 rocks_work 1210、supply_work 153、staged_work 120。所有入选 CSV 均未记录正值 delta_index_build_ns。这是路径覆盖核查，跨版本数据不作时间对比，计时为零不能证明从未调用。

storage_domain.cpp 的整页 Read 不创建带位置索引的 late_page，预读缓存明确传入 index_rows=false。非空选择经 ReadSelected 读取晚列或目标时才可能走带索引的部分页读取。storage_data.cpp 跳过 PK 的 Delta。现有条件 SQL 五状态八查询为 full，test_catalog_scan.cpp 的 staged_projection 早读 value、晚读 id，明确断言 late.delta_pages_decoded 为零。两种样本都不能衡量晚读更新列的索引成本。

暂不优化该 map。普通列条件扫描优先复核实际 full 路径上位置匹配和整页散写的开销。若评估 late 索引，需独立覆盖过滤列与更新投影列不同、晚列有 Delta 的选择读取，同时检查快照、重复选择和缓存保留，不改变规划资格。

2026-12-14；P1/T3取证完成，整体P0/P1/P2继续活跃。本切片增加可选诊断，不改变磁盘格式、读取算法、缓存策略或既定存储设计，不宣称性能改善。

复用ScanReadMetrics/ScanReadTimer、现有rocks_scan.total指标和pipeline CSV，在关闭诊断时不启动计时器；未增加逐行计时。六项定义如下：

| 指标 | 范围 |
| --- | --- |
| delta_get_ns | 原生RocksDB Get函数墙钟，含NotFound/失败；不含overlay查找 |
| delta_record_decode_ns | DecodeDeltaRecord：封装、Roaring位置集和column page结构解析；不含encoded副本分配 |
| delta_index_build_ns | 现有index_rows路径的ordinal索引构造，含Position与map插入 |
| delta_positions_ns | ReadData内positions构造，含Position/map探测、范围/选择匹配、vector增长及orders写入 |
| delta_value_decode_ns | Delta Vector创建、值页解码和类型检查 |
| delta_scatter_ns | ScatterStorageColumn调用 |

Get/记录解析/索引可能发生在preflight，早于ReadData，不能将六项机械相加与read_delta_ns比较；位置/值解码/散写是ReadData Delta阶段内互不重叠子段。全部是函数墙钟，不能冒充独占CPU或物理盘IO。失败/部分调用延续既有累计工作口径。

六目标MSVC Release加载链实际重编通过；delta_phase_profile_adjacent_01共13项/13秒通过，0skip、冻结一致，涵盖SQL/source profile、失败指标、private/late、hot/partial/资源和原始Delta页/位置。SQL门新增实际UPDATE后聚合值核验、Delta分项非零及ReadData子段边界检查。核心C++单测开关仍关闭，未声称其覆盖。

delta_phase_profile_five_states_01共545记录（500正常计时、45独立诊断）、80计划，99秒测试/101秒驱动；源码/六模块冻结、CSV schema、值/类型/旧快照及维护门通过，无skip或采样内存上限命中。F盘SATA HDD，单前台线程、手工Base/后台worker关闭；不是完整默认生产配置、冷态或超RAM验收。源码/六模块/配置归档F:/db_test_data/storage_tuning_20261213/evidence/delta_phase_profile_20261214a，原始run不可覆盖，精确诊断见[JSON](Delta分项画像.json)。

以下为完整聚合rocks_work的单次独立诊断（ms），不是多次正常计时中位数：

| 状态 | Delta阶段 | Get | 记录解析 | 索引 | 位置构造 | 值解码 | 散写 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| clean | 1.476 | 1.312 | 0.000 | 0.000 | 0.000 | 0.000 | 0.000 |
| sparse | 1.671 | 0.444 | 0.198 | 0.000 | 0.036 | 0.519 | 0.075 |
| dense | 19.848 | 1.489 | 1.697 | 0.000 | 10.770 | 4.041 | 1.293 |
| hot_deleted | 19.301 | 1.359 | 1.494 | 0.000 | 10.629 | 3.985 | 1.282 |
| rewritten | 4.919 | 4.585 | 0.000 | 0.000 | 0.000 | 0.000 | 0.000 |

密集/热点删除状态的位置构造约10.2–10.8ms，在完整聚合、非PK范围和低NDV分组均存在，优先于约3.9–4.0ms值解码与约1.3ms散写。不能把位置构造总量全部归给Roaring select：其同时包含临时vector分配/增长、orders及选择匹配。下一候选细分实际ordinal访问量和容器增长，评估原生有序迭代/seek及有界容量预留；必须保留重复/乱序选择、稀疏、cache索引、快照与失败输出边界，不为该数据形状专设分支。当前4096位置范围常为array container，未证实select为平方复杂度。

clean/rewritten没有Delta值/位置工作，仍有空Get约1.3/4.6ms；后续若优化需可信原有快照事实，不得未经证明省略可见性读取。正常计时本轮clean完整聚合71.658/原生26.002ms，非PK范围58.954/7.606ms，dense完整聚合90.622/25.884ms，差距仍在；本轮不是ABBA优化对照，不将与旧run的波动解释为收益或回退。rewrite分组原生中位数51.317ms的波动保留原样。

T4职责待确认和T6延期边界保持；P0持续写入/更大容量、P2写入/PK/维护及T7逐路径对齐仍开放。
