# R0 冻结基线与验收清单

[专项入口](README.md) · [验收合同](acceptance.md) · [实施顺序](implementation.md)

## 源码、构建和边界

- 基线提交 `29b22092dcf54384aa6686dcb33136bff4057695`，CBO 实现交接点 `59c5572195d`。设计检查点 `ed3df30f789` 之后，初始表达式 Job 已能复用已完成的孩子闭包。保留该阶段及规则调度行为。本次两份专项排期提交均为文档。
- Linux x86-64，Intel Core i9-10850K，当前 `build/reldebug` 使用 GCC、C++17、RelWithDebInfo 和 unity。核对实际编译及链接命令和动态库依赖。工作区带有另一个专项的未提交改动，保留其原始补丁及校验值。R0 数字适用于该实际运行构建。R6 仍需核对可独立构建的提交树。
- 当前构建的 RocksDB 存储关闭。R3 仍须用启用 RocksDB 的目标构建验证真实 staged 路径。该路径留在 G2/G3。其他平台按实际受影响范围核验，未执行的平台单列。
- 单构建任务 `-j1`，两个可用 CPU，测试单 worker、最多两线程，现有温度保护及零重试。观察原始样本保存在忽略目录 `.superpowers/sdd/implementation/`。
- 旧调用点已按三类保留检索证据。R4 负责 `NativePhysicalPlanRecipe`、路径清单、地址索引和 `selected_builder` 回调分支。R5 负责 `NativePhysicalCandidateRecipe`、`GetRecipe/StoreRecipe`、直接 vector 读写与 finalize 捕获的参数查找。保留默认规划器、共用原生构造、局部程序以及 ImplementationId 的稳定搜索身份。

## G1–G6 的固定证据

A 从胜者记录读取有序物理子槽、请求、成本、实现变体、属性和 enforcer。B 从旧抽取的逻辑布局及配方观察，再与新物理树独立比较。C 从实际 PhysicalOperator、结果与回调计数验证。固定测试和客户端测试分别证明选中图和用户入口。

| 验收 | 阶段与固定用例 | 通过标准及证据 |
| --- | --- | --- |
| G1 | R1、R5。原生相同逻辑 Join 的两个合法内核，零预算同组 ORDER 和非恒等别名布局，父选择较贵但适用的孩子，两个槽复用同一孩子，错请求、错阶段、过期 provider、不可执行和被剪枝记录、环与中断。复用 `cbo_plan_selection`、`cbo_selection_integrity`、`cbo_window_finalize`、`cbo_stage_sequence`。 | A/B/C 保留选定的孩子、成本、实现、变体和属性。错请求在搜索选取边界拒绝，抽取不重取；未达标反例在所属阶段保存。 |
| G2 | R2、R3。下表的 34 个实现标签及在册变体，逐一关联实际入口。 | 受支持实现逐项有证据及同族边界。R0 的运行结果是基线，未运行的族留给 R2/R3。 |
| G3 | R3、R4。复用 `cbo_client` 和 `cbo_physical_builder` 的真实客户端、开关/不准入、EXPLAIN、重复 PREPARE、CTE、回调预检，以及下表 TopKey/staged/TableInOut。 | 相同输入和设置下的类型、列顺序、结果多重集或确定顺序、错误、警告和回调次数相同。已选定路径由实际结果收集器观察。 |
| G4 | R4、R5。重复 R0 的三组引用检索，并核对默认规划器、间接调用和清理表。 | 路径回放、地址分派和按 ID 回查可执行参数的旁路退出，旧生产入口和到期过渡代码清零。 |
| G5 | R0 对照 R4/R5。下节六类输入、八个样本及固定步骤。 | R4 路径工作清零，R5 旧查表清零。同机同构建口径，无可归因超噪声回退或无界持有。 |
| G6 | R6。独立提交树、构建身份、影响面和 G1–G5 证据逐项复核。 | 映射到验收矩阵的全部必测项通过，范围内阻塞数为零，列清理和回退提交。 |

### 34 个实现标签与原生入口

