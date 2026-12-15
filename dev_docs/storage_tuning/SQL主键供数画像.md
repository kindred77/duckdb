# SQL主键供数画像与后续接线

2026-12-15；画像切片通过，生产候选接线尚未实现。接续[实施方案](实施方案.md)的P1共同供数与P2 PK SQL接线，不改变既定存储逻辑设计。

## 代码与既有证据

检查了StorageSnapshot::LookupColumns、LookupRowLocations、RocksTableEntry::GetScanFunction、TableScanWork/TableScanPlan、CBO physical_candidate和原生计划构造入口。现有PK API批取可复用；SQL普通/分阶段扫描使用原生Vector和过滤器。现有规划回调只有普通和分阶段扫描，尚无PK索引批取候选；不能在adapter中强选PK或借分阶段接口隐瞒另一种访问路径。

固定值直接解码后的同档SQL命中/未命中/128行LEFT JOIN分别约2.850/0.966/55.821ms，原生约0.385/0.322/2.331ms；API 1/128键约0.114/0.332ms。是代表样本，不是稳定收益证明，也不能将API和完整SQL直接作等价倍率。普通EXPLAIN的原生命中为Sequential Scan，未命中为Empty Result；但原生table_scan.cpp在初始化时会TryScanIndex，不能凭未执行EXPLAIN认定实际不用ART。本次同时补存执行后的profile计划核对实际访问路径。需要量化源算子实际工作及耗时，再定下一切片。

## 最小取证范围与复用

复用隐藏rocks_pipeline_cost的operations_only三类既有查询、全值oracle、现有F盘operations runner与内存采样。将multiwriter的现有profile记录器下沉为共用测试helper，默认仍只记录原有total和两个table_scan字段；新增可选native计数只给本诊断。测试环境开关DUCKDB_ROCKS_TUNING_PK_PROFILE仅允许tuning+operations_only；每类每侧追加一次单独profile，核对值和精确类型/NULL，诊断不进入正常速度样本。

新增文件六字段query,path,node,operator_type,metric,value；各算子时间/行数和现有rocks_scan.total/native计数。只解释原始计数；总耗时减源算子耗时不等于规划耗时。不开新永久热路径计数，不新增基准框架，不改生产访问路径。

验证顺序：测试bundle定向构建；新增模式一次及关闭开关对照一次（正常474记录/14组）；旧multiwriter profile smoke及无profile smoke验证共用helper保留既有合同。仅这四个小档，数据/原始产物均在F:/db_test_data/storage_tuning_20261213；冻结输入和全部实际模块，不并行构建/其他测试。原全清单与长稳证据不因测试代码变化重跑；无性能生产改动，不作ABBA收益声明。

## 后续边界

若源扫描成本证实为主要差距，复用原PK批取、快照和预算，扩展现有规划能力与成本候选合同；保留普通扫描竞争，由规划器选择，不在adapter/执行器重选。先明确常量等值与批量关联的不同资格、所有tablet范围、PK投影/残余过滤、NULL/重复/顺序、参数重绑、快照事实冻结及结果owner，不能以一个点查候选冒充批量关联完成。现有RBO基线和CBO候选必须分列，不更改优化器默认；尚未实现接线。

缓存A/B、T4原职责、T6延期、原P0公平性失败与更广容量/长稳均保持活跃边界。本次画像不能关闭这些事项。

首次构建因诊断块误入相邻fixture而失败（pk_sql_profile_build_01），修正后pk_sql_profile_build_02四步/47.377秒通过。第一档profile/control均通过且输入冻结，新增356条六字段；发现普通EXPLAIN与实际访问路径需进一步区分，因此补存QueryProfiler执行后树，仅重建测试bundle并补一次profile，不机械重复正常控制或长窗。初版源码及测试模块已归档evidence/pk_sql_profile_20261215a/first_profile。

## 画像结论与局部验收

最终pk_sql_profile_02：1项/19秒、0skip、输入冻结，正常474条/14组与额外356条六字段、6份执行后计划通过。正常样本中位数：SQL命中Rocks/native 2.882/0.422ms，未命中0.944/0.320ms，128行LEFT JOIN 56.259/2.321ms；API 1/128键0.114/0.332ms。profile_01及control_01分别1项/21秒、1项/25秒通过，但正常样本明显更慢，两侧同时波动；不能把这些相邻run解释为开关收益或回退，不用来证明稳定性能。

| 查询 | Rocks实际工作/画像 | 原生实际计划 |
| --- | --- | --- |
| 常量命中 | 源2.552ms，ReadData 0.732ms；3组/256页synopsis共259次，最终读1个2048行窗口、4个列页/4096个单元，输出1行 | 执行后Type: Index Scan，普通EXPLAIN仍为Sequential Scan；源耗时见原始六字段文件，不与普通EXPLAIN混算 |
| 常量未命中 | 源0.714ms，3个组synopsis，未读Base页 | Empty Result，规划期已排空 |
| 128行LEFT JOIN | 源54.863ms，ReadData 49.680ms，读536640行后native过滤输出17行；1296个列页、1073280个列单元，128行最终关联输出保留未命中/重复 | 扫描+动态过滤，源读计数122880，输出17行；非PK索引关联 |

