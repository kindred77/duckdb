# S3：属性、统计、成本与上下文搜索（实施中）

S3 尚未验收；S4 未实施。S2 最终完整回归与验收见 `s2_rules_search.md`。本记录只说明当前属性切片，不代表已经具备成本搜索或原生物理计划。

## 属性切片

- `properties.hpp/.cpp`：Required/Derived 使用稳定 group output slot 与原生 LogicalType，列布局另外由最终 recipe 保存；类型匹配显式包括 collation。
- `OrderSpec` 保留方向、NULL 方向、collation 和 local/global，按前缀满足，不把每个 worker 的局部顺序当作全局顺序。
- 相关环境保留原生 ColumnBinding、depth 与类型；派生实际依赖必须在请求环境内。rescan/replay/mark-restore 独立登记，不由其中一个布尔值推导其他能力。
- topology 区分 hosts 与 workers_per_host；distribution 保留 host/worker 作用域、keys、hash identity、NULL 合同与明确 placement。H>1 仅属性框架测试，没有可执行远端 Exchange。
- EnforceProperties 只生成 SORT/MATERIALIZE 的抽象需求，能力由注册实现明确提供；后续成本服务必须计价，S4 必须绑定实际 recipe。现在未创建 PhysicalOperator，也不宣称这些补齐已经执行验证。
- 六项测试先因缺少头文件真实编译 RED（`artifacts/s3/properties_initial_red.log`），首版 6 用例 / 38 断言通过（`properties_first_green.log`）。
- 两项补充用例真实行为 RED（`properties_edges_red.log`）：sort 不能继承输入 mark/restore；缺少 key 应不可补齐而非生成非法属性后抛错。修正使用注册 sort 的独立 rewindability，排序前核对输出键。
- 修正已构建并运行通过：8 用例 / 40 断言（`properties_edges_green.log`）；随后增加显式 sort mark/restore 能力的正例，最终全 CBO 102 用例 / 1651 断言通过（`properties_cbo_green.log`）。格式检查及 `git diff --check` 通过，typos 未安装明确跳过。
- 完整默认回归 session `34223` 已退出 0：9386 passed、218 require skipped、19 partially skipped，126 秒；`artifacts/s3/properties_verification.json` 为 passed，受测源码/二进制未变化。

## 剩余退出门

- 属性已通过专项/默认回归；完整 key/child request 与搜索集成仍待 S3.2。
- 查询拥有的只读统计服务、未知/过期/事务/参数版本验证。
- 原生成本服务、资源可行性、required-context 搜索、固定 child selection、失效/穷举/剪枝、incumbent/预算与取消。
- S4 原生实现候选和固定最终构造、统一入口、SQL 与资源/性能证据，保持原阶段范围。

属性首切片已验证；不等于整个 S3.1 或 S3 完成。下一项为查询级只读统计服务及事务/未知统计/参数重绑定版本测试，之后执行成本、上下文搜索和全部 S4 退出门。

## 查询级统计（实施中）

`NativeStatisticsProvider` 已接入标准构建，原生源 metadata 与节点局部估算保持只读，提供 optional rows/NDV、原生 NULL/range/nested BaseStatistics、source 和 width。事务/查询/参数/Memo 版本隔离，Catalog 变化报 stale。首轮投影丢 metadata 与 callback 改 Memo 均有真实失败/修复证据；当前 8 项统计测试 / 47 断言通过，`statistics_edges_green.log`。

完整统计切片尚未验收：正在测试事务内其他连接未提交状态、局部多算子估算和嵌套宽度；尚无当前版本全 CBO/默认回归。成本与上下文搜索、全部 S4 仍待实施。局部 layout carrier 和禁用聚合结构细化的决定见本机推进记录，不将 carrier 当真实空输入。

### 统计切片当前验证

- `statistics_scope_red.log`：事务内本地 INSERT 与另一连接未提交数据隔离、完整 Join/Filter/Aggregate/Order/Limit 估算首次通过；嵌套 STRUCT 宽度真实为 0，测试失败。
- 递归计算 STRUCT/ARRAY 的 inline storage，并增加 `has_variable_width` 明确 heap payload 未知；不把 type-size 当成实际平均字符串/list 字节数。新字段亦有缺接口编译 RED（`statistics_variable_width_red.log`）。
- 最终专项 `statistics_cbo_green.log`：113 用例 / 1712 断言全部通过。定向格式检查及 `git diff --check` 通过（typos 未安装，明确跳过）。
- 完整默认回归 session `7497` 正在运行，`statistics_verification.json` / `statistics_default_regression.log` 待终态；运行期间不修改受测源码和二进制，尚不作统计最终验收。

### S3.1 最终验证

`statistics_verification.json` 已为 passed：113 专项用例 / 1712 断言；完整默认回归 9397 passed、218 require skipped、19 partially skipped，123 秒，退出 0，受测源文件/二进制未变化。所有统计源码接标准构建，定向格式及 diff check 通过。以上关闭 S3.1 工作包；S3.2 成本、最佳上下文/子选择、穷举剪枝/预算及全部 S4 工作仍未实现，S3 阶段不标记完成。

## 成本基础（实施中）

`NativeCostModel`/`CostInput`/`CostEstimate` 已接标准构建；为初始非负、相加、relative-work 模型，无实际耗时标定，不把排序冒充执行性能。资源、local/global rows、build/probe/group state 与 child cost 显式记录。原语测试先编译 RED，实际发现 infinity 默认值、resident memory spill、遗漏 nested-loop build state、缺省聚合 state、阻塞 startup 低估等问题并逐项修复；原始日志和序列决定见本机推进记录。

