# A5：VOLATILE 聚合调用与别名发生身份

本切片补 Task 8 的绑定/求值身份合同，不关闭全部聚合函数/类型/策略、全族迁移或 A5/A6。

## 实际缺口与共享修复

测试通过 Catalog 正式注册一个声明为 VOLATILE 的聚合：状态及更新复用原生 COUNT，finalize 返回实际计数加上每次求值递增的序号，计数器由函数私有 shared info 持有。它的两个相同源调用必须独立求值；不是给现有逻辑计划手工改一个 volatility 标志。

原生公共聚合消除和 CBO 原有求值身份保护均已识别 VOLATILE，但 Binder 在进入 Memo 之前，无条件通过 aggregate_map 合并相同聚合。默认和 CBO 两配置都实际得到相同结果、只有一次 finalize，形成四个运行 RED。PREPARE 没有提前求值，原生 COUNT 载荷和返回类型检查均通过，故缺口在源调用身份而不是执行器返回值。

直接对 VOLATILE 跳过去重后，两个独立调用通过，但 `SELECT agg(v) AS a,a` 的同一个原调用被别名展开绑定两次，产生第二组四个真实 RED。最终修复在原生 SelectBindState 中，用原 SELECT 项和其 volatile 聚合绑定顺序建立每个源发生的独立表达式映射；原项绑定和别名展开使用栈作用域保存/恢复位置。相同别名可复用原发生，两个源调用及同一宏体的多次展开仍独立。不使用可能被宏复制的 SQL 位置充当身份。

一致性聚合继续使用原来的全局 aggregate_map；VOLATILE 的直接 HAVING 源调用不跨发生缓存。修复位于共享原生 Binder，CBO 的 Memo、token、等价校验、规则合法性、预算及固定配方均未放宽，也没有新建生产搜索路径或依赖 fallback 完成迁移。中间的简单“全部不去重”实现已直接替换。

## 实际执行与准入

14 类上下文在默认/CBO 两配置各 PREPARE 并执行两次，共 56 次重放；规划期 finalize 为零，完整值类型、原生 COUNT 载荷、求值次数和别名一致性均验证。包含 DISTINCT、FILTER、排序、空输入、直接/别名 HAVING、QUALIFY、嵌套别名、宏的重复调用/别名、同一宏体两次调用后再引用别名及 CTE。各类 CBO 配置还直接检查实际完整 Planner 产物的 CanOptimize/ShouldOptimize，不把配置打开当作准入证据。

分组固定图检查先以原生 CommonAggregateOptimizer 阳性对照保留两个 VOLATILE 状态，再由九组实际产品规则和真实 SearchEngine 搜索/定价。每个可执行成本根均检查 current/baseline、有限成本及胜者比较，按固定配方构造真实物理图，实际确认两个 VOLATILE 聚合状态；同一图执行两次，三个完整 BIGINT 元组含 NULL 分组正确，每次恰有六个新的 finalize。它不使用 SQL 重规划替代固定图执行。另验稳定 COUNT 仍共享一个状态，旁边两个 VOLATILE 调用保持两个状态。

新增普通 SQL 用真实 nextval 验证重复参数、FILTER、ORDER、别名、宏、HAVING、PREPARE 重放和空输入；默认及显式 CBO 配置均通过。这也覆盖聚合函数本身一致、但参数/过滤/排序表达式为 VOLATILE 的发生身份。

实际日志、身份及库存见[验收结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_intrinsic_volatile_aggregate_v1/result.json)。共享 Binder/布局修改后 13 个目标重建；最终加入准入检查和扩展夹具后 6 个目标重建。定向/相邻 **63/63、0 跳过、20 秒**，完整 CBO **674/674、0 跳过、185 秒**；公共 SQL 4/4、显式 CBO 新 SQL 1/1，禁用优化器、warnings-as-errors、序列化配置各 4/4，原冗余排序门 1/1。

共享 Binder 影响默认语义，因此扩大原生 SQL 范围到冻结的 393 个聚合/list/grouping/export、别名/HAVING、宏及预备语句文件。首次 385 通过、1 项扩展别名失败、7 条件跳过（另 1 部分跳过）。失败是 demo_double 扩展仍标记旧 DuckDB 版本，未执行到相关语义；重建它及测试实际使用的 explicit_schema_alias，补验该文件 1/1、3 秒。总计 386 通过、7 条件跳过；部分跳过为 struct_extract_macro.test 的 mode skip instable。条件项为 autocomplete 两项、longdouble 两项、quack/sqlite_scanner/tpch 各一项，均保留未验证状态。

原 385 项及公共 SQL 成功结果绑定初次 1004 源码/8 运行文件；之后只有新增 C++ 准入断言/测试模块及两个测试扩展发生变化。[身份桥接](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_intrinsic_volatile_aggregate_v1/native_reuse.json)确认所有原生核心/SQL 和实际运行文件一致，仅扩展别名测试引用这两个重建夹具，故补验实际失败消费者，未机械重跑其余 385 项。最终定向、完整 CBO 及配置门冻结 **1006 份源码/测试、10 个运行文件、26 份参考文件**，各阶段保持一致；原有 43 份工作文件保留检查通过。早期 802/8 控制身份不包含新增 Binder 文件，不回填成最终覆盖身份。格式检查通过。

原 AVG 盈利性第 38 行仍失败，DISTINCT 21 通过/2 个计划断言失败、9 秒；失败后的语句仍不算已验证。分组 UDF 夹具遗漏临时 finalize 输出长度，以及一次 audit 环境变量遗漏导致 63 项未运行的诊断，均与实际功能 RED 分开保留，未用夹具失败充当生产缺口。

## 继续保留的范围

完整函数/类型/策略、其余操作数/输入/消费者上下文、内在 VOLATILE 的其他 Window/相关/扩展形态及全部规则/族/入口仍开放。七个条件跳过和部分 instable 跳过不算已验证。原 AVG 盈利性和 DISTINCT 两个计划断言继续保留。完整 A6 的框架穷举/剪枝、默认与产品域、资源/并行/取消/重绑定/恢复、实际固定候选成本/资源/留出校准和最后整分支审计保持原范围。

## 远程集成

首次 push 遇到远程 pending insert 存储提交前进，已正常合并，无冲突。[集成核对](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_intrinsic_volatile_aggregate_v1/integration.json)记录 18 个 Rocks/测试/存储文档路径；后端及 programs 关闭，Ninja 不包含 Rocks，两个变动 SQL 属 rocks_catalog 且要求 rocksdb，不改变 CBO 范围。合并前后 1006/10/26 身份及原有 43 份文件保留检查完全一致，沿用本纪元证据；未机械重建，亦不声称运行或修复独立存储并发门。
