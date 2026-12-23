# A5.4：CTE 实际中断、异常与关闭后的固定计划重用

更新：2026-12-10。状态：本切片已验证；Task 6 / A5.4 和 A5/A6 整体仍未完成。

## 原生生命周期

本切片验证已有原生实现，没有新增执行适配或修改生产行为。
`QueryResult::Close` 对活跃结果调用原生 Abort/Cleanup；executor 取消并清空任务后结束查询。
CTE 重新构造管线时重置执行状态和 consumer 注册状态，重新初始化 producer、exchange 及物化集合。
预备语句仍拥有选定物理图；其析构移除原生预备语句，释放物理 arena、exchange 和 working table。

因此区分执行状态释放与物理图所有权：失败/关闭后 producer 活跃状态应归零，
保留的物化集合允许由预备计划继续拥有，在再次执行时重建，最终随计划销毁释放。
不能用“每次取消立刻全部内存归零”代替原生所有权合同。

## 测试方法

可控表函数提供 200000 行 BIGINT/VARCHAR；字符串长 64 字节，每第 17 行为 NULL。
注册原生基数服务，记录初始化、活跃状态和实际输出行数；优化/提取不能初始化或执行该源。
测试源使用单一全局扫描状态，查询调度线程分别为 1/2，不宣称覆盖多分片并行源。
最终物理图由真实 Memo/Engine 选取并通过 NativePlanSelection/NativeBuilder 构造，
释放优化和绑定对象后安装到原生预备语句；每次 collector 检查同一根地址，防止重绑定或重规划掩盖问题。

| 场景 | 组合 | 触发与证明 |
| --- | --- | --- |
| 实际中断或转换异常 | 三种模式 × 线程 1/2 × 预算 0/200000 × 两种故障，共 24 组合 | producer 输出恰好三批后调用实际 Interrupt/InterruptCheck 或抛转换异常；核对错误类型和活跃源归零 |
| 提前关闭 | 三种模式 × 预算 0/200000，共 6 组合，线程为 1 | 对未完成句柄逐任务推进，确认已输出且未输出完、源仍活跃，再 Close 两次；不能靠执行前关闭或已完成结果关闭满足 |
| 同一图恢复执行 | 每组合重复故障/关闭与恢复两轮 | 共 48 次故障、12 次关闭、60 次完整恢复执行；每次源重新初始化，完整输出 200000 行且没有重复 producer 求值 |

三种原生模式分别由单 consumer 聚合、双排序 consumer、聚合加排序 consumer 形成；不修改模式枚举或强制全部物化。
恢复执行比较独立常量/VALUES oracle 的全部结果类型和元组，包括 NULL 与非空变长字符串。
另外核对实际模式、consumer 注册数量不累积、没有未决注册，以及 working table 的零行或完整人口。
物化/hybrid 故障前观测实际 buffer 使用；最终销毁预备计划后 buffer 使用回到先前基线。

## 验证与边界

[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_lifecycle_v1/result.json)与[身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_lifecycle_v1/identity.json)。
最终 CTE 联动 17 项通过、0 跳过、8 秒，包含两项新测试及已有构造参数/物理属性/重优化/固定构造/提取测试。
139 源码、7 运行文件、17 参考在验证前后相同，原有 43 份工作文件保留，范围格式和 diff 检查通过。
相对上一构造参数切片，仅本测试源码及测试 bundle 改变，生产运行文件相同；
未机械重复上一切片 218 项相邻门、完整 CBO、默认/配置或性能门，Task 6 收尾及 A6 完整门保持。
参考沿用既有实际读取快照，不宣称统一上游版本或完整依赖闭包。
此为已有原生能力的验证切片，不制造功能 RED，也不为取得 RED 更改原生语义。
首次编译补齐了测试源所需的转换异常头文件，编译错误不作为行为失败。

单线程提前关闭不代表已经验证并发关闭；中断由源在实际消费期间触发，不代表覆盖全部阻塞 exchange、
等待 I/O 或外部线程取消时机。跨重绑定、未知统计、严格资源拒绝和完整并行/恢复组合仍需后续验收。
最终自适应模式的成本与资源准入、独立 consumer 完整要求、重扫/物化合同仍属 Task 6，
CTE 主入口继续关闭；阶段策略、全族迁移、完整 A6 与末尾整分支 review 范围不缩减。

## 后续边界验证

[外部线程中断等待中的 producer](gporca_alignment_a5_4_cte_external_interrupt.md)补充真实 Connection.Interrupt 路径，三模式与线程 1/2 的 12 次取消及 12 次同图恢复通过；原有同线程故障与提前 Close 证据保持。其余范围按最新 Task 6/Task 8–10 审计，不将此等待回调泛化为所有 I/O 或并发结果操作。
