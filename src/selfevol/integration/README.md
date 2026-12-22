# integration · 宿主接线

负责将查询和物理算子的状态绑定到执行入口。宿主持有调度权。这里不生成机器码，也不独立重选计划。

- [filter_binding.cpp](filter_binding.cpp) 从连接状态取得过滤、计数、边界和扫描绑定。[filter_product.cpp](filter_product.cpp) 负责物理融合和宿主回退。
- [projection_binding.cpp](projection_binding.cpp) 匹配 ProjectionPlan 与内核并建立 ProjectionBinding。
- [scan_observation.cpp](scan_observation.cpp) 将原生扫描观测接入反馈，专用扫描执行见 [scan_selection.cpp](../runtime/scan_selection.cpp)。
- [maintenance_binding.cpp](maintenance_binding.cpp) 仅在可选 LLVM 目标中构建。按训练或验证阶段安装、撤销观测与已选版本，复用现有定价和版本捕获逻辑。维护调度见 [maintenance](../maintenance/README.md)。

[返回源码导航](../README.md)
