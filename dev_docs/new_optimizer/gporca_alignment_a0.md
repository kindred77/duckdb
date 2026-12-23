# A0：参考基线、框架对应与适配合同

- 日期：2026-12-08；起点：DuckDB `4a5ede4633d`，专项分支 `cbo_20261204`。
- 范围：A0 决策与来源记录；本文的目标结构尚未实现，不是 A1–A4 验收。
- 方向：[框架对齐清单](gporca_alignment.md)；语义边界：[设计](design.md)。

## 1. 固定参考与更新规则

本批参考为 `/home/kindred/mywork/projects/cpp/yihudb/optimizer`，父仓库 HEAD `af834b1187d219fbdaffe86ffe7f35c1d03c6a23`。捕获前后 HEAD 一致、`optimizer` 工作区无修改，73 个文件在捕获后再次核对原始字节 SHA-256 一致。路径、大小、哈希、核心状态枚举和实现方法名见 [参考指纹](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a0_reference_v1.json)。这是本地参考身份，不推测上游 ORCA commit，不以旧行号代替指纹。

用户正在更新参考仓库。后续每个实现切片读取参考前核对实际文件指纹；参考有变化时先比较本切片涉及的核心文件。无关更新不阻塞推进；影响合同的变更登记为新参考版本并说明采纳范围。已经使用的 v1 保留，不能原地改写为更新后的内容，也不能把未读取的新版本用于本批来源声明。

本地历史 `git log -S` 将 `CCostContext::m_pdrgpcc` 和 `COptimizationContext::m_pdrgpstatBaseline` 的引入定位到 `8acf379e2`；`CChildPlanEnumeration` 定义在 `base/CCostContext.h`，不是独立 search 头文件。`48ba46a1e` 又修改了统计上下文组织。选定子计划、枚举前缀和统计基线作为本地参考合同保留，但不泛称为上游原生行为或自动继承其生产验收。

## 2. 类、方法与职责对应

目标列中的类职责须有实际拥有者；现有类名可以保留为入口或适配服务，不能让下表所列职责继续散落于匿名回调后宣称完成。所有方法定位相对参考根，实际版本以指纹文件为准。

