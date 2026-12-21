# compiler/llvm · LLVM 后端

将具体计算翻译成 LLVM IR，生成可调用代码。按过滤、投影、聚合与通用区域组织生成逻辑。

## 阅读入口

从 [过滤](filter_compiler.cpp)、[投影](projection_compiler.cpp) 或 [聚合](aggregate_compiler.cpp) 进入。通用区域指令见 [region_emitter.hpp](region_emitter.hpp)。隔离编译路径由 [宿主进程](compiler_process.cpp)、[worker](compiler_worker.cpp) 和 [链接实现](worker_link.cpp) 协作。

## 职责边界

隔离路径受 Linux 和 LLVM 版本条件限制。进程内镜像缓存不保证重启复用。LLVM 类型和链接细节留在后端，R5 计划按原语拆开发射逻辑，复用统一的语义校验结果。

[返回源码导航](../../README.md)
