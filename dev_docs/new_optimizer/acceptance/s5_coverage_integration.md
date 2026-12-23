# S5 覆盖与入口集成

- 状态：实施中；S5/S6 未验收，默认入口未切换。
- 起点：`18f5b21a6aa`；执行计划：[s5_s6_execution_plan.md](../plans/s5_s6.md)。
- [逐项矩阵](s5_coverage_matrix.md) 登记当前 68 个物理分派、55 个构造文件、65 个顶层调用点与 40 条表达式规则；历史 S0 计数保留作对照，未将有限实现误标为 S5 全覆盖。
- S0 清单仍为完整范围：不能以本表的工作包数替代逐条规则和物理特殊路径验收。

| 工作包 | 实现 | 验证 | 退出证据 |
| --- | --- | --- | --- |
| TopN 与 ORDER＋LIMIT 成本竞争 | 基础竞争、裁剪布局、纯投影链已接入；动态过滤/资源仍待闭合 | 本批完整验证通过，仍非全能力验收 | 见下方日志 |
| CROSS PRODUCT / EMPTY RESULT 固定实现 | 基础实现已接入；资源能力待完整关闭 | 白盒 2/9、SQL 1/26 通过 | fixed_red.log → fixed_green.log / fixed_sql_green.log |
| 完整聚合/去重实现与 mandatory 展开 | grouped/ungrouped/perfect/partitioned基础候选及共享内存布局已有增量；完整族未完成 | 定向证据见S6；mandatory/全部函数/资源并行仍未闭合 | [当前正确性记录](s6_correctness.md) |
| 完整 Join 族/动态过滤/投影 | outer/semi/anti/普通 MARK 基础实现已接入；完整族未闭合 | 定向 3/25、SQL 1/117 通过 | 见 Join 记录 |
| Window/集合/UNNEST/sample/表函数/固定关系族 | Window/集合/UNNEST/SAMPLE原生固定配方及候选已有接入；完整族/表函数及特殊上下文未闭合 | 当前389纪元及各族封存证据见S6，不能替代完整资源/性能/入口门 | [当前正确性记录](s6_correctness.md)、[采样计划](../reference/sample_execution_plan.md) |
| CTE/delim/递归及共享状态 | 未完成 | 未完成 | 待补 |
| 现有规则清单及后处理成本依赖闭合 | 未完成 | 未完成 | 待补 |
| 全入口/扩展/命令与副作用 | 未完成 | 未完成 | 待补 |
| 68 分派、55 文件特殊路径逐项关闭 | 未完成 | 未完成 | 待补 |

## 当前范围复核

2026-12-07 注册库存（本地归档）仍为68原生switch case及55个plan_*.cpp（另有固定builder）；候选工厂直接枚举17类/25实现，不等同于68分派验收或完整入口。当前完整CBO389及采样定向已封存；完整默认快测和慢测包含的allunit等价范围正在单独运行，尚无通过结论。当前Linux编译依赖子集已刷新v12（本地归档），不关闭全部来源/载体/平台门。下方早期225等计数保留历史，不能把过时“Window/采样未接入”当作当前进度。

## 执行记录

- 用户已授权推进完整 S5/S6。沿用既有设计和当前专项分支，按族实施，不重新进行命名整理。
- 起点工作区仅保留 S4 的两个未跟踪本地测量可执行文件；不将它们纳入源码变更。
- Ruling：不再请求选择方案或工作目录；本次是执行用户已指明的设计阶段，既有设计明确采用原生 Memo 与固定物理构造。

## TopN 首个切片

- 已登记 LIMIT→ORDER 的 TopN 等价候选，保留完整排序＋LIMIT 保底。小 LIMIT 选 TopN、大 heap 仍可选完整排序；零预算保持可执行保底，TOP_N 禁用开关生效。
- 快照保存 limit/offset/unpruned_offset、键表达式、方向和 NULL 顺序；拒绝共享运行态 dynamic filter。身份测试区分 limit、offset、方向、NULL 顺序并验证抽取副本隔离。
- 属性传播输出顺序；统计复用原生 LIMIT 的 offset/行数/列域规则；成本显式计入 limit+offset 的 heap 状态与阻塞 startup。成本仍是相对工作量，未完成 S6 校准。
- 固定 builder 仅构造选中的原生 TopN；客户端 prepared plan 销毁搜索会话后重复执行，实际物理树含 TopN，结果逐行核对。
- RED：[无候选](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/topn_red.log)、[缺 TopN 统计](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/topn_statistics_red.log)、[heap 溢出未拒绝](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/topn_overflow_red.log)。均先观察失败再补齐实现。
- GREEN：[CBO 211/3997](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/topn_cbo_green.log)、[warnings SQL 4/199](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/topn_warnings_green.log)、[关闭优化器 SQL 1/29](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/topn_disabled_green.log)、[格式](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/topn_format_check.log)。全量回归待本批固定关系实现收口后运行。
- 首批冻结快照尚未覆盖裁剪后的 ORDER projection_map、跨投影移动的合法性、动态过滤竞争及资源/并行能力。后续扩展见下节；完整工作包仍未判完成。

## TopN 布局与投影链扩展

- 裁剪布局先观察 [没有 TopN 胜者的 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/topn_layout_red.log)，再补原生 projection-map 恢复路径。选中 TopN 后实际执行，返回单个 VARCHAR 列及手工指定的五行字符串；隐藏排序列不泄漏，见 [9/75 定向 GREEN](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/topn_layout_green.log)。
- 匹配扩展到 LIMIT→纯投影链→ORDER；volatile/throwing 投影保留在原位。输入 group 保持 opaque，仅复制匹配链；不按空关系 carrier 的行数做推断，也不展开整个输入树。
- RED：[纯投影无法选 TopN、opaque 子 group 无法构造局部 fragment](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/topn_projection_red.log)。基于局部 fragment 的改写随后通过 CBO 218/4061；加入类型异序 alias 的载体及执行回归后，CBO 219/4071 通过，见 [扩展回归](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/topn_extended_cbo.log)。
- Ruling：先补齐 EMPTY_RESULT 的原生快照/构造，再用其布局结构承载 opaque fragment 子输入；carrier 在候选捕获时恢复为原 group 引用，不进入执行树。opaque 根仍明确拒绝，保留原有“不展开整树”的合同。
- 动态过滤竞争及 TopN/排序的资源、并行能力仍未闭合；不据基础路径通过声明 S5/S6 完成。

## 普通 Join 类型扩展

- 先观察五种 Join 均被准入拒绝的 [RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/join_types_red.log)，再扩展原生 Hash recipe。LEFT/RIGHT/FULL/SEMI/ANTI 和无 delim 状态的普通 MARK 可进入搜索；含相关/delim 状态、非列比较和其他特殊 Join 仍待后续实现。
- nested-loop 候选保留原生检查，并额外拒绝其执行 switch 未实现的 SINGLE/RIGHT_ANTI；MARK 限制为单比较。MARK 的左投影处理与原生构造保持一致，未把 IsSupported 的宽松返回当作完整执行能力证明。
- [定向 3/25](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/join_types_final.log) 覆盖零预算 Hash、outer Join 可选 nested-loop、普通 MARK 实际进入新搜索。[SQL 1/117](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/join_types_sql.log) 覆盖重复行、NULL、空 build、NULL-safe 比较、IN 的三值结果及零预算 FULL Join。
- RIGHT_SEMI/RIGHT_ANTI/SINGLE 的完整规划入口及更多算法/残余谓词/动态过滤仍未验收，不能由当前普通类型通过外推。