| 参考类及主要入口 | 当前 DuckDB 实现 | A1–A4 的目标职责与所有权 | 验证位置 |
| --- | --- | --- | --- |
| `CMemo::PgroupInsert`、`PexprExtractPlan` | `Memo::InsertGroupExpression`、`InsertEquivalentPlan`、逻辑抽取 | Memo 拥有逻辑和物理优化表达式；规范组身份、去重/合并；胜者沿固定子 cost contexts 抽取 | `cbo_memo.cpp`、`cbo_extraction.cpp` |
| `CGroup` 的状态、表达式列表、优化上下文表与等待队列 | 私有 `Memo::Group`，上下文另存于 SearchEngine | Group 拥有等价关系的表达式索引及请求注册；session 统一拥有实际对象；合并使关联缓存和任务失效 | `cbo_memo.cpp`、`cbo_search_engine.cpp` |
| `CGroupExpression::SetState`、`PccComputeCost` | 私有逻辑 snapshot 与独立物理 provider | 表达式身份包括类别、原生描述、子组和必要 occurrence；保留来源规则、探索/实现状态及按请求组织的 cost contexts | `cbo_memo.cpp`、`cbo_cost_search.cpp` |
| `CBinding::PexprExtract`、`FAdvanceChildCursors` | `NativeRuleAdapter::EnumerateBindings` | 原生只读 binding 游标/视图，枚举组内表达式及子绑定；Job 可恢复，不能每次生成整棵可变计划 | `cbo_rules.cpp`、`cbo_fragments.cpp` |
| `CXformFactory`、`CXform`、`CXformResult` | NativeRuleRegistry、合法性/生成回调、emitter/sink | 保留规则注册、promise/启用判断、探索与实现分类、原子结果提交和来源；具体规则继续来自 DuckDB | `cbo_native_rules.cpp`、`cbo_join_rules.cpp` |
| `CEngine::Optimize`、`ScheduleMainJob`、`FinalizeSearchStage` | CostBasedOptimizer 顺序调用 Explore，再调用 SearchEngine | Engine 持有本次搜索服务及阶段；每阶段创建根请求、调度 group optimization、运行 scheduler、记录胜者并结束阶段 | `cbo_optimizer.cpp`、`cbo_search_engine.cpp` |
| `CJobFactory::PjCreate`、`CJob::FExecute`、`CJobQueue` | SearchScheduler 的通用 callback 与 waiters | 明确的 Job 类型、身份、生命周期、状态和依赖；相同工作只有一个执行拥有者，多父任务可等待 | `cbo_scheduler.cpp` |
| `CJobGroupExploration/Implementation::ScheduleJob`、`FScheduleGroupExpressions` | NativeRuleSearch 全局任务与 provider 按需枚举 | group job 维护表达式游标，发现新增表达式继续闭包；implementation 依赖 exploration 完成 | `cbo_rules.cpp`、`cbo_scheduler.cpp` |
| `CJobGroupExpressionExploration/Implementation::FExecute` | 规则匹配/生成及物理候选回调 | 先处理子组，再执行本表达式适用变换，最后更新表达式状态；物理结果插入 Memo | `cbo_rules.cpp`、`cbo_physical_candidates.cpp` |
| `CJobGroupOptimization::EevtStartOptimization`、`EevtOptimizeChildren`、`EevtCompleteOptimization` | SearchEngine 私有 Context 的 initialized/current/complete | 按请求等待 group implementation，调度物理表达式及请求组合，按优化级别遍历后完成 context | `cbo_search_engine.cpp` |
| `CJobGroupExpressionOptimization::EevtInitialize/OptimizeChildren/AddEnforcers/OptimizeSelf/Finalize` | SearchEngine 私有 Evaluation 和 candidate callbacks | 显式状态机：初始化、子请求、选定子方案、属性补齐、自身定价、下一组合/结束 | `cbo_search_engine.cpp`、`cbo_cost_search.cpp` |
| `COptimizationContext` 的请求、阶段、统计上下文、最佳成本上下文、状态及等待队列 | OptimizationContextKey 与私有 Context | 按 canonical group、plan/relational 要求、输入统计上下文、阶段、版本及环境区分；拥有候选/胜者索引与请求状态 | `cbo_properties.cpp`、`cbo_statistics.cpp`、`cbo_search_engine.cpp` |
| `CCostContext` 的表达式、请求号、子 contexts、派生属性、统计、成本和剪枝状态 | SearchCandidate、FinalizedCandidate、BestPlan 分离 | 一个候选评估有明确 cost context；已定价对象冻结具体 child cost contexts、配方、属性、统计和成本；胜者更新不改写旧子选择 | `cbo_cost_search.cpp`、`cbo_plan_selection.cpp` |
| `CExpressionHandle`、required/derived 属性对象、`CEnfd*` | 原生 snapshot、Required/DerivedProperties、provider | 只读原生视图；按子位置及执行顺序计算请求；基于已选子结果推导；真实原生 enforcer 进入 Memo 参与成本比较 | `cbo_properties.cpp`、`cbo_physical_builder.cpp` |
| `CChildPlanEnumeration::Select/FAdvance`、`CStatsContext` | 私有 Evaluation choices/frontier 与统计缓存 | 对固定候选快照枚举前缀；前缀变化使后缀请求和统计失效；selected/baseline 统计分别传递 | `cbo_search_engine.cpp`、`cbo_statistics.cpp` |

以上文件均位于 `test/optimizer/`。测试文件已有不代表上述新合同已覆盖或已通过；实施时先补充会暴露具体缺口的行为测试。

## 3. 状态及控制流合同

| 拥有者 | 参考状态顺序/分支 | 目标约束 |
| --- | --- | --- |
| Group | Unexplored → Exploring → Explored → Implementing → Implemented → Optimizing → Optimized | 状态不能替代各请求 context 的完成状态；新增表达式或 merge 不能沿用旧闭包完成结论 |
| GroupExpression | Unexplored → Exploring → Explored → Implementing → Implemented | 逻辑探索和物理实现有独立完成点；物理表达式定价按请求放在 cost context 中 |
| OptimizationContext | Unoptimized → Optimizing → Optimized | 相同请求共用等待与完成记录；预算/取消不能制造“完整搜索”结果 |
| CostContext | Uncosted → Costing → Costed，另有 pruned 标记 | 剪枝记录不可当可执行计划；只有配方有效、属性满足的完整子选择可成为胜者 |
| Group exploration job | Initialized → ExploringChildren → Completed；新表达式继续枚举 | 不只遍历启动时的表达式集合；等待中的任务可恢复 |
| Group implementation job | Initialized → ImplementingChildren → Completed；先等待 exploration | 实现不绕过逻辑闭包合同；变换输出统一提交 Memo |
| Expression exploration/implementation job | Initialized → ChildrenExplored/Implemented → SelfExplored/Implemented → Completed | 子任务完成后才继续本阶段；重复调度不重复完成同一工作 |
| Group optimization job | Initialized → OptimizingChildren → DampingOptimizationLevel → Completed；可回到 OptimizingChildren | 保留优化级别的显式遍历；不导入 GPDB 的强制算法偏好 |
| Expression optimization job | Initialized → OptimizingChildren → ChildrenOptimized → EnfdPropsChecked → SelfOptimized → Completed | 子失败、属性不满足及下一组合存在提前结束/回到子优化分支；不能实现为只能向前的一条流水线 |

