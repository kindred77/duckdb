# A5.5：产品编译入口的阶段策略

更新：2026-12-10。当前状态：本切片已验证；Task 7 / A5.5 已按[逐项审计](gporca_alignment_a5_5_audit.md)验收，A5/A6 整体未完成。

## 产品策略与配置所有权

CostBasedOptimizer 现通过 OptimizeStages 消费实际阶段策略。内部 CostBasedOptimizerOptions.stages
未设置时通常使用以下顺序，重复表上的分组 MARK 使用下述扩展顺序。显式设置时完整替换默认序列，显式空序列拒绝。

| 阶段 | 探索规则 | 可选工作额度 |
| --- | --- | --- |
| 0 | 空集合，保留所有原生物理实现能力 | min(查询总额度 / 8, 4096) |
| 1 | 全部查询级启用规则 | 同一查询预算的剩余额度 |

必需完整 incumbent 不消耗可选额度，之后先完成无逻辑探索的实现搜索，再开放昂贵变换。
两个阶段共享同一个 SearchBudget，不重置总计数；查询总额度为 0 时在阶段 0 返回原有完整 incumbent 与 BUDGET_WITH_PLAN。
1/8 和 4096 是确定的搜索分配策略，不是已经校准的性能结论；实际成本和性能仍由 A6 验收。
本切片没有新增 SQL 设置，debug_enable_cbo 默认仍为 false。

配置由优化器拥有，接受策略后再复制冻结；调用方后续修改自己的 options 不改变本次搜索。
产品入口和 Engine 共用 SearchStage::Validate：所有阶段 ID 必须有效且唯一，显式规则 ID 必须有效、在注册范围内且不重复。
显式序列在规范化、元数据/统计回调和必需 seed 前验证，后续阶段错误也不能留下已执行的规划回调。
原生规则提前注册只提供能力目录，不执行规则或查询元数据。

初始 incumbent 使用第一个配置阶段的 ID，避免先创建默认阶段 0 的无关上下文；初始上下文和 incumbent 诊断保持原合同。
阶段有效探索集合仍与查询级启用集合求交，物理工厂不会因空探索集合消失。

## 分组 MARK 的定价额度

2026-12-22。沿用 SearchStage、注册表和 SearchBudget。默认策略在规范化后的输入含 MARK、
至少两个带分组键的聚合以及重复表时，若聚合复用和 MARK 简化均启用且剩余额度 R 至少为 8，
保留阶段 0，随后按以下顺序执行。这个入口仅安排搜索优先级，具体改写仍需逐个绑定验证。

| 阶段 | 逻辑探索 | 可选工作上限 |
| --- | --- | --- |
| 1 | 聚合规则注册区间与查询启用集合的交集 | R / 8 |
| 2 | 所有查询启用规则 | R / 2 |
| 3 | 不再增加逻辑备选，按当前 Memo 定价 | 余量 |

R 在本次 SelectPlan 入口扣除前序输入的已用额度。规范化、各阶段共用总预算，没有重置。
显式配置仍先于回调完整校验。内置策略从已注册的规则 ID 构造，由 OptimizeStages 在执行前校验。
逻辑探索改变 Memo 版本时，旧统计与实现参数失效，末阶段仍须重新验证属性和成本。
阶段 2 若触及局部上限，整体仍按局部停止报告。比例是当前搜索策略，未作全域校准。
[原例和固定计划验证](gporca_alignment_a5_family_audit.md#第-34-项分组状态复用与跨阶段选胜)。

## 结果与停止语义

CostBasedOptimizerInfo.pre_search_work 记录进入阶段序列前已消耗的可选工作，包含规范化的计费。
与各阶段增量相加等于 optional_work，初始必需工作仍单列。
CostBasedOptimizerInfo.stages 拥有各阶段 ID、有效规则位图、结果状态、可选工作增量、是否有方案及成本，
不保留 Memo、provider 或 CostContext 的借用。阶段局部停止与查询总预算停止沿用已有优先级：
后续阶段耗尽查询总预算时整体返回 BUDGET，而非先前的 STAGE_LIMIT；否则曾局部停止的序列仍标为部分搜索。

search_finished 表示搜索调用已返回，预算停止或无方案也可以为 true；是否完整搜索由 outcome 判断。
局部停止且无完整方案使用单独的 stage work limit 错误，不能误报不可行或查询总预算耗尽。

## 验证与范围

初始仅增加配置/诊断类型与测试，实际产品尚未消费策略时，两项测试共 46 处失败：
16 个组合都没有阶段诊断，六类非法配置未拒绝并进入元数据及物理构造。
第一轮实现后非法配置及局部无方案用例通过；两个断言错误地要求局部状态覆盖后续查询总预算停止，
核对 Engine 与已有优先级合同后修正测试，保留生产逻辑，不增加额度来回避查询停止。

- 默认、显式两阶段、首阶段局部额度 0、显式无探索单阶段，分别组合查询额度 0/200000 和剪枝开关，共 16 个真实三表 Join 图。
- 核对策略复制、非默认首阶段身份、零额度上下文不增长、每阶段额度与总计数、实际 Join 探索及 incumbent 成本上界。
- 每图在释放优化器、Binder 和 Planner 后固定物理根执行两次，共 32 次；默认策略另有四次正常客户端查询。全部核对 INTEGER 三列及完整三行 (1,1,1)、(1,1,1)、(2,2,2)。
- 空序列、非法/重复阶段 ID、后续非法规则、默认无效规则 ID、重复规则 ID 六类错误，均验证真实 cardinality 回调计数为 0，且未 seed、未完成搜索、未构造物理图。
- 严格已知内存请求下局部 0 且无可行 seed，验证独立 STAGE_LIMIT_WITHOUT_PLAN、零工作、无物理图及准确错误。

[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_5_product_stages_v1/result.json)与[身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_5_product_stages_v1/identity.json)。
最终定向 **3/3、0 跳过、7 秒**，完整当前 CBO **602/602、0 跳过、142 秒**，计数重叠。
本批改变实际产品默认阶段顺序及共同策略预检，影响所有 CBO 入口/规则/原生族，
因此稳定后运行一次当前完整 CBO 门；不重复另跑已被覆盖的相邻门。完整 CBO 仍不能代替 A6 默认/配置和性能验收。

## 切片验收时的剩余范围

以下保留本切片当时的推进边界；Task 7 当前状态以[逐项审计](gporca_alignment_a5_5_audit.md)为准，不重新开启已完成项。

[成本目标切片](gporca_alignment_a5_5_cost_threshold.md)已补达到目标后结束后续阶段的合同。[时间限制](gporca_alignment_a5_5_stage_time.md)也已接入，Task 7 进入策略/生命周期/版本的逐项关闭审计。
Task 6 的其他相关/未知统计、重扫物化 owner 和阻塞/并发生命周期，Task 8 全族/规则/入口迁移及旧代码退出，
Task 9–10 完整框架/产品/配置/资源回归、成本校准与最终整分支 review 均保持开放。
