# integration · 宿主接线

[projection_binding.cpp](projection_binding.cpp) 读取连接状态，把 Lowering 生成的 ProjectionPlan 与可用内核绑定，也为观测窗口提取原生图。仅在图匹配后建立 ProjectionBinding。连接和执行状态由宿主管理。

[filter_product.cpp](filter_product.cpp) 保留已有物理融合、计数调度和执行实现。R6 进一步拆分物理接线与批次适配。该目录不增加独立的计划重选或成本竞争。

[返回源码导航](../README.md)