主流程为 `CEngine::Optimize → root OptimizationContext → ScheduleMainJob → GroupOptimization → GroupImplementation → GroupExploration`，group job 通过对应 expression job 完成子组及自身工作，之后进入物理表达式优化。每个 expression optimization 冻结选定子 contexts，检查/生成 enforcer，定价并提交 cost context；阶段结束沿 root winner 抽取。`CJobStateMachine::FRun` 在状态不变时让出，在 final 状态完成；恢复后继续原状态，不重启 Job。

参考 `RecursiveOptimize` 作为辅助对照，不作为主迁移入口。第一条可执行路径可先只有一个默认搜索阶段，但阶段身份、结束状态和多阶段测试不能省略。可选预算之外的 incumbent 必须仍是已验证完整方案；内部错误不可伪装成预算耗尽，也不可自动退回整套旧 optimizer。

## 4. 原生边界与明确差异

| 编号 | 适配决定 | 必须保留的语义与代价 |
| --- | --- | --- |
| E1 | 不导入 CLogical/CPhysical/CScalar；使用 DuckDB snapshot、Expression 和原生物理配方 | 关系等价、出现身份、绑定及规则合法性不变；原生标量 matcher 处理嵌入标量，A4 不声称实现通用 ORCA scalar-group xform。需对 scalar 子结构读取和副作用保护给出测试 |
| E2 | 稳定 typed IDs 和 RAII 替代引用计数/内嵌链及裸指针 | session 拥有对象，context 固定子 cost IDs/不可变对象；取消/异常按逆序释放，不保留执行期借用 |
| E3 | 单线程查询内 scheduler 替代 GPOS worker/task 平台 | 保留 Job 类型、状态、去重、依赖、等待/唤醒与阶段；不引入执行器线程安全要求 |
| E4 | 原生 Catalog/表函数统计和规则替代 MD、IStatistics、GPDB xform | plan/relational 需求与统计上下文角色保留；没有原生能力的具体属性/xform 不伪造支持，CTE/相关输入合同在 A3 建模，超出首批路径的实现归 A5 |
| E5 | 原生成本和资源模型替代 GPDB 公式/分布偏好 | selected-child 统计、baseline 统计和语义上下界分离；硬资源拒绝不能被低成本冲掉；子配方 finalized 前无可信下界则不剪枝 |
| E6 | PhysicalPlan builder 替代 ORCA expression/DXL 输出 | 从已选 cost context 固定抽取，最终物理对象不进入共享 Memo；执行可在 session 销毁后重复运行 |
| E7 | ClientContext 中断、配置快照和 SearchBudget 替代 TLS/trace/env/task 错误设施 | 不新增隐藏环境策略；规则/候选/上下文循环可中断；预算、取消和失败结果区分明确 |

GPOS 依赖按功能替换：allocation/pool → 查询作用域 RAII 及原生 allocator；容器/哈希 → DuckDB 容器；refcount → 独占拥有与必要的不可变共享；task/queue/lock → 单线程 Job 队列与显式依赖；异常/assert/cancel → DuckDB 异常、D_ASSERT 和中断；timer/trace → 原生测量/诊断。不得先 vendor 完整库再留下永久 shim。73 个指纹文件是本批阅读范围，不冒充最终编译依赖闭包；A1 验证实际 C++17 单元，完整产品闭包仍归 A7。

## 5. 现有工作处置与后续切片

[工作区清单](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a0_worktree_v1.json)固定本批开始时的 41 个未提交文档/代码/测试路径及哈希，并对 5763 个历史 artifact 路径记录数量与路径列表摘要。它不是文件内容备份，不删除或重写已有改动。

- bounded partition statistics 新接口、stub 和七项测试保留，源码中的 `return nullopt` 仍说明实现未完成；接入 A3 统计来源后再推进，不把过去 RED 当成新接口的 GREEN。
- Catalog/依赖管理及 API/并发测试独立保留。LocalStorage/storage 的混合改动必须按差异切片提交，不整文件夹带。
- 原生规则、出现身份/列映射保护、能力/资源门、固定构造服务及已有执行 oracle 复用。通用 Memo、Context 和 Job 结构调整，旧 provider 只作迁移中的原生配方服务，不成为第二个长期搜索核心。
- 历史构建/测试/排名材料保留其源码纪元；后续切片重新生成相关证据，不重写历史结果。

实施顺序：A1 固定原生只读视图及 session 生命周期；A2 增加统一表达式身份/存储和 group 生命周期；A3 建立 OptimizationContext/CostContext；A4 用 typed Job 贯通 exploration、implementation、优化与固定抽取。A2/A3 必须协同设计，不能先建立无法表达选定子成本上下文的物理候选表。具体签名和失败测试按切片补入实施记录。