## UNNEST 基础实现

- [RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/unnest_red.log) 先确认原先准入拒绝，再补齐快照、unnest_index 身份、统计列映射、展开工作量成本和原生固定构造。
- [零预算白盒 1/5](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/unnest_green.log) 验证保底及输入/展开列类型；[SQL 1/64](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/unnest_sql.log) 验证递归列表、定长数组、NULL/空列表、多列不等长补齐、参数重绑定、sequence 不在搜索阶段求值，以及零预算执行。
- 行数沿用原生统计估计，不声称已经精确掌握列表长度分布；放大倍率及性能质量留给 S6 诊断与校准。

## TopN/Join/UNNEST 批次验证（历史快照）

- [验证程序](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/verify_coverage.py) 绑定本批 23 个源码/测试文件与 unittest 哈希，依次运行格式、diff、CBO、warnings、关闭优化器、现有原生结果回归在 CBO 开启配置下的验证，以及默认全量；每项命令、退出码和日志均保留。[coverage_verification.json](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/coverage_verification.json) 状态为 passed，源码和 unittest 在验证期间未变化。
- 本批结果：CBO 225/4282、warnings 7/408、关闭优化器 7/408、原生兼容回归 7/552，默认全量 9509 通过、218 跳过（19 部分），126 秒。
- unittest 动态链接当前 `libduckdb.so`，CLI 则静态链接，因此另行核实了重建后的主程序。六项 CLI 检查分别验证 TopN 实际结果、UNNEST、outer Join、PREPARE、TopN 胜者和零预算 ORDER 胜者，全部通过。[CLI 验证](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/coverage_cli_verification.json) 记录 CLI/shared library/unittest 三者哈希及检查前后不变结果；SQL 和原始输出分别保存。

## 后续顺序与未关闭项

- 继续按完整 [执行计划](../plans/s5_s6.md) 补齐聚合/去重、集合操作、窗口、CTE/delim/递归、表函数及全部规划入口与扩展合同；逐条关闭 [67 分派/59 顶层调用点矩阵](s5_coverage_matrix.md)，补齐 54 个构造文件的特殊路径与 39 个表达式规则验证。
- TopN 动态过滤、资源/并行/spill 与更多 Join 实现仍须完成；不得将普通类型已可执行外推为完整覆盖。
- S6 校准仍须解决 S4 已观测的成本排名与耗时不一致：百万行测量中可选改写模型成本更低，实际执行中位数却高于零预算方案。该记录不是新旧 RBO/CBO 的 ABBA 产品验收，必须使用冻结协议和受控候选对照进一步归因，不允许逐 SQL 特判或跳过性能门。
- 本批是完整 S5/S6 目标的中间进展；尚未完成 S5，未启动默认切换，也未完成 S6 产品/平台/依赖及清理验收。工作区未提交，S4 两个本地测量程序保持原样。

## 固定关系首批

- CROSS_PRODUCT 已有 Memo 快照和原生统计，本批补齐准入、物理 recipe 和固定构造；使用现有 nested-loop 工作量模型计入双输入、重复 probe 与右侧缓存状态，未伪造新 join 重排规则。
- EMPTY_RESULT 增加独立快照与零输入 recipe，保留返回类型/绑定，直接构造原生空关系，不额外扫描。
- RED：[原先均被准入拒绝](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/fixed_red.log)；GREEN：[零预算构造及空关系无扫描](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/fixed_green.log)、[重复行/NULL/空输入/零预算执行](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/fixed_sql_green.log)。
- 首批冻结快照的源码与测试程序身份：[batch_source_manifest.json](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/batch_source_manifest.json)，[验证汇总](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/batch_verification.json)。该快照默认全量 9498 通过、218 跳过（19 部分）；CBO 214/4032、warnings 配置 5/225、关闭优化器配置 5/225 均通过。现有原生 TopN 两份结果回归在 CBO 开启配置下 2/292 通过。哈希在该次验收时与运行前记录一致；后续扩展单独复验。

## 本批构建与回归现场

- 首轮完整回归为 9488 通过、10 失败、218 跳过（19 部分），[原始日志](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/batch_default_regression.log) 完整保留。失败项均涉及测试扩展：unittest 为 `18f5b21a6a`，部分扩展仍标记 `5d895fe822`，被原生版本检查拒绝。
- 原因是本批先构建 unittest target；该 target 不保证重建全部独立测试扩展。未修改或绕过版本校验，也未修改 FunctionData ABI。
- 执行 `cmake --build build/reldebug -j8`，35 个剩余目标全部完成，见 [完整目标构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/all_targets_build.log)。此前失败的 remote optimizer、quack_peeling 和 C API V2 扩展用例复跑 3/57 通过，见 [定向恢复](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/extension_version_green.log)。随后用相同命令重跑默认全量。

## Perfect hash 聚合候选

- [RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/perfect_red.log)：真实绑定的四个整数分组、SUM/COUNT，在满预算下仍没有 PERFECT_HASH_GROUP_BY；零预算 Hash 保底可构造。
- 复用 `PhysicalPlanGenerator::CanUsePerfectHashAggregate` 原生合法性检查，对候选副本补齐 group 统计；选中 recipe 持有不可变统计，抽取时复制到最终逻辑节点。固定 builder 验证后直接构造原生 perfect hash，不重选算法。
- 成本区分实际分组和完整 dense 槽位：后者决定初始化工作与状态空间；状态行宽复用原生 TupleDataLayout，并计入 occupied 标志。Hash 候选计入逐输入键的 hash 工作。相对成本尚待 S6 测量校准。
- 有序聚合先在查询内副本上调用原生 sorted aggregate binder，再检查 perfect hash 能力与状态布局；不构造物理算子、不执行状态初始化。
- 已完成本批候选和执行验证；聚合工作包仍未关闭。完整 S5/S6 范围和默认关闭状态保持。

- 定向扩展通过 5 个白盒测试 / 109 个断言；追加 dense 槽位缺失校验先观察 [RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/perfect_validation_red.log) 再修复。基础 SQL 回归通过 142 个断言；最初两轮失败为手写总和及 rowsort 期望顺序错误，独立 Python 汇总确认数值后修正测试，未修改产品行为。
- 首轮扩展验证中，warnings 和关闭优化器配置均为 8/550，原生兼容回归 11/2925；CBO 231 个测试中一项旧测试只统计 HASH_GROUP_BY 而失败。[实际 CLI EXPLAIN](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/perfect_client_explain.log) 明确显示上层 Hash combine 与下层 Perfect hash EXPORT_STATE，两级聚合仍在。随后将测试计数扩展到两种聚合实现，[定向复验](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/perfect_client_fix_green.log) 通过；未为满足旧算法断言限制新候选。

