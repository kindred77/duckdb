# Delta供数分项画像

## 脏页放行后的投影成本

2026-12-17，52d55c37550，Windows Release，单线程，沿用下节数据和七个状态。在 F:/db_test_data/storage_tuning_20261213/runs 下，locality_projection17a 对每个条件分别测 count、附带 packed 求和、id 求和、spread 求和、字符串长度求和及完整聚合。420 次 SQL 结果与原生表一致，均选 full。CBO 开关两侧的 Base 页数、字节、Delta 字节、剪枝后候选行一致。

31 个区间写入 999 后，packed < 1 的 count 与附带 packed 求和均读 32 列页、1660 B。分别加读 id、spread、payload 的 Base 增量为 131529、5632、303330 B。完整聚合共 442151 B，字符串占 68.6%。只减少过滤列解码无法解决主要读取成本。

locality_stage17a/proof.csv.stage 直接调用现有两个表函数候选，7 状态 × 3 条件 × 2 模式，共 42 次。逐行比较四列并断言行数，21 组 full 的 Base 页数、字节和 Delta 字节与 SQL 完整聚合一致。以下为同一张表的配对结果。

| 状态与条件 | 命中行 | full → 分阶段列页 | full → 分阶段 Base 字节 | read_data_ms 单次观测 |
| --- | ---: | ---: | ---: | ---: |
| 写 999，packed < 1 | 1024 | 128 → 35 | 442151 → 15282 | 6.30 → 2.30 |
| 写 999，packed < 0 | 0 | 124 → 31 | 428481 → 1612 | 6.06 → 1.29 |
| 写 999，spread < 1 | 1024 | 128 → 128 | 442151 → 442151 | 6.31 → 28.38 |
| 随后写 0，packed < 1 | 1055 | 128 → 128 | 442151 → 442151 | 6.44 → 28.13 |

同样命中 1024 行，集中在首区间能少读 93 列页，分散到全部区间则没有节省。只变动 31 行还可使同一谓词的晚列需求从 1 个区间增至 32 个。保持原有保守剪枝和候选竞争，不能仅凭行选择率或脏页数切换。下一步分离晚列绑定、目录验证与部分页读取，先控制分散命中时的额外工作。计时取自 read_data_ns，固定顺序单次采集，仅用于定位，未证明端到端收益。临时探针已移除，镜像归档于 evidence/pk_cost_pass_20261217a 下同名目录，复核脚本为 evidence/pk_dense_check_20261217a/stage17check.py。

## 局部更新与脏页剪枝

2026-12-17，Windows Release。F:/db_test_data/storage_tuning_20261213 下 runs/locality_dirty17a、locality_dirty17b 为修改前后，evidence/pk_cost_pass_20261217a 下同名目录保存临时探针和镜像。单 RG 共 32768 行，32 个页区间，packed 按 1024 行聚集，spread 按 32 取模。每轮 7 个累积状态 × CBO 开关 × 5 个过滤条件，70 次聚合与原生表核对均通过，两轮扫描指标一致。

| 累积操作 | packed < 1 候选行 | Base 解码列页 | Base 字节 |
| --- | ---: | ---: | ---: |
| 初始，随后只改 payload | 1024 | 4 | 13670 |
| id 32001 的 packed 先改 30，再改 0，再改 NULL | 2048 | 8 | 27498 |
| 其余 31 个区间各一行写 999，随后同批写 0 | 32768 | 128 | 442151 |

这里的 31 个区间指第 1 至 31 区间（从 0 编号），包含此前修改的末区间。写 999 没有新增命中，但脏页必须保守放行。spread < 1 始终读 128 列页。另测 packed < 0、双条件交集和 IS NULL。

DirtySynopsis 对多页有序目标只检查一次顺序，按列向前移动游标。每列定位的最坏工作量从页数乘目标数降至两者之和，乱序和单页沿用原查找。以一次传入上述 31 个有序目标为例，区间包含判断从 527 次降至 32 次，另有顺序检查和游标推进。此为单次调用推算，SQL 实际分批与耗时收益待测。保留原页目录校验及脏页语义。移除探针后 locality_dirty17green 通过 21 项定向回归，含正逆序、同页多行和跨页空隙。

