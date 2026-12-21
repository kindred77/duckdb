# kernel · 内核调用契约

[filter.hpp](filter.hpp) 定义过滤、计数、连接探测和扫描入口。[projection.hpp](projection.hpp) 定义投影和批量输出。接口只在本次调用期间借用输入；返回拒绝前不得提交可见结果。目录通过持有版本和绑定产物的私有实现保证调用期间有效。

已有过滤绑定仍以 FilterKernel 聚合多个角色。新消费方只取需要的接口，例如 CountDispatch 仅依赖 CountKernel。具体向量适配见 [runtime](../../../../selfevol/runtime/README.md)，版本管理见 [catalog](../../../../selfevol/catalog/README.md)。
