# 原生arena保留块计数修复验收

2026-12-15。P1资源准确性切片；整体存储优化目标保持活跃。

`ArenaAllocator::Reset`保留最新块并释放旧块，却将`allocated_size`归零。修复只让该缓存计数等于保留head的实际容量（无head为0）。实际分配、扩容、复用、Reset保留策略、释放、所有权、现有压力阈值及spill算法均不改；table/tablet/RG/ordinal、Base、Delta/bitmap和提交语义不改。

复用检索：ArenaAllocator现有分配/Reset/Rewind/Move接口、StringHeap与StringHeapHolder、ColumnDataCollectionSegment和GroupedAggregateHashTable/GetSizeInBytes、radix聚合的ArenaDemand/MemoryPressure/保留allocator计数。没有新增计数权威、旁路预算或复制执行器。已有BufferAllocator真实计费仍存在；问题在这些容量报告/压力消费者看不到已保留的字节，不是实际内存已被释放。

## RED与GREEN

复用test_scan_predicates的SynopsisAllocationCounts原观察器，在现有产品Catch bundle验证真实存活字节，不另建allocator框架。arena_count_red_01两项FAIL/0skip/冻结通过：Reset后报告0而真实4096B，增长报告8192而真实12288B，回卷/移动继续遗漏4096B；字符串向量报告24640而观察到32768B backing仍存活。原失败完整保留。

修复后arena_count_green_01为22项/13秒/0skip：空/多块Reset、原块复用且无新增分配、再次增长、Rewind、反复Reset、Move、FreeAll/Destroy与真实Allocator live相等；StringHeap报告等于真实块容量，向量报告覆盖观察器中的实际backing。压缩字符串owner/不同allocator/已有arena/晚期错误/保留输出和原codec/Delta/Base输出/多tablet相邻保持。

SQL覆盖新增32MB、禁止临时文件的递归hash聚合：长字符串逐轮增长、转为NULL但仍保留块的后续迭代；复用既有perfect_ht_memory_limit（低内存预期OOM/提高预算后成功）及recursive_cte_ordered_aggregate。原生核心C++开关OFF，不宣称common/radix C++测试本机执行。

原验证driver未纳入显式SQL文件的输入哈希，已在F盘既有run_storage_check中补匹配路径，未创建新runner。arena_count_sql_frozen_01单独3项/2秒/0skip/冻结通过，inputs.json实含这三个具体SQL文件。首个22项门保留原driver身份，SQL执行结果有效；后补门提供SQL文件冻结证据，不把旧driver的C++/模块冻结误说成SQL文件冻结。新旧driver分别归档。

## 相邻控制及限制

arena_count_before_narrow_01/after_narrow_01均33记录/65字段/4源记录，全值/类型/冻结/schema及原停止线通过，五条非时间工作记录完全一致。前测Rocks数值68.801ms/Native16.0555、文本83.8815/33.4905、供数95.005、预载22.3375ms，共同慢化；后测38.7455/9.1885、46.2445/20.0170、供数51.5455、预载13.1335ms。不将共同变快归因修复，不宣称速度或RSS收益，不机械追加完整ABBA/八查询五状态或长稳矩阵。此为容量报告正确性修复，实际分配/复用路径没有增加工作循环。

arena_count_operations_01的474条PK/写入记录、全值/类型/旧视图/重开及冻结通过。不以两个控制进程代表全部关键路径对齐、冷态、跨平台或长期容量验收。

输入/二进制/cache及原始证据：F:/db_test_data/storage_tuning_20261213/evidence/arena_count_before_20261215a、arena_count_red_20261215a、arena_count_after_20261215a。新旧全量模块保持各自身份，小摘要见[检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/storage_tuning/%E5%8E%9F%E7%94%9Farena%E8%AE%A1%E6%95%B0%E6%A3%80%E6%9F%A5%E7%82%B9.json)。

共享远端新增9b1beb7cad8/74ef5088fbc：已审查external hash aggregate成本的merge key、重复状态combine/init、强制导入工作及DebugForceExternal规划捕获；只涉及CBO成本和公共CostAggregateStateWork头。正常合并后六目标真实重建公共头闭包，补原生source/统计/early-staged、arena门及小型强制external分组SQL；不重复本次资源RED、原22项或旧性能矩阵。合并验证待记录。

合并门完成：arena_count_merge_build_01六目标实际75.057秒/13步通过；merge_green_01为12项/10秒/0skip/冻结通过，显式SQL文件也在输入清单。merge_sql_01开启debug_enable_cbo/force_external、单线程、64MB总内存/32MB算子/128MB临时盘上限，在F盘执行10000行：字符串min分17组得到646字节/后缀和136，list分组得到17组/10000行/49995000总和，stdout精确匹配且输入未变。此为实际接线/结果门，不宣称测得spill字节或core成本单测执行。核心C++仍OFF。最新源/六模块/cache/三driver及公共头归档arena_count_merged_20261215a，三个本切片源码SHA与合并前B一致；不把合并前控制秒数当新公共头后的成绩。