| 实现标签 | A / B 主要来源 | C 对照及阶段检查 |
| --- | --- | --- |
| TABLE_SCAN、DUMMY_SCAN、EMPTY_RESULT | 普通来源及空结果的固定扫描，含原始列坐标与来源身份 | R2/R3 `cbo_first_path`、`cbo_physical_builder`，保留投影、过滤、空结果类型与依赖。 |
| FILTER、PROJECTION、UNNEST | 固定局部表达式和输入槽，projection map 与 project_none | R2/R3 `cbo_first_path`、`cbo_fragment_identity_layout`、`cbo_unnest`，涵盖重复列、零输出、实际位置和原生省略。 |
| HASH_JOIN、NESTED_LOOP_JOIN、CROSS_PRODUCT | 原生候选和实际左右输入槽，子优化顺序独立 | R1/R3 `cbo_plan_selection`、`cbo_physical_builder`，同一逻辑 Join 固定两个内核，检查左右列与原生结果；补 `cbo_join_types` 的保留行语义。 |
| HASH_AGGREGATE、UNGROUPED_AGGREGATE、PERFECT_HASH_AGGREGATE、PARTITIONED_AGGREGATE | 最终聚合程序、分组范围、固定状态布局、选中来源 | R2/R3 `cbo_aggregate_metadata_fixed`、`cbo_a5_aggregate_eligibility`、`cbo_partitioned_aggregate`，核对错误范围、来源变化、NULL 和空输入。 |
| ORDER | 普通实现与同组 enforcer 的已定价记录 | R1/R2 `cbo_plan_selection` 中零预算和别名排序，核对 collation、方向、投影及真实原生排序。 |
| STREAMING_LIMIT、LIMITED_DISTINCT | 界限消费许可和所选早停程序 | R2/R3 `cbo_a58_limited_distinct`、`cbo_a58_limited_distinct_contract`，覆盖非法边、offset、警告和普通候选。 |
| UNION_ALL、UNION_DISTINCT、EXCEPT_ALL、EXCEPT_DISTINCT、INTERSECT_ALL、INTERSECT_DISTINCT | 物理输入槽、集合位置与 bag 程序 | R2/R3 `cbo_setops`、`cbo_setop_layout`，固定多重集、重复值、NULL、非恒等排列及多路输入。 |
| WINDOW | 最终 Window 程序与恢复投影 | R2/R3 `cbo_window_fixed`、`cbo_window_volatile_fixed`，包含规则关闭和副作用计数。 |
| SAMPLE、SAMPLE_SCAN | 固定方法、种子、来源边界和扫描表模式 | R3 `cbo_sample_candidates`、`cbo_sample_scan`，普通及下推两形态，核对独立执行。 |
| TOP_N、TOP_KEY_FILTER | 冻结配对、动态过滤目标、limit/offset 和类型 | R2/R3 `cbo_top_key_state`，包括成对选中、目标失效与跨查询状态隔离；保留客户端警告对照。 |
| STAGED_TABLE_SCAN、STAGED_FILTER | 原生 staged 程序及真实来源 | R3 启用 RocksDB 的构建中运行 test/rocksdb/test_catalog_scan.cpp 的已有 staged 扫描及 Filter 合取对照，核对真实来源、compact_output、零输出与一次绑定/构造。 |
| TABLE_IN_OUT | 已选 input_plan 和独立表输入槽解析 | R3 `cbo_a58_table_in_out`，覆盖原生转换、重复执行和同类型换列边界。 |
| MATERIALIZED_CTE、COLUMN_DATA_SCAN | 固定 producer、来源顺序、CTE 策略；区分 CTE_REF 和 CHUNK_GET | R2/R3 `cbo_plan_selection`、`cbo_physical_builder` 的物化/共享/列顺序/失败及执行时序。 |
| EXPLAIN、PREPARE | 语句入口的包装、提前返回和内计划 | R2/R4 `cbo_client` 的已选 EXPLAIN、逻辑检查和缓存 PREPARE；覆盖 ANALYZE、重绑、独立 arena 和回调时序。 |

## 基线执行

目标构建完成，既有入口和错误反例 120 项通过，选中参数及阶段补充 46 项通过，两批均无跳过。两批有交集时按批引用。原 Q16 用例在两种剪枝模式均耗尽 300000 工作额度并保留可执行 incumbent，属于移除 Recipes 前的既有失败。原 Q16 和 DISTINCT/AVG 仍归对齐专项。本次没有重跑 DISTINCT/AVG。完整构建身份、测试筛选和采样指标见[基线数据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/cbo_remove_recipes/r0_baseline.json)。

R1 复用旧抽取的身份、成本、统计、属性、CTE 和异常检查。旧抽取在子边验证了组及阶段，完整的请求归属须在 seed 和 frontier 取值处冻结和核对。R1 的对照必须证明在同组存在另一代价更低的记录时仍沿父记录持有的子选择，不能只对照子组当前 best。

