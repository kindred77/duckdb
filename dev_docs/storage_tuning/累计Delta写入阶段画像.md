# 累计Delta写入阶段画像

## Delta 点读在内存表与 SST 的差异

2026-12-17，基于 2607e866b07，Windows Release。沿用 DomainCore、SnapshotCore、原 Delta 编码器、受管迭代器与 F 盘驱动。上一轮宽表不能控制旧值所在介质及未命中，故用临时测试向独立目录写入 7 条单值 VARCHAR Delta，另留一个缺失键。每进程先查内存表，再同步 Flush 后查询同一批记录。两阶段分别固定快照，活动内存表条目为 10 / 0，不可变内存表均为空，SST 大小为 0 / 2448258 字节。三个独立进程共 3264 次操作，逐次检查命中、完整值和迭代器额度归还。

Get 使用 PinnableSlice。Seek 使用受管迭代器，以上界 key 加零字节限定单键，核对准确键。两种方式交替先后，各 34 轮去掉前 2 轮。表中为从定位到复制整个记录至已分配缓冲区并析构读取对象的耗时，按进程取 32 次中位数，再列三轮范围，单位 µs。比对结果和写日志在计时外。各大小按顺序测量，未模拟冷盘、并发或完整 SQL。

|记录字节|内存表 Get|内存表 Seek|SST Get|SST Seek|
|---|---:|---:|---:|---:|
|未命中|0.60–0.70|2.00–2.10|1.70–2.10|4.15–10.55|
|131|0.60|2.10–2.20|1.95–2.30|4.40–11.10|
|251|0.60|2.10–2.20|1.85–2.30|4.30–11.10|
|4219|0.80–0.90|2.30|2.10–2.50|4.60–11.40|
|16507|1.30|2.70|2.05–2.50|4.70–11.20|
|65659|4.00–4.05|4.10–4.20|3.40–9.30|6.25–13.25|
|262267|14.90–15.00|9.80–9.90|9.10–15.90|12.10–25.20|
|2097275|690.30–843.45|141.80–164.50|140.15–262.40|144.10–271.65|

热态命中 Get 的 IsPinned 在内存表为 0/672，SST 为 672/672。大值在内存表的优势未延续至 SST。第三轮 SST 整体变慢，按配对结果看仍是点读较快。未命中及窄列保留 Get，生产不引入仅按大小选 Seek 的规则，不增加存储状态探测或记录尺寸索引。

每阶段单槽占满后新迭代器均报 Busy，Get 仍能读出原值。永久回归 [rocks_delta_iterator_admission] 与已有关联测试共用 HeldIteratorSlot，在真实 Stage UPDATE 期间占满唯一槽位。首次写入 64 KiB 长串，第二次更新同一范围另一行为短串。验证槽位计数、释放后提交、旧快照、当前值与单条累计记录。此项验证暂存阶段，不代表占满槽位时所有操作都能提交。

证据根 F:/db_test_data/storage_tuning_20261213。evidence/delta_get_states_20261217a 内 states.patch 为已撤回的临时测量，cost.py 复核 runs/delta_get_states_{01,02,03}。同步 d02ede3367d 后 delta_slots_01 初测通过，移入 test_native_resources.cpp 共用资源夹具，delta_slots_final 重建并通过 13 项定向，零跳过。无生产改动。

## 累计 Delta 点读与编码复核

2026-12-17 基于 04697e48fb3，Windows Release，沿用已修正的 compare。StageGroupData 原路径优先读取事务内版本，否则以同一快照 Get 到 PinnableSlice。EncodeDeltaPayload 经 EncodeColumnPageInto 直接写最终记录，WriteOriginalColumnPageView 在地址相同时不复制整页。独立临时诊断在旧值 Get 前和编码分配前后加计时，避免将取值漏算或把整段编码计作分配。以下为普通 SQL 第 3–9 轮中位数，多列先按轮合计，单位 µs。编码含有效位、偏移、写入及目标内存首次触及。解码含旧值映射和临时工作区准备。

|case|旧字节|输出字节|Get|旧头和位置解析|解码|新值散写|位置编码及测长|分配调用|编码|完整比较|
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
|column_128|2262435|3059529|586.5|3.9|21.6|7.8|3.1|1.6|360.7|0.1|
|changed_1|5341278|5345736|979.6|32.2|295.7|6.8|32.5|37.2|929.5|0.4|
|changed_128|5341278|7125215|985.2|32.0|303.0|117.4|37.7|13.8|871.2|0.4|
|identical_128|5341278|5341278|885.4|31.0|297.4|117.0|32.6|14.8|528.8|386.0|

两轮交叉探针分别先 Get、先 Seek，各 1100 条记录。复用 Domain 的 NewIterator 和事务 Reads，按精确键设置上下界，每次定位后销毁。另一次同范围 Seek 与 Get 逐字节比对，所有匹配，Get 的 IsPinned 均为 false。定位计时不含逐字节对照和后续消费。column_128 SQL 点读 588.1 / 588.9 µs，定位 17.0 / 23.4 µs。changed_128 的 615、3401 字节小记录点读 1.1–2.1 µs、定位 9.7–14.8 µs。约 200 KB 的记录也出现定位慢于点读的反向样本。小记录来自不同列，不能用它推导 VARCHAR 阈值。

撤下计时后，B 仅对无事务内旧版本的 VARCHAR 尝试以受管迭代器借用旧值，精确键检查并保持到最终比较，其他类型仍走 Get。以下为独立普通执行 stage 热态中位，单位 µs。B2 原生同期也明显变慢，保留该轮并补 B3、A3。七轮准备表逐字节一致，每轮检查 320 条阶段记录。

