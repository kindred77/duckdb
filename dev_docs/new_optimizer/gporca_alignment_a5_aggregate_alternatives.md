# Task 8：原生聚合等价候选与共享输入准备

状态：**基础候选接入切片已验证；完整聚合族、Task 8、A5/A6 未关闭**。
基线 `3e2611a06ba`；[验收结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_native_aggregate_alternatives_v1/result.json)、[源码/运行/参考身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_native_aggregate_alternatives_v1/identity.json)。

## 框架与原生职责

保留现有 single-side aggregate pushdown，追加 `native_aggregate_functions` 和 `native_distinct_aggregate_stages`。
有界 Binding/NativeRuleFragment 复制匹配区域，分别调用原生 AggregateFunctionRewriter 和 MultiStageAggregateRewriter，再按原输出槽映射发布完整等价候选；原始表达式继续留在 Group。
阶段策略、原生禁用选项、共享预算及原子候选发布仍由原有 Job/搜索框架处理。实际选定子统计、current/baseline、成本及固定配方继续经过同一 SearchEngine 和原生构造器，不强选原 RBO 算法。

原生多阶段 DISTINCT 可产生共享 CTE。候选捕获现在允许由该候选实际 producer 拥有的非递归 consumer：producer 输入的完整类型/列数必须匹配，consumer 只能在 query 孩子作用域引用该 owner，类型含 collation 校验，且列名数量正确。
producer 自身不获得对自己的可见性；不同 owner、越界作用域、递归/不兼容 consumer 均拒绝。
这不放宽原有输入边界：任意新 GET、替换的 dummy/empty 边界仍拒绝。

## volatile 输入与求值身份

原生 StageVolatileAggregateInputs 把 group key、参数、ORDER BY 和 FILTER 的 volatile 表达式移入一次求值的输入投影。
若等到 Memo 内才搬移，原聚合节点的求值 token 会变为新 producer 投影的 token，严格的 occurrence 比较会拒绝该变换。

本次在已有 NormalizeInput、进入 Memo **之前**调用同一原生 helper；原始候选和改写候选由此共享相同输入 Group 和求值身份。
准备遍历受节点/深度与中断检查约束，计入 mandatory work，不消耗可选额度；尊重全局与原生聚合改写开关，保持结果类型/绑定，重复准备不再建立新暂存投影。
Memo 的 occurrence 检查、token 和等价合并限制均未修改，也没有新增证明豁免。
直接向底层 Memo 填入未准备的 volatile 聚合时，新规则安全拒绝变换，原始表达式保持可用；标准 SQL/CBO/SQL driver 使用既有 NormalizeInput 入口。
聚合函数自身被声明为 VOLATILE 的情况不同于 volatile 标量输入；后续[发生身份切片](gporca_alignment_a5_intrinsic_volatile_aggregate.md)已补共享 Binder 的源调用/别名缺口及列举上下文，其他 Window/相关/扩展等范围仍须审计，不以本页准备步骤声称已全部迁移。

## 验证及范围

- 功能 RED：九组原生改写阳性对照的完整类型/元组正确，但注册候选缺失共 18 处检查失败；另一个真实序列对照得到 count=5、sum=70、currval=5 后，Memo 内暂存触发 occurrence 拒绝。原始失败证据保留。
- 九组包括 AVG/COUNT、SUM 常量项、排序 LIST、单/多 DISTINCT、FILTER、NOCASE、空输入、NULL group key。完整搜索保留并实际定价原始和改写根，校验 current/baseline、有限成本及胜者比较；每个可行根以 NativePlanSelection/NativePhysicalPlanBuilder 构造，同一固定图执行两次，按独立类型/元组集合检查。
- 固定图通过测试专用 typed sink 和真实 Executor 执行，遵循 CancelTasks 排空后 Reset/析构的原生生命周期；没有 SQL 重规划或改动公共 PREPARE 的重绑定标志。首次夹具漏排空导致的一次异常终止、隔离诊断、后续正常回归均保留，不能用调试器运行替代正常门。
- CTE 正例及五个所有权/布局反例、十组规则禁用/预算控制、五组准备开关/零可选额度/不求值控制通过。
- 七种公共 SQL × 零/正常预算，共 14 组真实完整 Planner 的 Can/Should/CBO 物理构造检查，以及 28 次正常 PREPARE/Execute。覆盖独立序列、volatile FILTER、恒假 FILTER、有序 FIRST、计算键和空输入；校验完整结果及精确序列调用次数，保留表查询正常重绑定。
- 定向及相邻 **23/23、0 跳过**；完整当前 CBO **632/632、0 跳过，132 秒**。新增 SQL 文件单独通过，disable_optimizer、warnings_as_errors、verify_serializer 各 **1/1、0 跳过**。配置门使用真正 SQL 文件，不能以被配置排除的 C++ 测试代替。
- 所有最终门和附加排序复核匹配 728 源码/测试/配置、8 运行文件、26 参考文件。原有 42 文件字节保持，另一个头文件的原用户差异仍可经三次远程合并逆向恢复。RED 与最终 C++ 纪元的身份可从结果中的差异重建。
- 本次只修改 CBO 接入及其测试；未重跑不受影响的完整 API/默认产品门，不把旧纪元结果当成本纪元完整 A6 证据。

