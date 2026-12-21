# compiler/llvm · LLVM 后端

从[过滤](filter_compiler.cpp)、[投影](projection_compiler.cpp)或[聚合](aggregate_compiler.cpp)进入。编译器把已绑定的计算描述转成请求，调用 [CompileKernel](jit_artifact.hpp)。请求只描述代码形态，跨进程时不得携带宿主指针。后端不决定候选收益和发布。

## 区域发射

从 [RegionRequest 和 RegionEmitter](region_emitter.hpp) 查入口。宿主与隔离进程编译同一组源文件。

| 修改内容 | 位置 |
| --- | --- |
| 请求边界、节点引用、类型和快路径资格 | [region_request.cpp](region_request.cpp) |
| 入口函数、循环和输出写入 | [region_emitter.cpp](region_emitter.cpp) |
| 标量计算、有效位、异常保护 | [region_scalar.cpp](region_scalar.cpp) |
| 连接目录探测和链式选择 | [region_probe.cpp](region_probe.cpp) |
| 字符串 CASE 和向量筛选 | [region_selection.cpp](region_selection.cpp) |

修改请求布局或生成语义时，检查 FORMAT 和 [LinkedImage](linked_image.hpp) 的入口约定。区域请求检查保护后端读取，Program 的语义仍由上游校验。

## 产物生命周期

- [IRModule](llvm_module.hpp) 管理上下文、模块与 builder。两条路径都在[优化](module_pipeline.hpp)前后验证模块。
- 无页预算时，[JitOwner](jit_artifact.hpp) 持有独立 LLJIT。Install 将模块所有权转交给 ORC。首次 Lookup 可能触发编译和链接，函数地址仅在所属产物存活时有效。
- 有页预算时，[宿主](compiler_process.cpp) 先预留地址和额度。[worker](compiler_worker.cpp) 校验请求并选择优化流程，[目标文件生成](worker_codegen.hpp)限制输出大小，[JITLink](worker_link.cpp) 按宿主地址重定位。宿主复验镜像后设置页面权限。只有 Linux LLVM 19 配置支持此路径，其他配置拒绝带预算请求。
- [镜像缓存](image_cache.hpp) 由[编译批次](image_cache.cpp)持有，按预算实例隔离。访问时持有 cache_guard，匹配格式和请求字节后仍须取得原地址。缓存占用和映射分别计费，释放映射失败时保留额度。缓存不跨重启。

[定向测试](../../../../test/selfevol/llvm_backend.cpp) · [返回源码导航](../../README.md)
