# kernel/input · 只读批次输入

这里放借用 DuckDB 向量的只读视图和输入检查。运行时、观测、校准和编译产物可复用同一套规则。视图仅在源向量稳定的本次调用内有效，不进入版本缓存。

- [NullableInput](nullable_input.hpp) 检查类型、长度、有效位和索引。投影可通过 TryBorrowProjection 借用常量输入。多列输入由 InputPair 处理索引差异。
- [Int32ColumnView](int32_column_view.hpp) 读取整数列。[SmallIntSetInput](smallint_set_input.hpp) 检查小整数集合输入。
- [月份范围](month_input.hpp) 检查日期范围并计算月、季偏移。

无法借用时交由调用方决定是否回退。这里不执行内核、不采样、不发布版本。

[返回内核契约](../README.md)
