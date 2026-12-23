# A5.4：默认相关 SQL 的真实 CBO 客户端搜索

范围：默认 Planner 去相关化后的 LATERAL 分组、EXISTS、NOT EXISTS、标量 SUM/COUNT；保留原生 CTE、选择上下文和执行器，不直接开放 raw outer depth 或引入另一套相关执行。

## 实际缺口与修复

原有相关 LATERAL 固定执行测试显式指定 Hash/Nested Loop 配方；显式 WITH CTE 的客户端测试也不能证明普通相关 SQL 已经经过实际 Memo 搜索。新用例让完整 Planner 输出先通过 CanOptimize/ShouldOptimize，再由真实 CBO 搜索、定价、提取并构造。五种形式 × 可选预算 0/300000 共十组合。

EXISTS/NOT EXISTS 的普通比较 MARK Join 保留两列 mark_types，但已没有 duplicate-elimination 执行状态。旧构造门把非空 mark_types 一概当成 Delim 状态拒绝。现在仅接受 HASH 实现、mark_types 与条件数相等、逐项匹配的 null-safe 列键。原生 Hash Join 在该形态不创建额外的 correlated-count 分组状态，既有状态/成本描述继续适用。额外 ANY 分组状态、类型不符、非 null-safe 键、Nested Loop 和 duplicate-elimination 仍拒绝；原生构造继续接收固定元数据。

COUNT 会产生 LEFT ON TRUE，右侧直接为无分组聚合；原生语义保证成功执行时恰好一行，包括空输入 COUNT=0。现在在同一 CBO 准备阶段、导入 Memo 前将该严格形态转换为 LogicalCrossProduct，保留输出绑定、类型和已有估计提示。门要求无投影裁剪、额外条件或特殊状态；分组聚合、可能为空的右侧都不借用这个证明。转换只用构造语义，不以估计一行替代保证。

准备阶段先验证搜索阶段策略，清除旧 CTE filter dependency 后再转换；遍历有 mandatory work、深度/节点限额及原生中断检查。转换后的 Memo、Job、CostContext、配方和构造使用已有 CrossProduct 实现，不在固定构造时另选算法，也不调用整套旧优化器。

## 客户端执行证明

直接 CBO 搜索要求 physical_built 和完整 incumbent，记录选定物理算子序列后释放优化器/图。配置和目录保持不变，由正常 Connection.Prepare 编译并执行三次，每次物理序列必须匹配真实 CBO 选择，collector 核对物理序列，原生读取表的 SQL PREPARE 继续要求重绑定；没有手工替换正常客户端图或强选 Join 内核。

十组合共 30 次正常预备图执行，独立 VALUES oracle 核对完整类型、名称和元组，包括外层重复键、NULL、LIST 内 NULL/空列表、无匹配 SUM 的 NULL 与 COUNT 的零。两个附加用例保护纯键 MARK 的构造边界和空/分组右侧不能当作 singleton 的边界。

Planner post-bind 回调发生在完整去相关化之前，不能拿所有回调的 ShouldOptimize 结果冒充最终准入。最初的泛化观察器因此误计未准备好的计划，已移除；原有 CTE 专用观察器保持原样。本证据依靠完整 Planner 的实际 Can/Should、真实搜索、未变化的客户端编译分支以及正常图/完整执行，不依赖该临时观察器。

原生完整比较 Join 服务仍保守估计部分形态；本切片不宣称 A6 成本校准、全部相关/量词形态或非默认 Delim 已完成。Task 6 逐项审计和 Task 8–10 继续开放，默认 CBO 开关不变。

## 验证记录

- 初始六处真实准入失败与四处观察器夹具错误分开记录；移除不适用观察器后，六处准入失败仍复现。新增构造边界用例后，最终功能 RED 为 **两项失败、七处检查失败**；空/分组右侧负回归已通过。
- 修复后定向 **3 项通过**；客户端/固定构造相邻 **29 项通过、0 跳过，4 秒**。
- 由于本次修改公共准入、准备和构造能力，在稳定源码上运行完整当前 CBO：**621/621、0 跳过，167 秒**。它包含此前 Aggregate、完整 Join 外部统计和 CTE 外部中断切片；不是 A6 默认/配置或全 SQL 产品门的替代。
- 定向、相邻及完整门前后 166 份源码/测试、7 运行文件与 26 参考身份一致，原有 43 工作文件保持，定向格式及 diff 检查通过。见[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_correlated_client_v1/result.json)和[身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_correlated_client_v1/identity.json)。

准备阶段新增一次有界线性遍历，规划开销与新形态的实际成本排名继续由 A6 测量；此处不把通过总数或计时变化当成性能结论。


后续更新：[相关量词 MARK](gporca_alignment_a5_4_quantified_mark.md)已接通额外分组计数状态的选定统计、成本及资源合同，并验证正常客户端量词执行。上文额外 ANY 拒绝仅记录本切片当时边界；新能力仍要求 typed null-safe HASH 前缀及至多一个标准比较，不放宽其余保护。

入口审计校正：此前根地址相同不足以证明固定图复用；原始结果保留其历史身份，30 次正常公共执行不作为固定图证据。当前测试已改为明确检查原生重绑定合同，见[Task 8 入口审计](gporca_alignment_a5_mandatory_entry.md)。独立选定图构造/执行证据另行保留。
