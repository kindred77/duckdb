# A5.4：CTE 顺序要求回推与实际重优化 Job

更新：2026-12-10。状态：本切片已验证；Task 6 / A5.4 及 A5/A6 整体未完成。

## 流程与原生适配

参考 GPORCA `FScheduleCTEOptimization`、`PrppCTEProducer` 与 `PrppRemapForCTE`：
先形成 producer/query 完整方案并定价，再将 query 交付属性映射成 producer 要求，调度额外优化并等待其完成。
本切片实现顺序属性，不把不同 consumer 列之间的 Join 等价当作 producer 列等价。

Native provider 仅返回要求数据；控制流仍由 `ExpressionOptimizationJob` 和既有 `SearchScheduler` 持有。
初始方案发布后，父 Job 创建 `OPTIMIZE_CTE` 子 Job，进入等待状态；子 Job 复用普通表达式优化流程，
只覆盖 producer 0 的要求，随后通过既有 child request 为 query 1 生成携带新 producer 帧的请求。
新 query context 完成后继续完整定价；父 Job 被依赖完成事件唤醒。
没有第二个优化器或调度队列，也不修改旧 CostContext。

同一父 Job 的重复要求去重，子 Job 标记禁止再次递归发起自身这轮回推；全部工作使用原查询预算。
预算耗尽可以停止新增优化，已发布的完整基线保留。
成本模型、构造配方和 winner 比较仍使用原生服务；新方案无收益时保留原 winner。

适配决定：从当前已定价、可执行的 sequence 组合生成可选要求，而不要求它先替换同成本的顶层 Sort incumbent。
这样可以继续探索合法的 CTE 优化空间；额外工作有界，最终 winner 仍独立按原生成本比较。
生产代码对 volatile、可能抛错、副作用和查询侧求值敏感屏障保持保守，跳过不安全的可选顺序回推，不拒绝原始 CTE 查询。

## 列映射与提取

沿选定 query 图传播原始 ColumnBinding 到 CTE 声明槽，再映射到 producer 物理 child group 的要求坐标；
投影仅追踪深度为零的直接列引用，不猜测计算表达式的单调性，也不读取 Join 等价集合。
无法映射的顺序位置终止可证明前缀，空前缀不触发重优化。

最终选择提取器维护词法可见 producer：consumer 帧必须与实际 producer child 0 指向同一选定方案。
即使两个方案统计人口相同，也拒绝一边替换 producer、另一边保留旧 query 帧的混合图。

## 验证

[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_reoptimization_v1/result.json)与[身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_reoptimization_v1/identity.json)。

- 初始两测试复现五处失败：四种正常预算组合没有重优化方案，混合图没有被拒绝；实现后通过。
- 零/正常预算 × 剪枝开关 × 单/双 consumer × 普通/序列 producer 共 16 组合，各固定根执行三次，共 48 次。
  每次比较独立 VALUES oracle 的全部六行或八行、两列，覆盖重复元组与 NULL；序列每次只求值六次，三次累计 6/12/18。
- 正常、无副作用路径实际创建 CTE 子 Job，父 Job 有 WAITING/RESUMED 事件；producer 要求为槽 0 ASC、1 DESC，query 使用新物理帧与新 context。
  双 consumer 的 `a.k=b.v` 不会把 producer 的 0/1 两列折叠成一列。
- 单 consumer 的新 query 无重复 Sort，原生成本与基线相等；winner 不比已验证的基线/重优化候选更贵。
  这不是实际性能加速或成本校准结论，双 consumer 不保证因 producer 排序就能省去全局排序。
- 第三测试按完整运行工作量选择有限预算切点，实际观察 CTE 子 Job 已创建但未完成；结果为 BUDGET_WITH_PLAN，
  预算没有重置，保留方案可完成提取与原生固定构造。该项是预算截断，不代表查询取消/关闭验收。
- 最终定向 3 项、相邻 213 项通过，0 跳过、30 秒（计数重叠）。
  128 源码、7 运行文件和 17 参考在验证前后相同，原有 43 份工作文件保留，范围格式及 diff 检查通过。
  沿用既有实际读取参考，不宣称统一上游版本或完整依赖闭包。
- 未机械重跑完整 CBO、默认/配置及性能门；Task 6 收尾与 A6 完整门继续有效。

## 后续

继续核对独立不同 consumer 要求组合和完整原生属性合同，集成最终执行模式、重扫物化、成本/内存所有权与资源拒绝。
未知统计边界、实际取消/关闭、其他相关/递归/特殊入口仍需验收；上述合同齐备后再接通主入口。
阶段策略、全族迁移及 A6 完整产品和成本校准范围不缩减。
