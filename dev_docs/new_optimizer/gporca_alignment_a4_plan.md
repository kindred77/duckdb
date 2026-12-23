# A4 Engine 与 Job 实施计划

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. 当前会话已授权直接实施；沿用当前 checkout，保留原有未提交工作。

**Goal:** 以 GPORCA 的 Group/Expression Job 职责、状态和依赖贯通第一条原生执行路径，并移除被替代的生产控制循环。

**Architecture:** 保留现有 Memo、请求和不可变 CostContext 数据合同，将控制权移至实际 Job。原生规则、属性/统计服务和固定配方构造继续作为服务，不另建 SQL/operator 语义层。统一调度与阶段管理最终由现有 SearchEngine 承担，不能再包装一个调用旧全局循环的 Engine。

**Tech Stack:** DuckDB C++17、原生 RAII/容器、单线程 SearchScheduler、Catch 与已有 SQL 执行 oracle。

**Spec:** [专项方向](gporca_alignment.md)、[A0 状态/流程合同](gporca_alignment_a0.md)、[已验收数据合同](gporca_alignment_execution.md)。

## 全局约束

- 以 A0 冻结的参考文件为基线，采用更新参考前先比较相关文件，不把本地定制当作完整上游生产保证。
- 沿用 DuckDB 风格；不引入完整 ORCA/GPOS/MD/DXL，不复制原生估算和执行语义。
- 实际硬件使用当前更严格的单重负载、`-j1`、两 CPU affinity 和已有温控驱动，不启用 sanitizer。
- 保留零可选预算下的已验证 incumbent、硬资源拒绝、取消、原生能力边界及默认开关。
- 每个通过验证的独立切片 commit、push；不混入原有 dirty 工作。替代路径通过后删除旧实现及无用接口。
- A4 完成前必须做一次独立的全分支 review；现在不启动并行代理。

## A4.1：表达式级变换入口

涉及 `native_rule_adapter.*`、`rule_registry.*`、`cbo_rules.cpp`。

- [x] 观察新表达式根匹配接口的失败：组内指定非首表达式、固定根下的子组合、拒绝物理/opaque 根。
- [x] 在同一个持久 Binding cursor 中固定逻辑根，保留子组 Cartesian 游标、版本和预算检查；不能遍历兄弟根再过滤。
- [x] 生产 TransformationJob 与规则应用实际使用指定 GroupExpression；原子候选提交、来源、失败和禁用选项保持。
- [x] 专项与完整 CBO 验证；提交接口、生产调用点及证据，不以新增未使用重载关闭本切片。

## A4.2：探索与实现的实际生命周期

涉及 Memo 的 Group/GroupExpression、原生规则服务和新增的 Job 实现；具体接口在读取冻结 FSM 后落定。

- [x] Group exploration、expression exploration、transformation 分别持有实际状态和依赖；先等子组，再变换自身，继续处理新表达式。见 A4.2a 实施记录。
- [x] 把 `NativeRuleSearch` 的 rule × group 全局饱和循环替换为 Group/Expression Job；规则类保留匹配、合法性、生成、插入及追溯服务。
- [x] 生产探索收束到 root 可达组；已完成闭包在逻辑版本/规则策略有效时复用，不消耗重复可选工作，见 A4.2b。
- [x] Group implementation 等探索闭包，expression implementation 等子组；物理描述和变换来源统一入 Memo，物理插入不改逻辑统计 epoch。
- [x] 生命周期归 Group/GroupExpression，完成状态对应有效闭包；merge、插入、失败回滚和策略/阶段变化的验证见生命周期审计与既有策略/阶段测试。
- [x] 真实轨迹覆盖子先于自身、等待/恢复、新表达式、共享子组、合并、取消与预算；共享子组只有一组实际 Job，两个父任务共同等待。旧控制代码随对应切片移除。

### A4.2c 当前接口与接入（已验收切片）