- [最终验证汇总](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/perfect_aggregate_final_verification.json) 为 passed：30 个源码/测试文件及 unittest、共享库、CLI 在验证前后哈希不变。格式和 diff 检查通过；CBO 231/4536，warnings 8/550，关闭优化器 8/550，现有原生回归 11/2925，默认全量 9515 通过、218 跳过（19 部分），129 秒。
- [静态 CLI 汇总](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/perfect_aggregate_final_cli_retry_verification.json) 的 9 项检查全部通过，包含实际分组结果、满预算 Perfect Hash 和零预算 Hash 物理树。首轮 CLI 检查仅因验证器只识别枚举文本而漏认人类可读的 `Perfect Hash Group By` / `Hash Group By`；原始日志保留，修正解析后复验，未修改产品源码或二进制。
- 成本仍是相对工作量；dense 状态宽度来自原生布局，不代表已经精确覆盖线程局部/全局表、变长 payload 或全部运行时缓冲区。partitioned 聚合、mandatory aggregate lowering、完整 DISTINCT/有序函数合同以及资源/并行验收继续作为 S5 待办，S6 受控测量和产品门未关闭。
- 本批未提交；下一步继续聚合族的 partitioned 属性/候选和必需函数展开，不重新进行命名整理，也不启动默认切换。

## Partitioned 聚合增量与已观测规则缺口

- [首个 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/partitioned_red.log)：真实 Hive Parquet 聚合原先被 CBO 准入拒绝。补齐 native single-value batch 要求、上下文键/别名重映射、投影/过滤传播以及独立 partitioned 聚合 recipe；不以 HASH distribution 代替原生批次分区合同。
- 原生分区列的 projection/base-column 映射抽成共用检查，逻辑候选查询与最终物理子树验证走同一映射；排序/物化不继承此批次属性。
- Ruling：复制能力先在原生 multi-file wrapper settings 中显式声明，由 Parquet 开启；未改 FunctionData 虚接口，也未无条件调用未知扩展的 Copy。理由是分区源需要真实进入搜索，同时保持 opaque 扩展的准入边界；若声明错误，候选复制会丢失绑定语义或生命周期，必须以真实文件/重复执行/metadata 测试排除。
- 继续保留 Hash 零预算保底；partitioned 候选要求选中的子计划提供分组列的单值批次，最终固定构造重验后只构造该原生实现。构建与执行验证进行中，不据此关闭聚合或 S5/S6。

- [候选诊断](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/partitioned_diagnostics.log) 确认 child partition 请求可满足，但初版按估计输出组数计查找工作使两算法同价。现将 partitioned 的键查找按估计输入批次计价，Hash 保留逐输入行键哈希。批次数是基于 STANDARD_VECTOR_SIZE 的估计，并非精确 transition 次数；S6 仍须用多文件/小批次和并行负载校准。
- [复制元数据 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/partitioned_metadata_red.log) 确认 MultiFileBindData::Copy 原先丢弃 retained file statistics。对显式声明 copy 的 wrapper，现复制每文件 schema/统计绑定，并深复制 schema bind data；reader/global/local 执行状态不进入副本。未知 reader 保持原有准入边界。
- [固定计划身份 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/partitioned_metadata_green.log) 确认外部文件 PREPARE 会自动 rebind，原先仅比较结果不能证明执行的就是安装的物理树。白盒生命周期测试现仅在测试里关闭该固定计划的自动 rebind，并用 result collector 核对 Root 地址；另行保留原生 public PREPARE rebind 行为，验证 full/zero budget 的实际 Partitioned/Hash 选择与结果。未修改产品 rebind 合同。
- 别名测试初版试图合并两个独立 scan occurrence，被既有 Memo 求值次数检查正确拒绝；随后改为同一 scan 的两个投影布局，检查 request/context/derived partition slot 的重映射。[最新白盒 3/88](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/partitioned_projection_alias_green.log) 与 [SQL 1/116](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/partitioned_sql_extended.log) 通过。SQL 覆盖 Hive NULL/多键/过滤/布局、有序及 DISTINCT 聚合、grouping sets、空输入、sequence 执行次数、参数重绑定、多文件 union_by_name 和零预算。
- 全量构建已完成，源文件和三种运行程序绑定的扩展验证进行中；不以本批增量代替完整 S5/S6 验收。

- 首轮默认全量为 9518 通过、1 失败：旧 source_cardinality_bounds 测试仍断言复制会丢失最大行数。现在副本保留每文件绑定元数据，原生 cardinality callback 能继续从 retained row groups 证明上界；已将测试加强为 max_cardinality=5、且 initial/union reader 均为空。[定向 1/12](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/partitioned_bounds_green.log) 通过。
- [最终验证记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/partitioned_aggregate_final_verification.json) 绑定 40 个源码/测试文件（含 Parquet 扩展）及 unittest/shared library/CLI；前后哈希均不变。格式/diff、CBO 235/4740、warnings 9/666、关闭优化器 9/666 和默认全量 9519 通过、218 跳过（19 部分），130 秒。
- **验证汇总保持 failed**：扩展兼容回归 23 项中 20 通过、3 失败。[原始日志](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/partitioned_aggregate_final_native_enabled.log) 中 `parquet_hive.test` 和 `parquet_hive_column_alias.test` 缺少 File Filters/Scanning Files；`partitioned_execution_coverage.test` 缺少旧 PartitionedExecution 生成的 UNION。它们是完整 S5 尚未迁入的规则能力，未删除用例、修改期望、关闭 CBO 或恢复旧入口来掩盖缺口；相关后续断言尚不能据此判通过。
- [静态 CLI 记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/partitioned_aggregate_cli_verification.json) 的 12 项检查全部通过，新增 Hive 实际结果、满预算 Partitioned 和零预算 Hash；记录同时保留 coverage_status=failed/native_compatibility_exit_code=3，不能用于覆盖上述未通过的兼容门。
- 下一步先迁入原生文件过滤下推并验证别名/barrier/参数合同，再补集合操作能力与 PartitionedExecution 的 split/UNION 候选，随后继续 mandatory 聚合展开及其余完整工作包。默认仍关闭，未提交，S5/S6 均未完成。

## 原生扫描过滤候选增量

- [RED 2/59](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/scan_pushdown_red.log)：CBO 开启时两份 Hive 规划回归缺少文件裁剪。新增 FILTER→GET 的可选原生 FilterPushdown 候选，保留原树，复用原生别名归一化、barrier、表过滤和文件裁剪服务；不调用整查询 RBO。
- Ruling：为注册的扫描改写显式保存 source expression lineage。GET 变体使用独立冻结负载，但继承原扫描的逻辑 occurrence；原生矛盾剪枝的 EMPTY_RESULT 同样保留被消除扫描的 lineage。普通独立扫描的 merge 检查不变，扫描调用参数、函数、输出布局不允许借此变更。理由是新过滤负载与原 FILTER→GET 等价，而不是与独立扫描等价；若 lineage 声明错误，会掩盖重复/丢失求值，必须靠规则合法性与负向测试约束。
- 首轮已恢复 Hive 别名文件裁剪，继续运行原生用例后观察到 cast 范围矛盾的 EMPTY_RESULT 缺口；补齐原生空结果候选，并在捕获前 resolve 输出类型。[两份完整原生回归 2/121](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/scan_empty_green.log) 通过。
- [白盒 4/44](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/scan_extended_green.log) 验证扫描 lineage 与独立调用隔离、非法调用变更的原子回滚、原 Memo 扫描不变、full/zero/disabled-rule 竞争，以及普通参数 PREPARE 连续执行不同值。此参数用例实际通过原生按值 rebind 后的输入进入搜索；仍带共享 BoundParameterData 的表达式显式跳过本规则，不在探索阶段触发原生 InvalidateRecursive。
- [SQL 1/23](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/scan_sql_green.log) 覆盖 nested/NULL/CASE 错误屏障、矛盾谓词、conversion error、sequence 执行次数、显式类型参数及 NULL 值反复执行和零预算。原生压缩字典/RLE throwing-filter 回归加入本批扩展验证。
- 源码与运行程序绑定的全量验证进行中；已有的 PartitionedExecution split/UNION 缺口仍须关闭，扫描规则的其他族/运行态参数路径仍待完整 S5/S6 审计。

