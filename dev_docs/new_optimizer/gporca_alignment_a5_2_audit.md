# A5.2：有界变换与有效进展审计

状态：**Task 4 / A5.2 已验收**。[最终证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_2_task4_closure_v1/result.json)绑定稳定源码与运行身份：完整 CBO **543 通过、0 跳过**，包含匹配的 C++ 和 CBO SQL。上一 542 门与局部停止不变性负例的失败日志保留，最终状态以修复后的本次稳定门为准。

本项关闭范围是 Task 4 的绑定前适用性、有界变换、正常截断后的完整候选发布，以及实际探索/实现消费者核对。显式子优化顺序、相关/CTE、实际阶段策略、全产品迁移和 A6 仍未完成。

## 职责、流程与消费者

参考身份沿用 [A0](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a0_reference_v1.json)。本批实际核对的 `CGroupExpression.cpp`、`CJobTransformation.cpp`、`CExpressionHandle.cpp`、`CCostContext.cpp` 均与 A0 字节指纹一致，不宣称上游版本等价。

| 合同 | 当前生产路径 | 证据与边界 |
| --- | --- | --- |
| 绑定前适用性 | `ApplyRule` 先检查启用状态、根模式和可选 Promise，再创建绑定游标；绑定相关合法性仍在原生规则中 | [Promise](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_2_promise_v1/result.json)：拒绝不消耗匹配预算，Memo 更新可重新判断，禁用规则不调用 Promise |
| 单变换绑定额度 | 取规则与冻结策略额度的较小值；零额度在枚举前停止，已匹配或已记忆的绑定都计入本次额度 | [绑定限额](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_2_binding_limit_v1/result.json)、[冻结策略](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_2_policy_v1/result.json)：真实孩子 Join 两个备选进入根绑定乘积，0/1/2/3 额度及外部策略修改验证 |
| 单变换工作额度 | `SearchBudget::WorkScope` 读取同一查询计数器，覆盖匹配、绑定键与生成；不重置总额度，不把局部停止标为全局耗尽 | [工作限额](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_2_work_limit_v1/result.json)：0/1 边界、全局耗尽、绑定重试和作用域恢复 |
| 正常停止发布 | 生成中途局部停止时，在 emitter 析构前取出完整候选；退出匹配和局部作用域后提交，仍消耗总预算；未完成绑定不记为全部生成 | 两节点完整计划保留，未完成片段和 64 节点候选提交中途停止均不留下半个候选；Memo 枚举期间保持只读 |
| 探索变换 Job | `TransformationJob` 消费 `NativeRuleResult` 并记录停止状态；局部停止正常完成，只有全局耗尽让出；异常和取消继续传播 | 对应 GPORCA `Transform` 保留结果、`CJobTransformation::EevtTransform` 随后 `InsertXformResult` 的职责顺序；本地工作单位与额度按 DuckDB 制定 |
| 实现变换 Job | `ImplementationTransformationJob` 消费原生 provider 的结构工厂描述、共享预算和固定版本；完成后再准备、定价与抽取 | 当前原生每根最多四个描述/变体；真实 Engine 在探索禁用或局部额度为零时仍完成 Hash/Nested Loop 实现与定价，不静默丢失执行能力 |

原生物理工厂保留在 `NativePhysicalCandidateProvider`，由冻结的原生配置与 provider 版本校验约束。逻辑探索开关和零局部额度不能关闭必要物理实现。按阶段选择实际规则/工厂集合仍是 A5.5；本项不把查询级快照、固定工厂列表或更换 stage ID 视为 A5.5 完成。该适配符合主清单允许保留原生 provider 的边界，没有新增生产搜索控制循环。

## 生产 Join 与候选覆盖

[Join 证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_2_join_bound_v1/result.json)覆盖以下范围：

- 生产规则设置 32 个绑定、65536 工作单位及当前剩余预算四分之一的上限，冻结策略可进一步收紧。完整根配方一形成便生成、暂存并释放临时根树形，删除整批根树形缓冲与延后生成循环。
- 2–8 表 × 查询预算 4096/300000 的 14 组单次应用保留后续工作额度；8192 规则额度下，2–7 表仍保留完整候选。8 表不承诺额度内必然产生新候选，但保留原生可执行 incumbent。
- 独立递归连接划分枚举与 Memo 可组合空间对照，2/3/4 表链式 Join 分别为 2/8/40 种有向树形；不把该范围扩大成任意图或任意规模穷举证明。
- 2–8 表 × 0/4096/300000 三档预算共 21 组实际固定原生根各执行两次。不同输入表具有不同字符串值，完整类型与元组多重集一致，捕获根身份以排除重规划；结果规模为 5–257 行。

## 异常与清理

普通回调返回和正常局部停止都必须验证 Memo 版本与表达式数量。收尾负例先暂存完整候选，再通过外部引用非法修改 Memo 并触发局部停止；该调用必须报不变性错误，不发布待提交候选。回调已自行写入的非法内容不由此接口回滚，错误必须向调用者传播。

活跃源码已删除 `NativeRuleClass`、category 字段、无效赋值与只接受 EXPLORE 的重复判断。未实现的 MANDATORY/NORMALIZE/IMPLEMENT/FINALIZE 分类不再占位；职责由实际 Job 和原生工厂承担。旧 bool 应用接口和整批根候选缓冲均已退出。历史验收的源码快照仍作为证据保留，不参与生产构建。

## 最终验证

修复后定向 9 项、相邻 120 项及稳定完整 `[cbo]` 543 项均通过，0 跳过；计数重叠，不相加。84 份相关源码、7 份运行文件、4 份参考指纹在定向至最终完整门期间一致，原有 43 份工作文件指纹保留；格式和差异检查通过。

Memo 不变性负例先出现三处行为失败，修复后通过。完整门重跑的范围与理由在启动前登记：生产 matcher 新增异常路径校验，原 542 门不能证明该修复；不是对不变源码机械重跑。

`[cbo]` 包含匹配的 C++ 与 CBO SQL，不代替 A6 默认/配置、完整 SQL 产品域、资源、并行、取消/重绑定和成本校准验收。
