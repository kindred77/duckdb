# 物理候选按请求槽位读取 Memo 输出

GPORCA 的 `CPhysical::FUnaryProvidesReqdCols` 通过 `CExpressionHandle::DeriveOutputColumns` 读取已有的子输出，再检查所需列。DuckDB 原生物理候选原来把组的全部输出复制成 `DerivedProperties`，再用逐列查找检查请求是否可满足。这个校验发生在构造候选之前，即使请求只指定一个槽位。

现在从冻结的 Memo 输出布局直接读取所需槽位，检验范围和含 collation 的类型一致性。分布和重扫仍消费原生属性的可满足性判断，实际候选在准备和构造阶段继续给出完整输出及各自的来源、顺序和能力。请求校验仍消耗工作量并检查中断。

64 列已登记物理模板的基线中，完整请求和单列请求各使用 131 个可选生成单位。缺失槽位、错误类型、collation 不匹配和不支持的分布在额度 2 时均使候选准备提前停住。修改后，四组拒绝都能在至多一个可选工作单位内完成。同一模板上的单列请求比完整请求少至少 63 个可选生成单位，生成的候选仍保留 64 个输出列。

69 项物理候选、输出布局、来源属性和相邻搜索检查通过，0 跳过。Q16 完整诊断的九项对照一致，可选工作 366651→366651，必需工作 279241→279241。原 300000 产品预算门在两种剪枝模式下均耗尽。[运行结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_native_request_output_slots_v1/result.json)

## 归并后按所需列集合复用上下文

`DerivedProperties::Satisfies` 逐个检查所需列是否存在，`PlanProperties::Validate` 拒绝重复槽位。
但 `HashContextKey` 和属性相等判断按向量顺序比较。经反序别名进入同一规范组，原始列 0、1
映射为 1、0，直接请求规范组则为 0、1。即使二者需要完全相同的列和排序，仍会重复枚举。

对齐 GPORCA 所需列集合的语义，复用 `SearchEngine::State::MakeKey` 作为唯一规范化入口。
映射到规范组后仅在所需列无序时按槽位排序，类型和 collation 跟随列。保留实际输出布局，
不改变排序、分布及分区键的顺序。请求和输入快照校验复用 MemoSlotMapping，恒等路径不用
生成整组索引数组。按实际请求列计必需工作，快照仍逐列校验类型，统计列仍单独排序去重。

`[cbo_request_slot_set]` 先以反序别名请求升序键 0，再从规范组请求升序键 1。
修复前上下文 1 → 2、候选枚举 2 → 4。修复后复用原计划对象，枚举和上下文数不变。
反序列举同一集合也复用。改变排序键选择另一实现，缩小列集合另建上下文。

两批定向检查分别通过 181 项和 36 项，均无跳过，覆盖搜索、阶段、Q16、属性、CTE 重优化与外层统计。
CSE 探针与[上一版 48 条记录](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_6_cse_planning_work_v1/projection_inputs.tsv)
逐字节一致。收益由别名回归用例证明，未据此推断常规 CSE 查询提速。
