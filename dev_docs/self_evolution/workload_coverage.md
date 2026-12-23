# M5.3 后续验证 · YihuDB 专用负载覆盖率

[专项入口](README.md) · [804 条计划检查](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/self_evolution/yihu_plans.csv) · [执行对照](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/self_evolution/yihu_runs.csv) · [测试驱动](../../test/selfevol/workload_coverage.cpp)

**M5.3 基线在专用集上的可编译查询为 0/804。** 后续验证见 [M5.3D](m53d.md)。 M5.3 使用特定六列整数合取获得的加速无法直接推广。当前瓶颈出现在候选生成之前。维持默认关闭，本轮没有修改产品路径，也未实施 M5.4。

## 数据和口径

基线 50789695785 加本轮测试，Windows x64 MSVC Release，LLVM 21.1.8，测试包 SHA256 为 099577AC862C0ED18FAD09D2E1A924FE0A0993574FB9C7E77DDE4CDB1E4671A9。查询来自本机 C:/mywork/projects/cpp/yihudb/test/queries_full，按 Q01 至 Q810 的实际文件执行。以同仓库 data 目录的原始 Parquet 在内存库 test schema 建立 city、cust、prod、inv、orders、returns、clicks 视图。未缩放、未改写查询。设置 debug_enable_cbo=false、threads=4、memory_limit=4GB。

在普通规划入口安装仅诊断用的回调。对每条查询做 EXPLAIN，在可选谓词清理后的每个实际 Filter 绑定点调用与 M5.3 相同的 FilterBinding::Lower，回调始终返回空。计划检查没有执行全量查询。该口径只衡量当前接入点，不含扫描内部、Join、聚合 FILTER 或投影内部的表达式。CSV 中 conjunctions 包含 AND 和 OR。

| 层次 | 计数 |
|---|---:|
| SQL 成功生成物理计划 | 804 / 804 |
| 没有进入独立 Filter 绑定点 | 704 / 804 |
| 至少一个独立 Filter | 100 / 804（12.44%） |
| 实际 Filter 节点 | 101（Q542 有两个） |
| 转换为现有 SEIR | 0 / 101 |
| 可参与本轮专用编译 | 0 / 804 |

704 条中有 452 条源 SQL 含 WHERE。源文本仅用于分组提示，不能据此认定 452 条都已下推。以下按节点首个未满足的结构条件分类。

| 原因 | 节点数 | 解读 |
|---|---:|---|
| 单比较 | 37 | 当前要求至少两个合取项。部分是 HAVING，实际处理行数可能很少 |
| OR | 35 | 其中 29 条源 SQL 含 JOIN，另有 6 条含 IN；需区分 NULL 语义与集合成员判断 |
| 其他根表达式 | 22 | 包括 NULL 判断等，需进一步区分 |
| AND 中存在复杂项 | 4 | Q402、Q463、Q550、Q591 |
| AND 比较操作数不是 INTEGER | 3 | Q588、Q654、Q674 |

即使放宽发布阈值或降低编译开销，也不会让本轮这些计划获得当前内核。优先按高耗时、处理行数和可复用性筛选新规则。对 OR 和单比较先测原生过滤本身的成本，再评估扩展。禁止为了提高命中率而取消有利的扫描下推。

## 原始 Parquet 实跑

[14 条定向对照](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/self_evolution/yihu_runs.csv)包括谓词下推、表达式比较、IN、HAVING、外连接、窗口和分组。每条先观察两次并维护，接着关闭画像，按原生、实验、实验、原生计时，最后另开画像验证路径。计时列为 Connection::Query 微秒，含规划和扫描，不含外部 Fetch。统计行数只取最后一次。执行测试检查成功状态与路径，不做全量结果对拍。

- 14 条均执行成功，9 条实际进入残留 Filter，合计处理 375,360,413 行。所有维护状态为 1（COLD），所有专用执行行数为零。此处 COLD 的直接原因是没有可归并的合格图。
- 每条分别取开、关两次的均值，再累加 14 条。关闭 19.558 秒，开启 19.674 秒，约 +0.59%。两个连接模式均执行原生代码，只有两次计时，不能把差额认作稳定开销。也没有计入前期画像成本。**本次无可归因的机器码加速。**
- 14 条是定向抽样，未计时其余 790 条。804 条的结论限于原生 planner 本次生成的物理计划。程序版本、统计信息和输入布局变化时需重新检查。

## 选题建议

[单线程剖析](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/self_evolution/yihu_operators.csv)以同一构建、原生 planner 和原始 orders.parquet，设置 threads=1 和 enable_profiling='json'，逐条独立执行。分母为所有算子 timing 之和，非四线程墙钟。单次剖析用于定位热点，不用来预测可获得的加速比。

| 用例 | 原生 Filter 处理行数 | Filter 占算子累计时间 |
|---|---:|---:|
| Q222 | 100,000,000 | 17.59% |
| Q267 | 100,000,000 | 87.36% |
| Q268 | 100,000,000 | 83.24% |
| Q269 | 35,313,303 | 49.62% |
| Q274 | 19,582,931 | 30.49% |

优先研究 Q267、Q268 的 SMALLINT 小集合成员判断。Q267 的物理条件为 `(order_type = 0) OR (order_type = 2) OR (order_type = 4)`。Parquet 仍有可选 IN 过滤，残留判断实际执行一亿次。建议将同列常量等值 OR 识别为一个集合操作，先做原生向量化、手写融合和 LLVM 三方对照。补测 NULL、重复常量、越界值、字典与常量向量。用 Q269、Q274 作迁移验证，单独统计回退。仅扩展 Lowering 仍会被现有六列验证集拒绝，需配套验证集与维护准入。

## 复现

在仓库根目录启用 Parquet 与 M5.3 LLVM 测试包，沿用 [M5.3](m53.md) 的 run_tests 方式，选择 `cpp:yihudb_selfevol_tests:Self evolution YihuDB coverage`。先仅设环境变量 YIHUDB_COVERAGE_ROOT 为 C:/mywork/projects/cpp/yihudb，执行计划检查。再设 YIHUDB_COVERAGE_IDS 为 Q01,Q03,Q04,Q70,Q222,Q267,Q268,Q269,Q274,Q473,Q512,Q534,Q591,Q600 执行定向测试。未指定根目录时跳过外部数据测试。计划检查用例 12 项断言，执行用例 110 项，均通过。需额外核对输出 Y_PLAN、Y_ERROR 和 Y_RUN 记录数。

[补充基准记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/self_evolution/tpc_coverage.csv)来自本轮较早的独立测试包。用 DuckDB 1.4.3 的 dbgen 与 dsdgen 分别生成 SF 0.1 并 EXPORT DATABASE 到 build/m53-tpch 和 build/m53-tpcds，使用仓库原查询，单线程、关闭自研 CBO，设置 YIHUDB_TPC_COVERAGE=1 运行 Self evolution workload coverage。TPC-H 22 条中 7 条、TPC-DS 99 条中 47 条有实际残留过滤行，均无可转换图或 LLVM 执行。共 121 条成功，732 项断言通过。标准基准与专用集分别统计。
