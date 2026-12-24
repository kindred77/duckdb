# CBO 探索与实现规则统一重构（GPORCA 核心与 SelfEvol 扩展）

[主跟踪入口](../gporca_alignment.md#物理算子架构改造) · P0–P5 已验收 · DuckDB 基线 `99a5482531c`

本专项一次验收六项能力。探索与实现共享规则抽象，按算子声明和位集合筛选规则，跨组枚举多层绑定，复用 StagedFilter 的子组检查，允许多条规则生成同族算子，也允许同一规则对同一绑定输出多个候选。内置规则按 GPORCA 的职责和调用顺序实现。SelfEvol 经独立授权扩展探索与实现规则、物理定义、成本和执行绑定，复用同一搜索流程。动态扩展通过端到端验收后才可关闭专项。优先保证候选完整、恢复正确和结果一致，再验证规划开销。沿用现有 Memo、搜索 Job、成本和计划冻结机制。本期不增加生产算法、不调成本、不改变发布 ABI、默认优化器或搜索阶段策略。

## 1. 改造前基线和参考实现

下列行号对应改造前的 `99a5482531c`，路径相对于 [src/optimizer/cbo](../../../src/optimizer/cbo)。三处问题的共同点是当前接口用物理族代替规则身份，又在不同阶段重新发现规则。单独放开注册限制会造成错误选取。

| 本地入口 | 基线行为与后果 |
| --- | --- |
| `rule_registry.cpp:169–217`、`expression_request.cpp:38–65` | 同名或同族即拒绝。种子按 Native 类型找到首个可用族，再按族取一条规则。允许同族后可能调用不匹配的生成器。 |
| `implementation_matcher.cpp:38–53,115–154`、`seed_planner.cpp:134–154` | 先扫描规则得到主实现，再为每种实现扫描所有变体。常规搜索还另扫发布规则。主实现匹配不能证明未来同族规则的各自条件成立。 |
| `request_scheduler.cpp:59–68`、`published_request.cpp:40–45` | 前者按族反查并再次枚举，后者遍历注册表验证快照。两处都要保留防止外来候选混入的检查。 |
| `implementation_matcher.cpp:7–35`、`physical_implementation_rules.cpp:151–159` | 旧版 `e0d27777026` 的 `SupportsStagedFilter` 按子组复用。现在按族和父表达式保存扫描位置与结果。多个 Filter 共享输入时可能重复扣预算，同族不同谓词还可能串用结果。 |

上游依据为 Apache Cloudberry 的 GPORCA，固定在以下链接所指提交。这里借鉴职责划分，未引入上游代码。

- [CLogicalInnerJoin](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/operators/CLogicalInnerJoin.cpp#L67) 提供候选变换集合。[CEngine](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/engine/CEngine.cpp#L788-L803) 将其与探索或实现集合、当前阶段集合取交集，再应用变换。内置候选由逻辑算子声明。仅 SelfEvol 的动态部分根据已批准的发布记录补充。
- [CXformFactory](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/xforms/CXformFactory.cpp#L90-L110) 按变换 ID 登记对象。[CXformResult](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/xforms/CXformResult.cpp#L59) 收集产出表达式。因此规则身份、产出数量与物理算子身份可以分开。本期将单次 Native 生成接口迁入可恢复的多结果接口，发布版本作为独立枚举维度保留。
- [CGroupExpression](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/search/CGroupExpression.cpp#L844-L864) 迭代绑定。[CBinding](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/search/CBinding.cpp#L364) 在子组内寻找匹配。完整绑定可能依赖父模式和上一次绑定。下面的存在性缓存是本项目针对 `NextMember` 的设计，不能据此声称 GPORCA 使用相同缓存键。

### 三项新增能力的源码依据

| 机制 | GPORCA 调用链 | 本地可复用部分与缺口 |
| --- | --- | --- |
| 统一规则 | [CXform](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/include/gpopt/xforms/CXform.h#L270-L317) 定义 Exfid、Exfp、FCompatible、Transform。[CGroupExpression::Transform](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/search/CGroupExpression.cpp#L792-L865) 检查禁用、来源兼容性与 ExfpNone，再遍历绑定。这里的 promise 是应用价值判断，不能直接等同于物理计划成本或调度优先级。 | [rule_registry.hpp](../../../src/include/duckdb/optimizer/cbo/xforms/rule_registry.hpp#L91-L175) 中 NativeRuleDefinition 与 ImplementationRule 已共用注册表，但规则存储、匹配、回调和结果协议分开。 |
| 多层模式 | [CBinding](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/search/CBinding.cpp#L129-L302) 匹配根，逐个进入子组，并从前一绑定继续组合。 | [NativeBindingCursor](../../../src/optimizer/cbo/xforms/native_rule_adapter.cpp#L978) 已有 Frame、AdvanceChildren 和输出进度，逻辑侧在 rule_registry.cpp:1059 使用。物理侧 MatchesInputs 只检查首输入，Publish 沿首子组代表表达式走，不能覆盖所有等价路径。 |
| 多结果 | [CXformResult::Add / PexprNext](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/xforms/CXformResult.cpp#L59-L91) 分离生成和消费。[CXformExpandNAryJoinDPv2](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/xforms/CXformExpandNAryJoinDPv2.cpp#L142-L149) 对同一输入循环添加多个连接顺序。这是探索规则实例，将协议扩展到本地物理输出是设计选择。 | NativeCandidateEmitter 能收集逻辑候选。rule_registry.cpp:85 的 ImplementationRule::Apply 只返回一个模板。[ImplementationTransformationJob](../../../src/optimizer/cbo/search/memo_search.cpp#L770-L821) 先完成整批生成再逐项插入。多个注册变体或版本不等于一次绑定可生成多项。 |

## 2. 统一设计

### 共用规则入口，保留两类输出的类型约束

下述新名称为拟议接口。冻结后的 TransformDefinition 统一持有 ID、名称、类别、根限制、MemoPattern、阶段与开关、依赖声明、预算上限、来源兼容检查及 promise。逻辑和物理回调分别接收逻辑结果接收器和物理结果接收器，注册时拒绝类别错配。逻辑结果沿用列映射、等价性校验和逻辑插入，物理结果沿用成本合同、输入角色及物理插入。Enforcer 仍由属性需求触发。禁止用无类型指针把两套结果混装。

统一调用顺序为逻辑算子候选集合与动态集合取并集 → 类别与阶段筛选 → 来源兼容性 → 派生必要属性并检查 promise → 按需准备统计 → 枚举绑定、检查合法性并生成结果 → 清理规则临时状态 → 插入 Memo。复用 NativeRuleSearch 的阶段历史、依赖读集、开关及预算，保留独立的探索和实现 Job 屏障。规则默认兼容且可尝试。仅有确切证据时返回 None，未知统计不得误剪。原始表达式有显式无来源标记。兼容检查针对生成当前逻辑表达式的变换，不能用物理族替代。promise 在依赖变化时重算，本期保持原有顺序，不引入按分值重排。

### 注册和身份

1. 参照 [CXform::EXformId](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/include/gpopt/xforms/CXform.h#L65) 与 CXformFactory，内置探索与实现规则使用同一静态 TransformId 枚举。由工厂按 ID 放入固定槽，类别、阶段与开关通过集合表示。禁止依赖注册顺序分配内置 ID。旧 RuleId 只在既有配置和诊断边界映射。动态 ID 位于内置哨兵之后，由冻结快照分配连续槽，不能作为持久身份。
2. 分离族定义与规则。族定义负责物理类型、输入合同、成本和执行映射。多条规则可指向同一兼容定义，分别声明模式、合法性和生成器。一条实现规则声明允许输出的族集合，每个结果携带实际族。相同族的冲突定义、未声明输出及重复发布版本仍拒绝。保留提供方、版本、证据和 ABI 校验。
3. 参照 [CXformSet](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/include/gpopt/xforms/CXform.h#L383)，内置逻辑算子通过 CBO 逻辑算子视图提供 PxfsCandidates 等价接口。每个根显式列出适用变换，包括原通配规则可接受的根。保留规则自身的模式、元数和语义检查。工厂不扫描注册声明来推导内置候选。独立支持检查迁入族定义。SAMPLE 与 CTE 变体保留原前置条件和顺序。

### 从匹配到请求

- 按下列集合公式筛选，使用位集合交并和置位迭代，临时结果不得修改算子声明或查询快照。内置部分按静态 ID 顺序，扩展部分按冻结槽顺序。静态编号须对照原搜索顺序验证，避免改变零预算种子和同价选胜。

  ```text
  candidates = (logical.PxfsCandidates() ∪ snapshot.extensions(root))
               ∩ (当前为探索时取 exploration，否则取 implementation)
               ∩ current_stage
  ```

- 逐条按 ID 取规则，检查开关、来源兼容性、promise、绑定与合法性。动态规则必须同时进入正确的类别和允许阶段，不能在交集之后追加。现有发布记录生成物理实现，不能隐式获得逻辑改写权限。
- 输出带规则 ID、来源表达式、具体绑定及可选发布版本的匹配记录。常规 Job 直接按 ID 驱动结果游标，每项产出再确定目标族。SeedPlanner 共用匹配入口，保留首个合法候选、必要备选、源属性请求和 Sort 兜底。发布候选沿用现有参与范围。保留各入口原有优先级，特别检查有序 SAMPLE 和自适应 CTE。
- ExpressionRequest、RequestScheduler 根据已生成的物理定义校验输入、版本及请求条件。PublishedRequest 校验已捕获的发布快照与族。删除按族查首条规则及按 Native 类型重扫注册表的路径。来源 ID 用于兼容判断及诊断，不能用于重新生成物理表达式。
- 查询开始时冻结规则、开关和发布版本。阶段选择与请求环境仍在快照内检查。新版本、禁用或撤销对后续查询生效。已有查询不引入动态撤销、胜者传播或来源订阅机制。
- 游标显式保存规则位置、绑定栈、变体、发布版本、结果序号、待写项和组内扫描位置。成功提交或确定拒绝后才推进。预算中断保留进度，恢复不得重复发布。沿用 mandatory 与 GENERATE 计费及取消检查。恢复前核对读集，只有相关依赖改变时才重新匹配。物理模板另受 Memo 可见性版本约束。

### SelfEvol 动态扩展边界

以下是 DuckDB 的宿主适配。GPORCA 的内置枚举及集合仍按上游方式工作。没有动态发布时，动态集合为空。

1. **发布与发现。** 复用 [PublicationSnapshot](../../../src/optimizer/cbo/xforms/publication_snapshot.cpp#L27-L52) 在 ClientContext 中先校验再替换的流程。查询捕获一次不可变快照。[RegisterPublication](../../../src/optimizer/cbo/xforms/rule_registry.cpp#L104-L130) 将发布模式转换为规则。仅动态层按 pattern 的逻辑根建立扩展位集合。每条动态规则独立占一位，多个版本由该规则枚举。快照冻结后禁止追加。保留合成测试提供方与实际 SelfEvol 接点的区分。
2. **身份隔离。** 规则用提供方和规则名识别，槽号只在本快照内有效。物理族沿用 [PhysicalPublication::FIRST_FAMILY](../../../src/include/duckdb/optimizer/cbo/operators/published.hpp#L37) 的边界 512，该常量不用于规则编号。发布代次、版本、ABI 和成本证据随候选保存。重复规则名、冲突族定义、版本冲突和非法 ABI 在替换前拒绝，旧快照保持可用。多条规则可引用同一兼容物理定义，不能借此覆盖既有发布。
3. **绑定与成本。** 保留 ValidateShape 对非空输入、模式长度 1–32 和多节点仅限一元链的限制。支持多输入单节点与合法的一元融合链。按 [ImplementationMatcher::Publish](../../../src/optimizer/cbo/xforms/implementation_matcher.cpp#L57-L111) 检查副作用、绑定、顺序、布局及 supports。无模型版本不参加竞争，有模型须有证据。每个合格版本用已绑定路径实例化物理算子，经相同 Memo、属性请求、资源准入和成本比较选胜。禁止重新挑选代表路径或预先指定 SelfEvol 胜者。
4. **计划封闭。** 保持 [PublishedOperator](../../../src/include/duckdb/optimizer/cbo/operators/published.hpp#L112-L139) 的版本、证据和路径判等。执行前由 [Seal](../../../src/optimizer/cbo/translate/published_execution.cpp#L38-L51) 对已选版本调用 bind，Translator 只使用已保存的工厂。绑定失败沿用明确报错，不切换到最新版本。旧查询或已封闭计划持有其依赖直至释放。新查询才读取新发布或撤销结果。
5. **扩展约束。** 已支持 ABI 内新增规则、物理算子、模型或版本只通过提供方与发布入口接入，不能修改内置枚举、内置候选声明、Memo、搜索引擎或 Translator 主流程。新执行 ABI 仍需宿主适配。本轮不增加自动训练或任意分支融合。

### 多层绑定与可恢复的多结果生成

1. 从 NativeBindingCursor 提取共享遍历逻辑，沿用 MemoPattern 和 MemoBinding。固定根表达式，具体子模式遍历规范化子组的合法逻辑成员，组叶只绑定 GroupId 一次。兄弟槽按固定顺序逐个推进，进位时重置后续槽。多输入模式声明重复子模式及最小、最大元数，固定前后缀须保留位置。递归展开按路径防环并遵守深度限制，同一组出现在两个兄弟槽时允许独立选择。标量表达式仍由 DuckDB 快照检查，保留 filter_local 与 CTE 边界。
2. 具体绑定保留各槽表达式、输出映射及组边界。沿用现有 Job、Memo 组状态和 NativeRuleSearch 历史处理成员变化。只有存在性判断可提前返回。预算暂停不得标记穷尽。
3. 发布规则沿用现有 ABI 能表达的形状。把 Publish 的代表路径遍历替换为消费已绑定路径，逐条验证类型、输入数、布局、列映射、副作用及顺序屏障。多输入根按槽保留边界。ABI 无法表示的分支融合明确拒绝，不擅自扁平化。新发现的合法非代表路径需单独记录，不能用历史候选完全相等掩盖漏匹配。
4. 一次绑定创建一个结果游标。每次 Next 返回一项、完成或预算暂停，错误独立传播。允许零至多项。逻辑侧保留 NativeCandidateEmitter 的所有权与批次语义，物理侧把 generate 的单模板返回迁为逐项输出。将 SAMPLE 的普通及有序变体作为真实多结果试点，保持各自族、原有前置条件、可用性和顺序。逐项验证输出族、参数、输入、版本、成本模型及禁止伪造 Enforcer。每个模板独立竞争，不能只取第一项。
5. ImplementationTemplateCursor 只保留当前规则的结果、绑定进度和插入位置。当前规则插入结束并释放暂存后才进入下一条。
6. 逻辑或物理生成引起的写入不得让自身游标无限重启。将读取的逻辑成员依赖与物理插入区分，补测恢复和新成员通知。种子沿用现有必选工作及首个可行计划策略，常规搜索继续枚举剩余输出。禁止把种子截断状态当作规则已穷尽。

### StagedFilter 局部复用

复用旧版 SupportsStagedFilter 的子组检查。仅缓存规范化子组中是否存在带 get_staged_filter 回调的 GET。依赖现有 Memo 版本和 NextMember 位置区分未完成、命中及穷尽。版本改变后重新检查，预算耗尽不能写入否定结论。VALUES 的父节点可折叠性、代表输入条件和融合绑定仍逐次判断。禁止将该优化扩展为通用绑定缓存或新增失效通知框架。

### 同一逻辑来源内的物理去重

[上游 CGroupExpression::Matches](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/search/CGroupExpression.cpp#L915-L956) 比较算子、元数和输入组，只有算子声明输入顺序无关时才比较排序后的输入。本地 [Memo 插入](../../../src/optimizer/cbo/search/memo.cpp#L3463-L3506) 将 physical.origin 同时计入哈希与相等判断，[发布请求](../../../src/optimizer/cbo/engine/published_request.cpp#L38-L65) 还用它查找输入、行数与冻结参数。

1. 保留 origin、版本和现有输入顺序。[NextImplementation](../../../src/optimizer/cbo/search/memo.cpp#L3526-L3564) 通过 implementation_link 按唯一 origin 遍历。不同规则可以生成同一族，但同族不保证等价。仅在相同 origin 内复用 Memo 的哈希及完整相等检查，核对算子参数、输入角色、输出映射、属性、成本与执行合同、发布版本和证据。不同 origin 保留独立成员。
2. 沿用 GPORCA [CGroupExpression 的单一来源变换](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/search/CGroupExpression.cpp#L808-L824)。区分来源变换 ID 和本地逻辑 origin。重复结果保留已插入成员及其来源，不保存候选规则列表。将 [AdaptiveCTE 的 available](../../../src/optimizer/cbo/xforms/physical_implementation_rules.cpp#L78-L83) 等请求限制交给相应物理定义。若两项请求条件不同，必须保留独立可区分的物理变体，禁止合并后按注册顺序挑规则。

### 规则级统计准备与清理

[GPORCA 的 PreprocessTransform 和 PostprocessTransform](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/search/CGroupExpression.cpp#L746-L787) 按规则决定是否派生组统计，转换后按需重置。本地统计由查询级提供方维护，清理范围限于本次规则调用。

- 沿用 [NativeRuleSearch 的统计依赖](../../../src/optimizer/cbo/xforms/rule_registry.cpp#L487-L622) 和 statistics_boundary_type。规则默认不预取，确需统计时声明目标组或绑定输入。promise 通过后才准备组统计，依赖具体绑定的输入等到绑定确定再读。已有 promise 自身的统计读取也纳入依赖校验。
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

### 复用现有搜索状态

沿用 [Memo 现有版本检查](../../../src/include/duckdb/optimizer/cbo/search/memo.hpp#L266-L275)、NativeRuleSearch 的统计依赖和 Job 恢复条件。恢复前验证表达式身份、规则快照及相关版本，失效时按现有路径重新匹配。逻辑组新增成员后须覆盖新组合，允许重新枚举并由 Memo 去重。物理插入不得触发同一规则无限重放。无需新建版本体系或依赖图。

### 独立后续事项

跨 origin 去重单独评估。只有实测重复成员带来显著成本后，再设计来源与实现的关联索引，验证 NextImplementation、统计来源和执行映射。若单规则暂存仍是内存瓶颈，再评估有界分批。两项均不作为本轮交付，不预建待发布标记、事务式隔离或动态来源撤销。

## 3. 实施顺序和验收

| 顺序 | 交付与退出条件 |
| --- | --- |
| P0 基线 | 在现有 CBO 测试中记录规则顺序、候选指纹、子请求、成本、胜者和结果。增加同族不同条件、共享子组、无关规则增长、多层绑定、多输出及阶段隔离反例。固定数据、统计、设置和预算。 |
| P1 规则集合 | 固定内置枚举、工厂槽和算子位集合，接入动态快照、类别与阶段交集。复用兼容、promise、统计准备和清理机制。对照测试枚举检查所有根及开关，先保留同族限制。 |
| P2 共享绑定 | 逻辑先切共用游标，物理和发布接入，落实读集校验和三种停止策略，验证具体路径及成员变化后的完整性。保留组叶快速路径。 |
| P3 多结果 | 改造两个接收器和单规则结果游标，验证累计上限和暂停恢复。迁移 SAMPLE 试点，再覆盖全部 Native 和发布入口。 |
| P4 多规则同族 | 迁移请求限制到物理定义，验证同一 origin 去重及变体隔离，再解除同族唯一限制。覆盖动态发布、独立支持检查与种子路径。 |
| P5 缓存与清理 | 复核已有版本检查，迁移 StagedFilter，验证负结果后追加成员、合组、父条件相反、暂停恢复和取消。删除旧单值反查、独立规则筛选、代表路径专用遍历、单模板生成接口及生产双重扫描。复核所有调用点和文档。 |

以下验收与六项能力一并完成。

| 检查 | 必须观察到的结果 |
| --- | --- |
| 规则集合 | 调换注册顺序不改变内置 ID 和集合。扩展为空时与内置基线一致。动态规则仅在根、类别、阶段、开关均允许时运行。旧配置映射一致，跨快照误用被拒绝 |
| 物理身份 | 两条规则产生同一 origin 下的等价结果时仅有一个成员和一个来源变换。请求条件不同的变体分别保留，首项不可用时另一项能胜出。不同 origin 各自可遍历 |
| 动态扩展 | 用现有发布入口加入一元融合和多输入算子，分别测试多版本、缺模型、非法布局及冲突发布。改变报价让内置和扩展分别胜出，核对结果、计划和实际执行版本。捕获 A 后替换为 B 再撤销，分别验证旧查询仍用 A、新查询用 B、撤销后仅剩内置。覆盖暂停恢复及 bind 失败，确认接入无需修改核心 |
| 单规则结果 | 两条规则连续执行，确认前一结果容器在后一规则生成前释放。注入生成和插入暂停、取消、硬内存失败及跨规则第 100001 项，检查无重复计费、无资源泄漏、不误报完成 |
| 统计 | 无需求和 promise 拒绝时不触发额外预取。覆盖共享命中、未知统计、提前停止、暂停恢复、取消与异常，验证后续规则仍可复用有效统计 |
| 绑定停止 | 对同一 2×3 夹具分别验证全枚举 6 次、只调用 1 次、首个零产出后第二个有结果即停 2 次。增加策略继续、阈值边界及绑定中途暂停 |
| 恢复 | 追加成员、合组、统计变化、物理自写和失败回滚后与完整枚举比较，既有查询不得混入新发布 |

最终验收由以下证据共同决定，逐阶段可回退到前一提交。遇到漏候选、错误共享或执行差异先停在对应阶段，不保留长期双路径。

- 统一入口分别测试探索、实现、阶段禁用、来源不兼容、未知统计和 promise 为 None。禁止的规则不得进入生成器。原逻辑规则 ID、阶段计数和依赖失效保持可追踪。
- 构造两层以上模式，左右子组各有 2、3 个合法成员，应得 6 个绑定。右侧加一个成员后共 8 个，原 6 个不得形成重复 Memo 成员。覆盖相同组双槽、空组、可变元数、环、代表不匹配但非代表命中及取消恢复。
- 每个绑定发出两个不同模板及一个等价副本，固定 6 个绑定且跨绑定语义不同，检查生成 18 项、去重后 12 项，并让第二项以低成本胜出直至执行。补测零输出、错误族、生成中断、插入中断与版本切换。逻辑侧也验证多结果列映射及重复候选。
- 完整预算下，既有路径的候选、相对顺序、属性和成本保持一致。新增绑定或输出以独立穷举对照验证，允许合法新胜者，逐例解释计划差异，SQL 结果必须等价。零预算保留合法种子。单步恢复与一次完成的最终集合一致。有限预算因减少重复工作而多探索时，记录首次分歧和选胜依据。
- 固定 Memo 版本，N 个 Filter 共用含 M 个成员的子组。无命中时同一子组谓词最多检查 M 个成员，命中后停止。增加无关且非通配规则时，固定根的匹配访问数不增加。分别计数规则访问、成员访问、预算扣减、缓存峰值和生成次数。
- 复用 CBO、SelfEvol 和 RocksDB staged/lookup 定向测试，覆盖 Join、CTE、SAMPLE、窗口、发布版本和低内存。最终复跑完整 CBO 标签，记录失败、跳过及复测范围。沿用[物理重构对照方法](physical_rebuild_review.md)交替测量规划耗时、执行耗时与峰值内存，单列高共享及低共享负载。访问次数下降不能代替端到端测量。

### P0 补充决议与验证入口

2026-12-24。按本轮要求保留动态探索规则与动态实现规则。下列约束适用于 P1–P5。上文“现有发布记录生成物理实现”只约束原有物理发布入口。

| 职责 | 静态与动态合同 | 必须拒绝的反例 |
| --- | --- | --- |
| 规则 | 内置 TransformId 固定。动态持久键使用提供方、类别、规则名。快照内按稳定键排序分槽，版本顺序按已批准的发布顺序固定。来源、阶段及开关按同一快照解释 | 旧槽号指向新快照，借物理发布获得探索权限 |
| 探索 | 独立的宿主审批入口接收受信任的逻辑变换和依赖声明。与内置变换共用绑定、列映射、等价组提交和预算。提供方负责语义证明，宿主负责结构及作用域验证 | 不受信任的任意代码、列错配、错组、非法副作用或跨作用域改写 |
| 实现与族 | 实现规则引用已登记的族，物理定义持有输入、属性、请求限制、成本和执行合同。内置与发布共用结果检查。旧 PhysicalPublication 仍可一次提交配套定义及报价 | 按族反推规则、未声明产出、合并请求条件不同的物理变体 |
| 成本与执行 | 版本及成本证据随快照固定。模型变更产生新版本。相同 ABI 的发布无需改公共分派。物理 Hash 与 Matches 覆盖影响请求、计价和执行的差异，逻辑 origin 仍独立 | 同名覆盖、不兼容 ABI、封口后改查最新模型或工厂 |

在 P1 验证规则集合与授权，在 P2 验证同一多层模式的探索和实现绑定，在 P3 验证两类多输出，在 P4 用独立模块经连接入口发布探索规则及引用同族的实现规则。分别撤销，检查未授权、禁用、换版和预算暂停下的新旧查询。P5 检查生产路径没有静态规则旁路。已有合成发布测试只证明物理扩展。

本地参考 yihudb `af834b1187d` 的 libgpopt/src/engine/CEngine.cpp:988–1004 先取算子集合再与类别和阶段求交。search/CGroupExpression.cpp:778–841 先做来源兼容和 promise 判断，再准备统计、枚举绑定并按策略停止。动态部分在求交前并入，探索与实现共享这条执行顺序，保持不同的结果类型。

### P0 基线记录

基线源码与 `99a5482531c` 相同。按 cost_based_optimizer.cpp 的生产调用顺序冻结注册表，逐行输出 E、空格、逻辑名或 I、空格、实现名、空格、十进制族号，LF 结尾。共 70 条探索、51 条实现，SHA-256 为 `3f6b80c2e5c7cd92bec06ee127c91f6b2ad89b8177204f736d001dd7d1835df6`。CTE 顺序为 Adaptive 58、Materialized 59。SAMPLE 顺序为 54、55、52、53。P3 合并规则后按展开产出比较。保留 shell 于 build/rule-dispatch/duckdb-99a5482531c，SHA-256 为 `2ff8c085a7d304ce376a8bccb03091d607debb6a384afc277abc992027f1a210`。

RelWithDebInfo、单 worker。[cbo_sample_candidates],[cbo_sample_mode_competition],[cbo_sample_resume],[cbo_seed_pair],[cbo_binding_cursor],[cbo_binding_prefix],[cbo_stage_binding_history],[cbo_staged_restriction],[cbo_binary_publication],[cbo_sql_publication],[cbo_seed_alternatives],[cbo_seed_price],[cbo_union_selected_rows]，增加断言前后各 22 项通过，零跳过。SAMPLE 固定百万行、种子 42、两线程、搜索内存 1 MiB，切换下推，预算 0 与 1000000。独立探测四项模板的顺序和孩子，检查父子总价关系、串行输入、批次需求下的另一个胜者和实际执行。此处只记录已存在的路径。新增反例随对应接口先验证失败再验证通过，不将基线记作新能力通过。

### P1 规则集合与动态发布

- `ee49cc9748e` 固定内置 TransformId 和按逻辑根列出的候选位集合。规则槽与旧 RuleId 解耦。反向注册后对照全部 256 个逻辑类型取值和 0–5 个输入，八个物理通配模式按实际准入检查根。109 项首跑 72 通过、37 失败。修复无探索提供方的空引用和发布恢复时混用编号，调整无关规则不再耗尽预算的断言。原范围复测 109 项通过、零跳过。
- `289285c9a69` [探索审批](../../../src/include/duckdb/optimizer/cbo/xforms/exploration_publication.hpp)与物理发布分别更换，连接在同一把锁下捕获两类已审核定义。宿主 Review 在锁外验证受信任的进程内规则和证据，回调权限及语义证明由集成方负责。这里不提供不受信任代码的执行环境。查询不因撤销改变已捕获的定义。两类规则按来源检查兼容性。探索经阶段掩码和直接调用两处检查，动态实现按阶段选择并在请求已插入成员时再次核对。52 项通过、零跳过，含同名独立替换、伪造 ID、旧快照、阶段切换、promise、统计及发布版本。
- `2b7f8cff8b2` 声明根组统计需求时要求依赖覆盖根，在 promise 通过后取查询共享快照，发布前释放临时引用。绑定相关统计沿用已有按需读集。19 项通过、零跳过。验证无需求、拒绝、正常、绑定限额、暂停重入、取消和异常，并将 CTE 生产者替换反例分别放在 promise 和绑定检查中执行。

P1 各批为单 worker 定向运行，范围重叠。多层路径、同族限制和旧族反查仍分别由 P2、P4 与 P5 处理。阶段限制针对候选生成与当前阶段的请求，保留已有阶段间完整胜者比较语义。

### P2 共享绑定

- `72b9d727c1d` 为 MemoPattern 增加有界重复槽，保留固定前后缀，UNION 使用可变元数。探索在一个绑定的全部输出结算后检查停止策略。单 worker 定向测试 25 项通过。2×3 组合覆盖全枚举、一次调用、按结果停止、继续、拒绝首项及局部上限。重复槽共用组时仍独立进位。
- `cb4405a3e25` 让发布规则逐条检查具体路径。旧实现只选代表成员，Projection 上的二版本融合在指定非代表 Filter 时得到零个版本。新测试保留透明列布局，并让两个 Filter 共享同一扫描。分别在直接追加成员和合组后检查两个版本都能参选、胜者取自指定路径且执行结果一致。显式投影和重复创建底层扫描分别会触发测试提供方的布局限制和 Memo 的求值次数检查，这两项限制均保留。
- 同一批测试还验证绑定组合从 4 增至 6、8，旧游标和过期映射被拒绝，物理自写允许继续。普通 Filter 可在 StagedFilter 检查前产出，分段测试持有同一游标，核对成员访问、物理跳过及生成总数。RelWithDebInfo 单 worker 33 项通过、零跳过。构建曾触发温控停止，降温后以单任务完成。
- `fa8ea73fcab` 常规物理搜索和探索使用相同的多层模式与绑定游标。原生和发布规则按具体绑定执行合法性判断，组叶只构造一次输入边界。与探索相同的 CrossProduct(Projection, Projection) 夹具分别连续运行和按一个工作单位恢复。拒绝第一项后，全枚举访问 6 次、生成 5 次，只应用一次访问 2 次、生成 1 次，按两项结果停止访问 3 次、生成 2 次。单 worker 定向回归 72 项通过、零跳过，覆盖绑定历史、回滚、合组、物理 Memo、种子和发布。

P2 共享绑定已验收。多结果、种子、同族身份与缓存的验收见下文。

### P3 多结果与单规则生命周期

- `5b1e39f97ee` 常规搜索为每条规则保留当前绑定、下一结果或发布版本、未消费模板及插入位置。探索继续使用 NativeCandidateEmitter。物理生成器逐项返回模板和是否继续，允许合法调用零产出。SAMPLE 下推及普通规则各生成两个变体，静态槽 112、114 留空。展开后仍为 54、55、52、53，测试分别检查下推、顺序、输入、胜者和实际执行。
- 2×3 组合按每次一个工作单位恢复，每个绑定发出两种结果和一个重复项，18 项得到 12 个物理成员。首个绑定零产出时，结果停止策略在第二个绑定才触发。发布版本继续独立报价。常规 Job 每条规则插入完成后释放向量，检查下一条调用时容量为零。100000 个等价输出仅留一个物理成员，下一条规则的第 100001 项报错。取消与硬内存错误均未将部分结果记为实现完成。
- RelWithDebInfo，单任务构建，单 worker 定向回归 113 项通过、零跳过。覆盖绑定、物理成员、搜索任务、模板暂停、原生物理、种子、SAMPLE、发布、CTE 与阶段历史。容量和成员数量是结构断言，未作为进程峰值内存结论。P4 移除过渡的种子按族生成入口，P5 复核完整回归与资源消耗。

### P4 多规则同族验收

`5162ec6c44f`。规则引用独立物理族，族持有请求限制和执行合同。同一物理发布快照可携带多条分别检查支持条件的实现变换，探索审批保持独立。普通搜索和必需种子共用绑定及变体生成，种子只走内置规则。子请求沿用实际物理成员和孩子。验证同源等价去重、不同变体隔离、首项不可用、换版、撤销与零预算。

首次 142 通过、1 失败。2×3 绑定产生 18 项、去重为 12 项后，报价登记仍按来源、族和顺序合并不同参数。登记及提取补齐物理算子身份校验，单独复测 cbo_binding_execution 通过，低价第二项胜出并执行返回 200 行。补测错误变体和伪造来源。RelWithDebInfo 单 worker 合并 P0–P3、同族发布、执行、种子、CTE、过滤及候选测试，144 通过、0 跳过。

### P5 验证范围

P1–P5 共用的候选集合、绑定、注册、物理请求和快照变更覆盖 70 条内置探索及原 51 个实现入口，超过域内 10%。此前定向验证不能覆盖所有实现族、SelfEvol 版本及跨模块接入。先验证缓存反例，再分别单 worker 跑完整 [cbo]、[selfevol] 和 RocksDB staged/lookup 定向范围。失败先最小复测，按影响范围决定补测。沿用 P0 冻结 shell 作交替对照。本轮不跑 sanitizer。

### P5 缓存与清理验收

2026-12-24，`faa184f0ab9`。StagedFilter 按查询内 Memo 版本和规范化子组缓存 GET 能力、已检查位置和最终判断。父条件逐表达式检查。普通搜索和必需种子分别统计访问与产出。旧单值反查、按父表达式的 any_member 缓存和按族重复生成已移除。默认内置注册表仍用于原生可实现性预检，实际搜索沿冻结的查询注册表分派。

| 12 个 Filter，每组 16 个成员，无命中 | 规则访问 | 成员检查 | GENERATE 扣减 | 组数峰值 | 输出 | 单批峰值 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 共用子组 | 24 | 16 | 28 | 1 | 12 | 1 |
| 独立子组 | 24 | 192 | 204 | 12 | 12 | 1 |

一次完成和单步恢复、额外 64 条无关实现规则有无两种配置均符合上表。另测父条件相反、负结果后追加或合组、命中即停及中断后重建游标。新增测试首次 2 通过、1 失败，夹具混用两套物理族定义被拒绝。改用同一份定义后 3 项通过。

RelWithDebInfo 单 worker，完整 [cbo] 1405 通过，[selfevol] 39 通过。RocksDB staged/lookup 11 项首次 9 通过，2 项缺诊断环境。单次写入 32768 行触发存储资源预算，另建 256 行 BIGINT 主键与 VARCHAR 值的诊断库，指定输出前缀和只读输入后 2 项复测通过。另开 FULL 完整查询模式复测主键诊断通过。各组零跳过，无 sanitizer。诊断数据仅验证路径，不用于规模推断。

### 交替测量

A 为 P0 留存 shell，B 为 P5 构建，SHA-256 为 `f6004d7d677c3a48e88c6a4d20fee54dcc38b9dfde319e32d3b2b0a54bb1f9f1`。每组静置 61 秒后按 ABBA 单线程、1 GB、CBO 开启测量。每轮每例校验 18 份结果和 14 份 profile。四轮输入、设置及两侧各自的二进制哈希一致。11 个标准查询和 2 个补充查询的 EXPLAIN JSON 统一数据库名后逐字一致。原始数据在本机 build/rule-dispatch 下的 final-abba、sharing-abba 和 retest-abba。

首轮 33 项指标中 3 项越线。按既定阈值仅复测涉及的两个查询。表内为 A → B，单位 ms。规划取 planner 与 physical_planner 之和。

| 指标 | 首轮 | 单独复测 |
| --- | --- | --- |
| TopN 规划 | 2.196 → 3.596 | 3.327 → 2.485 |
| TopN 总耗时 | 3.570 → 5.662 | 5.425 → 3.929 |
| 嵌套类型规划 | 0.707 → 1.262 | 0.695 → 0.756 |

复测未复现越线。TopN 基线本身也有较大波动，不能据此推断提速。补充负载取 fact 的 10 个分支，按 k 为 0 到 9 分别过滤后 UNION ALL，核对 count 和 sum。共享物化 CTE 的规划为 22.043 → 21.803 ms，总耗时 24.262 → 24.006 ms，峰值缓冲均为 819744 字节。独立扫描的规划为 124.725 → 125.302 ms，总耗时 130.828 → 131.460 ms，峰值缓冲均为 824640 字节。两组均未越线。端到端负载只对照共享生产者和独立扫描，子组缓存效果由上表直接验证。峰值缓冲不代表进程 RSS。未调整成本或扩展优化范围。

### P5 验收后清理复核

范围为规则注册、计划预检和实现批次的残留接口。检索 src、extension、test 的调用点，保留 SelfEvol 发布快照、种子及递归 CTE 和列数据扫描的额外准入检查。结束条件为物理族类型只有一份定义，生产搜索只保留逐规则生成，测试收集不进入生产接口，无相应旧引用且回归通过。排除成本和优化策略调整。

规则类型和实现游标的共享头布局发生变化，所有内置实现与动态发布都经过同一预检或生成入口，受影响面超过域内 10%。之前的验收二进制不包含清理，单独的注册测试不能覆盖全部算子和暂停路径。重新构建后单 worker 验证完整 [cbo]，并核对 SelfEvol、RocksDB 依赖闭包及相关接入。不跑 sanitizer。

复核完成。第一批 `b44ca9e59cd` 删除 ImplementationRule 重复的原生类型、预检重复判断、全量模板收集模式及测试专用游标字段。37 项定向测试通过。第二批删除单种子虚接口和仅供测试的生成分支。搜索只调用 GetSeedCandidates，单条断言通过测试辅助函数检查实际生产结果的首项。模板检查使用 AppendImplementationTemplates 逐规则消费，测试自行保存副本。保留发布 ABI 的编号及保留槽，未修改物理成本、执行映射或审批流程。

清理后 RelWithDebInfo 串行重建，单 worker 完整 [cbo] 1405 项、[selfevol] 39 项、RocksDB staged/lookup 11 项通过，零跳过。RocksDB 诊断沿用 P5 的 256 行只读夹具。Ninja 复查所有目标，无待编译或链接项。src、extension、test 内旧单种子和一次收集接口、旧批次类型及 one_rule 开关均无引用。