- [验证汇总](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/scan_pushdown_verification.json) 绑定 46 个源码/测试文件和三种运行程序，前后哈希均不变。格式/diff、CBO 240/4807、warnings 10/689、关闭优化器 10/689、默认全量 9524 通过/218 跳过（19 部分，130 秒）。
- 扩展兼容回归从 3 个失败减到 1 个：24 项中 23 通过、1 失败，3398/3399 断言。两份 Hive 裁剪回归以及 compressed dictionary/RLE throwing-filter 全部通过；[唯一剩余 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/scan_pushdown_native_enabled.log) 仍为 PartitionedExecution 的 UNION 规划断言。汇总状态仍为 failed，不将单份默认套件通过等同完整门通过。
- [静态 CLI 14 项检查](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/scan_pushdown_cli_verification.json) 全部通过；新增别名过滤的实际结果和 `File Filters` / `Scanning Files: 1/2` 物理树证据。CLI 记录保留 coverage_status=failed、native_compatibility_exit_code=1。
- 该增量仅恢复原生直接 FILTER→GET 的候选服务；跨其他关系族下推、仍含运行态参数的共享绑定处理、metadata callback 的完整预算/取消边界等继续留在完整 S5/S6 审计。下一步补集合操作及有严格分区覆盖证明的 split/UNION 改写，不能用放松独立 occurrence 检查或跳过现有用例代替。
- 默认关闭，工作区未提交；原完整 S5/S6 目标、S6 测量/产品/依赖/平台门及默认切换要求均保持。

## 集合操作固定配方增量

- [RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/setops_red.log) 确认零预算 CBO 入口拒绝 UNION ALL。新增 UNION/EXCEPT/INTERSECT 的原生快照、字段身份与 fragment 输出所有权；保留 comparison_types、correlated_column_count、ALL 和 allow_out_of_order。
- 六种固定物理配方复用原生 `CreatePlan(LogicalSetOperation&)` 的确定性构造：UNION 路由、必要的全列去重，以及 bag EXCEPT/INTERSECT 的两个分组行号窗口、HashJoin 和行号列清理；子树仍经已选择的固定配方构造。
- Ruling：此处复用确定性语义 lowering，不复制第二套执行实现，也不让原生整查询优化器替 CBO 选择算法。代价是当前物理算法空间仍只有原生保底；一般 Window、集合代数探索及 split/UNION 证明仍须后续闭合。
- 成本显式区分多输入路由、去重状态、连接 build/probe，以及 bag 语义所需的窗口存储、工作量和写入。状态大小及窗口工作目前是保守估计，尚未通过 S6 冻结测量校准，不能据此宣称实际峰值或性能门通过。
- [执行/成本/身份和 SQL 检查](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/setops_extended_green.log) 5 项/190 断言通过，覆盖六种固定配方执行两次、重复值/NULL、行号不外泄、独立快照、collation、嵌套类型、空分支、sequence 次数与零预算。补充真正三输入 UNION 及错误配方拒绝测试后进行源码绑定的全量验证。
- 入场检查允许尚未 ResolveTypes 的 Binder 节点；Memo 导入与最终固定构造使用已 resolve 的布局。集合操作不声明未经证明的输入顺序或单值分区属性。
- PartitionedExecution 原 EXPLAIN RED 尚未关闭；承认 UNION 并不证明扫描 split 的互斥、完整覆盖、occurrence lineage 或全局顺序。默认保持关闭，完整 S5/S6 尚未完成。

- 扩展矩阵首轮 [setops_verification.json](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/setops_verification.json) 保持 failed：56 项中 10 项失败。除原 split/UNION 和压缩 EXPLAIN 缺口外，实际执行暴露 scalar NestedLoop mark kernel 不支持 `IS NOT DISTINCT FROM`，以及不同绑定 EMPTY_RESULT 被去重造成的 Memo boundary mismatch。另有三输入白盒测试误以为 Binder 保留二叉 UNION；原生 Binder 实际已展平。默认全量仅该白盒测试失败（9529 通过/1 失败），不能用 SQL 小集通过替代矩阵验收。
- 依据 `nested_loop_join_mark.cpp` 与 `nested_loop_join_inner.cpp` 的真实分派收紧固定配方合法性：scalar semi/anti/mark/right-semi 不登记 null-safe equality NestedLoop，保留合法 HashJoin；inner/outer 与原生支持的 nested mark 比较不因此关闭。EMPTY_RESULT 的身份加入输出 bindings，防止原生相同类型但不同边界被混合。修正三输入测试读取已展平节点，并新增最小 SQL 和 Memo 回归；本轮重新验证中。
- 验证器将未匹配的中间通配符替换为三个明确原生 setop aggregate 测试路径；首轮输出的 `No test cases matched` 不算覆盖证据。历史日志与汇总保留。

- [本轮最终验证](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/setops_final_verification.json) 绑定 47 个源码/测试文件、unittest/共享库/静态 CLI，前后哈希一致。格式/diff 通过；CBO **247/5007**，warnings 与 disable_optimizer 各 **11/753**，默认全量 **9531 通过、218 跳过（19 部分）、127 秒**。
- [固定配方、成本和 SQL 最小回归](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/setops_regression_focused.log) **7/200** 通过；新出现的 scalar null-safe NestedLoop 执行错误与空结果边界错误已有 GREEN。实际三输入 UNION 以及不匹配 ALL/type/arity 的配方拒绝也通过。
- [扩展矩阵](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/setops_final_native_enabled.log) **59 项、54 通过、5 失败，4993/4998 断言**。剩余观察到的失败均为 EXPLAIN 规划能力缺口：内部压缩；INTERSECT ALL 常量过滤传递；EXCEPT 外层过滤传递；PartitionedExecution split/UNION；bag 集合操作聚合/UNNEST 替代。未改期望或跳过用例，失败处之后的语句未据此判覆盖；汇总保持 **failed**。
- [静态 CLI 差分](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/setops_cli_verification.json) **12 组 × 旧优化器/full/zero 三种策略**结果一致，退出码全部成功；包含六种集合语义、三输入、nested、collation、NULL 和空分支，运行前后二进制身份一致。这是结果回归证据，不替代上述规划和完整 S6 门。
- 下一步继续迁入集合过滤传递、bag 集合聚合替代及带严格覆盖/顺序证明的 split/UNION；同时保留完整工作包中的其余规则/算子/入口与全部 S6 校准、产品、平台、依赖及最终默认切换要求。本批未提交或 push，CBO 默认仍关闭，S5/S6 均未完成。

## bag 集合操作聚合候选增量

