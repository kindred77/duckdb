# A5：原生 table-in-out 输入与常量参数源

本切片推进 Task 8，不关闭整个表函数族、全部规则/入口或 A5/A6。

## 形态和流程

带关系输入的 GET 使用独立的一元 TABLE_IN_OUT 实现：实际孩子进入同一 Engine 的子请求、选定 current/baseline 统计和最终定价，固定配方调用原生 PhysicalTableInOutFunction。常量参数调用沿用原生 PhysicalTableScan；其输入来自 Binder 折叠后的 parameters，不制造虚假的关系孩子。snapshot 只在回调、参数数量及含 collation 的类型均匹配时接纳这类源，projected_input 仍必须有实际孩子。

实际参考的 GPORCA CPhysicalTVF 明确没有关系孩子，并按其执行器的物化能力派生 rewindability。DuckDB 的 TABLE 参数确有关系输入，流式函数也没有同样的物化保证；因此保留两种原生执行形态，沿用已有请求、属性、CostContext 和固定构造职责，不复制不成立的重绕属性。两份 TVF 参考的读取身份单独登记，不回填到早期 26 份参考中。

## 实际缺口与修复

- 原始 `range((SELECT 3))` 原生结果正确，但两档预算下 CBO 准入均失败。接入一元实现后，实际 CBO 构造及同图两次完整执行通过。
- 原生隐式输入 CAST 已构造物理 Projection，原 CBO 成本却漏计它。真实 TABLE bind 回调要求 INTEGER→BIGINT，两个定价根实际得到额外 CPU 0，预期为两行乘以 CAST、reference、Projection 共 3 个工作单位。共享 NativeTableInOutInputPlan 提取原有原生准备流程，以 checkpoint 遍历实际表达式；冻结程序贯穿最终定价、选择和固定构造，类型变化明确拒绝，构造时复制已绑定表达式。
- 带 finalize 的函数即使没有输入也能返回结果。优化器关闭时原生执行返回一行 0，默认 EmptyResultPullup 却删除整个 GET。共享规则现保留这类 GET；未改变回调执行器。
- 整数和 TIMESTAMP 的 range/generate_series 常量调用带有估计用 bind data，缺少 Copy 及能力声明。实现完整复制和 Equals，包含基数与继承的 column_ids；未放宽 opaque/live 或未声明复制能力的函数保护。
- 常量表函数源的未知回调状态曾被当成内存已知，四类源共 12 个断言复现严格请求仍选出方案。常量扫描与一元实现现在均保留 deferred/estimated 标记，严格已知内存请求拒绝。

Get-with-child 统计继续使用原生表函数策略，并明确消费选定孩子的统计，避免估计暂存 EmptyResult carrier。可扩张输出不继承孩子的最大基数；projected 输入按原绑定传播列域和来源。完整函数成本和输出基数校准仍归 A6。

## 验证范围

最终定向及相邻 11/11、0 跳过、4 秒。17 类形态 × 两档预算形成 34 个固定根，每根两次完整类型/元组执行，共 68 次重放，另有正常公共 CBO 查询。覆盖 range/generate_series、常量/子查询 TIMESTAMP、真实隐式 CAST、NULL/空输入、VARCHAR/LIST、标量/TABLE ordinality、2051 行跨块输入与 finalize。基础用例另有两档预算的固定物理图检查和两次重放。

受控孩子提供 128/8/64 三种合法估计及 10000 的 baseline，两档预算 × 开关剪枝检查相同胜者、实际父子统计/成本输入、原生定价和严格内存拒绝。源能力与实际固定物理图的 OrderPreservationRecursive、AllSourcesSupportBatchIndex 对照。此项的完整四行执行针对提取的固定逻辑计划；固定物理重放由上述矩阵单独证明，不通过修改 prepared statement 的重绑定标志制造证据。

