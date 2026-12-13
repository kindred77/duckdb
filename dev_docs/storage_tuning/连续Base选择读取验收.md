# 连续 Base selection 复用范围读取

2026-12-14；P1/T3 局部切片接受，P0/P1/P2 与整体对齐仍 active。

已排序 ordinal 映射切片之后，Base fetch 仍有未分解成本。检索已有 BaseSegmentReader、ReadRange、ReadSelected、ScanReadMetrics 和跨页/损坏/保留输出测试，确认连续选择仍逐列逐行二分页目录并构造分组 map。新增两个受控指标：external Base selected 的逐行页定位次数与分组计时（fetch 子项）；默认关闭时不采时钟。它们不计 ReadRange 的一次起点定位，更不表示零元数据工作。

同一 532480 行单列实际扫描实测各 532480 次逐行定位，分组数值 7.1328 / 文本 7.2074 ms，成为本次明确目标。只在原整批范围校验循环中证明非空、严格递增连续，成立则复用原 ReadRange；不连续、重复、无序和空选择保留原实现。使用 idx_t 加法避免 uint32 探测溢出。所有范围和 max_read_rows 校验保留；格式、payload 认证、pending、Delta/bitmap、原 ordinal 和事务合同不变。

复用原生 Vector/Append 和既有 reader，不新造向量引擎或缓存。原输出/元数据/请求 workspace 预算与独立字符串 owner 保留；省去只用于 map/positions 的 scratch reservation，不将预留减少冒称 RSS 降低。失败仍在完整批成功前保留原输出和已提交 reader metrics。回退为移除连续分支，保留原逐行选择路径。

已有跨物理页、非零起点、投影、NULL/NUL 字符串、输入销毁后独立输出测试增加 selected range SECTION；原实现按预期 RED：4 行两列产生 8 次定位。复用后同测试 GREEN。22 项相邻测试全部通过（19s），还覆盖重复/无序 probe、typed Delta、空输入、损坏页/晚列失败、限额、旧/私有快照、保留字符串和 cursor 输出，见[检查点](连续Base选择读取检查点.json)。

| 同源单列证据 | 数值 before → after | 文本 before → after |
| --- | ---: | ---: |
| 逐行页定位 | 532480 → 0 | 532480 → 0 |
| Base 页数 | 520 → 520 | 520 → 520 |
| Base 编码字节 | 2137088 → 2137088 | 4670196 → 4670196 |
| ReadData ms（画像） | 36.9068 → 28.0481 | 68.8114 → 59.1048 |
| Base fetch ms（画像） | 26.6630 → 17.7843 | 50.1656 → 40.7415 |
| 普通 Rocks SQL 中位 ms | 52.9065 → 43.9330 | 82.1425 → 71.8205 |

正常窗口不启用画像；4 次路径平衡样本/形状，完整样本包含 Native/预载波动，单列类型（含 collation）、全值、旧快照、Native 实际 532480 行均通过。收益有精确少做工作支撑，不仅靠墙钟；不估尾延迟或跨机器倍数。前后输入比较只有 base_file.cpp 和两个重建扩展模块变化，其余冻结输入一致；编译工作树仍含不变的未接受范围原型，不能称已提交 HEAD 隔离成绩。

`base_contiguous_background_01` 默认后台原 fixture 通过（73s、冻结一致、488 条）：三查询五状态的非 PK/标量/分组、自动落地/fold/rewrite、旧快照、释放后回收及 reopen 均保持；140 请求/140 成功尝试/0 自然拒绝，逐请求 total 覆盖 attempt 时间。只作为新切片相邻验收，旧背景成绩不同身份不作单一改动归因。固定前台 threads=1/async=0，未替代默认线程、多客户端/多 tablet、容量或持续债务验收。

原始数据/日志/哈希/实际模块留在 F:/db_test_data/storage_tuning_20261213。narrow driver 不单独哈希 test_base_file.cpp，因此源归档额外与 RED run 的全测试源清单交叉核对，模块本身始终冻结。首次归档在该缺项上退出、随后 no-work 构建不计实现证据；真正快路径完整构建为 storage_tuning_base_contiguous_build_20261214b（6 步）。

提交仅包含本次 reader 复用、两个画像指标和测试/CSV；排除待确认范围职责、BETWEEN、校验复用、schema 借用及 dense 控制原型。下一回到 P0 的默认线程/并发最小覆盖，再按绝对关键路径成本推进 P1/P2；不以局部加速关闭专项。

K2 相邻 `base_contiguous_operations_01` 通过（21s、冻结一致、418 条），既有批写/小批 sync、SQL PK 与 API 命中/缺失/重复保序合同保持。API gather128 中位 0.3995 ms、单 probe 0.1440 ms；旧身份与完整样本分列，不以少量样本宣称尾延迟或新 SQL 索引候选已实现。