- [RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/bag_aggregate_red.log) 证明 EXCEPT ALL 没有聚合替代候选。复用原生 `SetOperationAggregate` 构造 aggregate→UNION ALL→双 UNNEST 的等价树，保留原始编号窗口/HashJoin 的固定保底。
- 新增 `CreateAggregateAlternative`，只执行原生比较语义合法性检查及构造；旧 optimizer 的 `FewGroupsOfManyRows` / `OneSideMuchSmaller` 仍只在原 Optimize 路径决定其旧行为，不作为 CBO 候选合法性门。成本竞争和资源约束仍由统一搜索执行，不能为了 EXPLAIN 期望强选聚合方案。
- Ruling：新增显式 `BINDING_LAYOUTS` 依赖合同。此类规则仅能读取 opaque 子组不可变的输出类型/绑定，不得读取其表达式、统计或派生属性。保留 `BINDING_EXPRESSIONS` 要求 fully specified pattern 的原检查；只读取布局的集合展开在相同绑定上成功生成一次，避免 fresh Binder 索引使同一候选在每个 Memo version 重复生成。错误使用此依赖会漏重估依赖子组内容的规则，必须维持这一窄合同。
- [固定选取候选的执行验证](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/bag_aggregate_layout_green.log) 2 项/10027 断言通过：原 Memo 和两个 opaque 子组保持；源保底仍存在；显式提取聚合候选后以零预算固定构造，再连续执行两次。EXCEPT ALL 的 4400 份结果跨越分块边界，INTERSECT ALL 返回 600 份；物理树恰有两个 UNNEST、一个 HashAggregate、无 Window。
- 下一步验证 EqualValuesAreIdentical 的原生门（整数/decimal/安全 nested，与浮点、nested 浮点、interval、collation 的区别）、零预算和禁用规则，再进行源码绑定的整体回归。一般 UNNEST 的倍数统计及新候选的排名仍需完整 S5/S6 校准，不能据新候选可执行就关闭原聚合 EXPLAIN 或性能门。

- [合法性/策略白盒](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/bag_aggregate_final_focused.log) **4 项/10047 断言**通过，包含原生 nested 整数/结构与 decimal 正例，浮点/signed zero、nested 浮点、interval、collation 反例，及零预算/禁用 `SET_OPERATION_AGGREGATE` 不改变 Memo。
- 首轮整体回归观察到一个注册边界失败：[原用例](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/bag_aggregate_final_cbo.log) 只禁用 partial aggregate 并以零预算登记其规则族；新增的无关集合规则也被登记而触发匹配预算。集合规则改为独立 `RegisterNativeSetOperationRules`，产品入口分别登记两个规则族；旧用例仍只验证 partial aggregate 的原合同，不修改其期望。修复后重建重验，历史 failed 记录保留。

- [登记边界修复验证](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/bag_aggregate_registry_focused.log) **5/10057** 通过，包含未修改期望的原零预算用例和全部 bag 聚合白盒。
- [最终源码绑定验证](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/bag_aggregate_registry_final_verification.json)：52 个源码/测试文件与三个运行程序前后身份一致；格式/diff、CBO **251/15054**、warnings 与 disable_optimizer 各 **11/753**、默认全量 **9535 通过/218 跳过（19 部分，131 秒）**。扩展矩阵仍为 **59 项、54 通过、5 个规划断言失败**，汇总保持 failed。
- [重建后的静态 CLI 差分](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/bag_aggregate_cli_verification.json) **14 组 × legacy/full/zero** 结果一致，二进制运行前后未变；新增 5000/600 行输入的 bag 分块展开结果回归。此结果与固定提取候选的执行证明分开记录，不把默认胜出的计划或其排名推断为已校准。
- 本批关闭的是 bag 聚合替代的生成与固定执行缺口。原来的聚合 EXPLAIN 尚未转绿，UNNEST 倍数/分组统计和实际排名仍须 S5/S6 验证；其余过滤传递、压缩、split/UNION、完整规则/算子/入口，以及全部 S6 冻结性能/产品/平台/依赖门与默认切换要求保持未完成。默认关闭，未提交或 push。

## 原生关系过滤传递增量

- [RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/filter_region_red.log) 确认 INTERSECT ALL 的常量过滤只有一侧扫描获得。新增完整匹配的原生过滤片段模式和可选候选：在 projection/filter/aggregate、普通 comparison join 与集合操作组成的有界树上复用原生 FilterPullup/FilterPushdown；匹配最终到真实 GET/dummy/empty 叶，不让 opaque layout carrier 被原生服务误判为空关系。
- Ruling：本规则的合法性检查限 64 个节点、48 层，独立片段捕获保留额外改写深度空间。只提交源扫描谓词/文件过滤确实改变、且所有原叶都在改写后各保留一次的结果。原生剪枝若删除、替换或增加叶，当前规则拒绝该可选候选，原树仍在；一般多源消除需要显式 occurrence 证明，不能沿用单扫描矛盾证明放松 Memo 的源求值检查。该界限是本规则的工作边界，完整 S5 其余节点与多源剪枝仍未关闭。
- 扫描变体沿用现有显式 source lineage 与独立快照；参数/volatile/side-effect 片段不进入这项改写。PRESERVE_COMPUTED_EXPRESSIONS 和原生 collation、KeepsEqualRowsTogether、barrier 服务保留其既有语义门。
- [两份原生集合回归](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/filter_region_native_green.log) **2/199** 通过：`except_intersect_semantics.test` 与 `except_intersect_filter_equal_values.test` 从原规划 RED 恢复，未改测试期望。
- [策略 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/filter_region_policy_red.log) 发现组合服务只读 Optimizer 配置，没有读取调用方显式 NativeRulePolicy 中的 FILTER_PULLUP 禁用值。新增 `NativeRuleContext::OptimizerDisabled`，将本次搜索策略传给组合服务；无显式策略时继续查询原生 Optimizer。FILTER_PUSHDOWN 顶层登记门保持。
- [白盒与 SQL](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/filter_region_final_focused.log) **4/57** 通过，包含双源过滤落地、原 Memo 不变、full/pullup-disabled/pushdown-disabled/zero 策略、多源剪枝拒绝，以及 nary UNION、空分支、collation/字节区分、conversion error、sequence 次数和参数连续执行的结果回归。参数用例并不证明含共享运行态参数的片段已获得下推，规则仍明确跳过它们。
- 源码/运行程序绑定的全量验证进行中。扩展兼容用例可能包含仍在 CBO 入场门外的原生规划路径，不能把配置开启时的文件通过等同所有查询均已完成 CBO 覆盖。

- [最终验证](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/filter_region_final_verification.json) 绑定 **54 个源码/测试文件**和 unittest、共享库、静态 CLI，前后哈希一致。格式/diff 通过；CBO **255/15111**，warnings 与 disable_optimizer 各 **12/777**；默认全量 **9539 通过、218 跳过（19 部分，164 秒）**。
- [扩展矩阵](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/filter_region_final_native_enabled.log) 从 5 个失败减到 **3 个失败**：**59 项、56 通过，5036/5039 断言**。两个集合过滤传递文件均完整通过；仍失败的 EXPLAIN 为 `compression_expression_collation.test:69`、`partitioned_execution_coverage.test:28`、`setop_all_aggregate.test:43`。未修改期望，失败处后续语句仍未据此判覆盖，汇总状态保持 failed。
- [静态 CLI 差分](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/filter_region_cli_verification.json) **18 组 × legacy/full/zero** 结果一致；新增左侧 INTERSECT ALL、外层 EXCEPT、bag EXCEPT 和多输入 UNION 过滤，运行前后二进制未变。
- 下一步继续原生压缩候选、严格 split/UNION 覆盖与顺序证明，以及 bag 聚合的倍数统计/排名；完整 S5 规则/算子/入口、S6 冻结测量/产品/平台/依赖审计与默认切换仍未完成。默认关闭，本批未提交或 push。