|路径|A1|B1|B2|A2|B3|A3|恢复|
|---|---:|---:|---:|---:|---:|---:|---:|
|column_128 SQL|4742|4078|6989|5490|4909|5569|4735|
|原生同 SQL|2611|2071|3619|2261|2097|2158|2461|
|column_128 PREPARE|4670|3852|6746|4791|3715|5719|4783|
|changed_128 SQL|24026|24521|23704|24311|24209|24692|23463|
|changed_128 PREPARE|21262|21975|38281|22351|22879|22724|21785|

大值单列有潜力，全列未稳定受益，且每次 Seek 需要节点迭代器额度。撤回通用 VARCHAR 候选。后续先补窄字符串、未命中、不同存储状态和额度竞争对照，核对是否有无需额外读取的可信大小信息。当前 collect_delta_layout 需要显式收集，不能为选择读取方式先扫描整个布局。保留原点读、事务覆盖、完整校验及比较。

F:/db_test_data/storage_tuning_20261213/evidence/update_encode_20261217a 保存 encode.py、seek.py、sizes.py、summary.py、临时补丁及镜像。对应 runs/update_encode_probe、update_seek_probe、update_seek_first 与 update_seek_{a1,b1,b2,a2,b3,a3,plain}。A 复用 update_step_restore，B 为 update_seek_b，撤回并同步 7025e8cebb2 后为 update_seek_restore。候选和恢复版各 30 项定向通过，零跳过。恢复轮只验证当前集成状态。

## UPDATE 首批 RG 加载和文件检查

2026-12-17 在 ccdcf1de13d 上复用修正后的宽表 compare，临时拆分 ColumnScanCursor::State::Step。四个 case、普通 SQL 和 PREPARE、两个后端各十轮，共 160 个窗口。80 个 Rocks 窗口的首轮剖析标记、批数、返回行数和计时嵌套均通过检查。下表取第 3–9 轮分项中位数，单位 µs。Advance 包含定位、RG 和 bitmap，Read 包含读取前准备及 ReadData，各项中位数不相加。

|首次 Step|定位 NextGroup|加载 RG|ReadDeleted|Advance|Read 前置准备|ReadData|Read|Step|
|---|---:|---:|---:|---:|---:|---:|---:|---:|
|column_128 SQL|21.7|248.3|10.1|282.7|1.7|221.1|224.6|506.4|
|column_128 PREPARE|18.3|240.8|9.5|269.6|1.4|213.7|215.9|492.5|
|changed_1 SQL|19.5|241.4|5.8|298.9|1.5|216.9|219.9|540.7|

column_128 SQL 后七批 Step 合计中位 353.8 µs，其中 ReadData 为 301.4 µs，无重复 RG 加载。结束 Step 为 36.4 µs，包括清理 13.3 µs 和确认无下一 RG 的定位 22.0 µs。Read 前置准备只覆盖 Read 入口到调用 ReadData，未包括 ReadData 内的动态准入。

第二轮在 SnapshotCore::RowGroup 加计时，80 个 Rocks 窗口各加载一次 RG，均检查一个外置文件。单列 SQL 的 RG 内部计时中位 380.6 µs，其中描述符 Get 3.3、解码及校验 10.2、manifest Get 5.4、JoinPath 与 OpenFile 329.2、查长度 3.7、释放句柄 12.8。八组文件打开中位数为 233.2–417.7 µs。两轮环境耗时有波动，不跨轮相减或推算提速。

首次读取有两次按路径打开。加载 RG 时先验证已提交文件存在、长度并取得 pin，首次 BaseFileMetadata 再打开并核对长度、头尾、目录与摘要。Windows 本地只读句柄允许 FILE_SHARE_DELETE，若路径被替换，旧句柄仍指向原对象。已提请确认能否在同次取批内直接交接只读句柄。确认前保留两次打开，不跨快照缓存，不改变原校验与 GC。GetStatsIfExists 在 Windows 本地实现仍创建句柄，且仅查询属性不能证明文件可读。

证据根 F:/db_test_data/storage_tuning_20261213。evidence/update_step_20261217a 内 step.py、group.py 对应 runs/update_step_probe、update_group_probe，保留临时补丁与镜像。撤回全部探针并同步独立优化器提交 062acdb5b22 后，update_step_restore 定向 37 项、update_step_plain 宽表 1 项通过，零跳过。恢复版 column_128 SQL stage 为 4780 µs，原生 2462 µs，仅作恢复核验。下一步独立核对单列变更暂存中完整值编码、校验与复制成本。

## 宽表 UPDATE 剖析隔离及新基线

2026-12-17，基于 d63a8b257e5，Windows Release。原 wide_delta_stage_compare_smoke 和 wide_delta_write_cpu_smoke 共用的测试体在关闭剖析后执行 SET profiling_mode='standard'。ProfilingModeSetting::SetLocal 会重新开启剖析，且该选项已弃用。旧版这两个模式的 stage 墙钟只代表开启剖析的执行，不能与修正后的普通执行混算。历史工作量、值校验、独立算子画像和同口径对照保留原身份。此修复只改变测试，不能计入产品加速。

在 RocksScanState 临时计时，测试体标记四个 case、四条路径各十轮的 160 个窗口。旧版所有 80 个 Rocks 窗口均开启剖析，按仅首轮开启的断言失败。PipelineExecutor 的最后一次取数在 EndOperator 前调用 FinishSource，包含 GetMetrics。单列普通 SQL 的旧热态 GetMetrics 中位数为 209.2 µs，不能将其当作生产扫描开销。

