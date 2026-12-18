# PK受控组批

## 稀疏探测直接定位 Delta

Windows Release，e78e1e9400e。F:/db_test_data/storage_tuning_20261213/evidence/pk_dense_check_20261217a 下 pk160 对 32768 行密集更新表的 32、48 个分散键各取 64 个 Base 页及 8 个 Delta 值页，后者解码 1030292 字节，仅散写 29、28 个值。ReadDataImpl 已处理整段连续覆盖、直接槽位、缓存索引及有序归并。未完全覆盖时归并仍要遍历窗口内全部更新。复用 Roaring::getIndex 同时判断命中并取得记录内零基位置，保留输出槽、重复值、缺值及原页校验。仅当每个选行对应至少 64 个待遍历序号才切换，作为保守的稀疏门槛，未按键值距离猜测布局。复用原 positions 和预约，无新缓存。回退可删该分支恢复归并。

probe161red 的 rocks_delta_range_walk 用 512 行、341 个非连续更新、5 个乱序含重复、NULL、未命中探测，旧实现实测遍历 341 个序号。probe161green 通过原值检查且归并遍历降为 0，仍需 5 次索引探测。查找列、位图、页目录、容量、取消、范围和更新合并共 17 项通过，零跳过。

pk161.py 和 audit161.py 按 ABBA 检查 32、48 键集中与分散的 count、sum、非空数及页数，集中 2 个 Base 页和 1 个 Delta 页，分散 64 和 8，两版一致。48 键分散 CLI 热态中位数 7、8、8、7 ms，补 precise162.py 同库只读 C API 完整 SQL，ABBA 后 BAAB，各进程各查询预热 5 次，计时 40 次，校验每次结果和输入冻结。每侧每项 160 次，单位 ms。

| 键数和分布 | Rocks 中位数 A → B | Rocks p95 A → B | 原生对照中位数 A → B |
|---|---|---|---|
| 32 集中 | 4.338 → 4.471 | 5.208 → 5.239 | 5.614 → 5.685 |
| 32 分散 | 7.170 → 7.253 | 8.440 → 8.458 | 5.614 → 5.687 |
| 48 集中 | 4.864 → 5.002 | 6.083 → 5.939 | 6.905 → 6.953 |
| 48 分散 | 7.645 → 7.726 | 9.163 → 8.718 | 6.917 → 6.999 |

分散查询中位数增加约 0.08 ms，原生同步变化，48 键首组两对 B 均快、反向组两对均慢。未复现固定 1 ms 回退。保留已验证的遍历量下降，未证明 SQL 提速或吞吐提升，分散查找仍慢于原生。至此结束本轮批读切片。

## 同一扫描交替捕获的绑定复用

2026-12-17，基于 16f8d06d4b9，Windows Release，沿用密集 Delta 数据。证据在 F:/db_test_data/storage_tuning_20261213/evidence/pk_dense_check_20261217a，下述 SQL run 前缀 pk_dense_17a_，冻结镜像在相邻 pk_cost_pass_20261217a。

### 为什么出现 24 个组

factor17、pfact17 复用前一轮发布诊断版做选项组合筛选。group17 在本轮临时记录新增组代表算子，原始源码保存在 grouptrace，已移除探针。完整分组查询三次各新增 15 个 GET、6 个投影和 3 个聚合。两引擎的关系过滤下推均有 16 个待发布候选，原生表在该窗口没有新增组。关闭公共子表达式提取、公共聚合消除、统计传播分别剩 9、14、6 个过滤下推新增组，三者全关仍有 3 个。关闭上拉或将前缀换为等价范围，仍有 24 个。groupoff17 仅作诊断，关闭存储剪枝后新增组归零，未更改产品开关。

NativeRuleFragment 从同一冻结扫描出发，NativeScansEqual 先检查 bind_data 的 COW 共享身份。CaptureStoragePredicates 旧逻辑只保留当前绑定与新编译内容相同的情况。bind_trace 观察到复杂过滤先显式捕获空集合，后续从表过滤器编译出两个范围条件。同一原始扫描的其他改写会重复这两步。单槽原型 dense_bind_green17a 通过重复捕获单测，但两个状态相互替换，bind_diag 仍有 476 个表达式，撤回单槽方案。

### 实现和边界

复用 BoundScanStatistics 现有锁和按 sizeof 计费的预留，每个扫描统计对象增加两个弱引用，分别指向最近的空和非空捕获。只在原固定点未命中时检查。复用要求同一统计对象、表对象、读视图、剪枝开关、模式、批大小、原生谓词、过滤器和查找对象，以及按既有 Equals 完整相等的列、操作、类型与常量。过期或不匹配即重新构造。自动状态与显式空保持区分，先编译校验再复用。保留原生 COW 语义和 Memo 判等。每个扫描最多两个弱引用控制块，随并发扫描数线性增长，不强持有快照、文本或谓词。未增加全局缓存。回退可移除两槽及其检查，保留原当前绑定相等短路。

### 验证与收益

