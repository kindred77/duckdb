# S0 合同独立审查记录

- 日期：2026-12-04
- 范围：`interface_contracts.md`，交叉核对设计、S0 计划、原生源码和能力清单。
- 审查形式：独立只读审查；审查者未修改文件、构建或运行数据库。
- 本记录只说明文档合同收敛，不能当作未来 CBO 实现或测试通过证据。

| 发现 | 收敛决定 | 后续实现验证归属 |
| --- | --- | --- |
| post hook 可修改估计/filter_pushdown/opaque 状态，语义 fingerprint 无法证明全部未改 | 只要调用 post hook 链就保守重导入和重新选择；无 hook 才复用完整选择结果；每个 hook 仍只调用一次 | S5 覆盖语义和非语义字段/opaque 修改、hook 次数及物理结果 |
| Catalog/扩展 callback 内再次 CreatePlan(child)，MERGE 又创建临时动作 | BuildContext 将独占原生构造节点映射到已选 child context；临时动作是登记的组合 recipe/固定动作；无映射不得调用旧通用选择器 | S4/S5 callback、MERGE、辅助投影与多节点所有权 |
| 首次搜索耗尽预算后，post hook 改树使旧 incumbent 失效 | 可选预算在全 Session 累计；mandatory lowering/seed/finalize 独立记账并受取消/树深度/内存约束；重导入先 reseed，无合法新方案则失败 | S3/S4/S5 预算耗尽、reseed、取消和无可行方案 |
| “禁止重选”可能误删 ART/CTE 原生运行时自适应 | ImplementationId 可标识有界的原生 adaptive 策略；其属性对允许分支都成立，成本显式覆盖，不能宣称锁定未锁定的算法 | S4/S5 adaptive scan、CTE pipeline fallback 与物理选择 trace |

主任务已将上述决定同步到接口合同和设计/实施计划。节点快照、原生 ColumnBinding 映射、直接输出 PhysicalPlan 及逻辑诊断共享选择的边界未发现需要另建 operator/Catalog 的问题。具体私有存储布局保留给 S1 实现，不将它伪装为已实现能力。

基线采集器和实际运行结果另行审查；本记录不覆盖它们。S0 综合退出条件仍见 `acceptance/s0_baseline.md`。
