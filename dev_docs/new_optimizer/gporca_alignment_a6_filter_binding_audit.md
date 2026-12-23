# Task 8 / A6：过滤区域绑定与原生遍历开销审计

> [Memo 输入性质与局部过滤检查点](gporca_alignment_a6_filter_memo_locality.md)已实现局部绑定、有限等价别名与较早驻留组复用，修复重复投影拆分及阶段种子成本回退。27项原生过滤、53项相邻控制、公共SQL默认/五配置及额外原生SQL通过；完整CBO **721通过/1个已知Q16失败、0跳过**。原CBO DISTINCT现为 **21通过/2失败**，新增过滤计划误排名已定位到被原生构造省略的恒等投影仍计价，优先继续修复；AVG、全族迁移及A5/A6仍开放。


状态：**根因范围进一步明确，尚无生产修复**。基线 `62c0e8acfd3`；不关闭 Q16 完整搜索门、原计划门或 A5/A6。证据见[范围、身份及结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_filter_binding_audit_v1/result.json)、[说明](acceptance/artifacts/alignment/a6_filter_binding_audit_v1/README.md)。

## 实际观察

在当前 ABI 上重新编译两个独立诊断程序。第一份保持原规则；第二份仅在诊断程序中以原生过滤规则的逐字副本包裹合法性与生成回调，测量 SearchBudget 前后差值。生产源码、库、规则集合、成本系数及 300000 查询工作额度均未变化。两次搜索均返回 BUDGET_WITH_PLAN，62组/83表达式/11上下文，成本2029.3020140342601。

搜索停止后，对该固定 Memo 的每个逻辑表达式分别完整枚举 FilterRegion：合计340个绑定、3860个绑定节点，匹配消耗7827工作量，所有根都完成、没有截断。327个绑定仅符合“有 Filter 且有关系节点”的形状条件，不等于全部合法。独立枚举上限300万只用于只读诊断，实际只消耗7827，不进入产品搜索、不生成候选。

| 原生规则 | 合法性调用 | 合法性工作 | 生成调用 | 生成工作 |
| --- | ---: | ---: | ---: | ---: |
| relation_filter_pushdown | 271 | 7918 | 258 | 83339 |
| filter_output_columns | 259 | 7398 | 246 | 77119 |

两条规则的合法性及生成合计175774抽象工作单位，占本次300000额度约58.6%。这不是CPU时间或峰值测量；匹配、绑定键、插入及其他规则开销另计。冻结图枚举只证明已停止图的规模，不证明后续候选闭包的规模。因此当前不能将主要问题直接归结为无限绑定乘积；已确认应优先处理每个完整绑定的重复片段工作及其依赖边界。

两个诊断阶段没有执行固定物理根，也没有重跑完整测试。之前705通过/1失败和四次固定根执行仍只绑定各自纪元，不作为本次新增通过项。

## 与参考流程的具体差异

本次实际读取的本地参考仍位于 `yihudb/optimizer`，仓库HEAD为`af834b1187d219fbdaffe86ffe7f35c1d03c6a23`；五个文件原始哈希登记在结果中。这不是未修改上游身份的证明。

- `CBinding::PexprExtract` 遇到 PatternLeaf 直接返回头部，不递归抽取关系孩子。不能由此推断所有参考变换都只看一层；Tree pattern仍有展开职责。
- `CXformSelect2Apply` 的关系孩子为 PatternLeaf，谓词为 PatternTree；`CXformSelect2IndexGet` 明确匹配 Select/Get；`CXformPushDownLeftOuterJoin` 只展开需要移动的关系层，其他关系孩子为叶。
- `CNormalizer::PexprNormalize` 在零孩子时直接返回，注释明确对应从Memo抽取的叶模式。其递归处理尊重已声明的展开边界。
- 当前两条过滤规则都声明完整 FilterRegion + BINDING_EXPRESSIONS，复制整片段后运行 FilterPullup/FilterPushdown 或 ColumnLifetimeAnalyzer。完成缓存可以避免同一完整绑定再次生成，但不能合并“只有无关深层实现不同”的绑定。

目标仍是参考的“声明变换实际依赖、关系孩子保持组引用、由子Job继续探索”的职责，不新增第二套SQL谓词语义，也不将参考类名复制视为对齐完成。

## 后续实现边界与验收

1. 先为列生命周期规则划出所需上层列引用、Filter输出映射和关系孩子布局的依赖边界；原生分析器负责列语义，Memo适配层负责冻结身份、布局和原子候选发布。不能简单只保留第一个代表树。
2. 为过滤下推提供能识别Memo不透明边界的原生入口，再按实际依赖拆分局部变换。当前片段的Opaque carrier是仅提供布局的LogicalEmptyResult，不能直接作为真实空关系交给原生改写；边界必须保留组引用，且不能被空集简化或意外下钻。
3. 在受控小空间中比较旧完整区域与局部变换闭包的候选覆盖、列布局、谓词和固定结果，覆盖Projection、Filter链、Join保留侧/NULL、SetOp、Aggregate及volatile/副作用保护；原有预算/局部停止/取消/重试与Memo回滚门保持。
4. 保持产品300000预算与完整规则集合，重新验证Q16搜索完成、原计划门及其后续语句；再按真实影响面运行完整CBO、默认/配置和固定候选成本实测。若当前假设被新证据推翻，先调整机制，不放松完成断言。

以上作为原Task8–10的继续工作；完整聚合/表函数/Join/递归/动作/扩展入口、规则与旧代码退出、全量A6资源与性能要求均保持。

后续[列生命周期局部变换](gporca_alignment_a6_column_locality.md)已实现并验证；本页计数保留原诊断纪元，剩余过滤下推边界、候选准备工作与Q16完成门继续开放。

[原生输入性质接口](gporca_alignment_a6_filter_input_properties.md)已提供局部变换所需的同步性质输入与作用域合同，复用同一原生保证谓词推导；生产关系过滤尚未切换局部匹配，不能据此宣布本页开销根因已修复或Q16完成。