dense_bind_red17a 在 test_catalog_scan.cpp 第 2377 行重复从同一原始绑定捕获的 shares_with 断言失败。dense_bind_final17a 扩展交替捕获及不同常量检查，25 项通过，零跳过，含长文本计费与释放、NaN、中断、显式空、分阶段读取、PK、执行所有权及规划事实。bind_final_diag 中 Rocks 分组 work 56306 → 11785、组 59 → 10、表达式 476 → 86、上下文 89 → 16。原生为 12197、10、82、15。未修改搜索预算或关闭规则。

bind_final 和 bind_reverse 分别为 ABBA 和 BAAB。A 为 dense_bind_red17a，B 为 dense_bind_final17a。每进程两轮预热、八轮交替正反序，核对结果和冻结输入。下表列各进程 SQL 中位数范围，单位 ms。保留正向第二个 B 整体偏慢的窗口。

| 场景 | A | B |
| --- | --- | --- |
| 非主键条件聚合 | 14–14.5 | 8–12 |
| 非主键条件分组 | 42 | 14–20 |
| 32 键集中 / 分散 | 8 / 12 | 5–7 / 9–12 |
| 48 键集中 / 分散 | 9 / 13 | 5–7 / 9–12 |

profile_bind_final 独立 120 次核对选路，PK 保持 lookup，非主键条件保持 full。末个 A 扫描时间偏高，未用于主张解码收益。bind_native 同版对照条件聚合 Rocks 8–9、原生 5，分组 Rocks 14–15、原生 11。bind_rbo、bind_rbo_reverse、bind_rbo8 的部分 B 进程六项同时偏慢，分组最高 10 ms。bind_rbonative 补八进程交替，每进程 16 轮混排原生和 Rocks，关闭 CBO 后分组 A 5–6、B 5、原生 2，条件聚合 A/B 5、原生 2。未复现稳定回退，保留波动。后续继续核对执行阶段约 3 ms 差距及大表、多列和并发场景。上述均为小表局部门。

合入 a9470870c41 的列生命周期分析变更后，dense_bind_merge17a 六目标重建，25 项通过，零跳过。bind_merge_diag 在两引擎各五种聚合组合各三次，结果正确，30 次的组、表达式、上下文和普通函数规则次数与合入前一致。

## 跳过不匹配的 SUM 改写

2026-12-17，沿用下节数据和目录。临时在 NativeRuleSearch::PublishCandidates 记录发布前后 Memo 数量，诊断源码保存在 pubtrace，已从仓库移除。growth17 五种形状、两种引擎各三次，summgrowth.py 核对重复结果。下表仅统计完整分组查询在发布窗口内的变化，未覆盖其他阶段新增的表达式。

| Rocks 规则 | 待发布 | 新增表达式 | 新组 |
| --- | ---: | ---: | ---: |
| relation_filter_pushdown | 16 | 40 | 24 |
| common_aggregate | 16 | 32 | 16 |
| cse_AGGREGATE | 15 | 30 | 15 |
| aggregate_statistics | 10 | 7 | 0 |
| aggregate_functions | 15 | 0 | 0 |
| aggregate_input_functions | 21 | 0 | 0 |

核对 AggregateFunctionRewriter、SumRewriteRule、RemoveRedundantOrder 和注册入口后，复用原 root_predicate。普通函数规则仅在 SUM 的函数参数为加减法时按该条件进入，继续遍历其他聚合，保留直接回调、AVG、有序 LIST 和原易变性限制。带输入的规则仍可单独消除排序，保持原资格。无新缓存、预算配置或存储变更。回退可恢复原共享谓词。

Windows Release，镜像在 pk_cost_pass_20261217a，A 为 dense_resume17a，B 为 dense_sum17a。shape17 与 sum_diag 各 30 次、sum_controls 两版各 42 次核对结果及组、表达式、上下文数量，含正反减法、加法、混合、乘法、排序、NULL 和 AVG。Rocks 分组普通函数规则 15 → 0，work 57177 → 56308，原生 3 → 0，12364 → 12197。sum_abba 与 sum_baab 每进程两轮预热八轮普通计时，Rocks 分组 A 42–43 ms、B 42–42.5 ms，条件聚合 A 15 ms、B 14.5–15 ms。收益限于减少搜索工作。sum_controls 带日志的计时有波动，仅作正确性及计数验证。

B 定向 18 项通过。合入 6b4fa8c3e8c 后 dense_sum_merge17a 重建，存储选路 1 项、sum_sql17b 四个 SQL 文件通过。新增 nullable 分组及排序输入混合 SUM 覆盖。sum_rule17a 两个 C++ 标签未选中，首次合并轮 SQL 路径仅选中存储项，使用通配路径单独复跑 SQL，未计入 C++ 覆盖。sum_merge_diag 30 次全字段对比出现 Rocks 分组 work 56308 → 56306，保留差异，verify_merge2 确认组、表达式、上下文与普通函数规则次数一致。下一步追踪过滤下推产生的 24 个组及其和公共聚合、CSE 的组合。

## 分组候选数量与聚合组合

