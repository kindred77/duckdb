# A5.4：选定 CTE producer 的物理上下文与 consumer 属性

更新：2026-12-10。状态：本切片已验证；Task 6 / A5.4、A5/A6 整体仍未完成。

## 原生合同与实现

核对 GPORCA 的 `CJobGroupExpressionOptimization::FScheduleCTEOptimization`、
`COptimizationContext::PrppCTEProducer` 和 `CReqdPropPlan::PrppRemapForCTE`：consumer 方案形成后，将有效交付属性映射回 producer，再调度重优化。
本切片先接通必要的选定物理上下文，尚未实现该回推/重优化流程。

新增独立 `CTEPlanInput`，以不可变的已完成 producer CostContext 表示选定物理方案，沿既有 query 子请求传播；统计人口仍使用原 `CTEStatisticsInput`。
物理上下文进入请求相等性与 hash，同一统计人口下不同 producer 方案不再混用 consumer 请求。
规范化重复输入，并校验已完成状态、provider、统计版本、阶段及 current/baseline 人口匹配；不同 producer 争用同一 CTE ID 时拒绝。

通过统计服务的已有缓存读取声明 producer group，按证明过的槽映射将 producer 排序重绑定到 consumer。
CTE scan 的候选资格延后到选定上下文可用时检查；既有普通 Sort fallback 保留。
已排序 producer 可直接满足 consumer 顺序，无需再添一层 Sort。

原生 `plan_cte` 在 producer 构造后，根据 `OrderPreservationRecursive`、`PreserveInsertionOrder` 和 `UseBatchIndex` 设置源声明及 exchange。
这些声明由选定 producer、保序设置和线程策略确定，**不要求最终 streaming/hybrid 管线模式已固定**。
CBO 复用已有冻结线程策略（改用通用字段名 `native_threads`）派生相同声明；公共源属性查询沿选定 producer 配方重新计算。
没有选定物理上下文时仍保留未知属性，精确 batch 要求不能取得方案。
这替代前一切片对所有 CTE scan 临时统一保留未知的处理；粗物化成本及 deferred 内存估计不因源声明已知而升级为硬资源证明。

## 验证

[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_properties_v1/result.json)与[身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_properties_v1/identity.json)。

| 检查 | 结果 |
| --- | --- |
| 单/双线程 × 保序开关 × 有序/无序 producer | 八组合的 CBO 与原生 scan 源声明一致，执行前后均检查 |
| 固定物理执行 | 八组合各三次，共 24 次；完整五行两列，含重复元组与 NULL |
| 有序结果与无序 bag | 有序 producer 逐行对照；其余逐元组匹配并核对重复次数 |
| 相同统计、不同 producer | consumer context 不同，旧方案及其属性保持不变 |
| producer 列槽置换 | 0/1 与 1/0 两布局均恢复 consumer 的 0/1 排序槽 |
| 已有 producer 排序 | consumer 直接选择 scan，无额外排序 enforcer |
| 缺失/非法物理输入 | 缺失帧的 batch 请求无解；空 producer、缺失人口、冲突 producer 与跨阶段输入拒绝 |
| 既有内部 CTE 搜索 | 共享/序列 producer 的 12 次固定执行及成本资源检查继续通过 |

初始两个测试复现 17 处功能失败。首轮实现通过八配置及原内部搜索；新增置换夹具因独立绑定产生不同扫描发生，被 Memo 正确拒绝。
改为在同一已有 child group 上捕获反向投影，生产身份检查未放宽；这次夹具错误不计功能 RED。

最终定向 4 项、相邻 200 项通过，0 跳过、36 秒（计数重叠）。
128 源码、7 运行文件和 17 份实际读取参考在验证前后相同；原有 43 份工作文件保留，范围格式及 diff 检查通过。
新增四份参考为本批实际读取快照，非统一 A0/上游版本，也不宣称完整依赖闭包。
未机械重跑完整 CBO、默认/配置及性能门，Task 6 收尾与 A6 完整门仍有效。

## 后续

继续 consumer 有效要求回推、producer 重优化与 CTE 依赖 Job 等待/恢复。
最终管线模式、重扫物化属性、成本/内存所有权、未知统计、资源拒绝及取消/关闭仍须完成，再接通主入口。
其他相关/递归/特殊入口、阶段策略、全族迁移及 A6 完整产品和成本验收范围不缩减。
