# SEIR 计算表示与融合边界

[专项入口](README.md) · [MVP 实施设计](mvp.md) · 单 Region 的选择与值出口已在测试包验证

SEIR（SelfEvolution IR）就是 Program 内的声明式 Suboperator 图。它保留 SQL 计算语义、数据依赖和允许的融合范围。可信生成器直接将它转换到 LLVM IR。首版不增加 C 风格过程式 IR、MLIR 或另一套调度机制。

## 图校验与后端准入

[M5.3G](m53g.md) 增加 `FinishProjection()`。与 `FinishFilter()` 共用类型、拓扑、槽位和活跃性校验，末节点须匹配调用者指定的出口。值出口的 IU 列表有序，可重复。单个 BOOLEAN 输出也不能与选择图混用。[M5.3I.1](m53i1.md) 的首个可执行值图仅生成一列 DOUBLE。宿主保留其他直接引用列和结果顺序，物理列号不进入机器码。[M5.3I.2](m53i2.md) 增加 DATE 列、DATE_TRUNC_MONTH、EMIT_VALUES 的单结果图。月份粒度由节点语义固定，季度不允许复用该图。

[M5.3C](m53c.md) 将通用单区域图与旧 LLVM 后端能力分开。`FinishFilter()` 校验类型、依赖与选择出口，`AcceptsBindings` 在绑定时核对槽数和类型。`Finish(expected_terms)` 还检查 INTEGER 合取形状与原始项数，用于现有 SQL Lowering。[M5.3D](m53d.md) 为同列 SMALLINT 等值 OR 增加独立的 `IsSmallIntSet()` 形状检查。[M5.3H.1](m53h.md) 增加 `IsCheckedCastComparison()`，只接受按序的 BIGINT 列、受检转 INTEGER、INTEGER 常量、比较及选择出口。[H.2](m53h2.md) 将集合形状校验合并到 `IsIntegerSet(type)`，按 SMALLINT 与 BIGINT 分配不同的常量和布局契约。

## 首期 INTEGER 合取闭环

- [ProgramBuilder](../../src/include/duckdb/selfevol/program/program.hpp) 顺序登记节点，Finish 接收绑定表达式的原始合取项数。[校验](../../src/selfevol/program/program.cpp)要求引用指向已定义值，输入槽连续，比较两侧均为 INTEGER，合取按原顺序恰好覆盖每个比较，唯一选择出口消费合取，拒绝孤立节点。类型由节点推导。现阶段只接受可信 Lowering 构造的绑定，结构校验本身不能证明任意外部图与 SQL 等价。
- 当前语法版本和节点字段以固定宽度、小端顺序计算 FNV-1a 结构指纹。比较方向、参数位置及重复引用进入身份。具体列号、地址和常量值只进入本次绑定。指纹相同还需逐节点判等，不能单独作为持久机器码缓存键。
- [CompiledFilter::Rebind](../../src/selfevol/compiler/llvm/filter_compiler.cpp) 在绑定时核对完整结构。新句柄保存自己的绑定，共享原 LLJIT 模块，最后一个句柄销毁时回收。热路径不计算指纹、不查目录。此处仅验证同进程显式复用，尚未实现跨查询自动查找与版本退役。
- [定向测试](../../test/selfevol/filter_baseline.cpp)将第一列的开区间下界 0 改为第二列的 4，保持上界 10 和比较方向。先核对原始结果行号 0、2，再释放原句柄，两种入口均应只返回行号 1。改变列别名关系或把严格大于改成大于等于时拒绝复用。反例还包括自引用、类型错误、重复合取项、跳号槽及缺失输出。

## 单区域回归与重测

Windows x64，MSVC Release，源码 26ae195aa7c 加本次修改。沿用[双入口实验](llvm_filter.md)中的构建和输入，关闭实验 CBO，单线程。开启 LLVM 时每轮 9,058 项断言通过。关闭 LLVM 后构图和校验仍执行，7,374 项断言通过。首次运行受同期桌面负载影响，仅用于正确性。确认 IDEA 与编译任务退出后，在独立进程重跑同一份 LLVM 测试包，保留[两轮原始记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/self_evolution/seir_samples.csv)。

每轮同进程、八次交错测量，下表为 domain=2 的 ns/输入行中位数。

| 轮次 | 行序 | 原生 | LLVM 短路 | LLVM 全量 |
|---|---|---:|---:|---:|
| clean | 随机 | 9.22 | 14.76 | 3.11 |
| clean | 分组 | 8.72 | 1.59 | 2.94 |
| repeat | 随机 | 5.57 | 8.83 | 1.75 |
| repeat | 分组 | 5.85 | 1.01 | 1.97 |

两轮内均发生行序相关的排名反转。原生及编译版的绝对时间跨轮波动较大，不能单独归因于 IDEA，也不能由此推断重构带来加速。仍是显式调用入口的微基准，没有在线选型或 SQL 端到端收益结论。

## 从 InkFuse 迁移的三个机制

