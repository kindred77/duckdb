# program · 计算图与语义

用 IU 表示中间值，用 Suboperator 描述操作，用 Region 组织可替换的计算。ProgramBuilder 负责构图，Program 提供结构校验和指纹。

## 阅读入口

[program.cpp](program.cpp) 和 [program.hpp](../../include/duckdb/selfevol/program/program.hpp) 定义图的构造和使用方式。比较两个图时，区分可复用结构和本次查询的列、常量绑定。

[ProjectionPlan 和 ProjectionPrograms](projection_program.cpp) 负责投影描述、规范图工厂和结构分类，不持有可执行内核。

## 职责边界

这里不持有执行线程或 LLVM 对象，也不调度 DuckDB Pipeline。[IU](../../include/duckdb/selfevol/program/iu.hpp) 标识图中的值，原语签名规则由 [suboperator](../suboperator/README.md) 提供，图的定义与使用关系仍由本模块验证。

[返回源码导航](../README.md)
