# Suboperator 定义与扩展规范

[专项入口](README.md) · [SEIR](seir.md) · [代码组织](code_structure.md)

## 定义放在哪里

首期将 IUId、IU、Suboperator、Region 和 Program 集中定义在 [program.hpp](../../src/include/duckdb/selfevol/program/program.hpp)。单输出节点的序号同时是其 IU 编号，EmitSelection 和 EmitValues 都是终点，不再定义 IU。[program.cpp](../../src/selfevol/program/program.cpp) 负责校验与指纹，[FilterBinding](../../src/include/duckdb/selfevol/program/filter_program.hpp) 保存本次查询的列位置和常量。[Lowering](../../src/selfevol/lowering/filter_lowering.cpp) 负责从绑定树构图，[LLVM 编译器](../../src/selfevol/compiler/llvm/filter_compiler.cpp) 按图生成入口。[M5.3C](m53c.md) 已扩展单区域图的类型和三值逻辑。[M5.3D](m53d.md) 增加 SMALLINT 同列等值 OR 的专用入口，保留原有 INTEGER 合取。

参考 InkFuse 的 [IU](https://github.com/kindred77/inkfuse/blob/b723fd7/src/algebra/IU.h) 和 [Suboperator](https://github.com/kindred77/inkfuse/blob/b723fd7/src/algebra/suboperators/Suboperator.h)。保留值的类型及生产消费关系。使用程序内 ID 表达引用，节点中不保存虚函数回调、宿主对象地址、线程状态或 LLVM 指针。

| 描述对象 | 最小字段和约束 |
|---|---|
| IU | IUId、LogicalType、值类别。ID 在一个 Program 内唯一，跨图比较先规范化 |
| Suboperator | SuboperatorId、操作种类、按语义排序的输入和输出 IUId、类型安全的参数。节点不持有运行时资源 |
| Region 边界 | 声明输入槽、结果格式与控制条件。Filter 的有序行号通过边界输出，不伪造 SQL 列类型 |
| 行为定义 | 每个操作种类唯一对应参数、输入输出、类型推导、纯度、异常、NULL、验证和成本所需工作量。LLVM 发射逻辑按同一种类分派 |

## 已验证语义的新原语

[M5.3G](m53g.md) 在图校验和单行参考求值中支持以下原语。SQL 自动识别、向量执行与后端准入逐项另验。

| 节点 | 输入 | 结果与约束 |
|---|---|---|
| CHECKED_INT32_CAST | BIGINT | INTEGER，越界报错，NULL 传播。[H.1](m53h.md) 已接入单列比较 Filter |
| BIGINT_TO_DOUBLE | BIGINT | DOUBLE，按宿主转换规则求值 |
| MULTIPLY_DOUBLE | 两个 DOUBLE | DOUBLE，任一输入 NULL 则结果 NULL |
| DATE_TRUNC_MONTH | DATE | 月首零点的 TIMESTAMP，保留 NULL 和正负无穷。[I.2](m53i2.md) 已接入 LLVM 投影 |
| EMIT_VALUES | 1 到 32 个 IU | 按列序输出值及有效性，每输入行对应一行 |

## 已接入 LLVM 的首期最小集合

| 原语 | 输入 | 结果 | 合法条件 |
|---|---|---|---|
| LoadColumn | 列槽 | INTEGER IU | 已绑定、类型精确匹配，调用时验证表示与有效性 |
| LoadConstant | 常量槽 | INTEGER IU | 同类型非空字面量，由本次绑定提供 |
| Compare | 两个 INTEGER IU | BOOLEAN IU | 只接受已核对的内建有符号比较 `=`、`<`、`<=`、`>`、`>=` |
| Conjunction | 有序 BOOLEAN IU 列表 | BOOLEAN IU | 只允许 AND。完全匹配、纯计算且可安全提前求值时开放双策略 |
| EmitSelection | 一个 BOOLEAN IU | Region 行号输出 | 每行至多写一次，仅保留 TRUE，按逻辑行顺序输出 |

以 `a < b AND c >= d AND e = f` 为例，六个输入列各有独立槽。以下是规范化后的示意图文本。

```text
u0..u5 = LoadColumn(slot0)..LoadColumn(slot5)
u6 = Compare(LT, u0, u1)
u7 = Compare(GE, u2, u3)
u8 = Compare(EQ, u4, u5)
u9 = Conjunction(u6, u7, u8)
EmitSelection(u9)
```

节点次序给出依赖约束。短路版可按需生成后续比较，全量版可先计算全部安全比较再合并。两者都从这张图生成。原型 Count 属于后者的一种实现，实际分支和访存以目标代码为准。

## 构建、校验和行为注册

- FilterLowering 使用 [BoundComparisonExpression](../../src/include/duckdb/planner/expression/bound_comparison_expression.hpp) 等现有接口检查实际绑定。能力探测和构图共用规则，禁止分别维护两份白名单。拒绝原因应能区分输入形态、语义风险、预算和后端能力。
- ProgramBuilder 统一分配 ID、维护槽映射与来源。ProgramVerifier 检查唯一生产者、输入已定义、无环、参数和类型一致、输出完整、边界合法及规模上限。另需核对与原绑定谓词的对应关系。缺少任一合取项的图即使类型正确也不得通过。
- MVP 采用静态登记与分派。语义定义不依赖 LLVM，后端按操作种类声明可生成能力。新增原语须覆盖校验、工作量特征和后端支持性测试。缺实现时拒绝该特殊候选，不允许默认生成空操作。CBO 统一换算成本。
- 新增策略先证明同一输入域上的语义等价，包括 NULL、异常顺序及外部可见行为。还要提供正例、拒绝例、原生差分和不同分布的性能对照。未来 LLM 只可提议已登记原语及策略，不能注册机器码或自行声明等价。
- [M5.3I.1](m53i1.md) 已在单列 Projection 中接入 BIGINT_TO_DOUBLE 和 MULTIPLY_DOUBLE。可抛错的投影还需定义异常合同。聚合、Join 还需状态初始化、更新、合并、并行与销毁规则。排序和窗口需要分区、顺序及物化边界。首期不预设这些操作已经能用纯值图表示。

## 按负载扩展的顺序

P0 已在图校验和维护测试参考实现中支持。LoadColumn、LoadConstant 通过 `source_type` 指定类型。Compare 要求同类型，Conjunction 通过 `operation` 选择 AND 或 OR。IsNull、IsNotNull 均读取一个 IU。SetContains 的首个输入为待测值，其余 1 至 32 个输入必须是同类型常量槽。所有谓词产生 BOOLEAN。SQL 入口当前只提取 2 至 32 个非空 SMALLINT 或 [BIGINT](m53h2.md) 常量的同列等值 OR，其余新形状仍需独立准入。

[机会发现](discovery.md)提供缺失能力及其工作量。分别描述语义原语、IU 类型、输入表示和实现策略。同一个集合判断可以有多种实现，避免按查询、类型与算法的组合增加节点。下表表示优先级，具体交付由热点证据决定。

| 优先级 | 语义能力 | IU 类型重点 |
|---|---|---|
| P0 | 扩展 Conjunction 支持 OR，增加 IsNull、IsNotNull、SetContains | BOOLEAN、SMALLINT、INTEGER、BIGINT |
| P1 | Not、Add、Subtract、Multiply、Cast、Select / CASE、EmitValue | TINYINT、FLOAT、DOUBLE、DATE |
| P2 | Divide 与更复杂的类型运算 | TIMESTAMP、DECIMAL、VARCHAR |

首个业务切片只要求 SMALLINT 小集合所需能力。按表示逐步验证 Flat、Constant、Dictionary 和 Sequence，单独检查有效性及选择向量。未获支持的组合整批回退。后续算术需核对溢出、转换、浮点特殊值与异常顺序。聚合更新、合并、终结、哈希查找与插入、连接探测和物化还需声明状态生命周期、并发与输出基数合同。

### SetContains 的语义和策略

- 仅合并同一绑定列上语义一致、可安全求值的常量等值 OR。保留常量槽与 NULL 信息。不同列、隐式转换不明或存在副作用时拒绝。重复值不改变结果。常量可重绑定，若生成代码内嵌集合内容则必须区分专用版本并校验绑定。
- 对非空集合，输入为 NULL 返回 UNKNOWN，命中返回 TRUE，未命中且集合含 NULL 返回 UNKNOWN，否则返回 FALSE。WHERE 仅输出 TRUE，投影保留 UNKNOWN。NOT IN 必须先做三值取反。测试包含重复、全 NULL、负数、类型边界和越界常量，禁止静默截断。
- 比较线性扫描、无分支比较、位图、查表和 SIMD。位图先检查偏移与范围，避免负数、溢出及非法移位。集合大小、跨度、命中率、布局和行序进入评测。策略变化不改变语义节点。
