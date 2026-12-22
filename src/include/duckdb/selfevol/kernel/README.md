# kernel · 内核调用契约

[输入视图](input/README.md)只在本次调用期间借用源向量。[布局与 ABI](kernel_contract.hpp)描述内核可接受的输入和输出。[页预算](jit_page_budget.hpp)负责按实例核算映射和缓存占用。

| 调用方 | 接口 |
| --- | --- |
| 过滤、TopN 边界、聚合过滤 | [SelectionKernel](filter.hpp) 返回选择向量 |
| 常量投影和集合计数 | [CountKernel](filter.hpp) 只返回行数 |
| 扫描和连接 | [ScanKernel、JoinProbeKernel](filter.hpp) 处理原始行号或宿主目录 |
| 过滤版本采样 | [FilterTrial](filter_trial.hpp) 同步调用一个版本，采样策略由运行时持有 |
| 投影、残余谓词 | [ProjectionKernel](projection.hpp) |
| 归约、分组、排序和窗口 | [BigIntAggregateKernel](aggregate.hpp) |
| 扫描页内容比对 | [ByteEquality](byte_equality.hpp) |

现有 FilterKernel 仍是绑定器返回的复合租约。物理过滤可能被融合为计数，因此保留完整租约到融合决定结束。连接和扫描从同一租约借用各自的调用接口。目录负责版本存活，运行时负责调用和回退。

[运行时](../../../../selfevol/runtime/README.md) · [目录](../../../../selfevol/catalog/README.md)

[FilterExecutable](filter_executable.hpp) 是发布后可重绑定的调用契约。投影诊断、聚合局部状态及稀疏选择也在本层声明，实际批次适配由运行时实现。
