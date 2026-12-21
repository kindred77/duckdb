# suboperator · 原语签名

[signature.cpp](signature.cpp) 的 InferResult 检查单个值节点的操作、输入类型、来源和参数，返回输出类型或拒绝。操作标签和签名见 [signature.hpp](../../include/duckdb/selfevol/suboperator/signature.hpp)。验证期间借用输入类型，禁止跨调用保存。

本模块不引用 IU 编号、图、运行时或后端。拓扑、输入槽位、结果出口和图指纹由 [program](../program/README.md) 验证。语义通过后，后端仍需确认该输入布局有可调用的实现。
