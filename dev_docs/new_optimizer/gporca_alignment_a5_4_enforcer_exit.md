# A5.4：旧抽象 enforcer 退出与 staged 接口集成

范围：删除已被生产 `NativePhysicalCandidateProvider` 替代的抽象属性补偿模拟器，保留纯属性匹配合同；同时验证远程 staged scan/filter 通用接口合并后的当前源码。不新增通用物化、rewind 或分布式执行能力。

## 删除与测试迁移

删除 `EnforceProperties`、`PropertyEnforcer`、`EnforcerCapabilities` 和 `PropertyEnforcement`。全仓 C++/hpp 检查无剩余引用；没有生产调用、独立编译单元或 CMake 引用需要保留。真实流程继续使用 `GetEnforcers` → 原生 Sort，CTE 复用内部物化及原生 owner。

四项只验证旧模拟器的测试移除。混合测试中的列/类型、排序、拓扑、相关深度、能力身份、未知与显式 false、分区来源及 sample 输入匹配断言保留；没有通过恢复虚假 MATERIALIZE 标志来维持旧测试。

真实 native Sort 测试现在覆盖零/正常预算下的固定 ORDER 配方、孩子请求、缺失键、remote 与三种 rewind 请求拒绝，并与构造后物理图的 source order、batch index 和 source 数量直接比较。另四组合使用真实内存表和既有分区表函数：实际 sample 输入与 partition source 证明不能被 Sort 继承，SQL 排序不能凭空同时满足原生单值分区；准确的负 batch/single-source 请求按真实 Sort 能力拒绝。

这些是生产路径已有行为的刻画与测试迁移，删除无调用代码不构造行为 RED。新增 filter_scan_input 检查只证明不支持的请求拒绝，不冒充已执行正向 staged Filter 或 Rocks 存储验收。

## 当前验证与范围

407 个目标串行重建通过；定向 7/7、0 跳过，包含六个真实 native 控制组合；相邻 Source/Partition/Sample/CTE/量词检查 23/23、0 跳过；完整当前 CBO 621/621、0 跳过、133 秒通过。与先前 624 的数量差异为移除四个旧模拟测试、增加一个真实测试，原有纯属性及生产能力合同已保留/迁移。

200 份相关源码/测试、7 份运行文件、26 份参考在每阶段前后保持一致。原有 42 份文件保持原始字节，另一份头文件保留用户改动，两个远程合并的逆向检查可逐字恢复原始内容。该身份清单是实际验证范围，不是整个构建依赖闭包。

本轮不重复已验证且实现未变的原生 MARK SQL 23 门；真实 CBO 量词执行已包含在相邻与完整门。完整 A6 默认/配置、产品范围、RSS/外存、并行/取消/错误恢复组合、成本及留出排名仍按 Task 9–10 推进；全族/规则/入口迁移仍按 Task 8 推进。


原生后端 owner 补充：既有 `broadcast_spool` 用例 1/1、0 跳过通过，核对真实 swap、四个并发 reader、两次 Reset 的完整 NULL/string/list 数据，以及 Cancel 后输出仍持有正确 pins。它是复用后端的生命周期证据，不冒充 CBO 所选图实际 spill 或任意阻塞事件取消。额外三份实际读取的源码在该检查前后一致，完整 200/7/26 身份亦保持。见[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_enforcer_exit_v1/result.json)、[完整门身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_enforcer_exit_v1/identity.json)及[原生后端源码](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_enforcer_exit_v1/native_spool_identity.json)。

Task 6 暂不关闭：源码审计发现 CTEProducerRequest 的重优化只由 query 的 SQL order 驱动，原生 source order/batch 等要求的 producer 备选竞争尚无真实对照。下一步用实际原生聚合实现备选检验该流程，不把计数通过或固定 producer 的属性检查当作完整回推证明。


后续集成边界：功能与证据提交为 `76a43815df9`。随后正常合并远程 `c2a79e4d44c` 为 `1a10a9a3682`，涉及 staged Filter 最终列需求、零输出列、LogicalFilter 元数据及通用回调签名。原有用户头文件改动经第三次三方合并及逆向字节检查保留。上面的 621 项结果不覆盖该新合并；下一轮与 CTE 源要求对照一并构建验证，当前尚未启动重复构建。