复用 SET enable_profiling='no_output' 和 PRAGMA disable_profiling，去掉两处 profiling_mode，每条路径每轮在 stage 计时前断言 QueryProfiler::IsEnabled() 仅第零轮为真。修正后探针核对 8 个 Rocks 剖析窗口、72 个关闭窗口，80 个原生窗口无 Rocks 扫描记录。每个 Rocks 窗口调用 ScanInternal 两次。下表取第 3–9 轮分项中位数，单位 µs。首次和后续 Next 包含实际读取，结束 Next 返回空，ScanInternal 总计还包含筛选、准备和发布。探针轮仅用于归因。

|case / 路径|打开游标|首次 Next|后续有数据 Next 合计|结束 Next|关闭|ScanInternal 合计|
|---|---:|---:|---:|---:|---:|---:|
|column_128 SQL|4.0|482.6|345.1|35.3|1.3|981.5|
|column_128 PREPARE|3.8|523.1|348.8|35.1|1.2|1014.9|
|changed_1 SQL|6.2|529.1|0|72.3|2.1|623.3|
|changed_1 PREPARE|6.3|505.5|0|71.8|1.9|604.8|

撤回探针后，用同一冻结镜像独立跑两轮 compare。每轮 320 条阶段记录，准备表逐字节一致。取 stage 的 CSV 样本 1–7 中位数，单位 µs，分别列出两轮。不含 PrepareCommit、回滚或持久提交。

|case|Rocks SQL|Native SQL|Rocks PREPARE|Native PREPARE|
|---|---:|---:|---:|---:|
|column_128|5354 / 5024|2621 / 2072|4474 / 4669|2099 / 1997|
|changed_1|19538 / 19597|17383 / 17173|17539 / 17994|15420 / 16722|
|changed_128|25028 / 24502|21124 / 20832|21803 / 21985|18757 / 18035|
|identical_128|24724 / 24312|19811 / 20099|21708 / 21981|18454 / 18386|

下一步拆分首次 Next 内的 Advance、RG 读取、页准入及 ReadData，复用现有证据区分首次 Base 打开成本。保留范围谓词、快照和资源约束。

证据在 F:/db_test_data/storage_tuning_20261213。evidence/update_cursor_20261217a 保存探针补丁、冻结镜像和脚本。before.py 对应 runs/update_cursor_probe，cursor.py 对应 update_cursor_check，summary.py 对应 update_cursor_final、update_cursor_repeat。另跑共用测试体的 update_cursor_cpu。五轮均通过测试体，零跳过，原版额外的剖析隔离检查失败已按上述结论记录。

## 双写者删除时序对照

复用双写者混合负载实验的请求记录、SQL 和旧快照检查。历史 11 轮含 delta_order_live_01、delta_reserve_live_{a1,b1,b2,a2}、wide_commits_01、wide_gate_01、wide_rewrite_01/02、wide_sync_01、wide_wait_01。两个客户端的 DELETE 起点相差小于 1 ms 的 56 对，逐对均为一方成功、一方表版本拒绝。其中 33 对来自前述四轮写批对照以外的旧诊断。各轮观测条件不同，只用于定位现象。小于 1 ms 是观察分组，未作为运行阈值。

固定 663c22913ef 的生产代码和同一份 Windows Release 测试镜像。wide_product_smoke 的两客户端各在不同键区间请求，每四次一次 DELETE，其余 UPDATE。原等待每次 20 ms。临时诊断只在选中客户端把 DELETE 前后等待改为 30、10 ms，每四次计划总等待仍为 80 ms，SQL 和键序列不变。实测调整方前后等待中位分别为 30.52/10.45、30.69/10.50 ms。默认后台、同步提交、旧快照、释放回收和重开检查均保留。

| 轮次 | 调整客户端 | DELETE 成功 / 请求 | 起点差小于 1 ms 的请求 | 表版本拒绝 | RG 退役拒绝 | UPDATE 成功 | 两客户端最长相邻 ACK 间隔 ms |
| --- | --- | --- | ---: | ---: | ---: | ---: | --- |
| A1 | 无 | 37 / 50 | 14 | 10 | 3 | 35 | 1188 / 914 |
| B1 | 1 | 47 / 48 | 0 | 0 | 1 | 34 | 1464 / 1060 |
| B2 | 0 | 47 / 49 | 0 | 1 | 1 | 37 | 943 / 803 |
| A2 | 无 | 46 / 59 | 22 | 11 | 2 | 34 | 1187 / 954 |

同一实现调整时序后，DELETE 表版本拒绝从 21/109 降至 1/97。A2 中两次近同时请求也遇到 RG 退役，历史配对现象不能当成固定规律。B1 最长 ACK 间隔仍大于 A 两轮。确认请求时序影响冲突，尚未证明写批优化对时序没有影响。保留原负载、事务冲突规则和长窗未决项，不引入生产休眠或重试。

F:/db_test_data/storage_tuning_20261213/evidence/delete_phase_20261217a 下 phase.py 和 prior.py 用于历史复核，扫描范围会随 runs 增加，历史统计只取上述 11 轮。check.py 复核 runs/delete_phase_{a1,b1,b2,a2}，四轮成功且冻结、CSV 和内存门通过。临时诊断已撤回，合入 5f301070ab9 后 delete_phase_restore 六目标构建成功。恢复测试首次因驱动缺少诊断环境变量在启动前退出，补记 none 后 delete_phase_restore_green 通过 18 项，零跳过。

## 单列更新算子复核

