# 探索绑定历史按搜索阶段隔离

GPORCA 的 `CEngine::SExplorationHistory::Key` 同时记录根表达式、规则、阶段和绑定节点；`RememberExplorationBinding` 与查询该历史的入口均使用当前阶段。此次对照本地 yihudb `af834b118` 的 `optimizer/libgpopt/src/engine/CEngine.cpp`。

DuckDB 的 Group/Expression 探索状态此前已按阶段重新准备，但完成绑定的历史只有规则与绑定节点身份。对同一根应用留到后一阶段的局部规则时，调度仍会发生，绑定回调却因命中前一阶段的历史而被跳过。

初始变换与 Group 晚到绑定都把实际搜索阶段交给规则服务。绑定历史按阶段判等和散列；归并后的历史重建携带原阶段，允许同一阶段恢复或重新进入时继续复用完成绑定。直接应用规则使用该独立搜索会话准备的阶段，默认阶段为 0。

既有闭包测试跨同一 Memo 的两个阶段，旧代码在第二阶段的局部规则回调累计 1 次，预期 2 次。修复后的测试同时覆盖原阶段与新阶段的全局规则重验、同阶段再次调度和返回原阶段时的绑定复用。

定向和相邻检查 95 项通过、0 跳过，覆盖规则、探索 Job、晚到闭包、阶段序列和产品阶段入口。另一条调度回归按新合同验证进入新阶段后重新检查两个绑定，累计回调从 2 增至 4，再次调度同阶段则复用完成状态。

Q16 完整搜索的九项对照一致。可选工作为 366651，必需工作为 279241，前后一致。 原 300000 门在两种剪枝模式下均耗尽，搜索尚未完成。[运行结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_stage_binding_history_v1/result.json)
