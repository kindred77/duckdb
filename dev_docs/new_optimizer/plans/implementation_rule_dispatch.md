# CBO 探索与实现规则统一重构

[主跟踪入口](../gporca_alignment.md#物理算子架构改造) · 提案，尚未实施 · DuckDB 基线 `99a5482531c`

本专项一次验收六项能力。探索与实现共享规则抽象，按索引筛选规则，跨组枚举多层绑定，复用安全的子组事实，允许多条规则生成同族算子，也允许同一规则对同一绑定输出多个候选。原有三个问题与新增能力共用一条迁移路线，不能仅完成物理入口优化就关闭专项。优先保证候选完整、恢复正确和结果一致，再验证规划开销。沿用现有 Memo、搜索 Job、成本和计划冻结机制。本期不增加生产算法、不调成本、不改变发布 ABI、默认优化器或搜索阶段策略。

## 1. 现状和参考实现

下列本地路径相对于 [src/optimizer/cbo](../../../src/optimizer/cbo)。三处问题的共同点是当前接口用物理族代替规则身份，又在不同阶段重新发现规则。单独放开注册限制会造成错误选取。

| 本地入口 | 当前行为与后果 |
| --- | --- |
| `rule_registry.cpp:169–217`、`expression_request.cpp:38–65` | 同名或同族即拒绝。种子按 Native 类型找到首个可用族，再按族取一条规则。允许同族后可能调用不匹配的生成器。 |
| `implementation_matcher.cpp:38–53,115–154`、`seed_planner.cpp:134–154` | 先扫描规则得到主实现，再为每种实现扫描所有变体。常规搜索还另扫发布规则。主实现匹配不能证明未来同族规则的各自条件成立。 |
| `request_scheduler.cpp:59–68`、`published_request.cpp:40–45` | 前者按族反查并再次枚举，后者遍历注册表验证快照。两处都要保留防止外来候选混入的检查。 |
| `implementation_matcher.cpp:7–35`、`physical_implementation_rules.cpp:151–159` | 旧版 `e0d27777026` 的 `SupportsStagedFilter` 按子组复用。现在按族和父表达式保存扫描位置与结果。多个 Filter 共享输入时可能重复扣预算，同族不同谓词还可能串用结果。 |

上游依据为 Apache Cloudberry 的 GPORCA，固定在以下链接所指提交。这里借鉴职责划分，未引入上游代码。

- [CLogicalInnerJoin](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/operators/CLogicalInnerJoin.cpp#L67) 提供候选变换集合。[CEngine](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/engine/CEngine.cpp#L788-L803) 将其与探索或实现集合、当前阶段集合取交集，再应用变换。本项目从注册声明反向建立逻辑根索引，避免每次扩展都修改 DuckDB 逻辑算子。
- [CXformFactory](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/xforms/CXformFactory.cpp#L90-L110) 按变换 ID 登记对象。[CXformResult](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/xforms/CXformResult.cpp#L59) 收集产出表达式。因此规则身份、产出数量与物理算子身份可以分开。本期将单次 Native 生成接口迁入可恢复的多结果接口，发布版本作为独立枚举维度保留。
- [CGroupExpression](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/search/CGroupExpression.cpp#L844-L864) 迭代绑定。[CBinding](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/search/CBinding.cpp#L364) 在子组内寻找匹配。完整绑定可能依赖父模式和上一次绑定。下面的存在性缓存是本项目针对 `NextMember` 的设计，不能据此声称 GPORCA 使用相同缓存键。

### 三项新增能力的源码依据

| 机制 | GPORCA 调用链 | 本地可复用部分与缺口 |
| --- | --- | --- |
| 统一规则 | [CXform](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/include/gpopt/xforms/CXform.h#L270-L317) 定义 Exfid、Exfp、FCompatible、Transform。[CGroupExpression::Transform](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/search/CGroupExpression.cpp#L792-L865) 检查禁用、来源兼容性与 ExfpNone，再遍历绑定。这里的 promise 是应用价值判断，不能直接等同于物理计划成本或调度优先级。 | [rule_registry.hpp](../../../src/include/duckdb/optimizer/cbo/rule_registry.hpp#L91-L175) 中 NativeRuleDefinition 与 ImplementationRule 已共用注册表，但规则存储、匹配、回调和结果协议分开。 |
| 多层模式 | [CBinding](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/search/CBinding.cpp#L129-L302) 匹配根，逐个进入子组，并从前一绑定继续组合。 | [NativeBindingCursor](../../../src/optimizer/cbo/native_rule_adapter.cpp#L978) 已有 Frame、AdvanceChildren 和输出进度，逻辑侧在 rule_registry.cpp:1059 使用。物理侧 MatchesInputs 只检查首输入，Publish 沿首子组代表表达式走，不能覆盖所有等价路径。 |
| 多结果 | [CXformResult::Add / PexprNext](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/xforms/CXformResult.cpp#L59-L91) 分离生成和消费。[CXformExpandNAryJoinDPv2](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/xforms/CXformExpandNAryJoinDPv2.cpp#L142-L149) 对同一输入循环添加多个连接顺序。这是探索规则实例，将协议扩展到本地物理输出是设计选择。 | NativeCandidateEmitter 能收集逻辑候选。rule_registry.cpp:85 的 ImplementationRule::Apply 只返回一个模板。[ImplementationTransformationJob](../../../src/optimizer/cbo/memo_search.cpp#L770-L821) 先完成整批生成再逐项插入。多个注册变体或版本不等于一次绑定可生成多项。 |

## 2. 统一设计

### 共用规则入口，保留两类输出的类型约束

下述新名称为拟议接口。冻结后的 TransformDefinition 统一持有 ID、名称、类别、根限制、MemoPattern、阶段与开关、依赖声明、预算上限、来源兼容检查及 promise。逻辑和物理回调分别接收逻辑结果接收器和物理结果接收器，注册时拒绝类别错配。逻辑结果沿用列映射、等价性校验和逻辑插入，物理结果沿用成本合同、输入角色及物理插入。Enforcer 仍由属性需求触发。禁止用无类型指针把两套结果混装。

统一调用顺序为根索引 → 类别与阶段筛选 → 来源兼容性 → 派生必要属性并检查 promise → 按需准备统计 → 枚举绑定、检查合法性并生成结果 → 清理规则临时状态 → 插入 Memo。复用 NativeRuleSearch 的阶段历史、依赖读集、开关及预算，保留独立的探索和实现 Job 屏障。规则默认兼容且可尝试。仅有确切证据时返回 None，未知统计不得误剪。原始表达式有显式无来源标记。兼容检查针对生成当前逻辑表达式的变换，不能用物理族替代。promise 在依赖变化时重算，本期保持原有顺序，不引入按分值重排。

### 注册和身份

1. 参照 [CXform::EXformId](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/include/gpopt/xforms/CXform.h#L65) 与 CXformFactory，在 NativeRuleRegistry 内为探索和实现分配同一全局 TransformId 空间。类别只作元数据和集合过滤。冻结时按确定的注册次序生成一张稠密直达表，保持各入口原有相对顺序。旧逻辑 RuleId 经双向映射供阶段配置、开关及统计接口使用，禁止把旧序号直接当成新 ID。拒绝重复全限定名。动态扩展以提供方和稳定名称重新解析，快照外引用核对所有者与代次，禁止跨快照复用裸序号。
2. 分离族定义与规则。族定义负责物理类型、输入合同、成本和执行映射。多条规则可指向同一兼容定义，分别声明模式、合法性和生成器。一条实现规则声明允许输出的族集合，每个结果携带实际族，注册时为每个族建立反向引用。相同族的冲突定义、未声明输出及重复发布版本仍拒绝。保留提供方、版本、证据和 ABI 校验。
3. 冻结时建立 ID 直达表、逻辑根到有序 ID 列表、通配列表、族到 ID 列表和发布快照成员索引。族索引用于校验和诊断。将 `native_implementation.cpp` 的独立支持检查迁往族定义，禁止按首条规则推断支持性。现有 SAMPLE 和 CTE 主从变体用显式关联保存原顺序及前置条件。

### 从匹配到请求

- `ImplementationMatcher` 按注册序合并根列表与通配列表并去重，先与探索或实现类别、当前阶段允许集合取交集并检查开关，再逐条检查模式、输入和 eligible。环境相关的 available 留在请求时检查。覆盖 Blockwise 的通配根及多输入发布模式。优先使用有序向量，测量后再决定是否用位图。
- 输出带规则 ID、来源表达式、具体绑定及可选发布版本的匹配记录。常规 Job 直接按 ID 驱动结果游标，每项产出再确定目标族。SeedPlanner 共用匹配入口，保留首个合法候选、必要备选、源属性请求和 Sort 兜底。发布候选沿用现有参与范围。保留各入口原有优先级，特别检查有序 SAMPLE 和自适应 CTE。
- `ExpressionRequest`、`RequestScheduler` 以匹配记录和已冻结的物理定义校验来源、输入、版本及环境。`PublishedRequest` 直接校验快照成员身份。禁止再由 Native 枚举或族反推唯一生成器。全表遍历只允许在冻结或诊断时使用。
- 查询开始时冻结规则、开关和发布版本。阶段选择与请求环境仍在快照内检查。新版本、禁用或撤销对后续查询生效。已有查询不引入动态撤销、胜者传播或来源订阅机制。
- 游标显式保存规则位置、绑定栈、变体、发布版本、结果序号、待写项和组内扫描位置。成功提交或确定拒绝后才推进。预算中断保留进度，恢复不得重复发布。沿用 mandatory 与 GENERATE 计费及取消检查。恢复前核对读集，只有相关依赖改变时才重新匹配。物理模板另受 Memo 可见性版本约束。

### 多层绑定与可恢复的多结果生成

1. 从 NativeBindingCursor 提取共享遍历逻辑，沿用 MemoPattern 和 MemoBinding。固定根表达式，具体子模式遍历规范化子组的合法逻辑成员，组叶只绑定 GroupId 一次。兄弟槽按固定顺序逐个推进，进位时重置后续槽。多输入模式声明重复子模式及最小、最大元数，固定前后缀须保留位置。递归展开按路径防环并遵守深度限制，同一组出现在两个兄弟槽时允许独立选择。标量表达式仍由 DuckDB 快照检查，保留 filter_local 与 CTE 边界。
2. 区分只需存在证明和需要具体绑定的规则。后者把每个槽的表达式身份、组、输出映射及未展开边界传给生成器。记录读取的子组及其成员变化，子组追加或合并时重新调度受影响的父绑定。不能用父表达式已处理标记挡住新组合。历史键只含阶段、规则、根身份和稳定绑定路径。依赖版本单独保存，用来判断旧结论能否复用。
3. 发布规则沿用现有 ABI 能表达的形状。把 Publish 的代表路径遍历替换为消费已绑定路径，逐条验证类型、输入数、布局、列映射、副作用及顺序屏障。多输入根按槽保留边界。ABI 无法表示的分支融合明确拒绝，不擅自扁平化。新发现的合法非代表路径需单独记录，不能用历史候选完全相等掩盖漏匹配。
4. 一次绑定创建一个结果游标。每次 Next 返回一项、完成或预算暂停，错误独立传播。允许零至多项。逻辑侧保留 NativeCandidateEmitter 的所有权与批次语义，物理侧把 generate 的单模板返回迁为逐项输出。将 SAMPLE 的普通及有序变体作为真实多结果试点，保持各自族、原有前置条件、可用性和顺序。逐项验证输出族、参数、输入、版本、成本模型及禁止伪造 Enforcer。每个模板独立竞争，不能只取第一项。
5. ImplementationTemplateCursor 只保留当前规则的结果、绑定进度和插入位置。当前规则插入结束并释放暂存后才进入下一条。
6. 逻辑或物理生成引起的写入不得让自身游标无限重启。将读取的逻辑成员依赖与物理插入区分，补测恢复和新成员通知。种子沿用现有必选工作及首个可行计划策略，常规搜索继续枚举剩余输出。禁止把种子截断状态当作规则已穷尽。

### 只共享可证明与父节点无关的事实

| 条件 | 查询内复用单位 | 示例 |
| --- | --- | --- |
| 子组存在满足条件的成员 | 规则 ID、输入槽、规范化子 GroupId | StagedFilter 只检查 GET 及其回调是否存在 |
| 同时读取父节点或代表表达式 | 规则 ID、父 GroupExpressionId、输入槽和解析后的子组 | VALUES 需要父表达式可折叠并检查代表输入，不能改成任意成员 |
| 依赖属性、资源、版本或有多组绑定 | 默认不缓存最终判断 | available、发布支持检查及融合路径 |

用只接收子节点的回调声明第一类，通用回调默认不共享。缓存属于单次查询和冻结规则快照，按下表校验实际依赖。无法证明读集完整时关闭跨版本复用。分开记录扫描中、已命中、已穷尽。预算用完不能写入否定结果。只缓存存在性，不缓存具体绑定、列映射或最终候选。统计缓存峰值，内存不足时放弃新增缓存并继续正确匹配。

### 同一逻辑来源内的物理去重

[上游 CGroupExpression::Matches](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/search/CGroupExpression.cpp#L915-L956) 比较算子、元数和输入组，只有算子声明输入顺序无关时才比较排序后的输入。本地 [Memo 插入](../../../src/optimizer/cbo/memo.cpp#L3463-L3506) 将 physical.origin 同时计入哈希与相等判断，[发布请求](../../../src/optimizer/cbo/published_request.cpp#L38-L65) 还用它查找输入、行数与冻结参数。

1. 保留 origin、版本和现有输入顺序。[NextImplementation](../../../src/optimizer/cbo/memo.cpp#L3526-L3564) 通过 implementation_link 按唯一 origin 遍历。不同规则可以生成同一族，但同族不保证等价。仅在相同 origin 内复用 Memo 的哈希及完整相等检查，核对算子参数、输入角色、输出映射、属性、成本与执行合同、发布版本和证据。不同 origin 保留独立成员。
2. TransformId 用于追踪生成规则。等价结果共用一个物理成员。若同一结果有不同的请求可用条件，在查询内为该成员保留去重后的匹配规则 ID，按注册序选择第一条完整可用路径。只记录实际命中的规则，不能把所有同族规则视为命中。若还需区分绑定语义，须在物理定义中体现差异。请求在对应实现 Job 完成后读取完整选择，计价到翻译始终使用同一选择。

### 规则级统计准备与清理

[GPORCA 的 PreprocessTransform 和 PostprocessTransform](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/search/CGroupExpression.cpp#L746-L787) 按规则决定是否派生组统计，转换后按需重置。本地统计由查询级提供方维护，清理范围限于本次规则调用。

- 沿用 [NativeRuleSearch 的统计依赖](../../../src/optimizer/cbo/rule_registry.cpp#L487-L622) 和 statistics_boundary_type。规则默认不预取，确需统计时声明目标组或绑定输入。promise 通过后才准备组统计，依赖具体绑定的输入等到绑定确定再读。已有 promise 自身的统计读取也纳入依赖校验。
- 通过 NativeRuleContext::GetStatistics 或已有物理元数据中的 NativeStatisticsProvider 取得估计，复用 GetDependencies 和 DependenciesAreLive。缺失统计沿用未知值处理，不据此判定模式不匹配。暂停由 Job 保存进度，恢复时校验读集。正常结束、提前停止、取消或异常都释放私有临时引用，已生成结果不得借用这些引用。禁止全局清空共享统计缓存。

### 单规则结果生命周期

[上游 CEngine](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/engine/CEngine.cpp#L729-L736) 为单次规则调用创建、插入和释放 CXformResult。本地 memo_search.cpp:770–821 先汇集同一表达式的所有规则，再检查 100000 个模板的限制并插入。改为每个 Job 同时只暂存一条规则的结果。

- 对一个根表达式按顺序执行规则。当前规则完成绑定枚举或按策略停止后，逐项使用现有 insertion.Insert，结束后释放结果容器，再执行下一条。逻辑侧沿用 NativeCandidateEmitter 的既有提交语义。
- 预算暂停保留当前规则及生成或插入位置，成功插入或确认等价才推进消费位置。恢复优先完成未结束的步骤。已插入项按现有 Memo 可见性处理，不能把部分结果当作实现完成。依赖完整枚举的消费者沿用调度器的完成检查。取消或错误按现有 Job 路径丢弃私有结果，不额外实现跨规则原子提交或回滚。
- 保留每个表达式任务累计 100000 个物理模板的上限，生成时先查剩余额度，跨规则累计，恢复不重复计费。硬内存不足按现有资源错误处理，不静默截断。分别测量单规则暂存和 Memo 常驻峰值，单条规则本身仍可能产生大量结果。

### 绑定停止策略

[上游 Transform](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/search/CGroupExpression.cpp#L844-L865) 在转换后检查绑定阈值、IsApplyOnce 和已有结果时的 [FApplyToNextBinding](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/xforms/CXformUtils.cpp#L1710-L1746)。后者还会检查去相关后的子查询或 Apply。复用本地 rule_registry.cpp:1016–1032 的 promise 及已有 binding_limit、work_limit，新增规则级声明。

| 策略 | 一个绑定的全部结果生成结束后 |
| --- | --- |
| 全枚举（默认） | 继续到无下一绑定，保留多候选竞争 |
| 只应用一次 | 首次合法调用完成即停止，即使零产出。模式未命中或合法性拒绝不算调用 |
| 按结果继续 | 累计有产出后，依据末次绑定与本轮累计结果摘要决定是否继续。此前零产出继续。不能依赖已释放的结果对象 |

仅允许有语义依据的规则提前结束。保留本地上限的计数口径，分别记录访问、合法调用、生成及去重数量。每个绑定只结算一次，预算暂停不清零。区分策略结束、枚举穷尽、局部限额和可恢复预算暂停。暂停不写完成历史，局部限额不得伪装成穷尽，相关输入变化后按策略重评。必选种子与常规搜索分开记录。

### 依赖失效顺序

本地已有 [Memo 版本接口](../../../src/include/duckdb/optimizer/cbo/memo.hpp#L266-L275)。复用以下检查，不新增独立的物理发布代次。

| 依赖 | 校验与动作 |
| --- | --- |
| 冻结规则快照 | 先核对注册表所有者、代次、阶段与开关。查询固定快照，新发布供新查询使用。跨快照禁止恢复游标 |
| 逻辑成员与属性 | 先检查规范化版本并重新解析组，比较 GetLogicalMembersVersion 中的组身份和成员版本。仅追加且前缀不变时可从旧末尾续扫，负缓存重开。合组或代表变化重建受影响路径。读取子树属性时增加 GetLogicalPropertiesVersion |
| 统计 | 优先校验提供方记录的实际统计依赖。无法细分时沿用提供方版本检查。纯结构匹配不因统计变化而重扫 |
| 物理成员 | 沿用 physical.memo_version、实现版本及 Job 完成检查。物理插入本身不重置逻辑绑定。结构事实可复用时仍需确认物理成员在当前版本可见 |

先检查快照与逻辑身份，再校验读集，最后决定续扫或重建。成员追加时，稳定路径已经完成且依赖未变的组合无需重放。若结论依赖完整成员集，则重新计算。合组或回滚后用组身份和 GetRevision 校验，无法证明有效时保守重算。旧版本的物理结果不得跨版本直接沿用。

### 独立后续事项

跨 origin 去重单独评估。只有实测重复成员带来显著成本后，再设计来源与实现的关联索引，验证 NextImplementation、统计来源和执行映射。若单规则暂存仍是内存瓶颈，再评估有界分批。两项均不作为本轮交付，不预建待发布标记、事务式隔离或动态来源撤销。

## 3. 实施顺序和验收

| 顺序 | 交付与退出条件 |
| --- | --- |
| P0 基线 | 在现有 CBO 测试中记录规则顺序、候选指纹、子请求、成本、胜者和结果。增加同族不同条件、共享子组、无关规则增长、多层绑定、多输出及阶段隔离反例。固定数据、统计、设置和预算。 |
| P1 身份与索引 | 引入全局 ID、旧 ID 映射、共用定义、类别索引、兼容、promise 检查及统计准备与清理，先保留同族限制。迁移注册、种子、常规 Job、独立支持检查和发布验证。用测试专用的全扫描枚举作对照，核对有序输出、通配规则及快照拒绝。 |
| P2 共享绑定 | 逻辑先切共用游标，物理和发布接入，落实读集校验和三种停止策略，验证具体路径及增量唤醒。保留组叶快速路径。 |
| P3 多结果 | 改造两个接收器和单规则结果游标，验证累计上限和暂停恢复。迁移 SAMPLE 试点，再覆盖全部 Native 和发布入口。 |
| P4 多规则同族 | 完成同一 origin 内等价判定、冻结快照内规则选择和请求恢复后解除同族限制。覆盖仅第二条命中、两条都命中、首条环境不可用、相同结果去重、不同参数并存、外来快照及错误 ABI。 |
| P5 缓存与清理 | 复核四类版本依赖，迁移 StagedFilter，验证负结果后追加成员、合组、父条件相反、暂停恢复和取消。删除旧单值反查、独立规则筛选、代表路径专用遍历、单模板生成接口及生产双重扫描。复核所有调用点和文档。 |

以下验收与六项能力一并完成。

| 检查 | 必须观察到的结果 |
| --- | --- |
| 全局 ID | 交错注册两类规则无碰撞。旧配置映射往返一致，跨快照错误 ID 被拒绝 |
| 物理身份 | 同一 origin 下两条规则的等价结果只保留一项，首条不可用时第二条仍可胜出。不同 origin 各自可遍历，交换敏感 Join 输入不得合并。新查询禁用规则不影响旧查询 |
| 单规则结果 | 两条规则连续执行，确认前一结果容器在后一规则生成前释放。注入生成和插入暂停、取消、硬内存失败及跨规则第 100001 项，检查无重复计费、无资源泄漏、不误报完成 |
| 统计 | 无需求和 promise 拒绝时不触发额外预取。覆盖共享命中、未知统计、提前停止、暂停恢复、取消与异常，验证后续规则仍可复用有效统计 |
| 绑定停止 | 对同一 2×3 夹具分别验证全枚举 6 次、只调用 1 次、首个零产出后第二个有结果即停 2 次。增加策略继续、阈值边界及绑定中途暂停 |
| 失效 | 分别注入无关组写入、相关追加、合组、统计更新、物理自写、跨快照误用和失败回滚。核对重算范围，并与禁用缓存的完整枚举比较 |

最终验收由以下证据共同决定，逐阶段可回退到前一提交。遇到漏候选、错误共享或执行差异先停在对应阶段，不保留长期双路径。

- 统一入口分别测试探索、实现、阶段禁用、来源不兼容、未知统计和 promise 为 None。禁止的规则不得进入生成器。原逻辑规则 ID、阶段计数和依赖失效保持可追踪。
- 构造两层以上模式，左右子组各有 2、3 个合法成员，应得 6 个绑定。右侧加一个成员后共 8 个，原 6 个不可重复发布。覆盖相同组双槽、空组、可变元数、环、代表不匹配但非代表命中及取消恢复。
- 每个绑定发出两个不同模板及一个等价副本，固定 6 个绑定且跨绑定语义不同，检查生成 18 项、去重后 12 项，并让第二项以低成本胜出直至执行。补测零输出、错误族、生成中断、插入中断与版本切换。逻辑侧也验证多结果列映射及重复候选。
- 完整预算下，既有路径的候选、相对顺序、属性和成本保持一致。新增绑定或输出以独立穷举对照验证，允许合法新胜者，逐例解释计划差异，SQL 结果必须等价。零预算保留合法种子。单步恢复与一次完成的最终集合一致。有限预算因减少重复工作而多探索时，记录首次分歧和选胜依据。
- 固定 Memo 版本，N 个 Filter 共用含 M 个成员的子组。无命中时同一子组谓词最多检查 M 个成员，命中后停止。增加无关且非通配规则时，固定根的匹配访问数不增加。分别计数规则访问、成员访问、预算扣减、缓存峰值和生成次数。
- 复用 CBO、SelfEvol 和 RocksDB staged/lookup 定向测试，覆盖 Join、CTE、SAMPLE、窗口、发布版本和低内存。最终复跑完整 CBO 标签，记录失败、跳过及复测范围。沿用[物理重构对照方法](physical_rebuild_review.md)交替测量规划耗时、执行耗时与峰值内存，单列高共享及低共享负载。访问次数下降不能代替端到端测量。