最后一项实际树两侧都有optional id IN PRF(k)动态过滤，Rocks没有因此避免全表供数。ReadData内认证22.013ms、解码9.617ms、文件调用3.156ms；这些是嵌套诊断墙钟，不能相加当CPU，也不能把其余差额称作规划时间。认证重复成本支持既有缓存方向，但本次不改其A/B读取语义。误把普通EXPLAIN当执行路径会低估原生ART优势，本次已用执行后树纠正。

共用helper回归：pk_sql_shared_profile_01与pk_sql_shared_control_01各1项/4秒、0skip/冻结通过。旧读取profile保持9字段/216条，旧mutation_profile保持10字段/195条且无新增native字段；关闭时两文件均0条。原始记录在runs/<上述名称>；构建03四步/47.589秒通过，01失败保留。完整六模块、源码、配置、runner及构建日志归档evidence/pk_sql_profile_20261215a/{first_profile,final,build_01,build_02,build_03}，摘要summary.json。首次外部汇总脚本将9字段文件误校验为10字段，属于汇总检查错误，修正后两份既有合同均通过，不是产品测试失败，也未重跑求绿。

## 按收益与职责拆分的下一实施项

1. P1共同供数：评估原生动态过滤与存储候选/分阶段读取之间的既有接线，优先避免批量关联的全表解码。复用原生过滤与能力/预算，不另写表达式引擎；若涉及T4 PruningOnly/精度/UTF8职责，保留原待确认边界，不能借本画像绕过。
2. P2 PK SQL：先扩展现有TableScanPlan/能力快照/成本竞争，增加明确的PK访问工作计价，复用LookupColumns。常量等值先行，普通及分阶段候选保留；不伪装成staged扫描，不在执行器依据成本换算法。不改RBO/CBO默认，分别验证真正选择与保底。
3. 接线验证随实现补：命中/未命中/NULL/重复，完整类型/排序/残余条件，非PK/rowid依赖保底，私有写/旧快照/删除/重插、多tablet、参数重绑、取消/预算/保留输出owner；先有界定向再决定更广门。PK仅投影与空非PK投影必须显式处理，不能误用LookupColumns空投影默认全列的合同。
4. 批量关联候选另列：外侧键按批供入、重复和miss位置映射、所有tablet访问、JOIN残余和LEFT语义及成本。点查候选不代表该项已完成，也不把只开启CBO才能受益的结果冒充当前RBO路径改善。

两条方向均未改磁盘/索引/bitmap/事务/ACK/UNKNOWN设计；发布门、P0现象和更广容量、既有缓存/T4/T6边界仍开放。


## 共享AVG改动合并复核范围

画像独立提交af15a2934ea，随后同步d2b8cc46c0c/d2d72b18df2并合并为1ae36821606。已审查聚合重写、AVG finalize、算子注册及公共声明，目标是整数/DECIMAL共享SUM/COUNT时保留原生精度和溢出语义，与本次测试helper无冲突。

核对六目标真实依赖构建；随后运行新avg_rewrite_precision.test、Rocks过滤类型/ANALYZE数值及字符串/源统计相邻门，再用既有aggregate_stats实际CLI补26项（含RBO/CBO聚合值/类型/NULL）。核心C++测试开关仍OFF，不宣称跑过CBO C++单元或Linux。该合并不涉及本次PK无AVG查询访问路径，不机械重跑474条或600秒；画像原模块保留，合并后模块及语义门单列，不跨身份宣称性能。

合并复核完成：pk_sql_avg_merge_build_01实际13步/68.339秒，含algebraic AVG、scalar arithmetic、函数注册及聚合重写依赖，六模块均重新链接。pk_sql_avg_merge_green_01六项/15秒、0skip/冻结通过（含新增AVG精度SQL），pk_sql_avg_merge_cli_01实际CLI 26项/冻结通过。合并模块/配置/源码及构建日志独立归档evidence/pk_sql_profile_20261215a/avg_merged与avg_merge_build_01；无额外性能声明。

后续源码复核：InitializeScan在运行初始化时收到原生optional PRF，AppendStoragePredicates只接受既有完整AND/比较/NULL合同，不能编译PRF，SelectNativeRows因此在ReadData之后筛选；当前CBO staged source也明确拒绝dynamic_filters。扩展到读取前剪枝/分阶段选择牵涉原T4资格与冻结职责，未在本轮擅自开放。P0混合变长容量可独立推进，见[容量补证](混合变长宽表容量.md)。