## 原生压缩物化候选与 Memo 输出视图

- [RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/compression_red.log) 确认普通 materializing ORDER 没有压缩候选。新增 ORDER/aggregate/comparison join 的压缩规则，复用原生 `CompressedMaterialization`；完整匹配终止于真实源叶，冻结 native statistics，经 CopyBinding 回调的实际输出位置映射到独立片段，保留原始保底。
- Ruling：新增 `CompressedMaterializationMode::ALL_LEGAL` 供候选生成，跳过原生 Join 的 build cardinality/column count/ratio 选择阈值；原生默认构造仍为 NATIVE_HEURISTICS，MARK/类型/统计等语义合法性门不变。候选的编码、恢复和窄物化类型参与现有统一成本/资源搜索，不进行强选。
- aggregate 的列引用 group stats 从冻结 child 元数据独立复制；grouping sets 引入的 NULL 和重复组分别扩展 NULL 标志、清除 additive 统计。未知元数据不补造范围；参数、volatile、side-effect 片段继续保留原路径。
- [固定候选执行与 SQL](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/compression_hidden_focused.log) **4/231** 通过：显式提取压缩候选、零预算固定构造，关闭该白盒 prepared owner 的自动 rebind，并通过 result collector 验证实际执行的 root 身份，连续执行两次。覆盖 ORDER、隐藏排序列、aggregate、Join、collated 输出；SQL 还覆盖负大整数/UTF-8/NULL、grouping sets、扩展值域后的公共 PREPARE/EXECUTE、sequence 次数、零预算和禁用压缩。公共入口回归与固定候选执行证据分别保留。
- 首次整体回归 [compression_final](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/compression_final_verification.json) 保持 failed，发现压缩与已有等价变换组合时的 `Memo child output boundary mismatch`。[最小 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/compression_alias_red.log) 复现两个已合并输入上等价 filter 去重后，父节点仍需第二套 raw binding names 的情况。
- Ruling：去重相同输出值序列的表达式时，若 raw names 不同，新增仅携带布局的 alias group view，父映射指向已有表达式的原 owner；不复制执行表达式、不修改已有组，因此失败插入可原子回滚。严格 child boundary/type 检查保留。[追加重排 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/compression_permutation_red.log) 则要求归一化输入后输出 binding 序列和含 collation 类型也相等，防止把相同关系中的不同输出列序当作同一表达式。异序表达式保持独立，由显式输出映射处理。
- 旧“禁用逻辑规则”测试只禁用 Join order 与 partial aggregate，却要求所有逻辑候选为零；新增压缩是另一项已启用的规则。该测试明确同时禁用 compressed materialization，原零候选和物理 NestedLoop 竞争断言未弱化。
- [作用域/回滚/组合修复](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/compression_scope_green.log) **11/472** 通过，包括新增 raw layout alias、透传列重排、无效 parent type 插入的 group/expression/version 回滚，以及原先失败的统一聚合/客户端/SQL 组合回归。
- [最终源码绑定验证](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/compression_scope_final_verification.json) 绑定 **59 个源码/测试文件**和三个运行程序，前后身份一致。格式/diff、CBO **261/15350**、warnings/disable_optimizer 各 **13/845**、默认全量 **9545 通过/218 跳过（19 部分，130 秒）**。扩展兼容仍 **59 项、56 通过、3 个规划断言失败**，整体状态保持 failed。
- [静态 CLI 差分](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/compression_cli_verification.json) **22 组 × legacy/full/zero** 结果一致，新增排序 payload、分组、Join 和 collation 输出。它不证明 CBO 已选择压缩 winner 或获得性能收益。
- **下一优先项是候选排名证据**：当前 SORT CPU 不随行宽变化，只计一遍输入读取；编码/恢复的显式额外工作可能结构性压过窄物化收益。应在编译/测试结束并按基线协议静置后，先冻结独立候选 ABBA/噪声口径并采样，再修正通用搬运/比较/状态成本。不能靠此轮生成/正确性证据关闭压缩 EXPLAIN 或 S6 性能门。
- 三项规划 RED（压缩、PartitionedExecution split/UNION、bag aggregate）未改期望；严格 split 覆盖/顺序证明、bag 倍数统计/排名、完整 S5 规则/算子/入口及所有 S6 产品/平台/依赖/默认切换要求继续保持。默认关闭，未提交或 push。

## S6 压缩候选排名局部诊断（进行中）

- [冻结协议 v2](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s6/compression_protocol_v2.json) 定义 9 个规模/行宽组合（5/50000/500000 行，0/2/6 个有 NULL 的定长 ASCII payload）、单线程/1GB、两个 cohort、每候选每 cohort 2 次预热、7 个 ABBA cycle。它是 plain/all-eligible compression 两候选的诊断 oracle，不替代完整 S6 产品语料、子集压缩搜索或平台门。
- 独立 C++17 测量程序固定提取 A/B 的原生物理图，另用普通 CBO 构造 auto 方案记录模型选择。计时覆盖 prepared Execute 和显式阻塞 Collection 物化；每次预热与测量都在计时外按独立逆置换公式校验每个 key、row id、payload 与 NULL，collector 核对实际 root 身份。记录当前 RSS/累计进程 peak、结果仍在时 buffer 占用及 OS block 计数，不把这些冒称专属峰值、I/O 字节或 spill。
- 初始预检发现整文件 SHA 读取使 Python 父进程峰值 RSS 干扰子进程记录，改为与 S0 相同的分块 SHA。首批实际运行在 50000 行预热阶段发现 `ColumnDataCollection::GetValue` 每格重建 GetRows，校验为平方复杂度；已明确终止该 sampler，失败和初始预检记录保留，全部排除性能结论。
- v1 的源码/driver/binary 已归档；v2 只把计时外校验改成每结果一次 GetRows，数据、候选、采样次数、顺序和噪声门未变。新协议固定 probe 与 driver SHA，预检通过后重新进行 60 秒静置，再采有效数据。当前产品源码/共享库未修改。

- [v2 有效采样](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s6/compression_before_v2/summary.json) 已完成：9 组、504 次计时执行、576 次独立结果校验；source/library/probe 身份前后一致。冻结门判定 4 组显著更快，全部为 compression，旧模型全部选择 plain；其余 5 组 unresolved，不能算模型选对或压缩获益。

| 行数 | payload 字符串列 | plain 中位数 ms | compression 中位数 ms | 冻结门结果 |
| --- | --- | --- | --- | --- |
| 5 | 0 | 0.250 | 0.277 | unresolved |
| 50000 | 0 | 9.446 | 3.324 | compressed |
| 500000 | 0 | 44.706 | 23.954 | compressed |
| 5 | 2 | 0.131 | 0.144 | unresolved |
| 50000 | 2 | 7.037 | 4.481 | compressed |
| 500000 | 2 | 73.696 | 51.019 | compressed |
| 5 | 6 | 0.143 | 0.164 | unresolved |
| 50000 | 6 | 11.925 | 10.929 | unresolved |
| 500000 | 6 | 130.011 | 118.062 | unresolved |

- Ruling：后续 SORT 成本修正以原生 Sort 实际 key/payload 布局为依据，区分键排序与 payload 搬运，显式 ORDER 与 order enforcer 共用口径；不按 SQL/行数阈值强选压缩。当前模型只有 N log N 的宽度无关 CPU，候选编码/恢复投影会增加显式 CPU，因此出现结构性排名问题。新增真实候选成本回归后再实现并复测同一冻结协议；本局部测量不关闭 S6 总体验收。