上述目录 operators.py 读取 single_delta_reserve_{a1,b1,b2,a2} 的 column_128 普通 SQL 独立剖析样本。RocksDB UPDATE 算子 1.856–2.797 ms，原生 0.109–0.241 ms。TABLE_SCAN 分别为 1.272–1.586 和 0.041–0.047 ms。投影分别为 0.539–0.639 和 0.354–0.457 ms。剖析样本只用于排序，独立计量的写批准备未计入。优先追踪 UPDATE 内部的累计长字符串构建，再查条件扫描和行定位成本。

## 单列 UPDATE 首次绑定及行定位

2026-12-17 基于 6127a8a53a4，Windows Release。复用 wide_delta_stage_compare_smoke 的独立剖析、ScanReadMetrics 和 GetMetrics，对照普通 SQL 和 PREPARE。column_128 仅修改 v0，过滤条件为 id >= 1408 AND id < 1536。两次无探针普通 SQL 结果如下，单位微秒。各阶段可能嵌套，不直接相加。

|指标|A1|恢复后 A2|
|---|---:|---:|
|原生 SEQ_SCAN|40.1|50.4|
|ROCKS_SCAN|1357.1|1314.2|
|Base 绑定|215.5|200.6|
|Base 取数|249.5|243.6|
|读取阶段行定位|33.7|33.0|
|原生过滤|21.6|20.3|
|行定位编码|14.1|12.1|

两轮均为 full，投影 id，8 个 Base 页返回 8192 行，过滤后选中 128 行，仅编码 128 个 RowTarget。单行 changed_1 对照读取 1 页、返回 1 行，扫描仍需 924、912 微秒左右。优先分解游标准备、批次切换和结束阶段，核对算子计时边界。现有证据不支持把差距主要归于行定位编码，也不据此修改范围下推职责。

首次绑定和后续绑定原计数合并，临时在 ReadData 加入计时，按测试体剖析窗口分组。四个 case 各两个 Rocks 路径逐次绑定时间之和均与算子 read_base_bind_ns 一致。column_128 普通 SQL 首次 186.9 / 合计 240.1，PREPARE 首次 166.1 / 合计 202.7。首次均读取 2296 字节元数据和 1 个列目录，后七次均为零。SnapshotCore::BaseLayout 已复用物理布局。

第二个临时探针分解 BaseFileMetadata 和 BaseSegmentLayout。八个 Rocks 窗口各构建一次文件元数据。JoinPath 与 OpenFile 合计 110.8–119.8，GetFileSize 3.1–3.6，文件头、尾和根目录读取及校验 26.7–33.5，根目录解析及范围检查 3.7–4.0，随后投影布局构建至预算缩减 9.1–10.5。探针影响墙钟，不能与无探针剖析相减。未更改跨快照句柄、缓存、GC 或认证语义。

证据根 F:/db_test_data/storage_tuning_20261213，evidence/update_scan_bind_20261217a 保存 meta.patch、驱动和核对脚本。用 Python UTF-8 模式运行 check.py 对应 runs/update_scan_bind_{a1,probe,a2}，meta.py 对应 update_scan_bind_meta。A1 使用 base_string_pin_restore，撤回探针后 update_scan_bind_restore 的源码清单哈希与 A1 一致，30 项定向测试零跳过，四轮宽表测试均通过，冻结镜像稳定，未触发内存停止线。

## 单条 Delta 尾部扩容

30370e07691 的 PutDeltas 只为多条记录提前预留。单条大值写入后仍需追加快照和回执。复用同一 TryReserveDeltas 处理所有非空集合，无新增阈值。空集合不申请。原上限、逐条校验和失败回退保留。单记录估算相对原 ReserveRecord 最多增加 128 字节，按原临时预留公式多至 256 字节，两并发多至 512 字节。实际持有量由字符串容量决定。新增单记录原生字节对比和追加真实快照、回执后容量不变检查。17 项定向通过。

Windows Release 下 wide_delta_stage_compare_smoke 共四轮，每路径去掉首样本取其余七次中位，单位 µs。列顺序为 A1、B1、B2、A2。单列 128 行 SQL 后准备为 1576、668、659、1565，预编译执行后准备为 1532、652、660、1621。序列化均为 3,063,503 字节，持有容量由 4,595,087 降到 3,063,520 字节。全列 128 行、全列 1 行、同值对照持有容量不变，四轮准备表除容量与预留外逐项相同。单列候选的 SQL 执行仍用 5.83–5.92 ms，原生 2.52–2.78 ms，不能将写批准备的改善外推至执行阶段。

## 双写者混合负载复核

### 删除请求相交

用下述归档的 delete_windows.py、pairs.py 复查相同四轮。按每位客户端请求号模 4 等于 1 识别 DELETE，按 SQL 起止时间判断是否与另一客户端 DELETE 相交。A1/B1/B2/A2 分别有 6/36/20/6 个 DELETE 请求相交，按请求计数，一个相交对的双方都计入。B1、B2 各有 14、9 次表版本拒绝，全部与恰好一次对端成功 DELETE 相交，且对端在拒绝返回前已返回。A1 和 A2 各有 1 次表版本拒绝，分别与对端 UPDATE、DELETE 成功相交。所有这些版本拒绝均未与已记录的自动 Debt 阶段相交。B1、B2、A2 各另有 1 次退役拒绝，均与 Debt 相交，tablet 等待约 514、451、447 ms。

两客户端都每四次请求执行一次 DELETE，完成后固定休眠 20 ms。重叠率随运行时序明显波动。请求相交不能证明底层事务提交顺序，也未证明新预留导致相交增多。后续在相同负载下分离请求相位与实现影响，保留原负载对照和冲突规则。合入 36e3fe7e89f 后 single_delta_merged 六目标及 18 项定向通过，含 CBO 扫描竞争。

### 四轮对照

