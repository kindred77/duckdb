# CBO 可扩展物理算子

**讨论稿，尚未排期。** 本页是后续实施方案的编写入口。当前工作顺序和验收范围仍见[主清单](../gporca_alignment.md#当前剩余事项的统一执行顺序)。

## 已明确的需求

SelfEvol 后续要能向 CBO 提供自定义物理算子和对应的成本估计。方案需要同时考虑已有算子内部的计算实现、独立物理算子和跨算子融合。改变子计划要求、物理属性或融合边界的方案交给 CBO 做全局比较，保留合法的原生候选。

继续复用 DuckDB 的绑定语义和执行引擎。搜索阶段使用物理实现描述，选优后沿固定的子计划构造执行对象。执行期只能在已选计划明确允许的范围内切换实现。

## 起点与待讨论问题

| 现有机制 | 方案需要回答的问题 |
| --- | --- |
| [Memo 物理表达式](../../../src/include/duckdb/optimizer/cbo/memo.hpp)与[候选参数](../../../src/include/duckdb/optimizer/cbo/physical_candidate.hpp) | 原生与自定义实现如何注册、匹配、标识版本并提交等价候选？ |
| [候选定价](../../../src/optimizer/cbo/physical_candidate.cpp)与[成本模型](../../../src/optimizer/cbo/cost_model.cpp) | 如何声明子属性请求、输出属性、局部工作量和资源需求，避免遗漏或重复计算子计划成本？ |
| [胜者节点](../../../src/include/duckdb/optimizer/cbo/native_plan_selection.hpp)与[原生构造器](../../../src/execution/physical_plan/native_physical_plan_builder.cpp) | 如何区分算子定义、一次计划选择和运行时状态，保证参数、布局与版本在抽取和构造时一致？ |
| [SelfEvol 规划和绑定](../../../src/selfevol/integration/filter_binding.cpp) | 如何让优化器通过公共接口获得候选和成本，并隔离实验开关、目录查询与运行时租约？ |

## 后续编写范围

待补充接口取舍、按算子族迁移的顺序、旧路径退出条件和验证矩阵。评审时对照[直接抽取合同](../../cbo_remove_recipes/architecture.md)、[SelfEvol 长期架构](../../self_evolution/architecture.md)与[当前重构范围](../../self_evolution/architecture_refactoring.md)。此处记录长期接入需求，现有实验范围和默认开关保持不变。
