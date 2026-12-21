# lowering · 从宿主表达式构图

读取 DuckDB 已绑定的表达式，提取受支持的计算、输入槽位和常量，返回绑定或拒绝原因。

## 阅读入口

从 [filter_lowering.cpp](filter_lowering.cpp) 的 `FilterBinding::Lower` 读起。行过滤和扫描入口分别见 `LowerRow`、`LowerScan`，声明暂在 [filter_program.hpp](../../include/duckdb/selfevol/program/filter_program.hpp)。

## 职责边界

这里只判断能否表达。后端能力、批次布局和收益分别由编译、运行和评估环节检查。[投影构图](projection_lowering.cpp) 由 ProjectionLowering::Describe 驱动。过滤与投影复用 [ColumnBindings](column_bindings.hpp)，按物理列和完整逻辑类型检查重复引用，分别处理自己的常量和输出约束。

[返回源码导航](../README.md)