非法布局/复制能力及冻结配方变更保护通过。真实 VARCHAR→BIGINT 运行错误在 PREPARE 时不提前求值；连续两次失败后更新数据，同一个预备语句两次返回 BIGINT 42。夹具遗漏 ResolveOperatorTypes、异常断言宏及头文件造成的编译/诊断失败，与生产 RED 分开记录。公共 SQL 的 SUM(INTEGER)→HUGEINT 参数需要显式 BIGINT CAST，已修正测试输入。完整 CBO 首轮的两个失败是把新接通的 range 当作“不支持”的过时负例；现先验证其准入，再明确移除复制声明，保留搜索前拒绝和 Window 固定构造检查。

稳定完整 CBO **684/684、0 跳过、159 秒**；新增公共 SQL 1/1、0 秒；受影响原生表函数/ordinality 共 21/21、0 跳过、4 秒；关闭优化器、warnings-as-errors、序列化配置各 1/1，原 ORDER 门 1/1。最终 **1028 份源码/测试、10 个运行文件、28 份参考**在各阶段一致，原有 43 份工作路径保留。早期较窄控制身份不回填为最终覆盖。

原 AVG 盈利性第 38 行仍失败。DISTINCT 本纪元为 20 通过/3 个计划门失败、7 秒：除原两项外，合法 range 进入 CBO 后，新暴露 `distinct_limit.test:107` 的 LIMITED_DISTINCT 候选缺口。它在此之前的结果检查通过，在该计划断言处停止；后续 CBO 语句不算已验证。相同文件在默认原生路径保持原断言并完整通过，1 秒。原生 plan_limit.cpp 在物理构造后改写子聚合，固定 CBO 配方不会据此重新选择算法；下一优先切片必须把 LIMITED_DISTINCT 作为真实候选接入选定统计、成本和固定构造，保留原断言，不用 fallback 关闭迁移。

证据见[结果与剩余门](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_table_in_out_v1/result.json)、[最终身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_table_in_out_v1/identity.json)和[原始/发布日志 SHA](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_table_in_out_v1/log_manifest.json)。共享原生准备的内联旧 CAST 实现已替换，不保留第二条生产构造路径。

## 仍开放的范围

raw Delim/LATERAL 的 owner 接入、完整 projected-input 组合、opaque/live/扩展来源、其他表函数/类型/策略、预算和取消边界、完整并行/重绑定/关闭生命周期及实际成本/资源校准仍须推进。原生不支持的 projected-input+finalize 组合保持拒绝。此次未运行显式四线程 JSON 压力文件，不把它算作已验证。

Task 8 的其余 Join、递归与共享状态、EXPRESSION_GET/CHUNK_GET/PIVOT/SECURE_VIEW、动作/扩展入口及全部规则继续开放。原 AVG 盈利性和三个 DISTINCT 计划门不因定向通过关闭；LIMITED_DISTINCT 为下一优先项。A6 的完整产品、框架穷举/剪枝、资源/并行/取消/恢复、固定候选实测及留出校准仍保持原范围。

## 远程集成

首次 push 遇到远程 20 个 Rocks 后端/测试及存储文档路径前进，已正常合并，无冲突。[集成核对](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_table_in_out_v1/integration.json)确认后端及 programs 关闭，六个所选构建目标的 Ninja 命令图不含 Rocks；变更与冻结源码和原有工作路径均无交集。合并前后 1028/10/28 身份及原有 43 份工作路径保留检查完全一致，复用本纪元证据，未机械重建，亦不声称运行或修复独立存储后端门。

## 三个外层参数和行号重置

2026-12-22，0b9370a9c62 加测试。沿用 FlattenDependentJoins::PushDownGet 生成的
projected_input、固定布局映射及原生 PhysicalTableInOutFunction 按输入行重置的 ordinality。
本批验证相关 range 左连接和 generate_series 横向展开，均为三个外层参数。
[cbo_a58_table_in_out_layouts] 先核对绑定后的 GET 透传列总数为 3，原有 17 种形态为 0。
再同时断言直接和客户端准入，以 0、300000 两档预算构造，逐根重放两次，对照原生类型和
包含重数的全部元组。新增 2 种形态共 4 个固定根、8 次执行。