当前修复构建 session `9096`，尚待全 CBO 和默认回归。真正的 required-context/BestPlan/search_engine、固定 child selection、版本隔离/失效、穷举/剪枝及 incumbent/预算/取消测试均未完成，S3.2/S3 不标记验收；全部 S4 仍保留。

### 成本基础当前 GREEN

最终全 CBO 127 用例 / 1813 断言通过，见 `cost_cbo_green.log`；包含 13 项成本框架测试和新增极端 ARRAY 统计宽度测试。定向格式与 diff check 通过（typos 未运行）。完整默认回归 session `53724` 运行中，`cost_verification.json` 待终态；S3.2 的上下文搜索/固定子计划/穷举/incumbent 等全部退出门仍未完成。

### 成本基础最终验证

`cost_verification.json` 为 passed：127 专项用例 / 1813 断言，完整默认回归 9411 passed、218 require skipped、19 partially skipped，124 秒，退出 0，受测源码/二进制未变化。成本基础切片已验证；S3.2 搜索、穷举和真正 native implementation 选择仍未实现，不将 relative work 单位冒充执行耗时或性能收益。

## 上下文搜索（实施中）

`search_engine.hpp/.cpp` 与framework测试已接标准构建。初版单best在父资源与更强子属性两项实际反例失败，现按derived properties保留cost/memory非支配前沿，父候选完整组合并固定child contexts；child request仅观察properties、可覆盖子环境。直接复用S2 scheduler依赖唤醒，mandatory seed与optional budget分离。

资源矩阵pruning开/关与手工3×2穷举已通过；reentry、empty exhausted batch及invalid execution profile均有实际失败/修复。当前最终构建session `70885`，尚待新边界、全CBO/默认回归及阶段审计。框架executable标记不是实际native PhysicalPlan；全部S4仍未实现，不提前验收S3。

## S3 退出门逐项审计

| 原要求 | 实际证据 | 判断 |
| --- | --- | --- |
| required/derived/satisfies/enforce，typed outputs/order/NULL/collation/correlation/rewind/topology | properties测试与真实RED修复；native stats/properties版本默认回归，slot alias/order选择及request完整key测试 | 已证明 |
| native只读统计、unknown/expired、事务/Catalog/参数与cache版本 | statistics_*日志、query-owned BaseStatistics、实际parameter SQL、query end stale、事务内私有数据隔离、Memo mutation/alias与极端width | 已证明 |
| Any/ordered不同winner、固定完整child contexts/implementations | search_first_run / search_seed_green / search_work_cbo_green；GetCandidate/derive冻结版本，返回shared const选择图 | 已证明（框架候选） |
| config/capability/resource/correlation/stat版本隔离，新增/合并失效 | context identity/env值、provider version、新候选、Memo merge、稳定slots；统计/参数query scopes前述证据 | 已证明 |
| 非负单调成本、global/local/CPU/bytes/build/probe/group/resources/children、重复调用 | NativeCostModel框架测试，finite/固定内存/阻塞startup真实RED；重复只放大local work，child cost不二次缩放，peak不随次数倍增 | 已证明当前相加模型 |
| 下界/pruning/完整小空间、unknown/resource拒绝/tie | 手工3×2 Cartesian、4memory limits、pruning开关对照；非最便宜子方案反例与强属性反例RED→GREEN；同cost完整child tie | 已证明当前模型 |
| incumbent/预算/NoPlan/seed infeasible/真实取消与错误 | quota0..32、无seed vs无可行集合、registered seed独立生命周期；native interrupt/error/reentry/schema/cycle及profile校验 | 已证明（框架seed） |
| 工作预算覆盖组合和前沿，mandatory不重置optional | 572比较仅60 GEN真实RED，optional比较/tie纳入GEN后通过；mandatory CreateIncumbent不消费optional有断言 | 已证明 |
| 格式、完整标准构建和默认回归 | 148 CBO用例/2345断言，格式/diff通过；s3_final_verification.json为passed，9432 passed/218 skipped/19 partially，122秒，源码和二进制不变 | 已证明 |

前沿仅在相同derived properties且成本/峰值内存/unknown-memory/tie上证明支配时删除；父请求回调只观察前序properties，不能以实现ID/隐藏cost偏好破坏此证明。资源矩阵和稳定tie已验证单一标量best不足以完成组合选择。子环境（含correlation和executions）固定入每条child key。

这些是S3框架可行候选，不是实际native PhysicalOperator/PhysicalPlan；人工work排序不提供真实执行性能证据。全部S4 native recipe/factory/入口/SQL与资源/性能记录和整体独立审查仍未实现。

### S3 最终验收

上述逐项审计及最终回归已关闭 S3。S4 仍需完整实施，框架 seed 不是原生可执行验收；不以成本 work 排序宣称实际加速。

### S4集成发现的未知零行边界

原生candidate资源合同接入后，新反例证明未知rows的数值估计为0不能推出已知零状态内存（`artifacts/s4/candidates_zero_memory_red.log`）。模型已分别保留build/groups/sort/materialize行数未知的memory标记，不被零估算抹掉；已知空输入仍可行。修复成本与候选专项29项/584断言GREEN，S4 candidates_verification.json已为passed：169个CBO/3037断言，默认9453 passed/218 skipped/19 partially，123秒，源码/二进制不变；不修改相对work模型或宣称真实耗时性能。