## S6 原生排序布局成本修正（局部诊断完成）

- [真实 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s6/sort_layout_red3.log) 在同样 1000 行上扣除子计划 CPU 后，SMALLINT 双键与 BIGINT 双键都是 9965.7842846621，确认排序本身缺少键宽影响。最初 range table-in/out 输入不在快照支持域，初版失败不作 RED 证据；改成已建立原生表后重跑，并扣除两种 cast 的不同 CPU。
- `Sort::GetKeyLayout/GetPayloadLayout` 提供只读原生布局；候选提供器在独立 order copies 上使用原生 ColumnBindingResolver，按 Memo child slot mapping 解析列、映射 projection_map，构造同一原生 Sort 布局。显式 ORDER 与 enforcer 共用此路径，不改 Memo/执行树。
- 成本增加 packed key words 对 N log N 的影响，以及 packed key+payload 两次线性触及的工作（写入物化、输出读取）；读写字节与内存也用同一行布局。payload 不乘比较次数，变长/未知内存标志保留；编码与恢复仍由显式投影成本计入。该表达式是结构性相对工作估计，不冒称原生排序每次比较都读取整个键或已完成普适时间校准。
- [聚焦验证](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s6/sort_layout_final_focused.log) **2/34** 通过：显式 ORDER/enforcer 的独立键宽影响、同样行宽下键与 payload 的 CPU 区分、内存拒绝/spill、非法数值和 lower bound。新增测试的触发点是取消键宽计费；既有排序内存、预算和成本剪枝测试仍保留。
- [全目标构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s6/sort_layout_final_build.log) **21/21**；[源码绑定验证](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/sort_layout_final_verification.json) 绑定 **61 个源码/测试文件**、unittest/共享库/CLI，前后身份一致。format/diff、CBO **263/15384**、warnings/disable_optimizer 各 **13/845**、默认全量 **9547 通过、218 跳过（19 部分，128 秒）**。
- 原生兼容仍 **59 项、56 通过，5036/5039 断言**，同样 3 个规划 RED，整体状态仍 failed；未改断言期望。新二进制的 [预检](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s6/compression_preflight_sort_layout/summary.json) 已通过，性能结论等待同一冻结 v2 协议的正式 ABBA 结果。

- [正式复测](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s6/compression_after_sort_layout/summary.json) **9 组、504 次计时/576 次校验**，source/library/probe 前后身份一致；[与前测比较](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s6/compression_sort_layout_comparison.json) 协议相同，4 个原显著 compression winner 的 model_misrank 从 **4 降为 0**。其余 5 个仍 unresolved，不计排名正确/性能改善。复测中 50000/500000 行、0 payload 的 A/B 中位数为 9.667/3.402 ms、45.478/23.925 ms；2 payload 为 6.816/4.290 ms、73.121/51.235 ms。这些是固定 A/B 图的运行时间，auto 仅选择与检查，不能冒称普通 SQL 的端到端加速。
- 后续边界检查 [empty ORDER RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s6/sort_empty_red.log) 确认原生构造会直接返回 child 的空 ORDER 不能进入 Sort 绑定（create_sort_key 没有参数）。新增回归要求零预算保底继承 child 的 total/startup/peak memory；修正将空 ORDER 映射为零自有工作的 PASS_THROUGH，不构造 Sort。该边界修正后的最终构建/回归待完成；上述 ABBA 证据绑定边界修正前的源码，仍完整保留。

- [空 ORDER GREEN](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s6/sort_empty_green.log) **3/39**，包含此前排序键/payload 回归；[全目标构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s6/sort_empty_green_build.log) **29/29**。最终 [源码绑定验证](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/sort_empty_final_verification.json) 仍绑定 61 个源码/测试文件和三个运行程序，前后身份一致；format/diff、CBO **264/15389**、warnings/disable_optimizer 各 **13/845**、默认全量 **9548 通过、218 跳过（19 部分，131 秒）**；同样 3 个原生 EXPLAIN 失败，整体状态 failed。冻结 v2 的最终源码复测已启动，结束前不再修改产品/测试源码。

- [最终源码 ABBA](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s6/compression_after_sort_final/summary.json) 完成 **9 组、504 次计时/576 次校验**，source/library/probe 未变，61 个源码身份与最终正确性验证一致。[最终对照](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s6/compression_sort_final_comparison.json) 确认空 ORDER 修正前后这 9 组非空排序的成本与 auto 选择完全相同，4 个显著场景全部选择 compression，misrank **4 → 0**；5 组 unresolved 仍不作通过排名统计。
- 各轮绝对时间存在波动（例如 50000 行/0 payload），结论只依赖各轮内冻结 ABBA 门和候选排名，不把跨轮时间下降归因于模型修改，也不把固定候选时间当作普通 auto 入口端到端时间。完整 S6 性能/资源/平台/依赖门继续未通过；完整 S5 覆盖仍有缺口，默认关闭，未提交或 push。
- 下一项继续原生 PartitionedExecution 的严格 split/UNION 集成：原生改写深拷贝扫描并加左闭右开范围过滤，ORDER 的 UNION 保留 child 顺序。候选需要显式分区覆盖/重复求值证明和全局顺序属性，不能降低现有 Memo occurrence 守卫；window/aggregate 覆盖及 bag 聚合倍数统计/排名仍在计划内。

## Split/UNION 有序范围覆盖合同（进行中）

- Ruling：首先为 ORDER 的范围切分建立 by-construction 候选工厂。各分支复用原 Memo child group 的独立执行副本，插入左闭右开过滤，再复制原 ORDER；候选根是保序 UNION ALL。范围由严格递增的 typed cut points 构造，自带两侧无界区间，NULL 只分配到 NULLS FIRST/LAST 对应的首/末分支，DESC 反转非 NULL 范围的拼接次序。
- 原子插入只对工厂创建、版本/目标正确且仍以该 UNION 为根的完整候选承认范围覆盖。Memo 会检查各分支实际 occurrence 向量恰好为原 child 的重复，再归一为一次；普通重复扫描/部分覆盖/任意 UNION 不获得豁免。证书不能用于其它目标或在根后追加任意表达式。源快照仍使用稳定性合同（scan CONSISTENT_WITHIN_QUERY/CONSISTENT，拒绝 VOLATILE）、参数/副作用检查和纯 FILTER/PROJECTION 单输入链；原生 range 选择服务、统计/成本和搜索登记随后接入，不把本合同当作完整 split 集成。
- 首个行为回归在带重复键/NULL 的 6 行真实表上比较 ASC/DESC × NULLS FIRST/LAST 的排序 bag；还需覆盖非法边界、陈旧/错目标/追加根、volatile/参数、普通重复扫描拒绝、budget rollback、hidden key、浮点/字符串及固定执行证据。未关闭原有 PartitionedExecution EXPLAIN RED。