2026-12-17，a0a316c2669 含 87be0ae00bc。Windows Release 六目标重建，pk_cost_pass_20261217a/dense_resume17a 冻结镜像，18 项定向通过，零跳过。沿用密集数据及原生表，证据在 pk_dense_check_20261217a，以下 run 共用 pk_dense_17a_ 前缀。

resume_normal 两进程直接分组 Rocks 43、44.5 ms，原生 12、11 ms。Rocks EXECUTE 为 42.5、60 ms，末轮偏高保留。resume_log 每类六次的 work、组、表达式、上下文均与上轮相同。分组 native_relation_filter_pushdown 规则调用 114 / 19，native_filter_output_columns 95 / 16，native_aggregate_statistics 51 / 9，native_common_aggregate 44 / 7。规则调用、生成回调和实际新增候选的计数含义各异。

shape17、shape18 只变更返回聚合，固定前缀过滤和按 length(value) 分组。各形状三次核对结果及规则次数。下表为 Rocks 的搜索计数。A 表示 count(*)，B 表示 count(value)，C 表示 sum(length(value))，D 表示 sum(id)。

| 返回聚合 | work | 组 | 表达式 |
| --- | ---: | ---: | ---: |
| A | 3094 | 7 | 52 |
| B | 6436 | 10 | 92 |
| A B | 11987 | 18 | 154 |
| A C | 8042 | 13 | 94 |
| B C D | 26740 | 26 | 228 |
| A B C | 50157 | 59 | 476 |
| A B C D | 57177 | 59 | 476 |

原查询分别做两个独立会话诊断，每种引擎每类六次。common17 关闭 common_aggregate 后分组表达式 Rocks / 原生降至 228 / 50，stats17 关闭 statistics_propagation 后为 94 / 30。两个选项影响多个阶段，不能把全部差额计给单条规则。带日志轮仅用于计数。所有普通与诊断轮冻结检查通过。

下一步以 A B C 追踪 native_rules.cpp 中 AggregateStatisticsGeneration 和 CommonAggregateGeneration 生成的不同绑定及发布结果，区分有效替代和重复构造。必须保留可空输入、计数语义、预算和完整候选。未修改默认配置或产品代码。

## 密集 Delta 非主键条件的规划成本

2026-12-17，沿用下节 M 和只读数据。在同一证据目录下，pk_dense_17a_prepared、rbo、ranges、notnull 各按 Rocks、原生、原生、Rocks 顺序，两轮预热、八轮计时，正反交替执行两条直接 SQL 与各自的无参 EXECUTE。每轮核对结果和冻结输入。单位 ms，列出进程中位数范围。

| 模式 | Rocks 条件聚合 / 分组 | 原生条件聚合 / 分组 |
| --- | --- | --- |
| CBO 直接 | 15 / 42–42.5 | 5 / 11 |
| CBO EXECUTE | 15 / 42 | 5 / 11 |
| 关闭 CBO 直接 | 5 / 5–5.5 | 2 / 2–3 |
| 关闭 CBO EXECUTE | 5 / 5 | 2 / 2 |

同一数据改用 [hot, hou) 范围，Rocks 直接仍为 15 / 43。改为 IS NOT NULL 后命中 30247 行，Rocks 15 / 40，原生两进程波动到 5–9 / 11–20，保留波动。关闭 CBO 仅作诊断，物理计划也可能改变。PREPARE 没有隔离掉本例规划。

独立 pk_dense_17a_planlog 日志从两次 PREPARE 后开始，各引擎每类三次直接加三次 EXECUTE 均有六条 CBO planning。costs.py 以 scalar_cache_entry_bytes 为分界，按组数汇总中位。以下时间含诊断开销，子窗口可能嵌套，不能相加或与普通计时直接相减。

| 引擎和查询 | 规划 ms | work | 组 / 表达式 / 上下文 | TRANSFORM 次 / ms | relation_filter 次 / ms |
| --- | --- | --- | --- | --- | --- |
| Rocks 条件 | 10.71 | 13182 | 18 / 154 / 19 | 137 / 4.37 | 52 / 1.56 |
| 原生条件 | 2.95 | 3348 | 5 / 36 / 5 | 30 / 1.16 | 7 / 0.30 |
| Rocks 分组 | 38.61 | 57177 | 59 / 476 / 89 | 547 / 15.10 | 181 / 6.18 |
| 原生分组 | 9.40 | 12364 | 10 / 82 / 15 | 95 / 3.30 | 22 / 1.05 |

Rocks 分组的 Rocks planning work 窗口合计中位仅 0.59 ms。优先定位候选扩展在哪条规则开始放大，检查过滤下推、分组表达式及候选发布的重复工作。保留完整搜索、统计语义和执行路径，另查关闭 CBO 后仍存在的约 3 ms 差距。

## 密集 Delta 与分散命中