- `MemoSearch` 统一创建探索、实现及 implementation transformation Job；`NativeRuleSearch` 保留原生规则服务和独立测试便利入口，已提交的探索算法从其内部迁到同一工厂，不保留旧循环。
- `MemoSearchRegistry` 按 Memo 会话管理 Group/Expression 的 Unexplored → Exploring → Explored → Implementing → Implemented；物理插入不改变逻辑 epoch。
- `PhysicalCandidateProvider::GetImplementationTemplates(expression)` 返回独立于请求/成本的描述和固定子组，`PrepareCandidate(physical, request)` 只准备一个 Memo 物理表达式；enforcer 单独提供。生产 `GetCandidates(group)` 已移除，直接服务测试的组收集放在测试头文件。
- A4.2c 时 MainJob 直接等待实现；A4.3a 已由实际 GroupOptimization 持有实现依赖并恢复 Main → GroupOptimization → GroupImplementation → GroupExploration 顺序。完整阶段序列管理已在 A4.3b 接入。
- 新测试验证实际子模板闭包及原生逻辑变换后的完整统计对/预算边界；完整 CBO 488/488，详见 A4.2c 实施记录。其余生命周期/轨迹/优化流程要求已由后续切片和最终 review 修复验收。

## A4.3：优化 Job 与 Engine 阶段

涉及 `search_engine.*`、`search_scheduler.*`、`physical_candidate.*`、`cost_based_optimizer.cpp` 和控制流测试。

- [x] 将原生 provider 的按组候选枚举拆成 implementation template 与按优化请求准备配方的服务，去掉 provider 的搜索控制职责。
- [x] Group optimization 驱动实现依赖和显式优化级别；expression optimization 持有固定前缀、后缀请求、等待、属性/enforcer、定价及下一组合状态。
- [x] 请求完成状态继续由 OptimizationContext 管理；相同请求共用等待/完成，不修改已冻结子成本对象。
- [x] Main job/阶段调度由 SearchEngine 承担，覆盖单阶段及多阶段。A4.3b 接入 Engine 序列、阶段结果和预算停止；后续边界测试证明真实原生变换可发生在第二阶段，旧 epoch winner 失效，重入及准备成本后的取消正确传播。单阶段生产入口复用同一驱动。
- [x] 避免在运行中的 scheduler 上用旧 Synchronize 路径销毁自身任务；重新登记、旧请求失效和 incumbent 生命周期须有失败测试。
- [x] 迁移最后调用点后删除 `ScheduleTask`、`CallbackJob`、旧私有 Evaluation/Context 控制字段和生产全局 Explore 调用；测试闭包适配留在测试内。

### A4.3b 阶段序列验收门（核心及阶段边界已验收）

A0 冻结的 `CEngine.cpp` 已重新校验一致。其 `Optimize` 自身遍历阶段、调度 Main、抽取并记录阶段结果，随后由 `FinalizeSearchStage` 清理阶段状态。原调用者循环只证明阶段隔离；现已由 `OptimizeStages` 持有阶段列表快照、逐阶段结果和最终选择，原生 root-ID 复用测试已迁入序列入口。

- Engine 持有阶段序列和各阶段实际结果；现有单阶段生产入口经过同一驱动。空序列、无效或重复阶段身份在修改搜索状态前拒绝。
- 所有阶段共享同一预算，耗尽后不再启动下一阶段；保留先前 winner 的前提是统计和实现版本仍有效，不能给旧图改阶段标签或混用不同阶段的父子成本对象。
- 后续阶段的逻辑变换若改变全局 Memo epoch，旧阶段 winner 不再参与当前版本选择；当前阶段重新绑定的统计和 incumbent 是有效性依据。
- 重入检查先于 `MemoSearch::Prepare` 和阶段结果清理，覆盖阶段间隙及 `CreateIncumbent`；回调吞掉重入异常也不能让外层搜索继续成功。
- 轨迹证明实际阶段 Main 调度、阶段结果发布和预算停止；取消必须传播，不能留下可当作完成结果使用的半成品。扩展已有原生 root-ID 复用测试使用 Engine 序列，不能新增另一个调用者循环冒充接入。

