# Kernel 契约与 Filter 执行 ABI

[专项入口](README.md) · [SEIR](seir.md) · [MVP 实施设计](mvp.md)

## 逻辑输出与可执行实现

[M5.3G](m53g.md) 在 [KernelContract](../../src/include/duckdb/selfevol/kernel/kernel_contract.hpp) 中区分选择与值输出。列槽按位置映射到宿主类型，常量单独校验。选择出口需要能容纳全部输入行的行号缓冲区。值出口逐列校验结果类型、顺序和行容量，保留 NULL，[M5.3I.1](m53i1.md) 已实现单个 DOUBLE 计算结果的专用写入入口。下述选择 ABI 均不能接收值出口。

## 调用边界

宿主 [PipelineExecutor](../../src/parallel/pipeline_executor.cpp) 管理任务、取块、阻塞、恢复和取消。[PhysicalFilter](../../src/execution/operator/filter/physical_filter.cpp) 继续接收 DataChunk，局部 FilterState 持有 SelectionVector、原生求值状态及可选的 KernelTrial。Runtime 负责本批适配、调用和结果检查。生成入口只读本批数据并给出命中行号，不获取下一块。

### 值出口的首个实验入口

[乘法入口](../../src/selfevol/compiler/llvm/projection_compiler.cpp)的参数依次为只读 int64 列、只读 double 列、合并后的有效位、uint32 行数和独占 double 结果区。两个入口分别处理全有效和含掩码的输入。掩码为每 64 行一个字，低位对应较小行号。宿主复制并合并有效位，只有双方有效时才读取负载。结果按原序写入，行数不变，无效位置的负载未定义。

只接受两列 Flat 输入，最多 STANDARD_VECTOR_SIZE 行。结果由 PhysicalProjection 初始化并独占，适配器核对类型、容量、对齐和缓冲区身份后调用机器码，写完更新向量长度。引用列由宿主原位绑定。未支持的表达式全程走原生路径，布局不兼容则仅本批回退。该入口仅在实验连接显式注册，未分配 Filter 的发布版本。

### 月初时间戳值出口

[M5.3I.2](m53i2.md) 与乘法共用投影循环、掩码分支和 ORC 生命周期。月初入口依次接收只读 DATE 列、月内偏移表、逻辑行有效位、uint32 行数、独占 TIMESTAMP 结果区和可空的 sel_t 索引。Flat 和单层字典各有全有效与带掩码入口。字典先核对每个索引，再按逻辑行映射有效位。LLVM 仅在有效位置访问对应字典项。日期用距 1970 年元旦的有符号 32 位天数表示，结果用有符号 64 位微秒表示。整批检查有限日期范围后才写回，跳过无效位置，保留正负无穷。

只读表由 DuckDB 的 `Date::ExtractDay` 生成，长度为 `Date::DAYS_PER_YEAR_INTERVAL`，每项为月内日号减一。宿主在装载首个月初内核时初始化一次。机器码只使用传入的表地址，图和指纹不存进程指针。

### BIGINT 集合入口（ABI 4）

[H.2](m53h2.md) 沿用四参数调用，常量指针按 ABI 解释。此入口读取 2 至 32 个非空 int64 键，禁止窄化和 NULL 哨兵。只接受正向 WHERE 同列等值 OR。发布使用固定线性比较，位图和预计算字典命中表仍限 SMALLINT。

- Flat 使用与 ABI 3 一致的数据和有效位指针，常量宽度不同。
- 单层 Dictionary 的第 0、1 项借用 Flat 子向量的数据和有效位，第 2 项借用 sel_t 索引。进入机器码前逐项检查边界，拒绝超出有符号 32 位 GEP 索引范围的偏移。按物理位置检查有效位及取值，输出逻辑行号。借用仅在本批调用内有效，无需逐行展开。

### BIGINT 判空与比较组合（ABI 8）

[组合谓词](suboperator_coverage.md)使用单列 BIGINT，Flat 与 Dictionary 沿用 ABI 4 的物理列、有效位与索引。Constant 仅求值物理第零行，命中时按逻辑顺序展开。宿主验证输出容量，常量键为本次绑定的非 NULL int64 列表。纯判空不读取键。只接受无副作用的内建比较、判空和二元 AND/OR 树。编译请求 filter-v2 最多 32 项，组合只能引用在先结果。无效行执行独立的 TRUE 集合判断，不读取载荷。显式维护重建合成参数后必须重新绑定并核对整图。

### BIGINT 受检转换与比较（ABI 3）

[M5.3H.1](m53h.md) 仅接受 FLAT_WITH_VALIDITY。[输入适配器](../../src/include/duckdb/selfevol/kernel/input/nullable_input.hpp)校验类型、容量和对齐。列指针表第 0 项为连续 int64，第 1 项为可空的 64 位有效位图指针，空指针表示全部有效。常量槽为非空 int32。

先查有效位，再读取有效值。缩窄后符号扩展不能还原原值时返回 `UINT32_MAX`，与零命中区分。调用方丢弃整批临时行号，返回空 optional，由宿主按原表达式重跑该批并生成原生错误。此约定仅适用于当前无副作用的选择图。

