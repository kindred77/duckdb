# A5.4：CTE 条件物化估计与资源准入

更新：2026-12-10。状态：本切片已验证；Task 6 / A5.4 和 A5/A6 整体仍未完成。

## 已复现的问题

原有 CTE 成本把 producer 行数乘行宽的完整物化估计加入必需峰值。
同一计划的原生 streaming 模式可以不分配 working table，这个估计不能据此成为必需常驻内存，
也不能向祖先传播成不可溢写的 resident floor。

失败回归先证明实际固定图能在原生 4MB 限制下执行，完整结果正确且 working table 为零；
再用同一额度搜索，零/正常预算与剪枝开关四组合均无解。
另两测试复现下界错误拒绝和条件物化量阻断父节点。

## 成本与内存合同

保持 CTE 原生自适应实现，不凭局部统计冻结最终模式。
现有完整物化 work/size 继续作为粗粒度估计，不能冒充已发生或已确定必需的状态。
自适应 fanout 可能避免物化，也可能在所有 consumer 不再需要输入后提前停止 producer；
因此其自身下界不强加完整 producer 的处理、读写、阻塞启动或条件物化状态。
调用者显式给出的固定内存/额外工作仍按既有合同处理。

`CostDeferredMemory` 独立保存必需峰值和条件峰值；`peak_memory_bytes` 保留两者的饱和总估计。
不能从总量减条件量恢复必需量，因为大数饱和会丢失较小的必需内存。
父节点的硬额度及溢写计算只消费必需部分，条件估计继续独立传播；
它没有获得 reclaimable/spill credit，也不因此增加虚构的 spill I/O。
已知必需内存超限仍拒绝，`require_known_memory` 仍拒绝未确定的模式内存。

可行性带 `memory_check_deferred` 和 `memory_is_estimate` 时，只表示没有由已知必需开销证明不合法；
不保证每一种最终模式能在额度内执行。实际分配仍由原生运行时准入，不能把未知条件内存当作已验证零开销。
不同条件估计保守保留在 frontier；比较必需峰值也使用独立分量，避免饱和误判。
既有 deferred 剪枝保护保持。

## 验证

[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_admission_v1/result.json)与[身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_admission_v1/identity.json)。
初始 3 测试共 6 处功能失败，实现后定向 7 项通过；完整当前 `[cbo]` 为 **584/584、0 跳过、130 秒**。
零/正常预算 × 剪枝开关 × 无约束/4MB 搜索共 8 个实际固定图，每图重复三次，
每门 24 次执行均在原生 4MB 下得到完整预期结果、同一根和 streaming 模式，working table 为零。
严格已知内存与零内存额度请求仍拒绝；零可选工作预算仍保留合法基线。
139 源码、7 运行文件、17 参考在完整门前后保持一致，原有 43 份工作文件保留，范围格式与 diff 检查通过。
参考沿用既有读取快照，不宣称统一上游版本或完整依赖闭包。
新增回归同时检查父节点拒绝、条件估计跨祖先传播、大数饱和、与真实可回收孩子的溢写对照及非法分量拒绝。
受控 framework 候选空间验证较大条件估计、较小必需峰值的方案能保留到父节点；
这项不作为原生执行或性能证据。
实际固定图在原生 4MB 下核对完整结果、相同根及真正 streaming 模式；不强选模式或伪造成本。

通用 CostEstimate、资源组合及 frontier 比较发生变化，因此本切片需要完整 CBO 门。
该门不替代默认/配置、完整产品语义/资源与性能验收。

## 后续

完整模式相关定价、运行时准入/拒绝组合、独立 consumer 完整要求、重扫/物化、未知统计和其余生命周期范围继续推进。
基础实际取消/异常/单线程关闭及同图重用已在前一切片验证，不重复列作完全缺失。
CTE 主入口保持关闭；阶段策略、全族迁移、A6 全部门及末尾整分支 review 仍有效。