## 固定认证字节与接近整页散写

2026-12-17，425fe55f9f0，Windows Release。复用 rocks_hash_buffer、ScatterColumnRangeInto 和现有测试驱动，临时在 test_base_file.cpp 同一测试包调用默认 SHA256 HashBuffer 和生产解码入口。A 仅反向应用 425fe55f9f0 的 base_codec.cpp，B 为当前实现。归档源清单两版仅该文件不同。F:/db_test_data/storage_tuning_20261213 下 evidence/pk_cost_pass_20261217a/pagecost_{a,b}17a 保存镜像和探针。runs/pagecost_ 后缀按 b17a、a17a、a17b、b17b 和 a17c、b17c、b17d、a17d 两组执行。evidence/pk_dense_check_20261217a/pagecost17.py、pagecost17rev.py、pagecost17check.py 复算。八进程各 273 条，冻结与内存检查通过。撤除探针后 pagecost_restore17a 六目标重建，5 项定向通过。

### 每轮 4 MiB 的认证耗时

输入按 256 B 周期填充，各片均独立认证，每档最后一片与可移植实现对照。七档轮换顺序，去首轮后取八轮中位。下表为第二组四进程中位数范围，单位 ms。

| 每次字节 | 调用数 | 耗时 |
| ---: | ---: | ---: |
| 256 | 16384 | 20.116–20.196 |
| 1024 | 4096 | 14.921–14.965 |
| 4096 | 1024 | 13.594–13.631 |
| 8192 | 512 | 13.354–13.365 |
| 16384 | 256 | 13.211–13.237 |
| 65536 | 64 | 13.033–13.094 |
| 262144 | 16 | 12.960–12.993 |

首组同进程 8 KiB 与 256 KiB 相差 0.33–0.35 ms，第二组约 0.36–0.40 ms。生产样本平均每页约 6.4 KiB。当前主成本随字节量增长。改变分片也改变摘要尾块工作量，差值不能全部归于函数调度。仅凭此结果不调整页长、不合并独立摘要。后续优先核对真实负载中能否减少无用列页读取。

### 部分散写

固定 2048 行，无 NULL、未压缩，取末尾连续区间写到倒序槽，覆盖 0、1、512、1024、1536、2047、2048 行。每样本 200 次，包含目标重置，轮换顺序，去首轮后取 14 轮中位。第二组每次 µs 如下。

| 字符串字节 / 行数 | A1 | B1 | B2 | A2 |
| --- | ---: | ---: | ---: | ---: |
| 8 / 2047 | 15.410 | 13.416 | 13.457 | 15.421 |
| 8 / 2048 | 15.402 | 14.555 | 14.579 | 15.402 |
| 64 / 2047 | 27.105 | 25.209 | 25.099 | 27.405 |
| 64 / 2048 | 27.077 | 26.231 | 26.140 | 27.425 |

首组首个 A 的 64 B 整页 48.573 µs，另一 A 为 27.242 µs，保留波动。整页沿用旧循环，两版也有差异，不能将全部差值归因于部分路径。接近整页未见可复现回退，保留实现。未覆盖混合长度或跨批缓存。

## 无 NULL 字符串页的部分散写

2026-12-17，基于 2d686650c1b，Windows Release。下节实测每次检查 60492 行，只写 15123 行。复用 DecodeColumnPageBuffer 已核实的有效位计数，不依赖 Delta 中缺省的 null_count。仅对于全有效且部分散写的 VARCHAR 页，先验证首尾偏移，再检查每对相邻偏移非递减。两端限定在 0 和 payload_size，因此区间外所有偏移也受界限约束。只遍历目标区间构造字符串并写入，仍按目标顺序覆盖重复槽，保留向量所有权。无新缓冲区，只给栈上 ScatterRange 增加布尔标志。含 NULL 的页继续逐行检查空载荷。整页、借用合并、固定宽度和普通输出路径保持原实现。回退可移除 TryWriteValidRange 及其标志。