- [覆盖 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/partition_cover_red2.log) 在占位接口上观察未实现异常；初版 QueryResult API 编译错误不算 RED。[首个 GREEN](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/partition_cover_green.log) **1/81**。[属性 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/partition_cover_order_red.log) 确认保序 UNION 缺少全局顺序，提供器现按原 ORDER 的可见位置报告方向、NULL 位置与后续键，不虚构隐藏列属性。
- Ruling 修订（[staged RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/partition_cover_staged_red.log)）：调度器先暂存同组多个候选，再逐个插入；绑定整个 Memo version 会使首次合法插入误伤后续候选。改为绑定所属 Memo 与不可变源表达式，保留目标/根检查，构建期间重入仍拒绝。合法 Memo 合并保持 child 的语义/布局/求值合同，无关追加不使覆盖失效。新增 staged 双插入、无关追加和错 Memo 拒绝回归；普通 UNION 的 occurrence 守卫未放松。
- 原生 `GetSplitInfo` 是既有 Optimize 和新 `GetOrderSplitBoundaries` 共用的选择服务，保留原生行数/线程/NULL/统计门及范围算法，CBO 将统计遍历、比较排序、分区增长接入可中断预算。新规则只登记 ORDER，遵从 PARTITIONED_EXECUTION 策略并保留原路径和零预算保底。通用可选 fragment 暂拒绝穿过已认证 UNION，以防重建时丢证；局部分支和最终 mandatory 提取仍可用，证明保留的组合服务仍是缺口。
- [规则 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/partition_split_red.log) 后，[聚焦固定执行](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/partition_split_fixed_focused.log) **4/221** 通过：非法/错类型/重复/降序边界，volatile scan/projection，错 Memo/目标、追加根、部分插入回滚及丢证普通 UNION 拒绝，full/disabled/zero 策略。固定提取后零 optional quota 构造原生图，collector 核对 root、连续执行两次，验证隐藏键、方向/NULL、重复键、UTF-8/零字节/NULL payload；白盒 prepared owner 禁止自动 rebind，不据此关闭公共 PREPARE 合同。
- [原生入口](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/partition_split_native_original.log) **1/36**；[CBO 能力门](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/partition_split_native_enabled.log) 从 line 28 推进到 line 44 聚合 RED，两个 ORDER 的 UNION 断言通过。窗口仍在 CBO 入场门外，配置开启时的 window 通过走原入口，不能算 CBO window 覆盖。
- [全目标构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/partition_split_final_build.log) **37/37**；[最终验证](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/partition_split_final_verification.json) 绑定 **64 个源码/测试文件**与 unittest/共享库/CLI，前后身份一致。format/diff、CBO **268/15610**、warnings/disable_optimizer 各 **13/845**、默认全量 **9552 通过、218 跳过（19 部分，159 秒）**。兼容矩阵仍 **59 项、56 通过，5042/5045 断言**；失败为 compression_expression_collation.test:69、partitioned_execution_coverage.test:44、setop_all_aggregate.test:43，整体状态 failed，原期望未改。
- **排名尚未校准**：[行数诊断](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/partition_split_stats_diagnostic/summary.json) 的源码身份与最终验证相同。在 5000000 行递增 INTEGER 表、单线程/1GB 下，原生边界 3932160；分支 FILTER 各估计 **1000000**，实际排序为 **3932160/1067840**；两个扫描各读 **5000000** 行、41 个 row groups。它是 EXPLAIN/EXPLAIN ANALYZE 行数诊断，非 ABBA/延时验收。CLI 直接输出 plan/profile JSON；初次解析器误当表格记录，保留原始输出后按实际结构解析，未重跑挑选结果。
- **下一优先项**：传递原生 range count/overlap 到分支统计、保持总行数语义并区分估计/精确计数；接通纯投影/过滤链下推及统计，让过滤进入扫描。核对 UNION ALL 成本与原生 BuildPipelines 的实际搬运方式，再冻结候选 ABBA/实际扫描量比较。当前形状通过可能受低估影响，纠正后必须重新检查选择，不强选保形状。随后继续聚合/window 切分、bag 倍数/排名及全部剩余 S5/S6 工作包。默认关闭，未提交或 push。

## 分区原生计数与扫描统计传递（进行中）

- [行数 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/partition_statistics_red.log) 在实际 5000000 行唯一 INTEGER 键的候选上独立按 FILTER cut points 计算应有行数：首分支当前 1000000，应为 3932160。测试还要求分支合计与 UNION 表达式估计都保持父输入 5000000；期望来自数据分布和实际谓词，不调用分区估计器生成期望。
- Ruling：原生边界服务同时返回范围的 row-group count/overlap。范围过滤携带源 child group 与累计行组权重，统计提供器按源输入估计做累计比例分配，避免分支分别取整丢失总行数。它始终是 NATIVE_ESTIMATE，不把行组计数当作过滤后精确行数；缺少有效权重时保留 UNKNOWN，并使用源输入估计作为保守基数，不继续把每个分区当作已知 20%。
- 在原生 Get/Filter 统计服务中增加显式过滤行数估计输入，让原生 domain/retention 逻辑在裁剪前使用它；默认调用保持原行为。覆盖证明与估计元数据分开，源 Memo/typed bounds 校验及插入回滚仍保留。扫描下推和行数等价变换的统计保留继续实施，不据此关闭排名或资源门。

- [扫描下推 RED](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/partition_scan_red.log) 观察纯投影下过滤未进入扫描；[聚焦 GREEN](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/partition_scan_green.log) **5/241**，[初始全 CBO](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/partition_scan_cbo_initial.log) **269/15630**。纯 PROJECTION 纳入过滤规则，等价根、已证明的纯投影 GET 链与压缩变换保留范围估计；Memo 仅沿 ORDER/PROJECTION 继承。分区覆盖证明与估计仍分别校验。
- 换机时停止功能推进；缺权重 UNION 根估计、DESC/取整/未知输入边界、修正后的实际扫描量与 ABBA/UNION 成本校准仍未完成。完整接手说明见 [2026-12-05 交接](../history/handoff_20261205.md)，不能将本段 GREEN 当作 S5/S6 闭合。

- **换机最终检查点**：[全目标构建](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/handoff_20261205_build.log) **29/29**；[源码绑定验证](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s5/handoff_20261205_verification.json) 覆盖 **66 个源码/测试文件**，源码、unittest/共享库/CLI 前后身份一致。format/diff、CBO **269/15630**、warnings/disable_optimizer 各 **13/845**、默认全量 **9553 通过、218 跳过（19 部分，134 秒）**。
- 原生兼容 **59 项、56 通过，5036/5039 断言**，整体 failed：compression_expression_collation.test:69、partitioned_execution_coverage.test:**28**、setop_all_aggregate.test:43。注意分区失败从旧检查点 line 44 回到 ORDER line 28：纠正低估后 auto 选择普通 ORDER→PROJECTION→SEQ_SCAN，不能继续声称最新 ORDER UNION 形状通过，也未为此强选候选或修改期望。
- 用户要求快速收尾，停止推进功能，本次将当前源码、文档和文本证据一并提交 push；提交身份以包含交接文档的提交为准。此前台账中的“未提交/push”是各历史检查点当时状态。S5/S6 仍未完成、默认关闭，恢复工作先读交接文档。

## 补充验证边界

- 分组聚合验证覆盖[小内存](../../../test/optimizer/cbo/aggregate_small_memory.test)与[大输入及溢写](../../../test/optimizer/cbo/aggregate_memory.test_slow)。正确结果不能单独证明峰值预测准确。
- [采样](../reference/sample_execution_plan.md)与 [TopKeyFilter](../reference/top_key_filter_execution_plan.md) 分别核对求值身份与运行态隔离。窗口和集合操作的排名结论见 [S6 性能](s6_performance.md)。