## DISTINCT 多分支跨阶段恢复

- `[cbo_distinct_resume]` 用同一搜索重复设置 STOP_SEARCH。16 个不同去重键生成共享输入；
  分组版本另加普通 COUNT(*) 和复用首个去重键的 SUM，输入包含 NULL 分组。
  原先每阶段 63、64、65 工作单位的六组搜索均在 128 个阶段后仍未完成。
- 复用原生 MultiStageAggregateRewriter 的候选判断、键与排序规则比较、过滤提取和分支构造。
  在一次绑定内保留当前聚合、已生成的键、比较位置、过滤器、分支及输出位置。
  分支合并时保留已接入的子树和待校验状态，暂停后从形状检查栈继续，不再次移动分支。
  最终投影按原槽序恢复，单输入规则统一执行最终形状校验、类型解析及候选发布。
- `ResumeCandidateCapture` 允许一个冻结输入展开成带物化 CTE 的树。
  转移所有权前按访问顺序累计节点、边界和 CTE 消费列的工作量。捕获仍检查生产者作用域、
  列数、排序规则及类型。单步捕获和直接捕获均验证合法输入，以及错误所有者、类型不匹配、
  递归引用、生产者缺失、生产者自引用五种拒绝情形。
- 六组搜索均要求每阶段不超额，首次发布前 Memo 版本不变，128 个阶段内完成并只发布一个候选。
  禁用后续优化，将该候选与重新解析输出类型的原始聚合计划逐列对照，按 NULL 安全的组键匹配行。
  另以不同 FILTER、不同去重键和普通 SUM 测试原生生成检查点，每次只放行一次，
  与连续生成工作数相同，输出为 3、2、3、7。
- 73 项定向测试和 626 项相邻回归均通过，无跳过。72 条宽聚合计划记录与基线逐字节一致。
- 恢复仅覆盖单聚合和冻结输入。单个分支构造、表达式复制、所有权转移后的捕获和类型解析
  内部的墙钟时间未单独限定。候选存在与结果一致不能替代额外 CBO 配置下的物理计划选择验收。

## 继续保持的待办与失败

1. 原 DISTINCT SQL 当前在额外 CBO 配置下 23 份普通文件全部通过，见[受限 DISTINCT 分组键定价](gporca_alignment_a5_limited_distinct.md#阈值处的分组键投影定价)。基础切片当时为 **21 通过、2 个计划断言失败**：`distinct_aggregate_rewrite.test:36` 的 CTE/direct fanout 和 `distinct_ungrouped_filter_plan.test:13` 的过滤/去重形态。基础候选已接入，后续仍需完整上下文/策略覆盖及真实成本、资源与留出校准；不能以强选 RBO 胜者满足同形断言。
2. 基础切片当时 `remove_redundant_order.test:29` 失败，CBO 选择的 COUNT/AVG 图保留子排序。当时 AVG 输入仍是 opaque Group；后续[输入上下文切片](gporca_alignment_a5_aggregate_contexts.md)已补原生排序/非空处理，原文件整份通过，当前状态以该切片为准。
3. grouped AVG 从真实 GET/Filter 获得非空证明已由[输入上下文](gporca_alignment_a5_aggregate_contexts.md)补齐；完整聚合状态共享、其余函数/类型/策略、grouping/相关形态、聚合函数自身的 VOLATILE、全部顶层/表达式规则及旧接口退出，继续按完整矩阵迁移。opaque layout 不能伪造非空性或代表统计。
4. Task 8 的其他 Join、表输入、递归/共享状态、动作/扩展和全部入口不缩减；Task 9–10 完整 A6 仍须框架穷举/剪枝、完整产品/配置、资源/并行/取消/重绑定/恢复及性能校准，最终全分支独立审查另行完成。

## 远程集成

功能提交 `d7ebaf0ff4e` 首次 push 因远程前进而拒绝；已正常合并 `b968f45b265`，无冲突。远程差异仅九个 Rocks 扫描/测试及存储文档文件；当前后端 OFF，ninja 不含对应源码。合并后 728/8/26 和原有用户工作保持身份完全一致，632 门仍绑定相同活跃代码与运行文件。未机械重建/重复测试，也未把未运行的 Rocks 测试计通过，见[集成记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_native_aggregate_alternatives_v1/integration.json)。

第二次 push 又遇远程前进，随后正常合并 `c08e010cfaa`（Rocks 多 rowgroup 基础文件及相关存储文档，共六个路径），并已 push `3e2aa679064`。对应后端仍 OFF，合并后全部验证/用户保留身份再次完全一致；未运行的后端测试不计通过。集成记录保留两次合并的独立范围。

后续聚合输入上下文及最新 642/642 证据见[专页](gporca_alignment_a5_aggregate_contexts.md)；本页 632 和输入布局限制保留为基础切片的历史纪元，不重复开启已修复的排序缺口。