## 性能对照协议

短计划、宽 UNION、复杂 Join 与聚合、物化 CTE、非 CBO 控制各一个，深链同模板取三个深度。固定数据、线程、内存设置及可选预算。每个样本一次独立进程，前 3 轮预热，保留后 7 轮，记录中位数、四分位距和 RSS 峰值。以冷启动与预热分开、同机交错 ABBA 做迁移比较。R0 的 RSS 是独立样本进程高水位，R5 仍须记录参数自身保留量、复制和注册次数。时钟由独立探针围绕既有流程采样，旧路径元素总数同时是收集和逐条地址定位的访问下限。列布局、绑定和构造的代码位置变化时仍按职责观测，不能只比较旧字段。

| 样本 | 搜索 ms | 抽取 ms | 类型和列解析 ms | 构造 ms | 规划总 ms / IQR | 配方条数 / 路径元素 | 原生节点数 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| short | 13.592 | 0.140 | 0.015 | 0.048 | 15.412 / 0.344 | 2 / 1 | 2 |
| wide_union | 118.247 | 0.254 | 0.063 | 0.046 | 127.136 / 1.583 | 7 / 9 | 7 |
| join_aggregate | 273.167 | 0.083 | 0.016 | 0.103 | 278.830 / 2.677 | 7 / 17 | 7 |
| cte | 38.578 | 0.218 | 0.021 | 0.384 | 41.349 / 16.138 | 10 / 26 | 10 |
| legacy_short | 0.000 | 0.000 | 0.001 | 0.005 | 0.248 / 0.004 | 0 / 0 | 1 |
| deep_4 | 24.538 | 0.115 | 0.004 | 0.050 | 26.032 / 0.493 | 10 / 45 | 5 |
| deep_8 | 164.477 | 0.221 | 0.009 | 0.303 | 173.159 / 10.132 | 18 / 153 | 9 |
| deep_16 | 344.853 | 0.352 | 0.059 | 0.080 | 351.127 / 14.562 | 50 / 1225 | 33 |

观测点固定如下。搜索从建立 incumbent 到 OptimizeStages 返回，抽取从 NativePlanSelection::Extract 调用到返回，类型和列解析及构造分别在 PhysicalPlanGenerator::ResolveAndPlan 中计时。规划总时间包含解析、绑定、搜索、抽取和执行对象构造，结束计时后才遍历原生计划。非 CBO 控制使用 Optimizer 和普通 PhysicalPlanGenerator。规划计时不含执行。局部程序及原生执行结果由上面的独立 Catch 用例覆盖。深链三档实际路径元素增长至 45、153、1225，保留到切换前后对照。Join 聚合和两档较深样本按确定性的 300000 工作量得到 incumbent，R4/R5 需保持其 outcome、成本与选择。

固定输入为内存库，threads=1、memory_limit=1GB。recipe_fact 有 512 行，id=i、k=i%32、v=i%97，三列均为 INTEGER；recipe_dim 为 0–31 的 INTEGER 键 k。

| 样本 | 输入 |
| --- | --- |
| short / legacy_short | SELECT id FROM recipe_fact WHERE v = 2，两种规划路径使用同一 SQL。 |
| wide_union | 三个 UNION ALL 分支，对 k=1、2、3 分别读取表，每支按 i=0..47 输出 id+i AS ci。 |
| join_aggregate | SELECT d.k, min(a.v), sum(b.v) FROM recipe_fact a JOIN recipe_dim d ON a.k=d.k JOIN recipe_fact b ON b.id=a.id GROUP BY d.k。 |
| cte | WITH t AS MATERIALIZED (SELECT k,v FROM recipe_fact WHERE v<80) SELECT count(*) FROM t a JOIN t b ON a.k=b.k WHERE a.v>50 AND b.v<30。 |
| deep_4 / deep_8 / deep_16 | 基础输入 SELECT id,v FROM recipe_fact。每层 SELECT id,v FROM (前一层) x，偶数层 ORDER BY v,id，奇数层 ORDER BY id,v，LIMIT 200-层索引 OFFSET 1。层索引从 0 开始。 |

R4/R5 按相同事件边界观察已移除的路径元素、访问及参数回查计数。同机交错 ABBA 时固定上述预热与采样次数，以本轮 IQR 作为噪声参考，配对中检查是否存在可归因的同向回退。出现噪声边界或证据冲突时按验收协议只补一轮受影响样本。