| 原型源码 | 迁移方式 |
|---|---|
| [Filter::decay](https://github.com/kindred77/inkfuse/blob/b723fd7/src/algebra/Filter.cpp) | 独立 Lowering 层分解已绑定的候选计算，保留来源和输出映射。首期不改 PhysicalOperator 基类 |
| [Pipeline](https://github.com/kindred77/inkfuse/blob/b723fd7/src/algebra/Pipeline.h) 与 [CompilationContext](https://github.com/kindred77/inkfuse/blob/b723fd7/src/algebra/CompilationContext.h) | 显式记录 IU 的生产和使用关系，以 Region 作为可编译边界。宿主提供行批和状态 |
| [repipeRequired 与 repipe](https://github.com/kindred77/inkfuse/blob/b723fd7/src/algebra/Pipeline.h) | 从子图的外部使用推导必须物化的值，切分后重建边界。MVP 验证边界信息完整性，后续再搜索跨算子切分 |

## 同一查询的两个视角

```mermaid
flowchart TB
  subgraph Host[宿主执行]
    S[Source] -->|DataChunk| F[PhysicalFilter]
    F -->|Reference 或 Slice| P[下游算子]
  end
  subgraph Generation[维护阶段生成]
    E[绑定计算描述] --> L[FilterLowering]
    L --> G[Program 中的 Filter Region]
    G --> A[短路 Kernel]
    G --> B[全量合并 Kernel]
  end
  F -->|已选融合策略| R[Runtime]
  A -->|已验证入口| R
  B -->|已验证入口| R
  R -->|有序行号| F
```

图中的生成与调用发生在不同时间。首次查询只观察，维护轮次依据保留的规范图准备产物。后续查询从就绪快照匹配已批准程序。未选融合时仍调用原生 SelectExpression。

| 对象 | 含义与约束 |
|---|---|
| IU | 有类型的逻辑值。由程序内 ID 引用。列值、常量、比较结果均可作为 IU。具体寄存器、Vector 地址和 LLVM Value 不进入描述 |
| Suboperator | 消费和产生 IU 的声明式节点。参数和行为见[子算子规范](suboperators.md) |
| Region | 具有明确输入、输出、控制和状态边界的可编译片段。首期每个 Program 只有一个 Filter Region |
| Program | 一次计算的不可变描述，包含 IU 表、节点、Region 及边界。由 Builder 构建、Verifier 验证后冻结 |
| State | 未来跨行、跨批或跨阶段共享的可变状态。需声明布局、作用域、读写顺序、合并和销毁。MVP 内核无此类状态 |
| Kernel | 对指定 Region 和策略生成的一个可调用入口。同一 Region 可以只有一个入口，也可以有多个等价入口 |
| DuckDB Pipeline | 由宿主管理的执行与调度单元。Region 没有独立取块、线程池、事件或阻塞恢复机制 |

一个 DuckDB Pipeline 可依次调用多个 Kernel。将来的 Join Program 可以包含 Build、Probe 等 Region，分别由不同宿主 Pipeline 调用。阶段依赖仍由宿主保证。State 的引用不能用普通标量 IU 隐式传递。对有副作用的节点，仅有数据依赖不足以确定执行次序。

## 结构身份与生成时机

1. 规划中，Lowering 读取候选所依据的绑定表达式和输入绑定，识别可分解形态。使用同一套规则生成规范结构和拒绝原因。搜索只做预算内匹配，不构造执行器或调用 LLVM。观察模式仅为最终执行的合格原生计算保留脱敏结构与统计。
2. 维护中，按规范结构选题。固定节点依赖次序、首次引用的槽号、精确逻辑类型、比较方向、常量槽类别、重复引用及语义版本。指纹用于查找，完整描述用于判等。生成策略、目标 CPU、LLVM 选项及 ABI 再区分产物。
3. 计划提取后，核对已解析列位置和实际输出映射，单独构造每次查询的 FilterBinding。当前字面量、列地址、表名、线程号和指针不参与通用内核身份。若未来将常量嵌入代码，则其值必须加入产物身份。
4. Runtime 按已选策略调用 Kernel。样本、当前入口、计数和租约属于执行状态，不修改 Program。只有作用域、错误行为、状态布局及输出完全兼容的入口才能共享一次试探。

## 从单 Region 到跨算子融合

以 Filter 后接 Projection 为例。切开时前段返回有序选择，投影必须能读取后段依赖的原始输入。融合时同一行先判断谓词，仅对命中行计算投影。若投影可能抛错，提前执行会改变错误行为，必须保留控制依赖或拒绝方案。

未来对一个候选子图，外部定义且内部使用的 IU 成为输入，内部定义且外部仍需的 IU 成为输出。保留原有输出顺序、选择映射及必须物化的边界，重建生产者和消费者并再次验证。遇到跨阶段屏障、状态生命周期或并行属性变化，先证明可行性再交 CBO 比较工作量、物化和资源成本。普通 Kernel 不能在执行时自行吞并相邻物理算子。