核心专项由 0/3 转为 3/3；阶段列表被回调修改的新增测试再现 3 通过、1 失败，改为 Engine 私有快照后 4/4。随后将原生 root-ID 复用夹具迁入 Engine 序列，覆盖第一或第二阶段真实插入；重入及中途取消的实际 Job 轨迹验证通过。边界专项 11/11、完整 CBO 499/499，详见 [A4.3b 实施证据](gporca_alignment_execution.md)。后续生命周期轨迹、组合执行及审计/review 均已补齐，最终状态见 A4.5。

## A4.4：抽取、执行与边界门

- [x] root winner 沿已选 child CostContext 抽取；配方算法、方向、enforcer、统计版本与定价一致。实际 winner 构造、排序 enforcer、异常图拒绝及组合路径验证见实施记录。
- [x] Scan/Filter/Project/Join + Sort 真实执行，覆盖零/正常预算和原生计划存活期；内部错误不伪装成预算或旧优化器 fallback。组合路径与原有错误传播门共同验证，不以单一成功查询证明错误边界。
- [x] 新表达式触发探索/实现/优化，重复请求合并等待，环、级别、阶段、预算耗尽和取消均可追踪。逐项证据见 [A4 审计](gporca_alignment_a4_audit.md)。
- [x] 旧路径已删除的证据与行为回归一起提交；不把清理统一留到 A7。生产无旧 Context/Evaluation 步进器、CallbackJob/ScheduleTask 或组候选枚举，便利适配仅在测试内。

组合路径已补齐：同一带过滤、连接、投影及隐藏排序列的查询在 0/200000 两档预算下，实际构造两个 Scan、一个 Filter、一个 Join、一个 Sort 及 Projection。逐节点检查固定成本图与统计/配方；搜索对象销毁后同一物理根执行三次，比对重复行、NULL、名称和类型。正常预算轨迹包含实际完成的 Main/探索/实现/优化 Job，零预算工作为 0 且无伪造 STARTED。完整 CBO 500/500，见 [执行证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a4_first_native_path_v1/result.json)。

新增取消测试在第二个表达式中中断，第一个表达式已到 EnforcedPropertiesChecked 并让出；轨迹不含 SelfOptimized，未发布任何成本，失败后不可复用。抽取新增三项失败回归，拒绝跨阶段子图及外来 current/baseline 快照；校验所选节点的阶段、完整统计对版本/组/坐标，再使用固定配方。其余组合执行与生命周期审计继续按本节清单验收。

## A4.5：完成审计与 review

一次独立 review 已完成并发现 7 项 Important，见 [修复清单](gporca_alignment_a4_review.md)。上文勾选保留 review 前技术证据，相关所有权、enforcer、epoch、定价和编译门已在修复后重验；最终完整 CBO 510/510，见 A4 审计。

- [x] 逐项核对主计划、A0 FSM、接口/所有权、阶段与实际执行交付物，见 [A4 审计](gporca_alignment_a4_audit.md)。
- [x] 实际 C++17 构建及最终完整 CBO 510/510，证据绑定 66 个源码/构建输入与 7 个运行文件；完整产品/性能门仍按 A5–A7 范围登记。
- [x] 一次 fresh whole-branch review，处理重要发现并补失败回归、提交和 push。
- [x] 全部上述要求已由当前证据证明，关闭 A4。原有 bounded partition metadata RED、其他产品工作和 A5 能力边界须明确保留，不伪报验收。

## Review Focus

- global Memo epoch 在 suspended jobs、group merge、插入、回滚和多阶段之间是否留下 stale context/统计/配方。
- 同一表达式/请求是否被重复优化或遗漏，prefix 改变后后缀是否重新派生，等待/级别循环是否可恢复。
- 状态是否实际驱动生产流程；是否保留旧全局控制循环或只套了 typed wrapper。
- 未知统计、缺 baseline、无可信下界、硬资源、取消和部分发布是否仍被错误转成可执行成功。
- 原生规则/算子能力、出现身份、列坐标、volatile/副作用和固定构造保护是否保留。