wide_product_smoke 对照两次预留改动的合计效果。A 为 073e660a11c，B 为本次单条候选。双客户端默认后台混合 UPDATE 和 DELETE，旧快照、释放后清理、重开、冻结及 CSV 门均通过。按连接核对递增 query_id、状态、操作类型、请求时长。容量异常未返回正常提交日志，剔除后逐笔匹配，其准备成本不可从下表推断。UPDATE 按已匹配请求的准备总耗时除以序列化总 MB，含正常返回的冲突拒绝。

| 轮次 | 请求 / 容量拒绝 | UPDATE ACK | DELETE ACK / 请求 | 匹配 UPDATE 数 | UPDATE 准备 µs/MB | DELETE 准备中位 µs | 两客户端最长相邻 ACK 间隔 ms |
| --- | --- | ---: | --- | ---: | ---: | ---: | --- |
| A1 | 200 / 56 | 33 | 49 / 50 | 94 | 1080 | 61.5 | 770 / 968 |
| B1 | 186 / 58 | 35 | 31 / 46 | 82 | 361 | 52 | 1095 / 1602 |
| B2 | 239 / 77 | 33 | 50 / 60 | 102 | 351 | 50 | 848 / 961 |
| A2 | 201 / 62 | 32 | 48 / 50 | 89 | 1092 | 49 | 1069 / 1114 |

B1 删除进展偏低，B2 成功数回升，两轮 DELETE 成功比例仍低于 A。DELETE 准备中位没有同向增加。需继续关联删除请求与后台退役、表版本冲突窗口。四轮工作量不同，保留公平性未决，不宣称吞吐改善。

证据根 F:/db_test_data/storage_tuning_20261213。evidence/single_delta_reserve_20261217a 中 compare.py a1 b1 b2 a2 读取 runs/single_delta_reserve_ 同后缀目录，单列 A 使用前一目录 delta_batch_reserve_20261217a 的 delta_batch_reserve_final，混合 A 用 delta_batch_reserve_a1。B 共用 single_delta_reserve_b。初版 live.py 的全请求匹配假设不成立，采用原 wide_commits 分析逻辑的 matched.py，逐轮结果已生成，用 summary_live.py 汇总 runs/delta_reserve_live_ 对应四轮。后续远端 CBO 变更未纳入这些成绩。

## 多条 Delta 写批预留

