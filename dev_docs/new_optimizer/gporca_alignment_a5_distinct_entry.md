# Task 8：DISTINCT 原生准备与逻辑计划入口

状态：当前入口切片已验证；**DISTINCT 全族、Task 8、完整 A5/A6 未关闭**。
后续[冗余排序规则接入](gporca_alignment_a5_redundant_order.md)已修复下文第一项历史失败；最新 DISTINCT CBO SQL 门为 21 通过/2 个聚合计划断言失败。本文其余计数保持原入口切片纪元。
[后续聚合基础候选](gporca_alignment_a5_aggregate_alternatives.md)已验证共享 CTE 及 volatile 输入准备，原 DISTINCT 全门仍保留上述两个失败。
基线为 `d948e7849bc`，结果及身份见[验收记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_family_distinct_entry_v1/result.json)。

## 原生流程与修改

公共 DISTINCT / DISTINCT ON SQL 已由 `Binder::PlanDistinct` 转为分组聚合、FIRST/ordered FIRST 和恢复投影。
旧库存根据 snapshot 没有 LOGICAL_DISTINCT 推断公共 SQL 缺口，证据不足，本次纠正。
有效的旧 LogicalDistinct 仍可通过 LogicalPlanStatement、序列化及原生物理分派执行；十个原生阳性对照通过后，完整 Planner 的 CBO 准入十次失败，构成本次功能 RED。

将原 Binder 的准备算法提取为共享 `PlanDistinctAsAggregate`。Binder 保留结果索引、ORDER/LIMIT 和 TRY 子查询元数据处理；分组引用按完整 ColumnBinding 匹配。
完整、参数已绑定的 Planner 在只读 CBO 准入前，用相同原生服务准备旧逻辑节点。实际孩子绑定映射只重写父节点自身表达式，再按真实输出位置向上传递，保持投影屏障及 Join 另一侧布局。
原生聚合统计、成本和固定物理构造继续共用，不添加第二套 DISTINCT 算法或成本模型。

准备前只读检查实际 DISTINCT 祖先路径的布局及表达式阶段；普通 SQL 不读取无关分支的绑定。
直接位置键已按下文迁移。未知绑定接口或布局不完整输入仍跳过降层，不保证后续原生规则可接受。
原生 `CreatePlan(LogicalDistinct)` 仍有实际用途：上述输入，以及在 Planner 准备之后由 optimizer extension 引入的节点。
因此当前不能删除该分派；只有这些入口也有经过验证的替代协议后才能退出。扩展准入仍归 Task 8。

## 验证范围

- 两个新增用例：公共 SQL 七种形态 × 零/正常预算，共 14 组、42 次正常公共执行；旧逻辑输入五种形态 × 两预算，共十个原生阳性对照及 30 次 CBO 公共执行。
- 覆盖 NULL、嵌套 LIST、重复键、计算键、collation、有序 FIRST、无显式 ORDER 的输入顺序、空输入和 nextval 求值次数；旧节点另验父 Filter/投影及 Join 单侧绑定传播。核对完整独立类型/元组 oracle、真实 CBO 构造与准备后的原生形态。
- 表查询正常 PREPARE 的重绑定合同保留；不以指针相同证明公共执行复用了固定根。
- 一致构建十个目标通过；定向 2/2、原生 DISTINCT 23/23、SQL 导出 206/206、API 819/819、完整 CBO 624/624，均 0 跳过。
- warnings 和 serializer 配置各 23/23；disable_optimizer 实际 22/22，运行器报告 0 跳过，但原配置预先排除了 `distinct_ungrouped_filter_plan.test`，该项不计通过。未修改配置或原 SQL 断言。
- 全部门绑定同一冻结源码/运行/参考身份；验证身份为 721 源码/测试/配置、8 运行文件、26 参考文件。原有 42 文件字节保持，另一个头文件的原用户差异保持并可经三个远程合并逆向还原。RED 与定向 GREEN 的身份差异可从结果记录重建。
- 初次测试构建的比较表达式构造错误，以及首次生产构建缺少显式 column_binding_map 头文件，均是构建失败，不当作功能 RED；修正后才运行上述测试。

## 历史规则缺口与当时的下一步

额外开启 CBO 的原 DISTINCT SQL 门为 **20 通过、3 个计划断言失败**，原始失败日志保留。失败前未观察到值差异；这些文件在失败之后的语句尚未全部执行，不能据此声称语义门全通过。

1. `distinct_planned_as_aggregate.test:41`：CBO 未接原生 REDUNDANT_ORDER 流程，普通 DISTINCT 下保留冗余 ORDER。
2. `distinct_aggregate_rewrite.test:36`：原生无条件 DISTINCT 聚合改写产生 CTE/direct fanout，当前 CBO 未提供对应逻辑候选。
3. `distinct_ungrouped_filter_plan.test:13`：原生先过滤、去重再聚合的计划形态尚未覆盖。

后续先接原生冗余排序语义和禁用策略，再补 DISTINCT 聚合的真实等价候选、共享预算/身份、统计及固定执行、剪枝与成本验证。
不能为了同形断言强选原 RBO 胜者；不同成本模型不要求任意等价计划同形。三个原始失败继续作为 Task 8 规则范围证据，不修改断言掩盖缺口。
其余表函数、Join、递归/共享状态、动作/扩展、全部规则及完整 A6 门继续按原计划推进。

## 直接位置键复核（2026-12-22）

旧逻辑输入将去重键和排序键直接写成 BoundReferenceExpression 时，5 种形态乘两档预算均在
原生对照的 BaseColumnPruner::VisitReplace 报内部错误。原生物理分派接受位置键不能证明
逻辑优化阶段也可接受，撤回此前对这类回退的兼容性判断。

PrepareDistinctOperators 在改写前检查整条相关路径。LogicalDistinct 与孩子的输出顺序相同，
仅将直接键按位置恢复为有效且唯一的子列绑定，保留别名、类型与位置来源。越界或类型不符报
InvalidInputException。随后使用原有自底向上绑定替换和聚合降层。本轮嵌套表达式和祖先中的
位置引用、缺失或有歧义的绑定仍不转换。扩展后插入的节点不在本项范围。

Linux reldebug 下 [cbo_a5_distinct_legacy]、[cbo_a5_distinct_entry] 共 3 项通过。
旧入口覆盖两种引用、五种形态和 0/300000 两档预算，逐组核对原生结果、CBO 准入、固定构造与三次公共执行。
另验越界和错误类型。test/sql/aggregate/distinct 下 23 份 SQL 默认与
a6_grouped_distinct_work_v1/original_cbo_config.json 各通过 23 份，均零跳过，原断言不变。

## 计算键中的位置引用（2026-12-22）

在旧输入的 DISTINCT ON 去重键与排序键上同时加 INTEGER 到 BIGINT 的 CAST，
两档预算都在原生对照触发 BaseColumnPruner 内部错误。改用 ExpressionIterator 遍历键内的
位置引用，仍在整条路径验证完毕后一次替换。遍历器不进入使用独立参数槽的 lambda 函数体。
祖先算子的位置引用不应用 DISTINCT 的列映射。

Linux reldebug 定向 3 项通过，旧输入扩大至六种形态、两种引用和两档预算。计算键与直接键
使用相同的独立结果预期，核对 NULL 顺序、返回列类型和实际执行。默认与原预算开发 CBO
各通过 23 份 DISTINCT SQL，零跳过。至此停止扩展键组合。
