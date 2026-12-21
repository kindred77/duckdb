# SelfEvolution 代码组织与依赖

[专项入口](README.md) · [实施设计](mvp.md) · [交付顺序](roadmap.md)

**当前设计入口**　[产品架构重构方案](architecture_refactoring.md)规定新的模块边界、依赖和验收。以下保留 MVP 阶段的原始设计。

专项实现集中在 `src/selfevol/`，跨模块声明放在 `src/include/duckdb/selfevol/`。下表列出拟议目录和首个使用场景，随实施切片创建。M0 先使用现有测试设施测量，无需预建模块。

| 目录 | 职责 | 边界 |
|---|---|---|
| program | IU、Suboperator 描述、Region、Program、构建、校验和指纹 | 使用 LogicalType 和程序内 ID。无 LLVM、调度器、目录及执行状态依赖 |
| suboperators | 每类计算原语的参数、语义、合法性与工作量特征 | 依赖基础描述。行为与节点数据分开，类型约束单处定义 |
| lowering | 将绑定表达式和候选输入映射分解为 SEIR，首个入口为 FilterLowering | 对应 decay。只读宿主语义，不规划、取块或编译。禁止依赖构造好的执行器才能检查资格 |
| compiler/llvm | 从已校验 Region 生成、优化、验证、链接和销毁 LLVM 产物 | 唯一引入 LLVM 头和链接依赖的边界。对外只给出宿主 ABI、产物 owner 与资源账单 |
| runtime | FilterBinding、向量适配、入口选择与调用、局部试探 | 复用执行上下文，禁止自行调度、发布版本或越过计划范围变更算法 |
| catalog | 实例级版本目录、不可变就绪快照、租约、失效与退役 | 复用现有缓存与预算设施。区分稳定描述与进程内资源，不在锁内执行编译和回收 |
| feedback | [原生 Filter 观察器](m51.md)、匿名结构画像、执行计数和收益反馈 | 复用 QueryProfiler，局部归并、有界保留。不能持有用户输入或自行决定发布 |
| maintenance | 跨查询维护轮次，组织选题、生成、差分、评测和发布 | 显式触发。仅此层协调多模块，不从查询热路径调用编译器 |
| synthesis | 后续扩展规则、枚举和 LLM 候选生成 | MVP 不创建。只提交可验证描述，无执行和发布权限 |

[M5.3](m53.md) 在 runtime 增加无 LLVM 链接依赖的固定入口接口和实验注册状态。仅在普通规划路径显式开启，后续由正式候选决策替换。M5.1 起核心库构建 program、lowering 和 feedback，包含原生画像所需的只读向量检查。可选测试包复用核心实现并继续承载[双入口实验](llvm_filter.md)。当前 TrySelect 与 ORC 模块在同一实现文件，产品接入前依照下述边界拆分。

## 避免循环依赖

- 基础描述只含数据。验证器消费语义定义，原语实现依赖最小描述头。具体 LLVM 发射函数保留在 compiler/llvm，按同一操作种类分派。
- CBO 读取值描述、能力与工作量，持有稳定版本标识。构建器解析获胜计划并绑定租约。共享的 ABI 和产物句柄声明不包含 LLVM 头。runtime 不回调搜索，catalog 不读取执行热路径对象。
- 物理执行器保留现有 DataChunk、Vector、SelectionVector 和 OperatorState。SelfEvolution 不构建另一套 Pipeline、TaskScheduler、Morsel 或线程池。
- 源码目录之间的依赖在评审时按实际 include 和链接目标检查。LLVM 可选目标禁用时不探测 LLVM，不遗留未解析符号。开启时核实目标架构、编译器、CRT 和部署依赖。
- 针对一个新增原语，评审应能从绑定识别、语义验证、LLVM 生成、成本特征追踪到差分测试。参考[子算子规范](suboperators.md)和[调用合同](kernel_abi.md)。

## 代码与测试约定

遵循[项目工程规范](../agents/AGENTS.md)和[根目录规范](../../AGENTS.md)。使用 duckdb 命名空间，文件及变量 snake_case，类型和方法 PascalCase，tab、120 列、UTF-8 无 BOM。使用仓库现有所有权、错误处理和 Vector 迭代器及 Writer 约定。测试归入现有 Catch 与 SQL runner，性能样本和设计决策由本专项主入口追踪。