F:/db_test_data/storage_tuning_20261213/evidence/pk_cost_pass_20261217a 下 A 为 dense_range_clean17a，B 为 scatter_valid17a。16 项定向通过。新增 rocks_page_direct_scatter 覆盖无声明 NULL 数、重复目标、空区间，以及区间前、中、后偏移损坏。沿用长字符串、分配、原始位图、NULL、压缩、Delta 和选路相邻测试。

默认压缩 runs/scatter_valid_17a_{a1,b1,b2,a2} 各 545 条流水线和 280 条阶段记录。evidence/pk_dense_check_20261217a/validanalysis.py 对比计划、阶段计数与流水线非计时字段均一致，冻结检查通过，未触发内存停止线。下表单位 ms。前三项为各状态八个查询的剖析中位数。最后两项为密集 query 3 预热后三次普通 SQL 中位数。

| 指标 | A1 | B1 | B2 | A2 |
| --- | ---: | ---: | ---: | ---: |
| 密集散写 | 2.288 | 1.823 | 1.817 | 2.287 |
| 热点删除散写 | 1.854 | 1.599 | 1.601 | 1.852 |
| 密集 Delta 阶段 | 6.148 | 5.705 | 5.649 | 6.095 |
| 密集 Rocks SQL | 56.409 | 55.122 | 55.270 | 56.482 |
| 密集原生 SQL | 21.795 | 20.708 | 20.800 | 20.637 |

稀疏散写 0.041–0.043 ms。密集 query 3 四轮均为 1040 页、6807284 B，BaseSegmentReader 每页调用一次 HashBuffer，认证 22.003、22.072、22.046、24.016 ms，约 270–295 MiB/s。小表 64 页 410924 B、约 1.33 ms，约 295 MiB/s。两组平均页长接近，无法分离每次调用和随字节增长的成本。后续用不同页长同字节量核对，保留逐页认证。

小表关闭 CBO 的 pk_dense_17a_profile_valid17 与 profile_vrev17 合计 320 次诊断，解码行数和字节保持一致。散写中位 µs 正向 A 307.5、B 318.6、B 249.4、A 308.3，反向 B 253.9、A 305.4、A 353.9、B 251.9。norm_valid17 中 B 第二进程四项 SQL 同时升至 8–10 ms，A 为 5–6 ms。保留波动，仅接受五状态散写成本下降，未判定端到端稳定收益。

valid_ctrl17 八进程混排原生与 Rocks，每进程 16 轮。七个进程分组和条件聚合均为 Rocks 5 ms、原生 2 ms，另一个 A 两引擎同步升至 Rocks 9–10 ms、原生 4 ms，未复现 B 特有回退。合入 904c071b467 后 scatter_valid_merge17a 六目标重建，18 项通过，零跳过。

## 1024 行扫描批次与 4096 行范围