projected_table_inputs.test 以不同于表列序的参数顺序读取重复键、负步长、NULL 和空范围。
PREPARE 的两个参数值覆盖包含终点的 2053 和 4101 行，按外层 id 检查计数、和、行号上下界
及每行与步长的关系。SQL 与 native_table_in_out.test 共 2 项、开发 CBO 下
table_in_out_unique_keys.test 1 项通过。重建测试扩展后与布局、拒绝及冻结三组 C++ 共 4 项
通过，无跳过。未发现上述输入的结果差异。带 finalize 的相关函数仍受原生限制，
本轮未验证第三方表函数或任意透传列置换。

## UNNEST 表函数与左侧输入过滤

bddfa6e5a88 加本轮改动。S0 q10 是 FROM 中的表函数。UnnestBindData::Copy 只复制输入类型，
UnnestInit 和 UnnestLocalInit 每次创建表达式与执行状态。沿用 range 的 supports_bind_data_copy，
保留一般 GET 准入限制。常量参数和关系输入继续按各自原生路径构造。

[cbo_a58_table_in_out_layouts] 加入 q10 原句、定长字符串数组、空列表、NULL 列表、
2051 行带序号的展开及查询输入。改前 6 例在 0、300000 两档均因 copy=0 未通过直接准入。
改后 12 个根同时通过直接和客户端准入，有胜者并完成固定构造，执行两次与原生全元组及类型一致。
客户端单次 profile 中 q10 两侧均返回 3，原生侧 56 项 optimizer 字段，CBO 侧只有 deliminator。
单次采样只核对分派。历史 q10 两侧均走原生，下一轮同版性能门必须重测。

相邻 lateral_unnest_over_left_rows.test:861 首次复验报非法列表转换。PlanLateralUnnest 已在绑定时
将此形态转为 LogicalUnnest。原生扫描先排除非法行，CBO 把 Filter 留在展开上方。这条路径与
表函数 GET 的复制声明独立。NormalizeInput 复用窗口过滤的投影穿透检查，识别 Filter 下的
LogicalUnnest，在进入 Memo 前按 FILTER_PUSHDOWN 开关调用原生 FilterPushdown。
PushdownUnnest 按绑定保留依赖展开列的条件，只下推可移动的输入条件。此步不消耗可选探索预算。
复验计划见扫描上的前缀范围。新增 unnest.test 在两档预算均检查过滤后结果及保留非法行时的异常。

Linux reldebug 串行构建，最高采样 72°C。最终 table-in-out 7 项 C++ 通过。
开发配置 SQL 两批 6+3 份通过，零跳过。包括 unnest、native_table_in_out、unnest_table_function、
unnest_aggregate、ordinality_constant、lateral_unnest_over_left_rows、native_window_rewrites、
shared_ranking_window 和 volatile_filter_join。未扩大其他表函数的复制声明。

## 固定列简单表函数与设置扫描

78c55420031 加本轮修改。SimpleTableFunction 的无参固定列重载使用空 SimpleBindData。
SimpleFunctionData::Copy 复制列类型和绑定数据，LogicalGet 的 TableFunction 持有 function_info，
扫描时才由 SimpleTableFunctionInit 创建结果集及游标。固定列重载登记复制能力。
带参数重载可能使用自定义绑定对象，只对完整复制 debug、deprecated 和 include_all 的
duckdb_settings 单独登记。保留 SimpleBindData::Equals 的保守语义，不据此合并不同扫描。

[cbo_simple_scans] 修改前两条正例在直接与客户端准入均失败。改后两入口均接受设置与连接数扫描，
未声明的 duckdb_secrets 仅绑定并验证拒绝。重复执行同一预处理语句时，连接数随第二个连接建立
和释放依次为 1、2、1，debug_cbo_budget 随 SET 读到 0 和 300000。保留原默认设置排序及 LIMIT 对照。

Linux reldebug 单任务构建与 C++ 定向验证最高采样 74°C。[cbo_client] 和 SimpleTableFunction*
合计 35 项通过。重链本地演示扩展，开发配置下 debug_deprecated_settings、test_connection_count、
duckdb_index_types、duckdb_log_types 四份 SQL 通过，均无跳过。后两份 LOAD 后注册优化器回调，
加载后的查询继续按原生路径核对，不能计入 CBO 覆盖。