2026-12-17，Windows Release，证据位于 `F:/db_test_data/storage_tuning_20261213/evidence/pk_dense_check_20261217a`。复制已关闭的 32768 行对照库，核对源文件哈希。两张表均有 BIGINT 主键，更新偶数 id 且非空的 15123 行为带 hot 前缀的 64 字符串。只读重开，单线程，CBO 预算 100000。非主键条件为 value LIKE 'hot%'，另按 length(value) 分组，只有一个组。全扫访问 Delta 32 次，检查 15123 个位置。[记录身份核验](Delta分项画像.md#1024-行扫描批次与-4096-行范围)确认 1 个 RG、8 个不同范围。未覆盖无主键表。

沿用冻结 CLI。A 为 pk_split_green2，B 为 pk_pass_green1，合并版 M 为 pk_pass_merge1。dense_gate1 的 48 项逐项核对行数、非空数、长度和、id 和，含 16/32/48/64/128 键与原生表。pk_dense_17a_normal、profile 为独立 ABBA，各进程预热两轮，普通八轮、剖析五轮，交替正反序。下表列两个进程各自中位数，单位 ms。pk_dense_17a_native 用 M 做 Rocks、原生、原生、Rocks 对照。三轮各自冻结检查通过。首次准备表名错误、旧 run 名冲突均在测量前退出，保留现场。首版解析字段错误已用 verify2 修正。

| 场景 | SQL A → B | 扫描算子 A → B | M 的 Rocks / 原生 SQL |
| --- | --- | --- | --- |
| 32 键集中 | 13、13 → 8、8 | 4.34、4.38 → 0.73、0.72 | 8、8 / 6、8 |
| 32 键分散 | 13、13 → 12、12 | 4.31、4.39 → 4.89、4.94 | 12、12 / 6、7.5 |
| 48 键集中 | 15、15 → 9、9 | 4.33、4.36 → 0.79、0.79 | 9、9 / 7、9 |
| 48 键分散 | 15、15 → 13、13.5 | 4.33、4.41 → 4.95、4.98 | 13、13 / 7、9 |
| 非主键条件聚合 | 15、15 → 15、16 | 4.50、4.56 → 4.54、4.51 | 15、15 / 5、6 |
| 非主键条件分组 | 43、43 → 42、43 | 4.61、4.68 → 4.65、4.69 | 43、43 / 12、15 |

32、48 键从 full 转 pk_lookup，集中访问 Delta 1 次，分散访问 32 次，分散算子慢约 0.6 ms。16 键保持批读，64、128 保持全扫。保留分散回退，继续拆索引、Delta 定位与解码，禁止由键值距离推断物理布局。两个非主键查询均保持全扫。M 的分组分别选 HASH_GROUP_BY 和 PERFECT_HASH_GROUP_BY。先分离规划和执行，再核对统计供给，单次计划差异不能解释全部耗时。毫秒级 CLI 和小表样本仅供排序。

## PK 单遍成本与跨范围 Delta

2026-12-17，基于 2ca0551bc0f，Windows Release。下文双 tablet 及拆批验证表明，LookupColumnsData 的页预检只使用描述信息。对正常完成的一批，ReadData 按命中主键页分组读取一次，按该页覆盖的全部 Delta 范围查询非主键列。原两遍估算高估了常见布局，直接减半又会低估跨范围页。

本次在 EstimateRocksScanWork 的现有布局遍历内，仍对每个 tablet 的每个去重键分别计索引和页，不假设命中、共享页或键序对应 ordinal。每列按最大编码页字节估一次 Base。每个非主键列按该 tablet 的主键页最大跨越范围数计 Delta 查询，字节乘该列最大编码块大小。范围首尾计算与普通扫描共用 DeltaRangeBounds，复用同一快照的布局与回放事实，不增加读请求、缓存、阈值或持久字段。原普通和分阶段估算、候选资格、执行预算、拆批及正确性验证不变。成本不预测容量重试次数，也不用于剪枝。回退可恢复 lookup 分支的两遍计价及相应测试预期。

扩展 rocks_lookup_tablet_work。默认布局三键探测两个 tablet，索引计 6，Base 计 12，Delta 计 6。第二种布局第一 tablet 的 257 行落在一页，Delta 每范围 128 行，另一 tablet 仅 1 行。直接减半原型 pk_pass_red 只计 6 次，期望 3×(3+1)=12。修正后实际分别命中一个主键页，合计查询 4 个范围。两种布局均验证 Pending、落地及更新阶段，核对未命中、重复键、旧快照、长串、NULL 和 SQL 结果。

### 选路和耗时

复用 32768 行只读表，单线程 CBO，预算 100000。11 种键数各测集中全命中、分散全命中和仅首键命中。A 为 pk_split_green2，核对其源文件与基线一致。B 为 pk_pass_green1。两版各 33 个独立诊断均通过。31、32、40、48 键的 12 个样本从 full 改为 pk_lookup，8、16、20、24、28 键保持批读，64、128 键保持全扫。这些是本表实测点，不形成产品阈值。32 键集中及仅首键命中均从 64 页降至 2 页，分散仍读 64 页。

普通 SQL 每组预热两轮、正式八轮，交替查询顺序。下表是进程内中位数，单位 ms。首次 A2 的两个不变计划对照也变慢，保留整轮并补反向 BAAB，共 384 个普通计时。

| 查询 | A1 | B1 | B2 | A2 | B3 | A3 | A4 | B4 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 32 集中 | 42.5 | 38 | 37 | 55 | 38 | 42 | 42 | 39 |
| 32 分散 | 42.5 | 39 | 39 | 55.5 | 40 | 42 | 42 | 40 |
| 32 仅首键命中 | 42.5 | 38 | 38 | 55.5 | 38.5 | 42 | 42 | 38 |
| 48 分散 | 50 | 46 | 46 | 65 | 46.5 | 50 | 49.5 | 46.5 |
| 16 集中对照 | 32 | 31 | 31 | 43 | 32 | 32 | 31 | 32 |
| 64 分散对照 | 58 | 57 | 57 | 74 | 58.5 | 58 | 57 | 58 |

另跑 ABBA 共 120 个剖析窗口，逐项断言选路。32 键集中 ROCKS_SCAN 中位 2511–2539 → 272–279 µs，分散 2504–2508 → 1563–1619 µs，仅首键命中 2489–2524 → 259–269 µs。保留执行计划对照，不将算子时间与普通 SQL 相加。已验证该小表收益，不能外推至大表、超内存或密集 Delta。

证据在 `F:/db_test_data/storage_tuning_20261213/evidence/pk_cost_pass_20261217a`。diag.py、final.py、final_check.py、final_abba.py、baab.py 对应两版诊断、正反计时及独立剖析。初版 check.py 假定 JSON 字段相邻失败，已按算子节点解析。pk_pass_b1 为仅减半的原型，其计时不混入表中。pk_pass_green1 六目标构建通过，18 项定向回归通过、零跳过。

快进至 41caf2355f7，复核 Memo 句柄校验续接和子绑定位置复用。pk_pass_merge1 六目标 8 步重建和 18 项回归通过，零跳过。merge.py 重放 33 个诊断查询，结果、读取方式和页数均核对通过。普通计时仍绑定合并前的两套镜像。Linux 和核心 C++ 测试未运行。

## 拆批前检查固定工作区下界

2026-12-17，基于 9ebb6bfadca。复核 ReadPrimaryLookupBatch、LookupColumnsData、ReadPageWorkspaceBound、StorageWorkspaceCapacityException、原容量用例和 BaseWorkFileSystem。两个独立 RG 各一行，双键都命中。旧实现 pk_split_red1 在 300 KiB 下拒绝合批前对落地 Base 已发生 7 次文件读、644 B，随后缩小前缀会重读。这里记录的是文件系统接口调用，未计 RocksDB 自身 I/O，不等于物理设备读取。

沿用每个保留页和最终输出各 65536 B 的固定工作区计费。完成键合法性、主键定位、bitmap 可见性和页分组后，若命中页组数 N 大于 1，先检查取消，再验证剩余空间整除 65536 后至少能放 N+1 份。用严格小于避免乘法和加一溢出。只使用已知下界，不预读值。保留原逐页、Delta、输出和宿主内存检查。单页和全失配不走新增检查。无法容纳固定开销的整批现在先报告工作区不足，未访问页上的错误只会在实际访问时暴露。已有错误仍按原类型处理，SQL 只对显式工作区不足缩小前缀。

扩展 rocks_lookup_batch_capacity 覆盖 Pending 和落地两种状态。300 与 360 KiB 都触发工作区异常，拒绝前落地 Base 文件读为 0。512 KiB 同批完整返回两行。300 KiB 下拆批后两次单键结果、顺序、保留期正确，落地 Base 总读取次数和字节等于直接两次单键读取。保留 NULL、低宿主余量、OOM、取消和检查次数断言。首版测试断言宏不支持 DuckDB 异常类型，恢复原分型捕获。Windows Release pk_split_green2 六目标构建及 12 项定向回归通过，零跳过。

正常路径复用前述 128 键集中、分散和非 PK 列 length 聚合，单线程 RBO，独立 ABBA BAAB 普通窗口和剖析窗口各 480 次。普通执行七轮三项中位分别 3/4/3 ms，2b 三项同时为 6/8/6 ms，保留该波动。独立剖析各进程 ROCKS_SCAN 中位范围（µs）如下。

| 路径 | A | B |
| --- | ---: | ---: |
| 集中 | 381.6–399.0 | 384.9–405.8 |
| 分散 | 1733.8–1751.4 | 1730.0–1821.1 |
| 非 PK 条件 | 2507.9–2518.9 | 2507.4–2615.2 |

分散最高值与同进程对照最高值同轮。未见稳定可归因的正常路径回退。仅接受固定开销已超限时的文件读取减少，未证明一般 SQL 提速。载荷、Delta 或页工作区才导致的晚期超限仍可能重读。证据在 `F:/db_test_data/storage_tuning_20261213/evidence/pk_split_20261217a` 的两套镜像、normal.py、profile.py 和同名 runs。Linux 未测。

## 双 tablet 的估算与实际取数

2026-12-17。新增 rocks_lookup_tablet_work，复用冻结 PK 测试的双 tablet 长串和 NULL 夹具、表函数绑定及输出保留检查。用已有 RegisterTestNativeStorage 隔离自动维护，显式执行 FlushBase。键集 (1,2,1,99) 去重后 3 键，两个 tablet 各命中一行，99 都未命中。独立核对估算、绑定候选的执行计数和普通 SQL 结果，保留原快照到最后。

| 状态 | 估算 index / Base / Delta gets | 实际探测 / 批次 | Base 解码页 | Delta 范围 / 命中记录 |
| --- | --- | --- | ---: | --- |
| Pending | 6 / 24 / 12 | 6 / 2 | 4 | 2 / 0 |
| 两个 tablet 均落地 | 6 / 24 / 12 | 6 / 2 | 4 | 2 / 0 |
| 将键 2 的 NULL 更新为字符串 | 6 / 24 / 12 | 6 / 2 | 4 | 2 / 1 |

Delta 字节估算仅在第三阶段非零。ResolveRows 负责索引、组描述和 bitmap 可见性。LookupColumnsData 对命中行按 RG 和主键页归组，ReadPageWorkspaceBound 按描述信息计算工作区，没有第二遍数据解码。随后每个命中页组调用一次 ReadData。当前每键两遍的保守估算同时计入未命中键和另一 tablet 的探测。表中 get、解码页、范围查询口径不同，不能把差值直接计为物理 I/O 节省。若工作区超额后缩小前缀重试，之前的页可能重复读取。后续评估单遍估算时保留这项对照，不改变执行端准入。

首次 lookup_work_01 在两行小表上断言普通 SQL 必选 PK，实际为 full，原失败保留。修正后直接绑定候选验证执行计数，再让同一 SQL 自主选路，核对两行全部值、顺序和旧快照。测试不会强制产品计划。Windows Release lookup_work_02 通过，快进至 bc40f248ade 同步 Memo 过滤安全检查续接后 lookup_work_03 六目标实际 8 步重建，12 项通过、零跳过，含容量拆分、旧快照、冻结和多键读取。证据仍在 pk_locality_20261217a 及同名 runs。未修改成本模型，未测 Linux。

## PK 键分布与页内准备

2026-12-17，a1623b21b63，Windows Release，原 32768 行只读表。选取非 NULL、等长 64 B 的值，每组键全命中，同键数的 count、非空数及长度和相同。集中组在一页内间隔取键，分散组轮流落到 32 个页范围。A/B 各 24 项独立诊断覆盖 Rocks RBO、Rocks CBO 和 Native CBO。全部结果通过，Rocks 读取方式、批数、拆分、页数、字节及复制量一致。

| 键数 | RBO 集中解码页 / B | RBO 分散解码页 / B | CBO 集中 / 分散解码页 | CBO 读取方式 |
| --- | --- | --- | --- | --- |
| 8 | 2 / 73156 | 16 / 585312 | 2 / 16 | PK |
| 16 | 2 / 73156 | 32 / 1170688 | 2 / 32 | PK |
| 32 | 2 / 73156 | 64 / 2341440 | 64 / 64 | full |
| 128 | 2 / 73156 | 64 / 2341440 | 64 / 64 | full |

复核 EstimateRocksScanWork、GetLookupScan、LookupColumnsData、ReadData 和 CostModel。lookup 对每 tablet 的每个有 Base 的投影列按两遍、每键一页、该列最大编码页字节估算。本例含 PK 两列，按 4N 个 Base get 计。执行时一次批读、零容量拆分，按 RG 和主键页归组。128 键集中只需解码 2 页，分散需要 64 页。get 估算与物理解码页口径有别。即使键数、命中数和输出字节相同，实际页数也差 32 倍，不能仅据键的数值间距推断 ordinal。保留估算与选路，后续核对两遍计价对应的实际工作，覆盖落地 Base、Delta、多 tablet 和拆批后再评估改动。

### 执行端改动与验证

LookupColumnsData 原先为每个命中页复制并排序选中行号以计算最大重复次数，又在汇总前重新调用 ColumnPageDecodedSize。现按已知条数预留两份位置向量，填充时检查严格递增，成立时最大重复次数必为 1，否则沿用原排序副本。输出字节直接累计各页已验证的 payload。页批从测长至汇总仅转移所有权，原 resident 已按每页四倍 payload 累加，汇总仍用相同上限和 Add 检查。保留最终输出和页内两道容量检查、取消、重复探针、顺序及所有权规则。无需额外缓存。按实际批次和页数，128 键集中与分散分别省去 2 和 64 次列测长，均省去第二次遍历 128 个字符串长度。无序及重复行不省略重数计算。

普通 RBO ABBA 共 512 次计时，128 键集中中位 3/4/6/3 ms，分散 6/4/4/4 ms。保留 B 慢化。另以每组 80 次累计复核，预编译 BAAB 集中 240/241/240/241 ms，分散 329/320/330/320 ms。普通 ABBA 集中 240/320/240/240 ms，分散 338/334/662/324 ms，分散第三轮进程 CPU 344 ms。诊断单独进行，首次脚本漏算关闭剖析的 Success 行，原运行标失败，verify.py 复核原 8 份输出及 320 个剖析文件。

增加同进程非 PK 列 length 条件全表扫描对照，ABBA BAAB 共 8 个进程，每进程 3 次预热、20 次正式，交替集中和分散先后顺序。480 份剖析全部核对。按每进程 ROCKS_SCAN 算子中位数除以同进程对照中位数，再取各版中位数，集中 A/B 为 0.1544/0.1553，分散为 0.7054/0.6936。最慢的 A 轮三路径同步升至 503/2314/3281 µs。未发现可稳定归因的算子回退，普通 SQL 时延仍有波动，本次只接受重复工作减少，不宣称端到端提速。

证据在 `F:/db_test_data/storage_tuning_20261213/evidence/pk_locality_20261217a`。measure.py、compare.py、normal.py、prepared.py、repeat.py、control.py 和 control_check.py 对应上述各窗口。A 使用 pk_pushdown_20261217a/pk_filter_b，B 为 lookup_b。六目标构建通过，lookup_locality_tests1 定向 11 项通过、零跳过，含重复、旧快照、私有回滚、容量拆分、bitmap、PK SQL 和冻结。Linux 未测。

2026-12-16，P1/P2进行中，承接常量多键候选及Lookup单页输出复用。真正批取、CBO/JOIN/动态过滤仍开放；本项先修复已有SQL静态键集逐键调用LookupColumns，重复同页读取/bitmap及Native准备的已知成本。不改已确认table/tablet/RG/ordinal、Base/Delta/delete bitmap、快照、提交、格式、默认设置或资源权威。

检索复用LookupColumnsData的ResolveRows/LookupRowLocations原生MultiGet、每RG一次bitmap与页分组、ReadPageWorkspaceBound、StorageReadCapacityException、StorageReservation及SelectNativeRows。原公开StorageReadCapacityException专用于隐藏行目标的物理前缀，不改其职责；沿用已有CompactionInputCapacityException的私有分型模式，在storage_reservation.hpp增加StorageWorkspaceCapacityException，只标记明确的字节工作区超额，仍为INVALID_INPUT且原消息保持。共同Add/Reservation::Take及显式读元数据/页/Lookup累计预算使用该类型，原公式与普通异常不变。Lookup计算原输出payload时先按codec既有INT32_MAX格式上界计量，再走原请求累计检查，使合批输出超额同样有明确类型；不是提高实际预算。

保持原LookupColumns全批成功/完整结果语义，不新增部分结果API；SQL源按原STANDARD_VECTOR_SIZE、存储行容量及下游输出capacity取前缀。新增轻量内部rocks_lookup_batch.hpp，原规划成本模块不承载执行/重试；同一真实helper供SQL及低预算测试复用，不造模拟算法测试。它只捕获上述工作区异常，将probe数减半，失败批所有owner退出作用域后才能下一次；一键原错误直接抛出，损坏、取消、宿主OOM或原生背压不重试。原128MiB与全部预算公式保留，键向量准备借用捕获Value的字符串并在原host权威内单独有界计费，原先单键快路保持。

宿主余量不足以容纳原请求预算的预留与实际向量保守双份及小键向量时，尝试前直接退到原单键，避免等待/捕获宿主OOM作为拆批信号；并发竞争后真实OOM仍直接失败。原生部分选择后用既有VectorOperations::Copy压实选中输出，避免一个保留结果持有整批无关字符串；全选Move/Reference保持，零选释放并继续。两者属于新合批的资源保护，不引入产品阈值或新权威，不将预留称作RSS。

成功结果逐行核对positions单调/范围与真实PK值，完整批验证后才消费键和tablet进度。复用原生谓词/选择及投影，不能延用单行实现而漏掉批内残余过滤。primary_lookup_requests继续按实际成功处理的probe计数，另记真实batch与容量拆分数；无额外逐行时钟。

验证先在旧逐键路径增加计数及要求三键一批的工作量RED，另补两RG/300KiB请求的单键可行而聚合容量不足反例，验证只报告显式容量拆分。随后覆盖两PK类型、重复/miss/NULL、非PK残余、乱序投影/PK-only、双tablet/私有/旧快照、保留输出/取消/预算和分批EOF；Base与Delta可见性不变。当前可复用静态32768行READ_ONLY多键/单键/非PK控制及现有SQL replay driver做正常ABBA，独立Profiler检查实际批数与读取页数，不把带profile时间当收益。新机制若暴露具体问题再扩大对应窗口，不重跑旧五状态/容量/长窗。旧实现/六模块及所有大产物在F:/db_test_data/storage_tuning_20261213/evidence/pk_bounded_batch_20261216a，原Base缓存A/B、T4职责与T6延期边界不变。

旧实现red_01确实显示三键实际batch=3而非1；同轮容量夹具用一次两行Stage，实际未形成两个RG，错误前提保留，不计作容量RED。改为两次真实单行事务并显式断言两个RG后，capacity_red_02确认两次单键成功、合批出现Read page exceeds workspace（剩余38712B不足65536B固定页开销）。后续正确性门要求新私有容量类型及同一真实helper缩小为1、两键依序完整输出；NULL非法输入只尝试一次，不能吞成拆批。

green_01十项/20秒通过。补外置Base和资源边界时contract_build_01因仓库禁止对DuckDB异常使用THROWS_AS而C2338失败，未运行旧模块；改为既有ExceptionMatches后重建成功。contract_green_01两项通过、一项新Base夹具失败（事务外访问catalog，ActiveTransaction错误），仅补该测试的合法事务边界；base_fixture_build_01后contract_green_02三项/14秒、0skip、冻结通过。覆盖真实私有/pending及外置Base两状态、两PK类型、RBO/CBO、残余LIKE、准备语句/更新/删除/旧快照及双tablet冻结source；实际三键一batch、一个Base范围。容量helper已证300KiB合批缩为1、16MiB宿主余量直接原单键、宿主OOM/NULL/取消只尝试一次且不拆批；相邻读写/维护预算门继续。

正常受控窗口复用同一32768行READ_ONLY数据及原生oracle，在原多键/单键/非PK三查询上增加128个不同键（含重复17及缺失40000）的IN聚合，双方相同逻辑值/NULL/结果，检查实际选择资格，不强选PK路径。两轮预热、八次正常样本，ABBA独立进程；附加规模用于暴露真实组批收益/成本接线边界，不替代旧反例。独立profile只做两侧多键/IN供数的模式、batch/页/行数证据。所有run独立F盘目录、源/模块/driver冻结；本轮不再运行旧474条写入矩阵，因为成功读路径之外仅改变明确预算异常的内部类型，原提交/INSERT算法没有变化，相邻真实容量/失败不发布门覆盖类型传播；出现具体回归再扩大。

## 验收与剩余

adjacent_01十五项/19秒、0skip、冻结通过，覆盖原Lookup owner/大串覆盖压实、累计Delta读取/写入、Base元数据/late/flush选择预算、pending准入、compaction失败不发布及fold容量恢复。六目标真实依赖重建green_build_01为51步/145.694秒，后续资源/夹具增量成功；编译失败、夹具失败及原始RED均保留，无失败构建后运行旧模块。

正常四轮均完整结果/冻结通过，各侧80行结果/32次计时；Rocks四查询中位ABBA为2/1/4/5、1/1/4/5、1/1/4/5、2/2/5/7ms，Native为1/1/3/4、2/1/4/5、1/1/2/3、1/1/2/3ms。小键集两次B均1ms、两个A均2ms，其他路径未见同向可归因回退；Native B1及Rocks A2波动原样保留，毫秒精度不外推倍率或尾延迟。正常数据是pending Base只读小档，不称外置Base大档或原生对齐；不拿进程启动时间当收益，未新增RSS节省声明。

独立profile_before_image/candidate_image各两项通过且冻结。小OR四个去重probe、三行输出，两侧均PK lookup；原三次命中各读一个范围，合批为一个实际batch/0split，Base范围3→1、解码页6→2、逻辑payload219468→73156B、Delta范围3→1，最终gather均0（前切片已有）；source单次诊断441.8→306.4us只作归因。这里payload包括原pending承载，不冒充文件系统实际IO。128不同键IN两侧仍full扫描32768行后输出128行，正常5–7ms没有组批收益；尚不能区分候选资格、重写后的输入形态与成本选择，下一分别核验，不能将它宣称为已接线/已对齐。

当前接受仅已有合法静态键集的真实有界组批、复制/选择与原资源/错误合同，非所有IN、CBO或JOIN。下一优先诊断128键IN及CBO候选生成/资格/成本，继续动态过滤、批量JOIN，以及P0公平性/容量和P1 DML/非主键表条件聚合；原缓存/T4/T6边界保持。数据/源码/六模块/补丁/normal_abba.json/profile_summary.json均在F盘专项证据目录；本机core C++ OFF、Linux未运行。

## 最终复核与主线集成

独立提交1f507b051f8后审查并正常合入远端158ee85ac20/c068fa358f6为b22188c7137：Memo输入前缀只在同版本继续，版本变化重置；物理模板不完整时不发布部分模板，原阶段预算/中断与插入验证保持。六目标八步真实重建78.675秒。最后仅将宿主余量查询移入多键分支、删除源入口与helper重复的取消检查（helper每次尝试仍检查），单键不额外读取host余量；无查询/结果/预算/批取资格变化，原计时仍绑定before_image/candidate_image，不重贴到最终模块。

final_build_01六目标真实增量26.980秒，final_01六项/17秒、0skip及resume_cli_01二十四项实际RBO/CBO SQL均冻结通过；最终源/六模块/源码身份在final_image，完整差异含新header及合并Memo源在final_source.patch。未重复正常ABBA/容量/长窗；原128键IN未受益及所有P0/P1/P2未决保持。
