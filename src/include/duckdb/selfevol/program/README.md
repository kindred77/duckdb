# program · 计算图与语义

用 IU 表示中间值，用 Suboperator 描述操作，用 Region 组织可替换的计算。ProgramBuilder 负责构图，Program 提供结构校验和指纹。

[实现入口与职责边界](../../../../selfevol/program/README.md) · [公共头导航](../README.md)

[work_sample.hpp](work_sample.hpp) 定义图、版本和实测工作量的交换值。窗口容量、合并策略和排序不属于 Program。
