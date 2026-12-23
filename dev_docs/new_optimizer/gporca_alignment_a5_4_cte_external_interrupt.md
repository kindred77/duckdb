# A5.4：外部线程中断等待中的 CTE producer

范围：验证真实 Connection.Interrupt 在另一线程发出时，固定 CTE 图的取消、owner 清理与恢复。测试未修改生产实现。

## 等待与取消边界

原有故障回归由源回调自身调用 Interrupt，不能证明外部调用者路径。新用例让真实表函数在输出三批后进入有界、协作式等待；回调继续调用原生 InterruptCheck。另一线程只读取原子状态并调用 Connection.Interrupt，不在该线程执行查询、Fetch、Close 或 Catch 断言。

只有确认 producer 活跃且恰好输出三批，才记录有效触发。等待与观察均有 10 秒失败期限，异常路径也 join 外部线程，避免测试失控或留下线程。这里不宣称覆盖操作系统 I/O 或所有执行器 BLOCKED 事件。

## 固定图与所有权

三种模式 × 查询线程 1/2 共六组合，零可选搜索预算；实际 Memo/Engine 选定并固定构造图后，释放优化器与 Binder。collector 每次检查同一物理根，规划阶段源初始化为零。

每组合两轮外部中断与完整恢复，共 12 次取消和 12 次恢复执行。取消要求原生 INTERRUPT 错误、producer 状态归零，物化/混合路径在中断前有真实 buffer 内存。恢复核对完整类型和元组、源完整输出、同一根及模式状态。每组合恰好四次 producer 初始化；预备计划最终销毁后 buffer 回到基线。

使用原生中断与执行器清理能力；重用预备图仍不表示查询内任意 rescan/replay。既有单线程 Close、OOM 恢复、模式切换和空人口证据继续有效，不重复声明它们尚未实现。

## 验证记录

首次实际行为运行通过，无生产功能 RED 或修复。定向一项覆盖上述六组合，既有 CTE 联动 **38 项通过、0 跳过，16 秒**；联动排除新增标签，共 39 项不同测试。验证前后 165 源码/测试、7 运行文件、26 参考身份一致，原有 43 工作文件保持，范围格式及 diff 检查通过。五份新增冻结文件覆盖外部中断 API、线程工具及原子类型，原有相关源码范围保留。见[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_external_interrupt_v1/result.json)与[身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_external_interrupt_v1/identity.json)。

本次只增加测试等待控制，默认关闭；没有修改原生执行策略或 CBO 生产代码，没有机械重跑完整 CBO、默认/配置及性能。Task 6 收尾审计、Task 8–10 与 A5/A6 整体仍未完成。
