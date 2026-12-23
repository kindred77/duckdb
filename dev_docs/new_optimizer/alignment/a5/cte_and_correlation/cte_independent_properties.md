# A5.4：独立 consumer 要求与 Sort 属性保留

更新：2026-12-10。状态：本切片已验证；Task 6 / A5.4 与 A5/A6 整体未完成。

## 缺陷与修复

同一 CTE producer 按 k ASC 交付时，consumer A 可直接满足 k ASC，而 consumer B 的 v DESC NULLS FIRST 应由自己的 Sort 补齐。
新增实际 Memo/Engine 回归在零/正常可选预算、线程 1/2、剪枝开关八组合均发现第二个请求没有可执行方案。
诊断确认请求没有额外的 exact native order/batch 或 preserve/batch 约束；不是冲突的源声明造成拒绝。

根因是原生候选的最终定价根据逻辑表达式为 CTE_REF 就调用 `DeriveCTEProperties`，
连同同组 Sort enforcer 一起重新继承 producer 的排序与源声明；这覆盖了 Sort 自己已经交付的属性。
现在仅 COLUMN_DATA_SCAN 实现派生 CTE scan 属性，ORDER 配方保留自身排序与 batch 声明。
没有修改原生排序、CTE 执行策略或成本公式。

## 流程对齐与验证边界

重新核对既有参考 `PrppCTEProducer`、`PrppRemapForCTE` 和 `FScheduleCTEOptimization`：
以已选 query 的交付属性映射 producer 要求，再重优化及等待，其他 producer 要求保留。
本切片继续该流程，不新增枚举任意内部排序组合的第二套策略。

首项检查的八组合中，两个真实 consumer 来自同一共享 CTE 查询；它们具有不同 context，使用同一不可变 producer 帧及其统计对。
另行选择 k ASC producer 后，A 不需要 Sort，B 需要 v DESC NULLS FIRST Sort，叶 scan 仍只声明 k ASC。
核对线程相关的原生 batch 声明，匹配请求可接纳、相反声明拒绝，原始选择及其 producer 帧不被改写。
rescan、replay、mark_restore 三种请求分别拒绝：整条查询重新 Execute 的能力不能冒充查询内重扫能力。
随后提取原先完整共享查询选择，在释放优化器/绑定对象后，同一物理根执行三次，核对独立常量 oracle 的八行三列，包括 NULL 和重复 Join 元组；共 24 次。
这些完整根执行不宣称重新优化过的两个独立叶 context 被手工拼入同一个图。

第二项专门选择完整 CTE 候选，其 producer 已按 k ASC，query 包含 CTE consumer 的 v DESC NULLS FIRST Sort。
核对 Sort 自身交付属性与子 scan 的不同排序/源声明；通过正常选定图提取与固定构造，在优化器释放后重复三次执行。
线程 1/2 × 剪枝开关四组合，共 12 次固定图执行，完整五行两列与独立 oracle 一致。
该检查使用实际已定价完整候选，不手工替换子 context，也不要求该候选必然击败同成本的外层 Sort winner。

## 验证与剩余项

[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_independent_properties_v1/result.json)与[身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_independent_properties_v1/identity.json)。
最终两项定向通过、0 跳过、1 秒；相邻 148 项通过、0 跳过、26 秒，计数重叠。
156 份相关源码/测试、7 运行文件、17 参考在相邻门前后相同，原有 43 份工作文件保留；范围格式及 diff 检查通过。
参考身份与前一切片相同，不宣称统一上游版本或完整依赖闭包。
第二个执行 fixture 最初错误要求所有候选保留 k ASC producer，两个合法重优化候选已按 v 排序；现按所需输入属性筛选完整候选并要求实际存在，不计作生产功能 RED。
本次只改变 CTE scan 属性对同组 Sort 的覆盖条件，相邻门覆盖所有 CTE 选择/生命周期/资源检查及候选、属性、统计输入、固定构造、提取和客户端。
未改原生执行、规则、调度或资源代数，没有机械重跑完整 CBO/默认/配置/性能门；先前 589 完整门属于前一源码纪元。

不同 consumer 排序、native order/batch 和这三种不支持的重扫请求边界已有本切片证据；不能据此关闭所有原生属性和物化 owner 合同。
未知统计、其余相关/Delim/递归/特殊入口、阻塞/并发关闭与外存/格式等生命周期变体仍待验收。
Task 7 实际阶段策略、Task 8 全族迁移及旧代码退出、Task 9–10 完整验收、成本校准和最终整分支 review 继续有效。