针对[封口同步与前台等待](宽表重写阶段耗时.md#封口同步与前台等待)中容量拒绝前的大批次，复核 StageGroupData、MetadataChanges、PreparedWriteBatch 和 StorageReservation。事务已按 EncodeDeltaKey 的结果索引记录，写批可直接使用有序 map 的键，移除重复的 DeltaKey 成员和再次编码。原 ReserveRecord 逐条扩容，前面已写入的记录可能随字符串扩容重复搬运。现对多条 Delta 汇总键、已编码值及原每条 16 字节余量，额外留最多 128 字节给快照及提交回执。预估只用于预留，后续原生 Put 和额度校验仍逐条执行，未改变顺序、格式、历史计量和发布时序。

复用 BufferPool::TryReserveMemory 和原 EXTENSION 账。超出剩余额度、溢出风险或无法无驱逐预留时走原逐条增长。临时申请仍按 2 × 需求 + 128 字节，增长后降至实际容量加一。一次申请可能增大某次瞬时预留，128 行案例按候选最终容量得出该次尝试至多 14,272,766 字节，两并发至多 28,545,532 字节，仅算这项缓冲。实际整机峰值没有据此推算。取消提前预留只需移除 TryReserveDeltas 调用及其专属实现，按条增长仍可独立运行。

Windows Release，073e660a11c 加候选，wide_delta_stage_compare_smoke 按 A1/B1/B2/A2 串行执行。每轮每路径 8 次，去掉首样本取 7 次中位，单位 µs。PrepareCommit 独立于 SQL 执行和回滚，不含 WAL 或成功提交。四轮各 320 条分段记录，受影响行、记录数、序列化长度、准入及散写计数相同。

| 更新 | SQL 后准备 A1/B1/B2/A2 | PREPARE 执行后准备 A1/B1/B2/A2 | 持有容量 A → B（字节） |
| --- | --- | --- | --- |
| 全列 128 行 | 9881 / 1825 / 1819 / 5946 | 10089 / 1890 / 1756 / 6214 | 10359572 → 7136320 |
| 全列 1 行 | 7697 / 1803 / 1396 / 4416 | 7570 / 1361 / 1390 / 4419 | 7669832 → 5356848 |
| 单列 128 行 | 2728 / 1621 / 1646 / 1590 | 3405 / 1717 / 1557 / 1547 | 4595087 → 4595087 |
| 同值 128 行 | 76 / 46 / 41 / 40 | 76 / 42 / 43 / 41 | 11336 → 11336 |

A1 连原生全列 128 行 SQL 执行也达 41.647 ms，其余三轮 21.472–22.649 ms，存在机器波动。对比更快的 A2，两轮 B 的多记录准备仍明显下降。单列和同值的准备时间未见稳定改善。全列 128 行序列化仍为 7,136,107 字节且准入失败，节约的是准备成本。该短测未证明拒绝率或长期公平性改善。

F:/db_test_data/storage_tuning_20261213 下 evidence/delta_batch_reserve_20261217a 保存镜像和 compare.py，参数 a1 b1 b2 a2 对应 runs/delta_batch_reserve_ 同后缀目录。A1 镜像源清单未单列 storage_reservation.hpp，原文见 073e660a11c。B 镜像为 delta_batch_reserve_b。正式对照后补充冻结检查，避免重复调用在报错前改变缓冲。

最终 delta_batch_reserve_final 六目标构建通过，17 项定向零跳过。新增原生写批逐字节对比、精确上限和少一字节、冻结后拒绝追加、TryGrow 失败保留原额度和释放核对。delta_batch_capacity_01 默认后台容量测试通过，首次拒绝后 468093 µs 观测到版本从 13 到 14，8192 行、Delta 块清零、PK 位置保持，再写 128 行 ACK。该观察时间含采样延迟。

## 顺序读取历史位置

Windows Release，A 为 9955a33a567，B 仅改 storage_data.cpp 两处循环。DecodeDeltaRecord 已验证位置集合和范围，按集合基数核对值页。构建并集、生成旧值散写目标时按原顺序各遍历一次 Positions()，每轮省去 458496 次按下标 select，仍逐项 add、rank。保留页校验、重复覆盖、准入和编码。之前撤回的双路归并未启用。

F:/db_test_data/storage_tuning_20261213/evidence/delta_iterator_20261217a 保存 delta_iterator_base_01、delta_iterator_01 镜像及 compare.py。两版各 37 项定向通过，零跳过。runs/delta_iterator_{a1,b1,b2,a2} 每轮 32 次同值更新，每次 18 列。四轮准备批和合并事件非时间字段一致，每轮 229248 个输出位置、170920896 B，冻结及内存检查通过。

DEBUG 探针中位 µs。定位与解码包含临时预留、rank 和旧页解码。两段之和先逐记录相加，语句列先按每次 18 列汇总，再取中位数。

|轮次|并集|定位与解码|两段之和|每语句两段|每语句合并各段|
|---|---:|---:|---:|---:|---:|
|A1|11.70|22.50|34.20|613.00|2058.85|
|B1|9.50|20.65|30.20|539.95|2060.05|
|B2|9.50|20.60|30.00|534.50|1969.85|
|A2|11.70|22.40|34.10|613.05|2080.25|

两段合计节省约 12%，每语句全部合并阶段仍有交叠。未测端到端 SQL 吞吐及默认后台公平性。读取侧另有按下标构建 late page 索引的访问，仅部分页路径启用，需核对实际命中和成本。

## 复用累计编码的位置集合

2026-12-17，Windows Release，A 为 178ed8f5a25，B 在其上更改 delta_store.hpp、delta_store.cpp、storage_data.cpp 和 test_delta_records.cpp。基于 F:/db_test_data/storage_tuning_20261213/evidence/delta_presence_20261217a 的 delta_presence_base_01 和 delta_presence_01 冻结镜像。compare.py 复核 runs/delta_presence_{a1,b1,b2,a2}。定向 A 36、B 37 项全通过，均无跳过。

源码复核发现 Measure<string_t> 只取长度。EncodeValues 写入最终分配，WriteOriginalColumnPageView 在同址时仅补头和翻转有效位，不再复制内容。相同记录仍做完整字节比较。保留原 Roaring 并集、rank、覆盖和准入，移除并集展开为 DeltaPosition 数组再逐个 add 的过程。已有集合按基数、最小和最大序号校验，首次写入仍校验严格递增，两个入口共用载荷编码。连续、间隔 2 和间隔 127 的跨容器集合与原输出逐字节相同，覆盖精确页上限、少一字节、空集、上下界和基数不符。

DEBUG 提交探针每轮 32 条同值更新 × 18 列，576 条事件的非时间字段及准备批跨轮相同。每轮省去 229248 个 ordinal 的展开和重建，输出仍为 170920896 B。下表均为中位 µs，按单列记录及每语句 18 列求和后分别统计。小记录为 17、18 列，大记录为 1–16 列，以 100000 B 分组。

|轮次|单列编码|小记录编码|大记录编码|单列比较|每语句编码合计|每语句合并各段合计|
|---|---:|---:|---:|---:|---:|---:|
|A1|26.60|11.20|27.00|11.40|790.55|2233.00|
|B1|18.30|3.30|18.60|11.40|617.20|2020.20|
|B2|18.90|3.40|19.85|12.05|717.40|2216.10|
|A2|26.30|11.05|26.50|11.20|747.30|2090.35|

两组编码均下降，语句合并各段合计区间交叠。探针未计入完整 SQL 和同步提交，不能推算吞吐改善。后续核对历史位置两遍 select 的成本，维持原 rank 和完整旧页校验，不恢复已撤回的顺序合并算法。

## 更新列定位与统计目录访问

Windows Release b0e24c40997 加本次 storage_data.cpp。复用 ValidateMutationColumns 已找到的 schema 列和 group_descriptor.hpp 的 FindGroupPage。部分列或乱序 UPDATE 在校验时按输入顺序保存物理序号，完整顺序直接用列下标。映射随 StageData 返回释放，借用给各 RG。非空 UPDATE 按输入列数和表列数较小者每列预留 4 B，18 列为 72 B，完整顺序也保守预留但不分配映射数组。未增加持久缓存。

DirtySynopsis 和各 Delta 范围共用序号，省去每组每个更新列在统计和各范围的重复 schema 搜索。统计置脏按页集定位该列，目录访问从每更新列 P×C 项降至 P 项（P 个页集，C 个表列）。仍检查页序号与列号，缺页报错，保留目标行命中判断、主键跳过、统计读写及范围编码。未改变落盘格式。

F:/db_test_data/storage_tuning_20261213 下 evidence/update_ordinals_20261217a 保存候选和 compare.py，原版为 delta_order_20261217a/delta_order_01，归档源码仅 storage_data.cpp 不同。runs/update_ordinals_01 的 42 项定向覆盖交错范围、部分覆盖、跨 RG、主键、统计维护、剪枝、私有及损坏统计。update_ordinals_a1、update_ordinals_b1 各一项宽表对照，均零跳过，镜像未变，每轮 320 条比较记录，wide_stage_work 去时间字段一致。

|场景|SQL 原版 / 候选 ms|原生 SQL 同轮 ms|预编译原版 / 候选 ms|原生预编译同轮 ms|
|---|---:|---:|---:|---:|
|变更 1 行|22.47 / 23.28|18.44 / 18.47|21.76 / 20.82|16.60 / 17.20|
|变更 128 行|34.22 / 28.01|23.63 / 21.79|31.12 / 25.25|22.39 / 19.47|
|单列 128 行|7.13 / 6.76|2.73 / 2.15|7.35 / 6.50|2.05 / 2.07|
|同值 128 行|29.99 / 26.53|22.27 / 21.50|25.79 / 25.13|19.48 / 19.48|

每格为两轮各 8 次 stage 中位数，不含持久提交。单行 SQL 反向波动约 3.6%，预编译方向相反。单组 A/B 只能确认减少的查找与目录访问，无法确认稳定墙钟倍率。单列更新仍与原生有明显差距。

## 历史位置顺序合并试验撤回

Windows Release 3325bcad68f。复用 DeltaRecordView::Positions，先用 contains 计算并集基数并保持原 scratch 准入，再按序生成并集和两份散写位置，省去临时 Roaring 与逐行 select、rank。保持旧值完整解码、新值覆盖、完整编码与字节比较。37 项定向检查通过。下表为同机 DEBUG 日志开启的 32 次宽表提交探针，非正常吞吐基线。

|轮次|每查询七段总和中位 ms|七段累计 ms|批次线程 CPU ms|进程 CPU ms|批次墙钟 ms|
|---|---:|---:|---:|---:|---:|
|A1 原版|3.344|114.106|703.125|812.500|2290.110|
|B1 候选|3.193|111.786|781.250|937.500|2359.738|
|B2 候选|4.454|137.020|921.875|968.750|2829.070|
|A2 原版|3.351|111.515|796.875|875.000|2473.596|

每轮 576 条事件，逐条非时间字段一致。候选将部分位置处理移至 decode_ns，单看 union_ns 降低会高估收益。B2 多段同时变慢，无法确定全部波动来源。整体未见稳定收益，候选两轮进程 CPU 均高于两轮原版，撤回并恢复构建 merge_linear_restore_01。保留原排名与散写机制，不重复同候选求绿。

F:/db_test_data/storage_tuning_20261213 下 evidence/merge_linear_20261217a 保存 candidate.patch、候选镜像与 compare.py。A 为 evidence/delta_order_20261217a/delta_order_01，归档源码仅 storage_data.cpp 不同。runs/merge_linear_01 为定向检查，merge_linear_a1、b1、b2、a2 为顺序对照，四轮各一项通过，零跳过，镜像及 CSV 检查通过。

## 有序范围直接使用输入顺序

Windows Release a98de572f1d 加本次改动。StageGroupData 按输入顺序收集每个范围的 ordinal 和源行索引。原路径为每个范围构建排列、排序、复制位置并逐列 Slice。现用 is_sorted 检查范围内顺序，有序时复用位置数组。若该范围包含组内全部输入行，源索引必为恒等映射，可直接消费原向量，即使 ordinal 有间隔也成立。部分有序范围通过 SelectionVector::Initialize 借用该组已有索引，分组完成后索引不再修改，选行向量仅在该组同步编码和散写期间使用。乱序保留排序与重排。未改变范围、重复目标检查、Delta 格式、历史合并、预算或提交。

新增交错目标 3、4、1、6，范围宽 3，同批覆盖逆序与有序子集并逐行核对两个未修改值。F:/db_test_data/storage_tuning_20261213 下 evidence/delta_order_20261217a 归档镜像。runs/delta_order_01 覆盖绝对位置、页准入、跨 RG、事务和主键定位，37 项通过。delta_order_live_01 正式入口宽表混合写入 1 项通过，两个客户端 ACK 38、40，明确拒绝 63、60。旧读 8192 行，当前、回收后和重开 7832 行全列一致，6 个受保护文件释放后删除。两轮零跳过，镜像未变。单有序范围 128 行更新 18 个非主键列时省去一次排序与 18 次 Slice，未测端到端倍率。长窗公平性仍未决。

2026-12-16，P1进行中。承接[同值提前证明原型撤下](同值Delta合并CPU优化.md)，本轮定位真实成本，不重试该原型、不改原存储设计或预算。现有读路径Delta画像不覆盖StageGroupData写合并，SQL Stage又包含规划/扫描，尚不足以选择替代机制。

复用现有Logger/Profiler、DEBUG开关及原wide commit模式，在原32次autocommit窗口按列记录7段函数墙钟、输入/旧/输出行数与编码字节。关闭DEBUG不读时钟，不逐行计时；日志异常隔离，原算法、校验与版本/fence/ACK/UNKNOWN保持。既有Logger与Profiler已足够，无新API、类型注册、缓存或全局状态。

| 字段 | 实际范围 |
| --- | --- |
| record_ns | 原encoded预留和DecodeDeltaRecord，封装/位置/页结构解析 |
| union_ns | 旧/新位置并集构建与基数 |
| decode_ns | 原scratch准入、merged向量分配及旧值完整解码 |
| old_scatter_ns | 旧位置rank映射构建、旧值散写及原工作量计数 |
| input_scatter_ns | 输入位置映射、输入值散写及原计数 |
| encode_ns | 合并位置向量、完整记录编码及分支局部对象释放 |
| compare_ns | 原完整编码字节比较 |

7段不含前置Native Get/私有查找和后续元数据，也不含日志格式化/写入；不能当独占CPU或物理IO，不用总SQL减某段推断剩余CPU。日志探针中的墙钟不当正常性能。结合既有批次线程/进程CPU及真实行/字节解释上限，保留原反证。

复用现有8192行/19列夹具、完整值/类型/旧快照/rewrite/reopen，预期32×18=576条合并事件；driver核验每列32条、输入128行、输出行/字节与旧记录相同、identical及累计散写合同。生产cpp与测试bundle定向六目标重建，冻结后独占运行一次此探针及必要相邻门；不重跑P0容量/60或600秒窗口、全领域或原型ABBA。所有产物放F:/db_test_data/storage_tuning_20261213/evidence/delta_merge_phases_20261216a及独立runs，结果待实测。

首次delta_merge_phases_01已通过4项/31秒、0skip及冻结，含原同值/partial/资源门。真实构建81步/162.777秒；576条事件完整，单次SQL重编码总5341278B。按18列求和后的32个query中位：record 0.027ms、union 0.210ms、decode 0.830ms、旧散写1.141ms、输入散写0.370ms、encode 0.790ms、compare 0.424ms；各query七段总和中位3.780ms。每阶段中位不能直接相加代替总和中位。32次探针总2.157秒/线程CPU0.813秒/进程CPU0.922秒；非正常性能对照。

结论：合并成本真实存在，但上述阶段不是完整提交几十毫秒的主要解释。下一步复用PerfContext/IOStatsContext补提交阶段具体缺口，再选机制，不由Commit墙钟猜IO。审计[既有跨DLL无效传感器记录](提交请求成本记录.md#原生线程局部计数的接线问题与修正)确认测试bundle和SQL扩展各静态链接RocksDB；已在运行前删除刚加入测试侧的采样代码，中间编译产物不作实测证据。改在RocksTransactionManager原DEBUG有写提交内，同模块/同线程Reset后采集WAL、memtable、delay、调度、写线程/DB锁等待及write/fsync，复用既有日志导出32条事件，无新生产API或开关。关闭DEBUG不触碰Perf等级/计数，RAII恢复原等级。Perf计时可嵌套，不相加冒充CPU，IOStats仅当前线程，不能当全进程/物理盘总IO；driver要求实际WAL、memtable和写字节非零，防止再次接入全零传感器。日志与CSV在采样窗口后，补同小档一次，无算法变化。

## 提交分项实测与优先级

delta_merge_native_01的9项/36秒、0skip、冻结通过，覆盖原wide全值/类型/旧快照/rewrite/reopen、同值省PUT、partial/资源及Native提交/回滚/实际UNKNOWN恢复/冲突门。native_image和两份summary.json保存精确源/模块及原始CSV。每个提交均有实际WAL、memtable及写字节，排除了本探针的全零传感器问题。

| 同一32次探针的指标 | 单次中位 | 32次累计 |
| --- | ---: | ---: |
| Commit阶段 | 40.576ms | 见原CSV |
| RocksDB WAL | 37.947ms | 1.249秒 |
| IOStats fsync | 37.864ms | 1.238秒 |
| memtable | 0.056ms | 1.904ms |
| IOStats write | 0.027ms | 0.930ms |
| 实际IOStats写字节 | 10036B | 321215B |

delay和write-thread wait均为0，DB mutex累计200ns、condition wait为0；仅支持本单前台、默认Base worker关闭的小档，不能关闭P0原600秒公平性或其他负载。WAL包含fsync，不能相加；也不能相减两列中位来声称剩余独占CPU。Prepare中位76.5µs，32次总SQL墙钟2.724秒/线程CPU0.969秒/进程CPU0.984秒；开启日志和Perf计时，不作正常性能或与上轮的收益对照。

当前证据说明该场景主要的提交阻塞在同步WAL持久化。保持原sync ACK、原子域/收据/UNKNOWN，不通过关闭同步或延后ACK消除成本；当前也不擅自改域级提交串行/冲突规则。单连接逐次等待ACK与多连接重叠组提交的可摊销条件不同，后者须先核对既有合法并发与实际Native写组，不能直接假设可合并。这里没有同合同原生DuckDB的32次sync提交对照，不宣称原生没有相同介质成本。

下一执行顺序：先推进P1共同DML/扫描供数的实际CPU差距和必要的原生同合同写入对照；约3.8ms合并成本仍活跃，保留原解码/旧值散写/编码替代方向，但不再用它解释约40ms Commit或仅凭减少7164次散写接受实现。P0公平性/容量、非主键表条件/聚合及其余P2不关闭，不重复现有ABBA求绿。

## 最终集成检查点

同模块native诊断六目标9步/52.689秒；其后审查并合入远端79e9577fff5的CSE保守root资格前置（合法候选和完整分析回退保持），六目标9步/69.952秒重建。delta_merge_phases_integrated_01三项/12秒、0skip与delta_merge_phases_shared_sql_01的24项RBO/CBO实际CLI均冻结通过；包含原同值省PUT、两规划source门及CTE/重复投影/聚合/PREPARE重放。未重跑画像或P0长窗，不能把集成门当新的性能成绩；最终源/模块在integrated_image，画像分别保持before_image/native_image。

driver新增内容仅为commit模式下两份CSV的精确核验；与driver_before_merge_phases.py逐段比较证明模式/环境配置和旧核验未变，继承原50模式×5种writer配置审计，不新造模式。关闭DEBUG时Profiler默认构造仅初始化空TimePoint、mark立即返回，Perf等级/计数亦不访问。未改格式、默认设置、算法或原预算；本机core C++ OFF，Linux未验收。专项仍进行中。