### SMALLINT 集合入口（ABI 2）

[M5.3D](m53d.md) 的专用入口沿用四个参数，列指针表采用 `const void *const *`，由已验证的图和实际布局选择对应入口。常量为符号扩展至 int32 的非空 SMALLINT。只允许正向 WHERE 成员判断，以下两种输入互斥。

- Flat 入口读取 `columns[0]` 的连续 int16，要求所有有效位为真。
- 字典入口读取 `columns[0]` 的临时 int32 字典和 `columns[1]` 的只读 uint32 行索引。[输入适配器](../../src/include/duckdb/selfevol/kernel/input/smallint_set_input.hpp)检查单层 Flat 子向量、索引容量和每个索引的上界。最多 256 个字典项，逐项符号扩展，NULL 映射为键域外的 32768。该映射仅保证选择 TRUE 的行号，禁止用于投影或 NOT IN。索引可重复或乱序，输出仍为逻辑行号。其他布局整批回退。

### M5.3E 实验变体

[多实现测试](m53e.md) 中三个变体分别持有独立模块。线性入口沿用以上合同。位图额外从列指针表的槽 2、3 分别借用 int32 最小值和 uint64 掩码，Flat 模式不读槽 1。两者由绑定对象持有，重绑定时重新计算。字典查表入口只读取预计算的 0/1 临时字典和已校验索引，不接受 Flat。三者只在实验驱动内按明确变体调用。产品目录仍限于既有固定实现，未来发布时必须把策略和对应参数布局纳入版本匹配。

### 首版 INTEGER 合取签名（ABI 1）

以下为逻辑签名，实施时在 C++ 和 LLVM 两端核实位宽、对齐、调用约定及目标布局。仅支持契约一致的目标。

```cpp
using FilterKernel = uint32_t (*)(const int32_t *const *columns, const int32_t *constants,
                                  uint32_t row_count, uint32_t *selection);
```

| 参数 | 约束 |
|---|---|
| columns | 按规范槽序排列的只读连续列，各至少 row_count 个有效元素。槽数量由已验证 Program 固定，不能从未验证的索引读取 |
| constants | 按本次绑定提供的同类型常量。零常量槽时允许空指针，生成代码不得解引用 |
| row_count | 从宿主行数受检转换，超过本契约支持范围或为零时不调用 |
| selection | 独占写缓冲区，容量至少 row_count，与输入不重叠。直接写宿主缓冲区前须确认 sel_t 的实际类型、对齐与 ABI 一致 |
| 返回值 | 命中数，范围为零至 row_count。有效前缀为严格递增、无重复且小于 row_count 的逻辑行号 |

当前 [sel_t 定义](../../src/include/duckdb/common/typedefs.hpp) 为 `uint32_t`。实施时仍需核对 [SelectionVector](../../src/include/duckdb/common/types/selection_vector.hpp) 的实际类型和容量。ABI 与策略版本随产物记录。入口地址仅在本机租约内有效。签名不传递 DataChunk 的内部布局，也不假定某个固定块长。

## 每次调用的顺序

1. 检查租约、绑定、列槽、输入表示、有效性和容量。空批直接结束。连续读取能力在 [VectorIterator](../../src/include/duckdb/common/vector/vector_iterator.hpp) 边界检查。[暂存对照](m0.md)已测。当前[Int32ColumnView](../../src/include/duckdb/selfevol/kernel/input/int32_column_view.hpp)在完整检查后通过 FlatVector 的 const 接口借用，不从非连续迭代器推断地址。
2. 不符合所选入口合同的批，如含 NULL 的连续列、超限字典、Constant，整批进入计划声明的原生 SelectExpression，不消耗有效样本。适配属于已选策略的一部分。版本或 ABI 错误不能按输入适配处理。
3. 可用批只调用一个入口一次。入口不得分配、抛错、发起回调、持有跨批引用或越界写入。检查命中数，差分和诊断测试逐项验证行号。出口检查无法防止错误机器码越界，准入前还须验证生成规则、索引上界和独立进程中的边界用例。
4. 全中由宿主 Reference，部分命中 Slice，无命中保留空结果。中断或错误不提交半批，不通过另一个版本重跑。由宿主维持输出引用的所有权。

## 状态和测试

- 计划固定入口集合、租约和版本化策略。试探状态随局部 OperatorState，复用时 Reset，结束时只归并一次。锁定胜者后不再逐块对内核计时。各批的预热、比较与预算见 [MVP 决策规则](mvp.md)。
- 实例目录退役版本时先停止发放新租约，等所有实际调用与计划结束才释放模块和额度。隔离已知错误版本时阻止继续进入。编译或校验失败不影响旧的健康版本。
- 定向验证空输入、零常量、槽重用、不同布局、最大合法行数、短尾、全中全空、混合表示、取消和并发退役。对比每个行号及最终输出，记录适配、内核、结果处理和整条查询耗时。
- 未来带状态入口单独定义 ABI。Build、Probe、Combine 及 Finalize 的调用顺序由宿主执行阶段保证。不得将本签名扩展为无布局约束的任意指针接口。