2026-12-17，89a7449c98d，Windows Release 单线程，关闭 CBO 分离执行。复用[同一扫描交替捕获的绑定复用](PK受控组批.md#同一扫描交替捕获的绑定复用)的数据、CLI 和指标。F:/db_test_data/storage_tuning_20261213/evidence/pk_dense_check_20261217a 下的 pk_dense_17a_profile_range17 使用临时探针，镜像和源码在相邻 pk_cost_pass_20261217a/dense_range17a。探针仅记录本次只读库的表、tablet、RG、列序、范围、字节、起点、行数与目标槽。未输出值。r17check.py 逐条配对 640 次读取和散写。未逐字节比较记录，结论限于同次只读扫描同一逻辑键。探针已撤下，dense_range_clean17a 重建六目标成功。

32768 行属于一个 RG。每次全扫 32 个 1024 行批次，每四批连续覆盖同一 4096 行范围，8 个不同 Delta 键共访问 32 次。按键仅计一次为 1061434 B，累计访问 4245736 B。每次全扫解码 60492 行，散写 15123 个位置。20 次查询均符合，覆盖前缀条件、按长度分组、非空双列及仅取字符串。额外 24 次访问对应 3184302 B 逻辑记录和 45369 行值验证。不能换算成物理盘读取量，也不能免除范围外校验。与[2048 行批次对照](实施方案.md#相邻批次-delta-重复解码核验)的两次访问不同。

### 执行阶段

移除探针后，pk_dense_17a_profile_host17 对 Rocks、原生、原生、Rocks 四个进程各预热两轮，五轮 JSON 剖析，交替正反序，冻结及结果检查通过。sum_range.py 核对 40 份 Rocks 计数。表内为两进程共十次中位，单位 µs。Base 包含认证和解码，Delta 包含 Get、记录解析和散写。各项独立取中位，不相加。

| 条件和投影 | ReadData | Base | 认证 | Base 解码 | Delta | Get | 记录解析 | 散写 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| hot 前缀，双列聚合 | 3517 | 2538 | 1332 | 629 | 830 | 229 | 154 | 306 |
| hot 前缀，按长度分组 | 3594 | 2564 | 1334 | 633 | 869 | 257 | 156 | 307 |
| 非空，双列聚合 | 3539 | 2557 | 1334 | 628 | 843 | 235 | 155 | 306 |
| 非空，去掉 sum(id) | 2699 | 1748 | 901 | 386 | 820 | 215 | 155 | 305 |

前缀条件扫描算子两个进程中位 Rocks 4.41、4.46 ms，原生 1.31、1.33 ms。分组扫描 Rocks 4.52、4.56 ms，原生 1.33、2.40 ms，保留原生波动。另有 pk_dense_17a_profile_clean17 对照更新前后的非空双列，原表两个进程约 2.98、5.56 ms，更新后 4.93、4.97 ms，原表波动大，未用相减归因。上述均是诊断计时。

Base 认证仍为最大单项。即使忽略全部 Delta 成本也解释不了前缀查询的差距。下一步核对现有逐页认证的调用与吞吐，在完整认证下评估批量供数。Delta 优先评估当前值页非目标区间的校验成本。现有 ReadDataCache 绑定 first/count，未跨批延长生命周期。

## 按散写区间构造字符串

2026-12-17 Windows Release，基于 d96b7e250b4，归档源码仅 base_codec.cpp 变化。原先 DecodeStringValues 为所有非 NULL 值构造 string_t，进入 ColumnScatterWriter 后才判断是否需要写入。短串会拷贝内联内容，长串读取前缀。密集更新夹具每个查询解码 532480 个 Delta 值，连续源区间合计只需 266240 个目标。改为先验证偏移、范围和 NULL 载荷，传入地址和长度，命中目标后构造 string_t。区间外仍校验，长串仍由输出向量持有。普通解码、累计合并的借用规则、页格式和资源准入保持不变。

F:/db_test_data/storage_tuning_20261213 下 A 为 evidence/delta_slice_20261217a/delta_slice_base_01，B 为 evidence/delta_string_range_20261217a/delta_string_range_01。runs/delta_slice_base_01 和 delta_string_range_01 各通过 17 项，含空区间、范围外损坏、长串所有权、重复位置、旧快照和私有合并。默认压缩 runs/delta_slice_default_{a1,b1,b2,a2} 各 545 条流水线记录和 280 条阶段计数，compare.py b1 b2 a2 复核四轮计划、计数及非时间字段完全一致，冻结和内存检查通过。

单位 ms。前三列为每状态八个查询独立诊断的中位数，散写包含逐行检查。SQL 取密集复合条件聚合 query 3 去首轮后三次中位数。

|轮次|密集散写|热点删除散写|密集 Delta 阶段|Rocks SQL|原生 SQL|
|---|---:|---:|---:|---:|---:|
|A1|4.448|2.890|8.374|63.440|22.156|
|B1|2.287|1.686|6.326|61.661|20.740|
|B2|2.282|1.680|6.246|61.989|20.743|
|A2|4.447|2.891|8.441|64.535|20.647|

密集散写下降约 49%，热点删除下降约 42%。稀疏复合条件 SQL 56.456、57.412、56.758、57.212 ms，未见一致收益。该夹具衡量带 PK 表普通列过滤与聚合，单线程手工落地。密集复合条件仍约为原生三倍，不能外推到默认后台、真正无主键表或其他平台。

证据维护记录：创建本次 A 目录时误用了旧 delta_slice_20261217a 目录，覆盖了 run.py 和 archive_image.py。已用同期 scan_stages_20261217a 的脚本恢复，run.py SHA-256 与旧 delta_slice_a1/inputs.json 一致。archive_image.py 没有独立原始哈希，恢复版的源码集合与六个旧镜像相同，逐项复核六份 source_identity.json 的源码及模块哈希通过。历史 runs 未覆盖。本次 A 的定向驱动副本留在 delta_string_range_20261217a/run.py。

## 直接散写批量读取位置

2026-12-17 Windows Release，4cb0ccbd4a7。ReadData 对 direct_slots 且没有保留记录的连续源区间，在原 seek 和 rank 定界后用 Roaring 的 roaring_uint32_iterator_read 每次最多读取 256 个绝对 ordinal，转为相对目标槽。固定栈缓冲 1024 B，目标数组仍按命中数分配，原准入不变。按实际读取量核对期望数量，短读报错。保留缺值标记、整页校验及范围外损坏检测。目标可不连续。重复、乱序选择和保留记录使用原路径。未改变存储格式、剪枝、限流、快照或缓存。

F:/db_test_data/storage_tuning_20261213 下 A 为 evidence/delta_iterator_20261217a/delta_iterator_01，B 为 evidence/delta_bulk_20261217a/delta_bulk_01，归档源码仅 storage_data.cpp 不同。B 的 runs/delta_bulk_01 定向 15 项通过，含范围、游标、未选中损坏、旧快照及 PK。首组调用 scan.py 时漏传 default，按未压缩诊断保留 runs/delta_bulk_{a1,b1,b2,a2}。另跑默认压缩 runs/delta_bulk_default_{a1,b1}。分别用 compare.py、default_compare.py 复核。每轮 545 条流水线记录、280 条分阶段计数，组内计划、阶段及非时间字段相同，冻结和内存检查通过，无跳过。均为手工落地、单前台线程的代表测量。

单位 ms。位置、散写和 Delta 阶段取八个查询各一次独立 rocks_work 诊断的中位数。SQL 为密集普通列复合条件聚合 query 3，排除 sample 0 后取三次中位数。

|组别|密集位置|密集散写|密集 Delta 阶段|热点删除位置|Rocks SQL|原生 SQL|
|---|---:|---:|---:|---:|---:|---:|
|未压缩 A1|1.640|4.456|9.906|2.156|256.054|20.815|
|未压缩 B1|0.374|4.485|8.705|1.495|257.511|20.568|
|未压缩 B2|0.369|4.467|8.710|1.517|257.521|22.073|
|未压缩 A2|1.627|4.454|9.783|2.127|256.721|21.905|
|默认压缩 A1|1.638|4.451|9.761|2.140|66.870|21.200|
|默认压缩 B1|0.371|4.453|8.556|1.462|64.392|20.625|

密集位置成本下降约 77%，稀疏默认压缩为 0.066→0.057 ms。密集复合条件两版仍检查 266240 个位置、读取 1040 个 Base 页及 260 个 Delta 页。未压缩 SQL 略慢，默认压缩仅一对，不能确认整句稳定改善。默认密集复合条件单次认证出现 22.07→39.37 ms 波动。后续聚焦 Delta 散写中的整页字符串检查和复制，保持区间外校验及结果所有权。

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
