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

统一调用顺序为根索引 → 类别与阶段筛选 → 来源兼容性 → promise → 绑定 → 本绑定合法性 → 逐项生成与校验 → Memo。复用 NativeRuleSearch 的阶段历史、依赖读集、开关及预算，保留独立的探索和实现 Job 屏障。规则默认兼容且可尝试。仅有确切证据时返回 None，未知统计不得误剪。多来源按各条合法推导分别判定，原始表达式有显式无来源标记。兼容检查针对生成当前逻辑表达式的变换，不能用物理族替代。promise 在依赖变化时重算，本期保持原有顺序，不引入按分值重排。

### 注册和身份

1. 参照 [CXform::EXformId](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/include/gpopt/xforms/CXform.h#L65) 与 CXformFactory，在 NativeRuleRegistry 内为探索和实现分配同一全局 TransformId 空间。类别只作元数据和集合过滤。冻结时按确定的注册次序生成一张稠密直达表，保持各入口原有相对顺序。旧逻辑 RuleId 经双向映射供阶段配置、开关及统计接口使用，禁止把旧序号直接当成新 ID。拒绝重复全限定名。动态扩展以提供方和稳定名称重新解析，快照外引用核对所有者与代次，禁止跨快照复用裸序号。
2. 分离族定义与规则。族定义负责物理类型、输入合同、成本和执行映射。多条规则可指向同一兼容定义，分别声明模式、合法性和生成器。一条实现规则声明允许输出的族集合，每个结果携带实际族，注册时为每个族建立反向引用。相同族的冲突定义、未声明输出及重复发布版本仍拒绝。保留提供方、版本、证据和 ABI 校验。
3. 冻结时建立 ID 直达表、逻辑根到有序 ID 列表、通配列表、族到 ID 列表和发布快照成员索引。族索引用于校验和诊断。将 `native_implementation.cpp` 的独立支持检查迁往族定义，禁止按首条规则推断支持性。现有 SAMPLE 和 CTE 主从变体用显式关联保存原顺序及前置条件。

### 从匹配到请求

- `ImplementationMatcher` 按注册序合并根列表与通配列表并去重，先与探索或实现类别、当前阶段允许集合取交集并检查开关，再逐条检查模式、输入和 eligible。环境相关的 available 留在请求时检查。覆盖 Blockwise 的通配根及多输入发布模式。优先使用有序向量，测量后再决定是否用位图。
- 输出带规则 ID、来源表达式、具体绑定及可选发布版本的匹配记录。常规 Job 直接按 ID 驱动结果游标，每项产出再确定目标族。SeedPlanner 共用匹配入口，保留首个合法候选、必要备选、源属性请求和 Sort 兜底。发布候选沿用现有参与范围。保留各入口原有优先级，特别检查有序 SAMPLE 和自适应 CTE。
- `ExpressionRequest`、`RequestScheduler` 以匹配记录和已冻结的物理定义校验来源、输入、版本及环境。`PublishedRequest` 直接校验快照成员身份。禁止再由 Native 枚举或族反推唯一生成器。全表遍历只允许在冻结或诊断时使用。
- 区分生成来源和物理身份。请求选择一条完整且可用的来源，计价、冻结与翻译沿用该来源。具体去重约束见下文。
- 游标显式保存规则位置、绑定栈、变体、发布版本、结果序号、待写项和组内扫描位置。成功提交或确定拒绝后才推进。预算中断保留进度，恢复不得重复发布。沿用 mandatory 与 GENERATE 计费及取消检查。恢复前核对读集，只有相关依赖改变时才重新匹配。物理模板另受 Memo 可见性版本约束。

### 多层绑定与可恢复的多结果生成

1. 从 NativeBindingCursor 提取共享遍历逻辑，沿用 MemoPattern 和 MemoBinding。固定根表达式，具体子模式遍历规范化子组的合法逻辑成员，组叶只绑定 GroupId 一次。兄弟槽按固定顺序逐个推进，进位时重置后续槽。多输入模式声明重复子模式及最小、最大元数，固定前后缀须保留位置。递归展开按路径防环并遵守深度限制，同一组出现在两个兄弟槽时允许独立选择。标量表达式仍由 DuckDB 快照检查，保留 filter_local 与 CTE 边界。
2. 区分只需存在证明和需要具体绑定的规则。后者把每个槽的表达式身份、组、输出映射及未展开边界传给生成器。记录读取的子组及其成员变化，子组追加或合并时重新调度受影响的父绑定。不能用父表达式已处理标记挡住新组合。历史键包含阶段、规则、根身份、绑定路径和相关依赖版本，不能仅依赖全局版本反复清空历史。
3. 发布规则沿用现有 ABI 能表达的形状。把 Publish 的代表路径遍历替换为消费已绑定路径，逐条验证类型、输入数、布局、列映射、副作用及顺序屏障。多输入根按槽保留边界。ABI 无法表示的分支融合明确拒绝，不擅自扁平化。新发现的合法非代表路径需单独记录，不能用历史候选完全相等掩盖漏匹配。
4. 一次绑定创建一个结果游标。每次 Next 返回一项、完成或预算暂停，错误独立传播。允许零至多项。逻辑侧保留 NativeCandidateEmitter 的所有权与批次语义，物理侧把 generate 的单模板返回迁为逐项输出。将 SAMPLE 的普通及有序变体作为真实多结果试点，保持各自族、原有前置条件、可用性和顺序。逐项验证输出族、参数、输入、版本、成本模型及禁止伪造 Enforcer。每个模板独立竞争，不能只取第一项。
5. ImplementationTemplateCursor 把生成、插入、释放拆成可暂停的步骤。按单条规则消费有界批次，完成本条规则后才进入下一条。详见下文的结果生命周期。
6. 逻辑或物理生成引起的本批写入不得让自身游标无限重启。将读取的逻辑成员依赖与物理插入区分，补测恢复和新成员通知。种子沿用现有必选工作及首个可行计划策略，常规搜索继续枚举剩余输出。禁止把种子截断状态当作规则已穷尽。

### 只共享可证明与父节点无关的事实

| 条件 | 查询内复用单位 | 示例 |
| --- | --- | --- |
| 子组存在满足条件的成员 | 规则 ID、输入槽、规范化子 GroupId | StagedFilter 只检查 GET 及其回调是否存在 |
| 同时读取父节点或代表表达式 | 规则 ID、父 GroupExpressionId、输入槽和解析后的子组 | VALUES 需要父表达式可折叠并检查代表输入，不能改成任意成员 |
| 依赖属性、资源、版本或有多组绑定 | 默认不缓存最终判断 | available、发布支持检查及融合路径 |

用只接收子节点的回调声明第一类，通用回调默认不共享。缓存属于单次查询和冻结规则快照，按下表校验实际依赖。无法证明读集完整时关闭跨版本复用。分开记录扫描中、已命中、已穷尽。预算用完不能写入否定结果。只缓存存在性，不缓存具体绑定、列映射或最终候选。统计缓存峰值，内存不足时放弃新增缓存并继续正确匹配。

### 物理等价与来源保留

[上游 CGroupExpression::Matches](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/search/CGroupExpression.cpp#L915-L956) 比较算子、元数和输入组，只有算子声明输入顺序无关时才比较排序后的输入。本地 [Memo 插入](../../../src/optimizer/cbo/memo.cpp#L3463-L3506) 将 physical.origin 同时计入哈希与相等判断，[发布请求](../../../src/optimizer/cbo/published_request.cpp#L38-L65) 还用它查找输入、行数与冻结参数。因此分两步迁移。

1. 在同一规范目标组和有效版本内，先合并同一逻辑来源的重复产出。物理键保留算子语义与参数、输入组及角色、输出映射、顺序、强制器、优先级、计价与执行合同、发布版本和证据。哈希只筛选，碰撞后完整判等。默认输入有序。只有交换保持构建与探测角色、列布局和属性请求等价时才允许规范化。
2. 跨 origin 合并需逐族证明输入绑定、统计来源、成本、属性、执行映射和失效条件等价，并审查算子自身 HashValue 与相等函数内嵌的身份。证明不足保留 origin 隔离，包括依赖特定融合路径的发布算子。等价时以独立来源集合保存 TransformId、逻辑 origin、绑定身份、版本及可用性依据。来源追加去重并计入内存。新增可用来源触发此前不可用请求重评，不重复发布物理成员。失效只撤销对应来源，最后一个失效时撤销该候选并使依赖胜者失效。已冻结计划持有原快照，禁止就地替换。原生与发布路径均须验证。

### 结果生命周期与可见性

[上游 CEngine](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/engine/CEngine.cpp#L729-L736) 为单次规则调用创建、插入和释放 CXformResult。本地 memo_search.cpp:770–821 先汇集同一表达式的所有规则，再检查 100000 个模板的限制并插入。采用单规则生命周期，额外的分批与恢复是本地预算适配。

- Job 持有一个活动规则及一批待写结果，同时限制条数和字节数。入队前检查容量，满批先排空，尾批在规则完成时排空。保留每次表达式任务累计 100000 个模板的上限，跨批及恢复不重置，重试同一待写项不重复计数。单项超限或硬内存不足报告资源错误，不能无限暂停。分别计量暂存、Memo 常驻和来源集合内存。
- 生成器交付完整结果后保存下一生成位置。插入游标在插入成功或确认等价后推进，逐项释放暂存。暂停先恢复未完成插入，再继续生成。沿用逻辑侧批次提交与回滚边界。物理侧分批写入仍保留表达式实现完成屏障，增加 Job 所有的待发布标记，成员、来源追加和唤醒通知一同在完成时可见。所有读取入口包括直接按 ID 访问均须检查可见性。其他任务不得把未发布成员当作已完成结果。
- 取消、版本失配和异常时撤销本任务未发布的写入，释放缓冲及预留，不删除其他任务已有成员。相同键遇到未发布项时只在发布点合并，复核版本及来源。禁止仅清空游标就留下可读取的半批结果。分批只限制暂存峰值，不能据此宣称 Memo 总空间有界。

### 绑定停止策略

[上游 Transform](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/search/CGroupExpression.cpp#L844-L865) 在转换后检查绑定阈值、IsApplyOnce 和已有结果时的 [FApplyToNextBinding](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/xforms/CXformUtils.cpp#L1710-L1746)。后者还会检查去相关后的子查询或 Apply。复用本地 rule_registry.cpp:1016–1032 的 promise 及已有 binding_limit、work_limit，新增规则级声明。

| 策略 | 一个绑定的全部结果生成结束后 |
| --- | --- |
| 全枚举（默认） | 继续到无下一绑定，保留多候选竞争 |
| 只应用一次 | 首次合法调用完成即停止，即使零产出。模式未命中或合法性拒绝不算调用 |
| 按结果继续 | 累计有产出后，依据末次绑定与本轮累计结果摘要决定是否继续。此前零产出继续。不能依赖已释放的结果对象 |

仅允许有语义依据的规则提前结束。保留本地上限的计数口径，分别记录访问、合法调用、生成及去重数量。每个绑定只结算一次，批次排空不清零。区分策略结束、枚举穷尽、局部限额和可恢复预算暂停。暂停不写完成历史，局部限额不得伪装成穷尽，相关输入变化后按策略重评。必选种子与常规搜索分开记录。

### 依赖失效顺序

本地已有 [Memo 版本接口](../../../src/include/duckdb/optimizer/cbo/memo.hpp#L266-L275)。下表是对本地增量搜索的设计，GPORCA 的规则集合和绑定机制没有规定这组版本键。

| 依赖 | 校验与动作 |
| --- | --- |
| 冻结规则快照 | 先核对注册表所有者、代次、阶段与开关。查询固定快照，新发布供新查询使用。跨快照禁止恢复游标 |
| 逻辑成员与属性 | 先检查规范化版本并重新解析组，比较 GetLogicalMembersVersion 中的组身份和成员版本。仅追加且前缀不变时可从旧末尾续扫，负缓存重开。合组或代表变化重建受影响路径。读取子树属性时增加 GetLogicalPropertiesVersion |
| 统计 | 对读取统计的 promise、生成器和成本请求记录 GetStatisticsSourcesVersion 及实际统计提供方版本。变更后重新验证对应判断和胜者，纯结构匹配可复用 |
| 物理成员与来源 | 保留 physical.memo_version 和实现版本的可见性检查。新增组内物理发布代次，仅在有效成员或可用来源变化时通知对应请求，不使纯逻辑绑定重新开始 |

先验证读集，再决定续扫或重建，最后在发布前再次校验。逻辑绑定历史以稳定路径识别已处理组合，成员追加触发增量检查，不把整组新版本直接拼入所有旧组合的唯一键。若规则结果依赖整个成员集则重新计算。即便结构事实可复用，旧 Memo 代次下不可见的物理结果仍须重新提交。失败回滚按 GetRevision 与组身份核验，无法确认时废弃受影响状态。不得仅凭计数相同恢复。

## 3. 实施顺序和验收

| 顺序 | 交付与退出条件 |
| --- | --- |
| P0 基线 | 在现有 CBO 测试中记录规则顺序、候选指纹、子请求、成本、胜者和结果。增加同族不同条件、共享子组、无关规则增长、多层绑定、多输出及阶段隔离反例。固定数据、统计、设置和预算。 |
| P1 身份与索引 | 引入全局 ID、旧 ID 映射、共用定义、类别索引、兼容及 promise 检查，先保留同族限制。迁移注册、种子、常规 Job、独立支持检查和发布验证。用测试专用的全扫描枚举作对照，核对有序输出、通配规则及快照拒绝。 |
| P2 共享绑定 | 逻辑先切共用游标，物理和发布接入，落实读集校验和三种停止策略，验证具体路径及增量唤醒。保留组叶快速路径。 |
| P3 多结果 | 改造两个接收器、单规则分批生成与插入游标、内存限额和发布屏障，迁移 SAMPLE 试点，再覆盖全部 Native 和发布入口。 |
| P4 多规则同族 | 完成物理等价判定、来源独立保留和请求恢复后解除同族限制。覆盖仅第二条命中、两条都命中、首条环境不可用、相同结果去重、不同参数并存、外来快照及错误 ABI。 |
| P5 缓存与清理 | 复核四类版本依赖，迁移 StagedFilter，验证负结果后追加成员、合组、父条件相反、暂停恢复和取消。删除旧单值反查、独立规则筛选、代表路径专用遍历、单模板生成接口及生产双重扫描。复核所有调用点和文档。 |

五项补充验收与六项能力一并关闭，不能用单条 SQL 成功代替下列检查。

| 检查 | 必须观察到的结果 |
| --- | --- |
| 全局 ID | 交错注册两类规则无碰撞。旧配置映射往返一致，跨快照错误 ID 被拒绝 |
| 物理身份 | 同来源多规则合并、跨来源等价合并、不等价映射或统计隔离。交换敏感 Join 输入不能合并。禁用一个来源后另一个仍能选胜 |
| 分批 | 批容量为 1 和大批时结果一致。注入暂停、取消、硬内存失败及跨批第 100001 项，检查无半批可见、泄漏或重复计费 |
| 绑定停止 | 对同一 2×3 夹具分别验证全枚举 6 次、只调用 1 次、首个零产出后第二个有结果即停 2 次。增加策略继续、阈值边界及绑定中途暂停 |
| 失效 | 分别注入无关组写入、相关追加、合组、统计更新、物理自写、快照替换和失败回滚。核对重算范围，并与禁用缓存的完整枚举比较 |

最终验收由以下证据共同决定，逐阶段可回退到前一提交。遇到漏候选、错误共享或执行差异先停在对应阶段，不保留长期双路径。

- 统一入口分别测试探索、实现、阶段禁用、来源不兼容、未知统计和 promise 为 None。禁止的规则不得进入生成器。原逻辑规则 ID、阶段计数和依赖失效保持可追踪。
- 构造两层以上模式，左右子组各有 2、3 个合法成员，应得 6 个绑定。右侧加一个成员后共 8 个，原 6 个不可重复发布。覆盖相同组双槽、空组、可变元数、环、代表不匹配但非代表命中及取消恢复。
- 每个绑定发出两个不同模板及一个等价副本，固定 6 个绑定且跨绑定语义不同，检查生成 18 项、去重后 12 项，并让第二项以低成本胜出直至执行。补测零输出、错误族、生成中断、插入中断与版本切换。逻辑侧也验证多结果列映射及重复候选。
- 完整预算下，既有路径的候选、相对顺序、属性和成本保持一致。新增绑定或输出以独立穷举对照验证，允许合法新胜者，逐例解释计划差异，SQL 结果必须等价。零预算保留合法种子。单步恢复与一次完成的最终集合一致。有限预算因减少重复工作而多探索时，记录首次分歧和选胜依据。
- 固定 Memo 版本，N 个 Filter 共用含 M 个成员的子组。无命中时同一子组谓词最多检查 M 个成员，命中后停止。增加无关且非通配规则时，固定根的匹配访问数不增加。分别计数规则访问、成员访问、预算扣减、缓存峰值和生成次数。
- 复用 CBO、SelfEvol 和 RocksDB staged/lookup 定向测试，覆盖 Join、CTE、SAMPLE、窗口、发布版本和低内存。最终复跑完整 CBO 标签，记录失败、跳过及复测范围。沿用[物理重构对照方法](physical_rebuild_review.md)交替测量规划耗时、执行耗时与峰值内存，单列高共享及低共享负载。访问次数下降不能代替端到端测量。
