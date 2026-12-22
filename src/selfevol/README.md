# SelfEvolution 源码导航

宿主从[连接配置与诊断](integration/README.md#连接生命周期)进入，默认关闭。

从一次查询开始阅读，先看观测，再看构图、编译和执行，最后看候选验证及版本管理。

| 想了解的问题 | 模块 |
|---|---|
| 图是否合法、两个结构能否复用同一份代码 | [program](program/README.md) |
| 一段 SQL 表达式能否转换为计算图 | [lowering](lowering/README.md) |
| 宿主如何绑定过滤、计数、投影与维护入口 | [integration](integration/README.md) |
| 如何创建独立参考表达式 | [evaluation](evaluation/README.md) |
| 原语输入与结果类型是否合法 | [suboperator](suboperator/README.md) |
| 内核调用契约在哪里 | [kernel](../include/duckdb/selfevol/kernel/README.md) |
| 如何发现热点和估算净收益 | [discovery](discovery/README.md) |
| 如何采集真实批次的执行数据 | [feedback](feedback/README.md) |
| 计算图如何变成可调用的内核 | [compiler](compiler/README.md) |
| LLVM 如何生成和链接机器码 | [compiler/llvm](compiler/llvm/README.md) |
| 专用实现为什么命中或回退 | [runtime](runtime/README.md) |
| 谁拥有版本、何时能释放机器码 | [catalog](catalog/README.md) |
| 如何编排候选准入和自动复查 | [maintenance](maintenance/README.md) |

[公共头导航](../include/duckdb/selfevol/README.md) · [重构方案](../../dev_docs/self_evolution/architecture_refactoring.md) · [进度](../../dev_docs/self_evolution/implementation_plan.md#产品架构重构)

## 构建与依赖

`duckdb_selfevol` 提供宿主对象，`duckdb_selfevol_support` 提供参考与试探实现。配置有效的 SELFEVOL_LLVM_INCLUDE_DIR 和 SELFEVOL_LLVM_LIBRARY 后可构建 `duckdb_selfevol_llvm`。以上目标均可脱离测试包构建。

从仓库根目录运行 `cmake -P src/selfevol/check_dependencies.cmake` 检查模块的直接头引用。迁移时一并删除 [旧依赖](legacy_includes.txt) 对应行。新依赖应符合[目标架构](../../dev_docs/self_evolution/architecture_refactoring.md#模块与依赖)。

新增模块时随首个实现添加 README.md，说明当前职责、入口、所有权和边界。迁移时同步更新移出和接收双方的说明。
