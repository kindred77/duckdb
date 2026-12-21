# compiler · 编译与产物

将计算描述变成运行时可调用的实现，管理编译产物及其资源开销。当前后端位于 [llvm](llvm/README.md)。

## 阅读入口

先看 [CompiledFilter](../../include/duckdb/selfevol/compiler/compiled_filter.hpp)、[CompiledProjection](../../include/duckdb/selfevol/compiler/compiled_projection.hpp) 与 [JIT 页预算](../../include/duckdb/selfevol/compiler/jit_page_budget.hpp)。LLVM 和隔离 worker 的构建条件暂在 [测试构建](../../../test/selfevol/CMakeLists.txt)。

## 职责边界

编译成功只说明产物可供验证。收益判断和发布由外层负责。R1 计划迁移构建归属，R5 计划拆开后端发射、链接和产物管理，消除对维护策略的反向依赖。

[返回源码导航](../README.md)
