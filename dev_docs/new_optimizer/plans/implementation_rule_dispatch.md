# CBO 物理实现规则的注册、匹配与复用

[主跟踪入口](../gporca_alignment.md#物理算子架构改造) · 提案，尚未实施 · DuckDB 基线 `99a5482531c`

目标是让两条独立规则能安全地产生同族物理算子，同时消除候选生成中的全表重复遍历，让共享输入的 Filter 复用子组检查。优先保证候选完整、恢复正确和结果一致，再验证规划开销。沿用现有 Memo、搜索 Job、成本和计划冻结机制。本期不增加生产算法、不调成本、不改变发布 ABI、默认优化器或搜索阶段策略。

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
- [CXformFactory](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/xforms/CXformFactory.cpp#L90-L110) 按变换 ID 登记对象。[CXformResult](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/xforms/CXformResult.cpp#L59) 收集产出表达式。因此规则身份、产出数量与物理算子身份可以分开。本期先支持多规则到同族，保留现有单次 Native 生成接口和发布版本枚举。
- [CGroupExpression](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/search/CGroupExpression.cpp#L844-L864) 迭代绑定。[CBinding](https://github.com/apache/cloudberry/blob/0ccd1a29fad0ca2ef04a537bd236ee381ea7da88/src/backend/gporca/libgpopt/src/search/CBinding.cpp#L364) 在子组内寻找匹配。完整绑定可能依赖父模式和上一次绑定。下面的存在性缓存是本项目针对 `NextMember` 的设计，不能据此声称 GPORCA 使用相同缓存键。

## 2. 统一设计

### 注册和身份

1. 在 `NativeRuleRegistry` 内新增强类型 `ImplementationRuleId`，冻结快照内唯一，按注册顺序分配。保留原逻辑 RuleId、稳定规则名和物理族编号。禁止重复全限定名。跨快照引用必须核对所有者和版本，禁止持久化裸序号。
2. 分离族定义与规则。族定义负责物理类型、输入合同、成本和执行映射。多条规则可指向同一兼容定义，分别声明模式、合法性和生成器。相同族的冲突定义、未声明输出及重复发布版本仍拒绝。保留提供方、版本、证据和 ABI 校验。
3. 冻结时建立 ID 直达表、逻辑根到有序 ID 列表、通配列表、族到 ID 列表和发布快照成员索引。族索引用于校验和诊断。将 `native_implementation.cpp` 的独立支持检查迁往族定义，禁止按首条规则推断支持性。现有 SAMPLE 和 CTE 主从变体用显式关联保存原顺序及前置条件。

### 从匹配到请求

- `ImplementationMatcher` 按注册序合并根列表与通配列表并去重，先用已有阶段和开关过滤，再逐条检查模式、输入和 eligible。环境相关的 available 留在请求时检查。覆盖 Blockwise 的通配根及多输入发布模式。优先使用有序向量，测量后再决定是否用位图。
- 输出带规则 ID、来源表达式、目标族及可选发布版本的匹配记录。常规 Job 直接按 ID 调用 Apply 或 Publish。SeedPlanner 共用匹配入口，保留首个合法候选、必要备选、源属性请求和 Sort 兜底。发布候选沿用现有参与范围。保留各入口原有优先级，特别检查有序 SAMPLE 和自适应 CTE。
- `ExpressionRequest`、`RequestScheduler` 以匹配记录和已冻结的物理定义校验来源、输入、版本及环境。`PublishedRequest` 直接校验快照成员身份。禁止再由 Native 枚举或族反推唯一生成器。全表遍历只允许在冻结或诊断时使用。
- 规则 ID 记录来源，不单独参与 Memo 物理等价判定。若两条规则产生相同定义、参数、输入和版本，保留全部合法来源，按请求选择可用来源。来源被禁用不能误删另一合法路径。不同执行语义、成本合同或发布版本必须有不同物理身份。禁止把两个来源的约束拼成一个请求。
- 游标显式保存规则位置、变体、发布版本和组内扫描位置。成功提交或确定拒绝后才推进。预算中断保留进度，恢复不得重复发布。沿用 mandatory 与 GENERATE 计费及取消检查。Memo 变化后丢弃陈旧匹配并从有效快照重新枚举，借助 Memo 去重。

### 只共享可证明与父节点无关的事实

| 条件 | 查询内复用单位 | 示例 |
| --- | --- | --- |
| 子组存在满足条件的成员 | 规则 ID、输入槽、规范化子 GroupId | StagedFilter 只检查 GET 及其回调是否存在 |
| 同时读取父节点或代表表达式 | 规则 ID、父 GroupExpressionId、输入槽和解析后的子组 | VALUES 需要父表达式可折叠并检查代表输入，不能改成任意成员 |
| 依赖属性、资源、版本或有多组绑定 | 默认不缓存最终判断 | available、发布支持检查及融合路径 |

用只接收子节点的回调声明第一类，通用回调默认不共享。缓存属于单次查询和冻结规则快照，沿用 Memo 版本失效机制。成员增加、合组或代表变化时先验证版本递增，不能保证时禁用复用。分开记录扫描中、已命中、已穷尽。预算用完不能写入否定结果。只缓存存在性，不缓存具体绑定、列映射或最终候选。统计缓存峰值，内存不足时放弃新增缓存并继续正确匹配。

## 3. 实施顺序和验收

| 顺序 | 交付与退出条件 |
| --- | --- |
| P0 基线 | 在现有 CBO 测试中记录规则顺序、候选指纹、子请求、成本、胜者和结果。增加同族不同条件、共享子组和无关规则增长三组反例。固定数据、统计、设置和预算。 |
| P1 身份与索引 | 先保留同族限制。迁移注册、种子、常规 Job、独立支持检查和发布验证。用测试专用的全扫描枚举作对照，核对有序输出、通配规则及快照拒绝。 |
| P2 多规则同族 | 完成来源保留和请求恢复后解除同族限制。覆盖仅第二条命中、两条都命中、首条环境不可用、相同结果去重、不同参数并存、外来快照及错误 ABI。 |
| P3 缓存与清理 | 迁移 StagedFilter，验证负结果后追加成员、合组、父条件相反、暂停恢复和取消。删除旧单值反查及生产双重扫描。复核所有调用点和文档。 |

最终验收由以下证据共同决定，逐阶段可回退到前一提交。遇到漏候选、错误共享或执行差异先停在对应阶段，不保留长期双路径。

- 完整预算下，已有规则的可行候选集合、顺序、属性、成本及 SQL 结果与基线一致。零预算保留合法种子。单步恢复与一次完成的最终集合一致。有限预算因减少重复工作而多探索时，记录首次分歧和选胜依据。
- 固定 Memo 版本，N 个 Filter 共用含 M 个成员的子组。无命中时同一子组谓词最多检查 M 个成员，命中后停止。增加无关且非通配规则时，固定根的匹配访问数不增加。分别计数规则访问、成员访问、预算扣减、缓存峰值和生成次数。
- 复用 CBO、SelfEvol 和 RocksDB staged/lookup 定向测试，覆盖 Join、CTE、SAMPLE、窗口、发布版本和低内存。最终复跑完整 CBO 标签，记录失败、跳过及复测范围。沿用[物理重构对照方法](physical_rebuild_review.md)交替测量规划耗时、执行耗时与峰值内存，单列高共享及低共享负载。访问次数下降不能代替端到端测量。
