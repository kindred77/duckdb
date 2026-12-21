# compiler · 编译与产物

将计算描述变成运行时可调用的实现，管理编译产物及其资源开销。当前后端位于 [llvm](llvm/README.md)。

## 阅读入口

先看 [CompiledFilter](../../include/duckdb/selfevol/compiler/compiled_filter.hpp)、[CompiledProjection](../../include/duckdb/selfevol/compiler/compiled_projection.hpp) 与 [JIT 页预算](../../include/duckdb/selfevol/compiler/jit_page_budget.hpp)。LLVM 和隔离 worker 的构建条件见 [产品构建](../CMakeLists.txt)。

## 职责边界

编译成功只说明产物可供验证。收益判断和发布由外层负责。产品目标持有编译实现。计数调用方通过 CountPolicy 提供本批的路径选择，校准数据和成本估算由维护层管理。后端仅接收集合表示等请求参数，发射器不持有校准模型。

[返回源码导航](../README.md)
