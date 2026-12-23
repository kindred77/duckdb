# A5：COUNT 统计规范化与公共聚合状态共享

本切片补充 Task 8 的聚合统计准备，不关闭完整聚合族、Task 8 或 A6。最终验证及原始日志见[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_count_statistics_v1/result.json)。

## 缺口与职责

物理候选准备原已使用选定子统计调用原生统计回调，因此本问题不是缺少 COUNT 的原生回调。缺口在逻辑候选：非空输入的 `COUNT(v)` 尚未规范化为 `COUNT(*)`，原生公共聚合消除无法在 Memo 搜索中共享两者。分组查询的独立原生统计传播加公共聚合消除能够生成单状态并返回 `(3,3)`；修改前的实际 CBO 搜索缺少此候选，形成运行 RED。分组夹具避免原生直接按精确存储基数求出整个无分组 COUNT，保留要验证的状态。

`native_aggregate_statistics` 作为独立探索规则消费 `STATISTICS_PROPAGATION` 策略，公共聚合消除继续独立消费 `COMMON_AGGREGATE`。只在真实匹配的 Projection/Filter/Order/GET 输入中调用原生 `NotNullExpressionAnalyzer` 证明列非空；其他输入边界保持 opaque，不把布局用 EMPTY carrier 当成真实空表。列统计从 unknown 开始，仅对证明成立的列设置 `CANNOT_HAVE_NULL_VALUES`，不编造基数、区间或 NDV。表达式转换继续调用原生 `StatisticsPropagator` 和 COUNT 回调，没有第二套 COUNT 语义。

逻辑候选必须同时满足表达式变化与原生 `HasRemovedExpressions()`；只修改函数错误模式等元数据的结果不发布。实际选定子统计后的物理准备仍负责元数据调整。此分工保留了原有溢出保护测试的严格“无额外候选”断言。原始候选、输出槽和 Memo 发生身份检查保持不变。

匹配、复制、生成、验证和发布沿用既有规则流程；已验证的局部停止不插入半成品、不重置查询工作额度。规则只发布完整候选；未改变的回调结果不增加候选。本功能切片提交时 checkpoint 位于聚合表达式边界；后续[递归表达式 checkpoint 切片](gporca_alignment_a5_count_statistics_bounds.md)已补实际 RED→GREEN 证据，不能用本切片三个局部额度测试代替该门。

## 验证范围

- 独立原生统计传播与公共聚合消除对照；实际 SearchEngine 的 current/baseline、有限成本及最小估计成本检查。
- 共享方案按固定配方构造真实 Hash/PerfectHash 聚合，检查只有一个 `count_star` 状态；同一物理图重复执行两次，两个 BIGINT 输出均为 3。
- 六个语义配置：可空输入、IS NOT NULL、比较过滤、DISTINCT、不同聚合 FILTER、空分组结果。原生对照与所有可执行固定逻辑选择逐个核对完整结果和类型；这些语义检查使用禁用优化后的逻辑执行，不冒充上述固定物理图证明。
- 八种独立/冻结/查询禁用策略及零查询预算；32/128/512 三个局部额度停止后保持 Memo 不变，并使用同一查询预算重新完成。
- 公共 SQL 额外覆盖 AVG/COUNT、NULL、过滤、DISTINCT、空结果、PREPARE 参数和插入后的重绑定。

最终格式化版本：定向/相邻 **44/44、0 跳过、11 秒**；完整 CBO **654/654、0 跳过、178 秒**。原生聚合范围 **206 通过、3 条件跳过、59 秒**（两个 longdouble、一个 TPCH 条件，跳过不算通过）。两项公共 SQL 正常配置 2/2；禁用优化器、warnings-as-errors、序列化配置各 2/2。原冗余排序配置门完整 1/1。

本纪元仍有 AVG 盈利性第 38 行计划断言失败，以及 DISTINCT 21 通过/2 个计划断言失败；失败后的后续语句不计已验证。没有修改这些断言，也没有为通过测试强选赢家。767 份源码/测试、8 个运行文件和 26 份参考文件在所有阶段前后一致，原有 43 份工作文件的保留检查通过。

## 未关闭范围

这不是完整统计传播规则迁移。复杂递归表达式的额度/中断门已由上述后续切片验证并增加默认空的原生 checkpoint，下一项为未使用状态清理；不据此声称所有内建回调内部计算均有硬额度。未使用聚合状态清理、完整函数/类型/策略及其余上下文、内在 VOLATILE 聚合、全族/入口/规则覆盖继续属于 Task 8。AVG 盈利性与 DISTINCT 原计划断言门按本次实际结果保留，不强选算法或修改原断言。A6 的穷举/剪枝、完整产品与资源生命周期、真实固定候选测量、留出成本校准及整分支最终审计仍须完成。

## 远程集成

首次 push 时远程增加 Rocks 节点默认策略和 Base 输入范围修复等提交，已正常合并。[集成核对](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_count_statistics_v1/integration.json)记录 22 个变更路径；其中 MySQL program 测试属于单独禁用目标。当前 Rocks/program 开关均为 OFF，Ninja 活跃闭包不包含这些目标；合并前后 767/8/26 身份及原有工作保留检查完全一致，因此沿用本纪元验证，没有机械重建或声称运行这些独立后端门。
