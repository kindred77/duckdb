# S1–S4 本机推进记录

- 目标：按优先级完成 S1 回归验收，再实施并验收 S2、S3、S4。
- 用户本轮授权覆盖至 S4，替代旧文档仅授权至 S1 的限制。
- 起点：`5d895fe8229`，分支 `cbo_20261204`；Linux，16 逻辑 CPU，约 62 GiB 内存。
- 参考核心：`/home/kindred/mywork/projects/cpp/yihudb/optimizer`，只读。
- 当前：S1/S2 已验收；S2 专项 94 用例 / 1610 断言，完整默认回归 9378 passed。正在进入 S3 属性/统计/成本搜索；S4 尚未实施，目标 active。

## 执行决定

- Ruling：沿用用户专项分支与当前 checkout，独立构建到 `build/reldebug`；记录统一存放本专项目录。既有未跟踪 `zig-build/` 不改动。其 unittest 不含 `[cbo]` 用例，不能充当当前验证。
- Ruling：S1 退出门通过后依次实施 S2→S3→S4。各阶段先细化测试与接口，再实现，保留真实 RED/GREEN 和回归证据；不提前标记完成。
- Ruling：GPORCA 是机制参考，不整体链接；实际复制/改写衍生代码之前补齐来源及许可。父仓库 HEAD 只证明本地来源身份，不等同上游 ORCA commit。
- Ruling：S2 先实现匹配/候选提交共同依赖的预算与任务调度内核，再接规则适配；这是同阶段施工顺序调整，S2 全部工作包及退出门不变。新内核采用原生容器/RAII 独立实现，不复制 ORCA/GPOS 类或源码。

## 依赖检查

| 生产阶段 → 消费阶段 | 接口与检查 |
| --- | --- |
| S1 → S2 | 稳定表达式/组 ID、只读快照、子组、输出映射；规则候选不能修改已插入快照。 |
| S2 → S3 | 可复现调度、候选 sink、规则触发与版本失效、预算和取消；上下文扩展共享查询预算。 |
| S3 → S4 | required/derived 属性、统计/能力版本、固定 child selection 与 BestPlan；builder 不重选算法。 |

## 待办

- [x] S1：本机 C++17 reldebug 构建、专项验证。
- [x] S1：隔离三个历史失败/超时，默认测试集完整回归并更新验收。
- [x] GPORCA：来源文件指纹、许可与保留方式核实。
- [x] S2：规则注册、原生候选适配、增量调度、预算/取消、语义测试与验收。
- [ ] S3：属性/统计/成本/上下文搜索、穷举对照与验收。
- [ ] S4：原生实现候选、最终物理构造、受控入口、SQL 对拍、资源与性能记录、验收。
- [ ] S1–S4：整体独立审查与最终验证。

## 本轮证据

- 新构建 session `88159`，日志 `build/s1_linux_configure.log` / `build/s1_linux_build.log`；CMake 配置成功，GCC 13、C++17、RelWithDebInfo，静态扩展含 core_functions/parquet/json/icu；编译仍在运行。
- GPORCA 来源 56 项中 26 项相同、30 项不同，转 CRLF 仍不能匹配；已保留原始指纹对照，不沿用旧来源结论。
- 找到参考父仓库根 `COPYRIGHT`，保存原始声明及其指向的 Apache 官方完整许可；已记录本地 commit、文件 hash、逐文件迁入与分发登记要求，见 `artifacts/gporca_linux/README.md`。
- S1 交接记录中的 8 个源码/构建接入文件按 LF 规范化后全部匹配，见 `artifacts/s1_linux/source_identity.json`。Memo unity 对象已实际编译，`ninja -t deps` 包含两个真实 `.cpp` 与对应头文件。
- 三个历史异常的原始用例已定位：`test_copy_output_lifecycle.cpp`、`test_metadata_chain_old_readers.cpp`、`test_compression_select.cpp`；本机新二进制产出后逐项验证。

## 当前恢复点

- S1/S2、S3.1/成本基础已验收；S3.2 search_engine、BestPlan/frontiers/版本/预算已实现，S3尚待最终回归终态和阶段审计。S4尚未实施，目标active。
- 新增源文件 `cbo/search_engine.hpp/.cpp`、测试 `cbo_search_engine.cpp` 已完整接标准CMake。当前全CBO 148用例/2345断言通过（`artifacts/s3/search_work_cbo_green.log`），定向格式/diff check通过（typos未安装）。
- 完整默认回归session `87365` 正在运行，`artifacts/s3/s3_final_verification.json` / `s3_final_default_regression.log`；续做先等待同一句柄终态，运行期间禁止改动产品/测试源码或二进制，不因观察超时重启。前一核心搜索版本147/2328、9431 passed已有独立通过证据，不能替代当前budget补强版本。
- 最重要的下一步：确认最新完整回归并按 `s3_properties_cost.md` 逐项关闭S3，然后进入S4.1原生implementation/构造。不要重做命名、S2或已验证搜索机制。全部S4.1/S4.2及最终独立审查保持原范围，未有可执行native CBO声明。
- 工作要点：按derived properties保留cost/peak-memory/unknown-memory/tie非支配frontier；纯properties child callbacks，ChildOptimizationRequest可覆子环境；scheduler依赖驱动枚举组合；registered seed graph独立于optional best；optional frontier/tie比较也计GEN预算，mandatory seed不受quota卡住。
- S4源码定位已只读核对：PhysicalPlanGenerator当前统一PhysicalPlan/Arena、ResolveAndPlan含type/binding解析、CreatePlan wrapper含repeatability、PlanInternal含debug vector wrapper/Root Verify。后续应提取fixed factory/route保留这些合同，禁止选中后进入旧join/aggregate/limit算法选择。
- zig-build不动；未提交/推送；当前不存在除上述回归外本任务运行中的构建。

## S1 收口与 S2 起点

- 默认 all 目标补齐，34 个 HTTP 用例/2959 断言在任务子进程移除代理变量后通过。
- 最终默认回归 session `87752` 已完成，退出码 0：9309 passed、218 require skipped、19 partially skipped，124 秒。未复用首轮通过片段，未改变测试筛选或放宽断言。
- S1 退出门已关闭。接下来按 `s2_s4_execution_plan.md` 的 S2.1 / S2.2 开始真实 RED→GREEN 实施。

## S2 调度切片

- 新测试 `test/optimizer/cbo_scheduler.cpp`：最初 8 用例因缺失 `search_scheduler.hpp` 实际编译 RED，日志 `artifacts/s2/scheduler_initial_red.log`；不是行为测试通过。
- 已实现首版查询级 `SearchBudget` 与稳定 ID/FIFO/依赖驱动的 `SearchScheduler`，补充第 9 个任务分配边界用例；正在构建/运行，尚未作 GREEN 声明。
- 首次实现构建发现仓库 catch wrapper 禁止针对 DuckDB exception 使用 `REQUIRE_THROWS_AS`；已改为检查稳定消息，保留取消/内部错误/循环错误的区分，不改产品行为迎合测试。
- 当前构建/测试 exec session `81658`，日志 `build/s2_scheduler_build2.log` / `artifacts/s2/scheduler_first_run.log`；格式工具安装 session `53829`，日志 `build/s2_format_setup.log`。续做先核实这些句柄及实际结果。

### S2 调度切片实际运行

- 首版 `[cbo]` 34 用例/529 断言通过。格式工具已安装，仓库 formatter 针对本切片五个文件成功；本机缺少 typos，明确使用 `--skip-typos`，不声称通过拼写检查。
- 临时移除任务数量上限后，第 9 个边界用例真实失败；源码在 finally 中恢复，再构建真实修正，证明该测试能拦截缺失边界。日志 `artifacts/s2/scheduler_task_limit_red.log`。
- 新测试发现依赖遍历未计预算（实际 0，期望 1），日志 `artifacts/s2/dependency_budget_red.log`。修正为计入 DEPENDENCY 工作，验证未完成前不追加边；`SearchBudget::IsExhausted()` 保留耗尽状态，回调预算失败不能伪造已完成任务。
- 修正后 `[cbo]` 35 用例/536 断言通过，构建 session `88363` 退出 0。日志 `artifacts/s2/scheduler_green.log`，源码/二进制及默认回归状态见 `artifacts/s2/scheduler_verification.json`。
- 正在执行本切片完整默认回归；尚未宣称切片最终完成，也未完成整个 S2。后续为原生匹配、候选 sink、规则注册及原生规则适配。

### 所有权合同补强

- `SearchBudget` 与 `SearchScheduler` 的 copy/move 在类型特征上原先均可构造，四项静态断言实际 RED，日志 `artifacts/s2/ownership_red.log`。已明确删除 copy/move，防止复制工作额度、失效预算引用或回调捕获。
- 构建及 35 用例/536 断言 GREEN，formatter 检查通过（typos 未运行）。当前改动是编译期所有权约束；前一轮默认回归记录不冒充在该头文件版本之后执行。S2 完整集成后仍须最终回归。

## 暂停期间的函数命名调整

按用户要求对照本机 GPORCA 改名，遵循 DuckDB PascalCase，声明、实现、调用及当前接口文档同步；完整对照见 [命名约定](../reference/naming_conventions.md)。不改变搜索行为，不继续实现 registry/S3/S4。

已实现模块编译成功，定向 CBO 验证 48 个用例 / 599 个断言通过。7 个 registry RED 用例保留在原文件，仍缺实现头文件；专项测试通过临时副本验证已实现部分，不能作为完整 unittest 目标可构建的证明。

## 恢复推进：S2 registry

- 上次目标工作已产生匹配/候选及专项验证证据，分类为 progress；本次从真实 registry RED 继续，不重做已验收切片。
- 重新构建 `test_cbo_rules`，确认缺失 registry 头文件而失败；日志 `artifacts/s2/registry_resume_red.log`。
- 正在实现冻结注册表、只读规则上下文、预算覆盖的候选暂存、基于 Memo 版本的 FIFO 重触发。

### S2 注册、节点适配与标量准备切片

- Registry 首版实际通过 `[cbo]` 55 用例 / 638 断言（`registry_first_run.log`）；补充配置失效和重入检查后，两项真实 RED（`registry_edges_red.log`），修正后规则专项 23 用例 / 115 断言通过（`registry_green.log`）。外部合并后的重触发同样有运行断言。
- 冻结注册表的 copy/move 类型断言真实 RED（`registry_ownership_red.log`），已禁止这两种操作，防止活动搜索的规则引用失效。
- aggregate/order/limit 三项 traits 测试先因不支持节点而运行 RED（`traits_red.log`）。实现完整字段复制、hash/equality 和输入映射；SQL 对拍的 NULL 比较改用原生 `Value::NotDistinctFrom`，不是放宽结果断言。三用例 / 64 断言通过（`traits_sql_run.log`）。
- 原生标量准备测试先因缺失接口编译失败（`normalize_red.log`），同时修正测试的 Parser 构造参数。加入 owned input 上原生 ExpressionRewriter/ConstantOrNullSimplification，secure view 分析在改写前运行；继承原生全局/逐项开关。`normalize_first_run.log` 为 `[cbo]` 63 用例 / 736 断言通过，随后正在做所有权补强后的最终构建与默认回归。
- Ruling：完整绑定枚举成功之后才提交该规则任务暂存的候选，枚举或生成失败时不插入该批候选 — 避免回调修改遍历中的 Memo — 代价是暂存内存，生成与候选数均受共享预算约束。
- Ruling：现阶段使用全局 Memo 版本及规则启用集合失效，重新调度全部活动组 — 保证 late insertion、外部合并和开关变化正确 — 代价是额外可选工作；预算统一计费，后续可收紧依赖范围而不更改语义。

- 注册/traits/标量准备最终格式检查及 C++17 reldebug 构建成功；`registry_final_green.log` 为 63 用例 / 736 断言。完整默认回归 9347 passed、218 require skipped、19 partially skipped，131 秒，退出 0；二进制和本切片源码在运行期间未变化，见 `artifacts/s2/registry_verification.json`。没有剔除 registry 源码；标准 unittest 目标已恢复正常构建。
- 下一切片已启动：现有单侧聚合下推的 owned fragment 候选接口。`aggregate_service_red.log` 实际因缺少服务而编译失败；正在保留原生语义检查、仅拆开两个收益阈值。尚未提交 Memo 候选，不据此标记 S2 完成。

### 单侧聚合候选服务

- 新服务 `PartialAggregatePushdown::TryGenerateSingleSideCandidate` 只作用于独占 aggregate-over-join 片段，复用既有单侧 state export/combine/finalize 构造。旧 `VisitOperator` 继续应用原收益阈值；新服务跳过基数比率和 lower group 数量两个经验门，保留类型、NULL、外连接方向、异常等原生检查，并拒绝 volatile/副作用/相关或 positional 引用。
- 三个新用例先观察缺少服务的编译 RED，随后实际执行通过：3 用例 / 49 断言；包括新生成的聚合状态方案实际执行，重复维表键得到 60，全部 NULL 聚合保留 NULL。
- 格式化后 `[cbo]` 66 用例 / 785 断言通过。尝试将 Catch wildcard 与 `[cbo]` 合并未装载原生 SQL 文件，日志明确提示无匹配；不将这次结果视作原生聚合回归。
- 改用 `build/reldebug/test/unittest -f dev_docs/new_optimizer/acceptance/artifacts/s2/aggregate_native_tests.txt` 精确登记 12 个既有 SQL 文件：11 个测试完成、1 个因 tpcds 依赖跳过，2725 断言通过；另有两个既有 mode skip。证据 `aggregate_native_green.log`，没有放宽任何断言。
- 当前继续实现多节点候选的原子提交，测试 `cbo_candidate_plan.cpp` 已真实因缺少 header 编译 RED（`candidate_plan_red.log`）。它仍属于 S2 的提交机制，不代表聚合候选已接入 Memo 或整个 S2 已完成。

### 多节点候选提交切片

- `NativeCandidatePlan` 使用独立的 CandidateExpressionId；新表达式只能引用较早候选节点或稳定 GroupId，最后节点为根。拒绝未使用节点，避免提交与候选无关的副产物。
- `InsertEquivalentPlan` 在一个事务边界内插入全部新节点并合并根；取消、内部错误、列映射失败或 INSERT 工作预算中途耗尽，均恢复组/表达式数量、索引和版本，并使布局缓存失效。sink 仅在成功后记录来源与输出映射。
- 测试先因缺少候选计划头文件实际编译 RED，随后 4 个新用例覆盖多节点共存/去重、配额与非法映射回滚、无效 DAG、真实 DuckDB 取消和内部错误。格式化后标准 `[cbo]` 70 用例 / 821 断言通过（`candidate_plan_green.log`）。
- 当前仅已验证提交机制；聚合转换服务还未通过有界片段进入该机制，后续不得将两项独立通过等同于完整规则闭环。

- 本轮最新版本完整默认回归已通过：9354 passed、218 require skipped、19 partially skipped，164 秒，退出 0；源码/二进制未变化，`candidate_plan_verification.json` 为 passed。两份定向格式检查和 `git diff --check` 均通过。目标保持 active，下一步仍为聚合有界片段接入与 Join 多候选，不将当前切片当作 S2 或 S4 完成。

## 原生规则闭环与有界片段

- 前一个目标回合分类为 progress：已新增多节点候选及原生单侧服务并有默认回归；本回合继续连接这些真实接口，没有重做已完成切片。
- `NativeRuleFragment` 仅复制显式 MemoBinding 中的节点，保留边界组身份，拒绝 opaque Group 整树展开；别名映射沿稳定组 slot 元数据计算，不调用代表树物化来获取列布局。候选捕获时复用原 GET/DUMMY 叶子，校验边界未丢失/替换、版本未失效；受共享预算及节点/深度边界控制。
- 片段测试先因缺失 header 实际编译 RED；本轮别名/列置换、根映射、预算/节点限制和边界不变性已通过。新增根映射测试还先观察缺失元数据接口编译 RED（`fragment_root_mapping_red.log`）。
- 原生聚合注册后，真实运行先出现重复生成导致 20000 配额耗尽（`native_aggregate_repeat_red.log`）；新增依赖策略及完整绑定键解决。默认规则仍按 Memo 版本触发，声明 BINDING_EXPRESSIONS 的规则在成功提交后才记录生成键；含 opaque Group 的模式不允许该策略（`binding_dependency_api_red.log`）。
- `NativeCandidateEmitter` 现在支持暂存整个 NativeCandidatePlan，完整匹配之后使用原子 sink 提交。聚合原位置与下推形态共存，扫描节点仍为原来两个；选中下推表达式实际执行验证重复键与 NULL，关闭原生选项后零配额无生成。
- 新增 `QueryGraphManager::BuildForEnumeration`，复用原生关系抽取、谓词模型、CD-C、inner companion 和 hypergraph edge 构造，不调用旧 JoinOrderOptimizer/DP 选唯一胜者。枚举以原生连接适用性和 IsJoinOrderCandidate 为准，输出多个有显式列置换的原生方案。
- Join 测试先观察缺少图准备/注册接口的编译 RED（`join_rules_initial_red.log`）。随后三表查询保留多个合法顺序，逐个实际执行对照四行重复值结果；仅保留原始三个扫描，外连接边界及关闭选项不被重排；预算和取消独立断言。
- 最新 `[cbo]`：83 用例 / 1222 断言通过（`native_rules_final_green.log`）。正在运行这一版本的完整默认回归（`native_rules_verification.json` / `native_rules_default_regression.log`）；必须确认终态和源码/二进制身份后再作最终回归声明。
- Ruling：首条聚合规则采用完整的 aggregate→comparison join→两个 GET 模式，生成只发生于独占有界片段，规则后续可增加受控模式而不放宽原生合法性 — 代价是当前不会为含额外关系节点的形态生成该条备选，原方案仍保留。
- Ruling：Join 按最多 8 个 GET 的闭合 inner comparison region 做预算控制的全方案枚举；更大匹配在复制前拒绝，仍探索较小子区 — 控制组合内存/工作量且避免旧 DP 唯一胜者 — 代价是当前不会跨超过 8 个关系的整个区域重排，S4 能力范围和测量须如实记录。
- Ruling：新 Join 适配仅接受原生 CD-C 判定可拆分的纯 INNER 区域，拒绝 volatile/可抛错条件及非完整输出投影，保留原生外连接/冲突屏障 — 代价是部分合法但尚未适配的区域只有原结构，不以取消检查/语义限制换候选覆盖。
- S2 仍未关闭：还需完整查询级选择后抽取/SQL 语料驱动及规则组合验收。不能将上述单个子树执行对拍当成统一入口或 S4 已完成；随后仍需按计划实施 S3 和 S4。

### 聚合异常作用域修正

- 新回归实际证明了普通 `SUM(HUGEINT)` 的风险：原查询只看 Join 匹配的值 1；生成的下推方案先计算被丢弃 key 99 的 HUGEINT 最大值加 1，出现真实 OutOfRange 错误。证据 `aggregate_fallible_update_red.log`（原查询成功，候选错误）。
- 第一版只检查 bound function 的 error mode 仍不足：模拟上层输入已经证明 CANNOT_ERROR 的状态后，生成的更宽输入仍实际溢出；证据 `aggregate_scoped_proof_red.log`。不能把错误标志当成跨输入域的证明。
- 新生成服务现要求原始 AggregateFunction definition 与当前 bound function 均声明不报错，且除已绑定参数/返回类型外实现及属性与声明相符，拒绝携带上层统计特化。该检查仅位于新 owned-candidate 服务；普通安全 INTEGER SUM 的正例持续通过。
- Ruling：暂不移动原始声明可抛错或已特化的聚合，即使上层 bound flag 被证明为 CANNOT_ERROR — 变换后输入域必须重新证明，而不是复用上层范围/行数 — 代价是一些实际安全的类型暂时没有该下推候选，原方案仍可选择。
- 不等式和 NULL 安全等值的补充回归首次即通过：原生 GetJoinSideExpressions 已正确限制普通等值条件，因此未修改其语义检查。记录 `aggregate_predicate_existing_guards_green.log`，不声称此项观察过行为 RED。
- 复合谓词形成残余过滤的各 Join 备选已执行对拍（`native_rules_residual_green.log`）；没有丢失必须延后求值的条件。
- 当前最终专项 `native_rules_safety_green.log`：85 用例 / 1373 断言通过。本修正版本完整默认回归已通过：9369 passed、218 require skipped、19 partially skipped，164 秒，退出 0；`native_rules_safety_verification.json` 确认源码及二进制未变化，session `50268` 正常结束。

### 后续恢复要求

- 先确认安全修正默认回归的终态与源码/二进制未变化，必要时按同一句柄继续等待，不因观察超时重启。
- 下一工作包为 S2 整查询级规则组合和 SQL 语料驱动，之后才能关闭 S2，再依次实施 S3/S4。禁止只因子树执行对拍已通过便缩小阶段退出门。
- 可复用 `test/sqlite/SQLLogicTestRunner` 的 virtual LoadDatabase，在测试子类中给其 DB 注册测试用 pre-optimizer hook；这样 `rule_semantics.test` 可真正经新规则执行，不必添加临时产品 SQL 开关。
- 该驱动仍需选择后完整逻辑树抽取：每个子组固定选中的表达式、按稳定 slot 元数据重绑父引用、根输出映射正确；最后抽取为 mandatory 工作，不能因可选预算已经耗尽而失败或重置搜索额度。只能在搜索结束后做一次完整树抽取，不能逐绑定展开查询。
- 考虑为 canonical 组显式保存代表 expression ID，使默认/seed 访问不必为每个组枚举整个表达式表；当前私有 GetRepresentativeExpression 仍线性查表，扩大查询规模时要纳入实现和验证。

- 安全修正版本最终回归与格式均已通过；下一步从 S2 整查询抽取及 SQL 驱动继续，目标保持 active，未作阶段完成声明。

## 整查询抽取与真实 SQL 规则驱动

- 上一目标回合仅确认不再命名，分类 no progress；本回合从实际编译日志/进程状态核实无遗留编译，再接入新 SQL 驱动，没有重复命名任务。
- `Memo::GetRepresentativeExpressionId` 使用组内稳定代表 ID，避免每次默认选择遍历全部表达式；合并后的代表语义有测试。
- `NativeRuleFragment::ExtractLogicalPlan` 在搜索结束后建立固定绑定树，并按子组稳定 slot 重绑父引用；mandatory 计数与取消独立于可选额度，零预算/已耗尽额度仍可完成抽取，拒绝外组选择和选择期间 Memo 变化。
- 整查询包含聚合子查询、另一分支 Join 和外层 Join/Order，断言聚合及 Join 均实际选中备选并执行对照。根置换补充测试实际 RED，发现空 Filter projection map 会在后续原生优化阶段被清空。
- Ruling：根最终输出非恒等布局用显式 LogicalProjection，TableIndex 从当前 Binder 分配，抽取 API 增加 Binder 参数 — 根输出顺序属于查询语义，不能依赖原生可重建的 projection map — 代价是根处可能多一个原生可消除投影，不以私有表 ID 分配器规避绑定合同。
- `rule_semantics.test` 在原生路径先修正旧 lambda 语法和自连接行数期望（实际 6）；这些是语料缺陷，不是 CBO 行为 RED。新驱动通过 SQLLogicTestRunner 测试专用 pre hook 接入真实 Normalize/Memo/Explore/Extract，每次断言搜索完整结束，关闭两规则时断言零候选。
- 语料覆盖 NULL、重复行、嵌套 struct/list、collation、自连接、函数身份（abs/sign）、volatile、可抛错 cast、DISTINCT/FILTER、NULL 安全/不等式 Join、order/limit。新规则选择计数、列名/类型和相关引用不下推屏障均实际断言。相关屏障测试首次通过，未声称其行为 RED。
- 格式化后标准构建成功；`extraction_sql_green.log`：94 用例 / 1585 断言。完整默认回归 session `56753` 进行中，最终退出状态和身份由 `extraction_sql_verification.json` 记录。S2 尚不标记验收；S3/S4 未实施。

### S2 SQL 相关性证据

- 完整默认回归 `extraction_sql_verification.json` 为 passed，9378 passed、218 require skipped、19 partially skipped，158 秒，身份未变化。
- 新增相关标量子查询到 SQL 语料。原先以为 Planner 会保留不支持的 delim 节点，测试断言 skipped 增加实际失败（`correlation_corpus_green.log` 保留原始失败）；真实结果表明原生去相关化已产出当前支持的比较 Join/聚合。因此改为断言查询进入新驱动，保留五行 NULL/重复值对照。这是纠正测试对原生依赖的错误假设，未修改产品行为。
- 尚未覆盖的 delim 等节点仍在 Memo 前明确选择既有路径；不据该条 SQL 宣称完整相关算子支持。相关表达式不能跨输入域下推的直接测试已通过。

- 相关 SQL 最终专项：94 用例 / 1610 断言通过（`correlation_corpus_final_green.log`），明确断言该去相关化查询进入新驱动。最终默认回归 session `79350` 运行中；S2 各退出门逐项对应见 `s2_rules_search.md`。

## S2 退出与 S3 起点

- 最终默认回归 session `79350` 已退出 0，9378 passed、218 require skipped、19 partially skipped，162 秒；`s2_final_verification.json` 为 passed，受测源码/二进制未变化。当前没有运行中的构建/测试。
- 按原计划逐项审计并关闭 S2，各要求证据及有限模式边界见 `s2_rules_search.md`，不是以已做切片替换整阶段。专项 94 用例 / 1610 断言，格式检查通过。
- 下一工作包 S3.1：required/derived/satisfies/enforce，输出列/类型、顺序/NULL/collation、相关环境、重扫、local/global、hosts/workers。先真实 RED，再实现；统计/成本/搜索与 S4 尚未完成。

## S3 属性首切片

- 原实施方案 S2 全部退出门有逐项证据后才开始 S3；没有缩小阶段范围。属性接口先六测试编译 RED，随后实现得到 6/38 GREEN。
- 补充两个有实际含义的行为测试暴露 sort 能力继承和缺失 key 错误，真实 RED 日志已保留；修复构建 session `89277` 在运行，尚待验证。
- 机制命名沿用 OrderSpec/DistributionSpec/RewindabilitySpec 与 DuckDB PascalCase；不复制 GPORCA 产品源码，不重新进行已完成的命名整理。

- S3 属性切片：8 项属性测试已通过，显式 sort mark/restore 能力正例也通过；全 CBO 102 用例 / 1651 断言，定向格式检查和 `git diff --check` 通过。完整默认回归 session `34223` 正在运行，不提前标记 S3 通过。
- 统计后续定位已核实：`optimizer/relation_statistics/relation_statistics_helper.hpp` 与 `relation_statistics_extractor.hpp`；不要使用不存在的 join_order/relation_statistics 路径。原生 `ExtractOperatorStats` 依赖完整 child layouts，不能直接把无 children 的共享快照交给它。优先只读字段/源统计服务或独占局部副本，禁止 StatisticsPropagator 改共享快照、禁止逐候选展开整树。
- 版本后续定位：Catalog::GetCatalogVersion(context) 可 unknown，事务局部 Catalog 版本与 MetaTransaction.global_transaction_id/TransactionContext::GetActiveQuery 可区分上下文；仅 Catalog version 不能区分数据变化/参数重绑定。统计必须查询拥有且有明确源/可信度/版本；未知 NDV 不当零。此处为下一工作包的源代码定位，并非已实现服务。

### S3 属性首切片最终验证

- session `34223` 正常退出 0：9386 passed、218 require skipped、19 partially skipped，126 秒，源文件和二进制 hash 未变化；`artifacts/s3/properties_verification.json` 为 passed。
- CBO 专项 102 用例 / 1651 断言；定向格式检查和 `git diff --check` 通过（typos 未运行）。属性首切片完成，完整 S3.1 仍缺只读统计；S3.2 与 S4 尚未实施，目标保持 active。
- 后续直接从统计测试与服务开始，不重复命名/S2/属性首切片；完整阶段范围仍以原执行计划和接口合同为准。没有提交、推送或修改既有 zig-build。

## S3 查询级只读统计切片

- 上一目标回合分类 progress：S2 整阶段验收、属性切片实现及默认回归。当前回合从已验证恢复点继续统计，不重做属性或命名。
- 原生源 callback 在 owned 局部 GET 副本上调用，行数 callback 每次缓存 miss 一次；列 NULL/range/nested metadata 转为 query-owned shared const BaseStatistics。未知 rows/NDV 显式 optional，原生 RelationStats 提供保守 fallback，未知 NDV 不当零。
- 版本区分唯一查询 session、原生 transaction/query、parameter version 与 Memo version；Catalog 引用/版本仅在查询 lifetime 内检查，未知 Catalog version 不跨查询缓存。Memo 变化清缓存并刷新版本，query/transaction/catalog 变化明确报 stale。
- 原始子组统计通过稳定 slot mapping 和原始输出 bindings 重绑到 snapshot 的局部输入坐标；不调用 Memo.GetOutputBindings 的整树布局物化。返回 view 按值复制，原生 BaseStatistics 为只读共享所有权，不借用 Memo payload。
- Ruling：局部统计复用原生 RelationStatisticsHelper，owned 节点下仅用原生 LogicalEmptyResult 承载输入 schema/layout；只调用已审计的 node-local helper，不估算这些 carrier。聚合先移除 carrier，只从显式 child RelationStats 派生，关闭必须检查真实子树的 distinctness/union 细化 — 防止把假空子树当真实基数/唯一性证据，也避免逐候选整树展开 — 代价是当前部分结构统计细化缺失，后续可通过只读服务增加，不伪称现有全树估算器已完整接入。
- 原生 TableScanCardinality/Statistics 仍是 native estimate，不承诺精确 MVCC 行数或用这些估计证明语义等价；新服务不扫数据，不调用会修改共享树的 StatisticsPropagator。
- 真实证据：`statistics_initial_red.log` 缺头文件编译 RED；测试构造签名错误另行按当前 BoundTableFunction/cow_ptr API 修正，不当成产品行为 RED；`statistics_first_run.log` 投影 metadata 丢失真实失败；修复后4/29，`statistics_edges_red.log` callback 改 Memo 未报错真实失败；修复后8/47 (`statistics_edges_green.log`)。
- query hook 测试对实际不同参数 SQL 取 metadata，provider 在 query end 后报 stale；Catalog DDL 变化和原生内部 callback 错误独立传播首次即通过，未声称它们有行为 RED。新增作用域测试正在构建，句柄见恢复点。

- 统计作用域测试：未提交数据可见性与完整局部链首次通过；STRUCT inline width=0 真实 RED 后递归修正，增加 variable payload 未知标记（字段先缺失编译 RED）。当前全 CBO 113/1712 GREEN，格式检查通过。完整默认回归 session `7497` 待终态。
- 下一成本服务定位：现有 `optimizer/join_order/cost_model.hpp/.cpp` 只提供 Join work/output-row 和递归内存策略，不是全查询物理成本服务；`BuildProbeSideOptimizer::GetBuildSize(types, rows)` 可复用原生 build-size 估计。S3 必须显式记录 global/local rows、CPU/bytes、build/probe/group state/resources/child cost，不把旧 DP 的唯一赢家当作新上下文搜索。

### S3.1 属性/只读统计验收与下一步

- 统计切片完整默认回归 session `7497` 退出 0，9397 passed、218 require skipped、19 partially skipped，123 秒；`artifacts/s3/statistics_verification.json` 为 passed，source/binary hash 未变化。全 CBO 113 用例 / 1712 断言通过；格式检查通过，typos 未安装明确跳过。
- S3.1 属性/只读统计工作包已按执行计划核对：typed slots/order/NULL/collation/correlation/rewind/topology 与补齐；native readonly services；query-owned native metadata、unknown/expired/transaction/catalog/parameter/Memo 版本；远端补齐不可执行并仅框架 H>1 测试。S3 整阶段仍未验收。
- 下一步是 S3.2（原阶段范围保持不变）：先写 CostInput/CostEstimate 非负单调、global/local rows、width/CPU/bytes/build/probe/group state、memory/threads/child cost 测试；再实现按 required context 的最佳子计划、固定 child selection、配置/能力/统计/相关版本隔离、确定性 tie-break、失效、穷举/剪枝与 incumbent/预算/取消。当前没有 cost_model/search_engine 产品文件，不能认为这些已实现。
- S4 尚未实施，之后必须完成原生 implementation/factory、固定构造、统一入口、真实 SQL 与规划/执行/资源测量，并按原计划完成整体独立审查。不得以统计专项或人工排序替代最终目标。

## S3.2 成本基础切片

- 上一回合分类 progress：只读统计服务及默认回归验收。当前核对源码后从 S3.2 开始，未重复命名。
- Ruling：先完成 context search 消费的 CostInput/CostEstimate/NativeCostModel 原语及资源/下界测试，再实现 Any/ordered 与固定 child context 等搜索测试 — 搜索的可行性与剪枝必须基于明确的非负成本服务，便于区分模型错误和控制流错误 — 代价是尚无 context winner 的运行证据，本阶段全部搜索/穷举/incumbent 退出门仍保留，不标记 S3.2 完成。
- 成本采用非负相加的 relative work：CPU operation / candidate threads，加数据移动 bytes / 4096，再加已选 child cost；没有 pipeline overlap 或 GPDB/segments 系数。此单位未作 wall-time 校准，不能用其排序宣称执行更快。global/local rows 明确由 candidate 传入；topology 区分 hosts/workers，模型不自行按 hosts 除行数。
- 记录 scan/filter/projection/hash/nested-loop/aggregate/order/limit/materialize 的 CPU、读写、startup、子成本、build/probe、组状态和 memory；并发/能力/资源仍由后续原生实现注册保证。can_spill 是注册能力合同，非模型自动授予；fixed resident floor/child retained memory 不能被其抹掉。未知 rows 与 variable payload 保留标记；严格资源策略可拒绝未知状态估计。
- 默认 NumericLimits<double>::Maximum 的特殊 infinity 语义是首轮真正失败原因（`cost_first_green.log` 文件名虽含 green，实际 1 passed/6 failed，不能将其当 GREEN）。有限默认上限和饱和运算改用 std::numeric_limits<double>::max；输入 NaN/infinity/负数仍明确拒绝。
- 实际 RED：`cost_resident_red.log` 为 7 passed/2 failed（fixed floor 被 spill、nested-loop build rows=0）；`cost_state_red.log` 为 aggregate state 未登记错误；修正后 `cost_state_green.log` 11/73 GREEN。极端 ARRAY 宽度 `cost_statistics_width_red2.log` 为实际 isfinite=false；前一轮测试构造类型推导编译错误另有日志，未将 No tests ran 当通过。
- 补充 `cost_startup_red.log`：13 用例 / 95 断言中1失败，SORT startup 664.3856 而 total 764.7762，少了完成 child 和 data movement 的工作。修复 SORT/MATERIALIZE 完全阻塞、HASH_AGGREGATE 含输入 child 完成、JOIN 含 build child 完成；当前修复构建句柄见恢复点。

- 成本及 width 补强版本最终全 CBO 127 用例 / 1813 断言 GREEN；源码完整接 CMake，定向格式检查及 `git diff --check` 通过（typos 未安装明确跳过）。当前默认回归 session `53724`，尚待 `cost_verification.json` 终态，不提前关闭 S3.2。

### 下一上下文搜索实现约束（尚未实现）

- 继续使用原 S3.2/S4 范围；必须先加入同组 Any/ordered 胜者、固定 child request/selection、相关/统计/能力/资源版本隔离等测试。不能只交付 CostEstimate 排序器就声称完成搜索。
- SearchEngine 消费只读 Memo、query statistics/version、共享 SearchBudget、原生 implementation provider 和完整环境快照；source expression/ImplementationId/child context 都使用独立稳定强 ID。BestPlan 保存全部固定 child contexts/implementations、属性和成本，不在构造阶段重新选子节点。
- 用现有 SearchScheduler 的 OPTIMIZE/ENFORCE 任务与依赖唤醒处理父子上下文；mandatory seed/final extraction 独立计费，不被 optional scheduling 的零额度卡住；不能仅用一个根 task 包装未计费的递归枚举。节点/上下文/候选数和深度有界，中断与内部错误独立传播。
- seed/incumbent 在 optional search 前按明确合法 recipe 建立；mandatory seed/extraction 不重置可选预算。没有 feasible seed 时预算耗尽返回无计划状态，不能伪造回退成功。S3 只用明确标注的 framework feasible candidate；真正 executable native seed 由 S4 注册并运行验证。
- context key 使用 canonical group、规范化 stable slots 的 RequiredProperties（含 collation/NULL/顺序/相关性/重扫/分布）、统计/Memo/能力/config/resource/相关环境版本及 topology/resource 值；不能只按 hash 或关系集合共享结果。外部新增/合并/能力变化后全局失效可作为保守初版，提供测试，不静默复用旧 BestPlan。
- 候选/回调在当前版本下冻结；源/环境若在回调中变化，明确拒绝当前选择。实现 provider 只保存参数/recipe，不能提前实例化有具体 children 的 PhysicalOperator。
- 只用 NativeCostModel 的非负相加下界；严格大于 incumbent 才能剪枝，同成本仍比较确定性完整 ID/child signature。用人工手算的小空间与开/关剪枝对照证明最优解、未知统计、资源拒绝；另测 zero budget、有/无 incumbent、seed 不可行、真实取消/错误，之后才验收 S3。
- CostInput 的 repeated execution/correlation-request 以及成本环境隔离仍须在完整 context 集成中明确；当前 profile 是单次调用，不自动宣称 pipeline overlap/重放收益或毫秒预测。完成 S3 后继续全部 S4 factory/entry/SQL/资源与最终独立审查。

### 成本基础最终验证与恢复点

- session `53724` 已正常退出 0，9411 passed、218 require skipped、19 partially skipped，124 秒。`artifacts/s3/cost_verification.json` 为 passed，受测源码/二进制未变化；全 CBO 127 用例 / 1813 断言 GREEN。定向格式与 diff check 通过，typos 明确未运行。
- 成本基础切片已验证，S3.2 搜索尚未实施。下一回合直接开始 Any/ordered/context key/fixed children 等测试与 `search_engine.hpp/.cpp`，复用当前 CostInput/NativeCostModel、NativeStatisticsProvider、SearchBudget/Scheduler 和属性服务；不要重新做模型原语或命名整理。
- 不将本切片当作真正物理选择/可执行 incumbent/实际性能证据；S3 必须继续完成全部 context、失效、穷举/剪枝和预算/取消门，之后全部 S4。

## S3.2 上下文搜索与资源/属性组合

- 上一目标回合为progress（成本实现和默认回归）。本回合核对实际源码后新增search接口测试，`search_initial_red.log` 缺header真实编译RED，再实现scheduler依赖的context/candidate任务。
- key: canonical Group、经stable slots归一的RequiredProperties（typed columns、direction/NULL/collation、相关/重扫/分布）、StatisticsVersion、implementation version、topology、资源值及相关/config/capability/resource versions、executions。返回BestPlan固定全部child context/implementation/属性/成本，shared const图不借用mutable候选树。
- first GREEN 6/48（`search_first_run.log`）。真正资源/属性反例 `search_frontier_red.log`：最快child+parent超内存时错误NoPlan；前序child更强order能降低后续child要求但被丢弃时22而非6。
- Ruling：每个context除标量best外，保留相同derived properties下(cost,peak memory,unknown-memory flag,tie)的非支配前沿；不同derived properties不能仅因标量成本更高而丢弃。父候选按前序child properties确定后续request，预算计费遍历完整组合 — 单best缺乏资源/属性可组合最优子结构 — 代价是更多planning memory/work，受共享预算及context/selection/task上限约束；S3的小空间穷举证明必需。
- child callbacks只接收前序DerivedProperties，不能窥视implementation/cost以制造不受上述支配关系约束的隐藏偏好。ChildOptimizationRequest可覆盖子环境（含correlation/executions），否则继承父环境，完整环境入key。
- 代价剪枝仅在derived properties已知且同属性incumbent在cost/内存/unknown-memory上证明支配local下界时使用；严格cost更小才早剪，同成本仍比较完整稳定implementation/expression/child签名。resource local infeasibility是另一个明确拒绝，不伪装quota。
- 资源矩阵手工枚举3×2子方案，4个memory limits，pruning开/关对照；memory tie高内存但较小ID在能放下时保留，放不下时选低内存方案。`search_matrix_red.log` 中矩阵及tie首次通过，reentry回调隐藏内部拒绝真实失败。
- repeated executions先缺字段编译RED（`search_execution_scope_red.log`），model只放大local CPU/bytes/spill一次，不重复放大已选child costs或peak memory；rows仍为单次逻辑估计，次数显式记录。child不同correlation17、executions3与parent2固定区分，26项/226断言GREEN（`search_execution_green.log`）。这是顺序重复/不复用状态的框架估计，不宣称native replay性能。
- `search_edges_red.log`：预算0..32扫到batch为空且quota耗尽时误报internal；非法infinite profile次数被环境缩放clamp为有限值。修复为budget yield与缩放前positive-finite校验。当前修复构建句柄见恢复点；原生真实取消/错误、cycle、alias slot映射已有运行断言。

### S3 搜索退出补强证据

- `search_edges_green.log`：16项/487断言（quota0..32每边界、NoPlan vs budget、无效seed、cycle、alias slots、invalid profile）。
- `search_seed_lifecycle_red.log` 真正失败：先优化child后，其低成本高内存best使父registered seed消失。独立保留seed_plan后 `search_seed_green.log` cost/search31项599断言通过，CreateIncumbent不消耗optional quota。
- order enforcer实际成为winner、完整request/config/resource/topology值入key、深层稳定tie由高ID seed更新到低ID child均有补充；核心全CBO147/2328，默认回归9431 passed、218 require skipped、19 partially skipped，122秒，source/binary unchanged (`search_verification.json`)。
- 最后预算审计实际发现frontier比较仅记mandatory，20个前沿点572比较却只耗60 GEN。新指标/测试先缺API编译RED，`search_frontier_work_red.log` 为60>=572失败。已将optional前沿扫描和深层tie比较按共享GEN计费，预算耗尽不做半次frontier提交，保留已验证best；mandatory seed仍只计mandatory。
- 当前全CBO148/2345 GREEN，最终默认回归session87365运行中，终态由s3_final_verification.json记录。S3.2正式验收需此终态。

### S4 起点源码定位（只读，尚未实施）

- PhysicalPlanGenerator protected typed CreatePlan重载；private CreatePlanInternal是原算法dispatch，不能以其旧最终选择冒充固定builder。public Make/ArenaRef可供原生构造facade统一Arena；CreatePlan wrapper维护non_repeatable_operators；Plan/ResolveAndPlan/PlanInternal的校验与包装须保留。
- plan_projection/order/filter的机械包装与精确恒等消除需纳入recipe；plan_get无child分支含dependency callback、table filters/projections/native adaptive scan布局；table-in-out不在当前Memo trait范围。
- plan_comparison_join的PlanComparisonJoin约177行、HashJoin构造约244、NestedLoop约281；plan_aggregate CreatePlan约251、Ungrouped约284、HashAggregate约310；plan_limit约173起含percent、batch/streaming、limited-distinct选择。都需factoring固定构造，不得在builder重选。
- 先用失败测试建立S4 capability/child requirements/实际algorithm+方向/arena与固定children等证据，再实施physical_candidate/native_physical_plan_builder；随后统一入口和SQL/benchmark/资源/独立审查。旧执行计划不缩小。

## S3 验收 / S4.1 开始

- 上回合属于 progress；本回合从实际 s3_final_verification.json 确认 passed，session87365已终止，9432 passed、218 skipped、19 partially，122秒，源码/二进制 unchanged。全CBO148/2345，关闭S3退出门。
- S4.1先建立最终固定recipe builder测试：显式算法必须构造相应native operator，完整路径预检，统一generator生命周期；之后继续native provider/属性/成本与完整BestPlan集成，未缩小S4范围。

- Ruling：最终构造通过PhysicalPlanGenerator的selected_builder路由复用原生Plan/ResolveAndPlan/CreatePlan wrapper；scan/filter/projection/order固定服务沿用，join/aggregate/limit直接使用选中构造分支，缺失recipe拒绝，不回到CreatePlanInternal — 保留arena、引用解析、debug wrapper与repeatability，同时避免旧算法重选 — 代价是部分固定构造参数与旧factory并存，S4后续审计需核对两者生命周期与projection-map合同。
- builder_initial_red.log：缺native_physical_plan_builder.hpp真正编译RED；builder_first_build.log为首轮标准构建，句柄80264，尚待终态和运行测试。

### S4 固定构造切片专项GREEN与回归

- 标准构建80264已退出0，原始2项/7断言GREEN。加入真实执行对拍后，private names编译错误修为GetNames；EXECUTE包装/旧Optimizer强制data-source rebind导致同图身份断言失败，属于测试接入问题，不是产品修复。测试向原生prepared owner登记bound properties和固定graph，collector只观察同一Root；Binder销毁后3次执行验证状态reset，未修改产品prepared行为。
- `builder_layout_run.log`：6项/215断言GREEN，涵盖固定hash/nested算法/方向、join projection map恢复、scan依赖、path完整预检/非法hash拒绝/取消/debug wrapper与实际SQL nested/null/duplicate/aggregate/order/limit结果和names/types对拍。
- 格式修正后标准构建28996退出0。最终验证句柄5754，verify_builder.py依次格式/diff/全CBO/默认回归，source+binary identity；当前全CBO154用例/2560断言GREEN，默认回归运行中，终态见artifacts/s4/builder_verification.json。回归期间不修改受测源码/二进制。
- 下一步仍是S4 native physical_candidate/immutable recipes、properties/cost/child requests与BestPlan对接和CostBasedOptimizer入口；本切片显式recipe由测试输入，不能当作已完成native搜索或S4退出门。整体独立review仅在全部S4实现后执行。

### S4 固定构造最终验证与恢复点

- session5754已正常退出0；`artifacts/s4/builder_verification.json`为passed，154个CBO用例/2560断言；完整默认回归9438 passed、218 skipped、19 partially，121秒。格式/diff check通过，typos明确跳过，受测源码与binary unchanged。Ninja实际依赖记录包含新builder.cpp/.hpp和generator header，固定构造基础切片已验证。
- 新产品：`execution/native_physical_plan_builder.hpp`与`physical_plan/native_physical_plan_builder.cpp`，接标准CMake；PhysicalPlanGenerator增加selected_builder构造路由（默认路径保持原原生dispatch）。NativePhysicalPlanRecipe用最终logical path+NativePhysicalImplementation指定固定算法；全部路径/覆盖/类型/arity/能力先于物理分配预检。Plan可向调用方merge原生LogicalDependencyList。join/aggregate/serial-limit直接固定构造；scan/filter/projection/order调用原生确定构造服务。测试`cbo_physical_builder.cpp`单独standard target。
- 下一回合从S4原生候选提供器开始，不重复S3搜索/命名或当前builder：新增`cbo/physical_candidate.hpp/.cpp`，消费Memo snapshots及NativeStatisticsProvider/NativeCostModel，与SearchEngine的PhysicalCandidateProvider接口对齐，GetSeedCandidate在optional前产生真正合法native recipe；Immutable ImplementationId→recipe登记，child请求/derived/cost按真实native能力审计。没有选择前PhysicalOperator分配。
- 将BestPlan的每个固定child context递归转MemoBinding（注意child.group为expression原始raw group，而key.group为canonical，NativeRuleFragment::CopyNode会严格检查）；final extraction会插入root输出恢复projection，所以native路径recipe必须包含它。enforcer同组child不等同Memo表达式arity，需要独立装配LogicalOrder并追踪recipe，不可通过group-only selector丢掉child context。
- 之后继续CostBasedOptimizer(Binder&,ClientContext&)统一入口、受控native SQL/diagnostics、零预算/取消及original/pushdown aggregate+physical组合联合竞争、尺度/资源/时间记录、完整回归和最终整体独立review。S4完整范围见执行计划和s4_native_physical.md，当前不标记S4.1/S4完成。
- 工作区全部dirty/untracked CBO文件为持续目标成果，不能清理；不commit/push，不动zig-build。当前无运行中的build/regression句柄。

## S4 原生候选提供器与资源/属性边界

- 上一目标回合为progress：固定builder+全默认回归；本回合核对当前源码后从physical_candidate开始，没有重复命名/已有搜索实现。
- 新增`physical_candidate.hpp/.cpp`与`cbo_physical_candidates.cpp`，标准CMake均接入。NativePhysicalCandidateProvider(context,memo,statistics)实现PhysicalCandidateProvider：GetOutputColumns(group,budget)、GetRecipe(ImplementationId)、GetSeedCandidate/GetCandidates；GetVersion为Memo版本。
- NativePhysicalCandidateRecipe为immutable expression/NativePhysicalImplementation/enforced_order/memo_version；vector<unique_ptr<const recipe>>保留地址，IDs只增不复用（100000上限），hash bucket完整字段复核。GetRecipe检查native stats查询/事务/Catalog和Memo版本。候选不创建PhysicalOperator。
- 复用builder的纯IsSupported(op,implementation,child_count)能力门；支持scan/dummy/filter/proj、合法direct-column inner hash/NL、grouped hash/ungrouped aggregate、ORDER和serial limit。required/derived都是canonical slots，透传节点映射order；volatile/fallible表达式不推送新排序。native order由已绑定resolved keys保守导出前缀。单host SINGLE{0}，不宣称rewind/remote能力。
- 原生stats/cost全复用，native state-size callback仅metadata；blocking/buffer state保留memory estimate，can_spill=false，threads1是相对模型保守估价不改变实际native并行度。global/local显式单host相同行数，不按worker分摊。
- mandatory seed工作独立计费，optional provider枚举/映射/注册逐步GEN、只捕获自身quota sentinel；真实native异常/interrupt不转为无计划或fallback。相同group ordered请求可登记ORDER enforcer（Any child，recipe保存OrderSpec），当前enforcer仅空collation，显式SQL order仍native执行；全部collation最终补齐仍待后续验证。
- 真实RED：初始缺头编译、Hash(string) API错误；contract_red为unused available outer refs误拒绝和已排序seed多套sort两项失败；expiry_red为query/transaction结束GetRecipe未拒绝。修复后候选14/452 GREEN，涵盖1/32源rows选不同native算法、quota0..80、typed reorder、child slots/order、ID/版本、strict unknown memory/interrupt、grouped/ungrouped状态和32/128列线性登记工作。
- 接S4资源合同又发现S3成本未知rows=0边界：zero_memory_red为unknown memory错误feasible=true。现在memory_rows_unknown独立于估算数值；join build、aggregate output(groups)、sort/materialize inputs未知即使0也标记未知memory，严格policy拒绝；known empty仍可行。成本+候选29项/584断言GREEN，zero_memory_green.log。
- 最终标准构建1580退出0。当前最终验证session91723，verify_candidates.py捕获全部旧/新source与binary哈希，依次格式/diff/全CBO/默认回归，终态看artifacts/s4/candidates_verification.json。回归期间不修改受测源码/二进制。
- S4尚未完成：native候选虽然有固定合法recipe，但完整BestPlan→构造/执行桥接、CostBasedOptimizer统一入口、真实native SQL/联合竞争/诊断及测量/最终review均须继续，不以分开的provider和builder测试冒充统一入口闭环。

### 原生候选最终验证与下一恢复点

- session91723正常退出0；`artifacts/s4/candidates_verification.json`为passed：169个CBO用例/3037断言；默认回归9453 passed、218 skipped、19 partially，123秒；source+binary unchanged，format/diff通过，typos明确跳过。Ninja deps实际包含physical_candidate.cpp/.hpp、native builder header和cost_model.cpp。当前无live build/regression。
- 本切片已验证，不重复已有provider/成本/属性/命名实现。尚未标记S4.1/S4退出门完成，下一步直接补BestPlan→最终固定构造/逻辑诊断的桥接测试，然后统一入口与真正SQL对拍。
- 桥接必须保留完整BestPlan children（含相同group不同context/implementation），不能退化成group-only expression selector。可使用MemoBinding固定树，但原始raw child group必须匹配memo.GetChildGroups(expression)，而key.group是canonical；已有NativeRuleFragment::CopyNode严格检查并映射slots。共享BestPlan是blueprint，不应因此跨逻辑occurrence共享可变runtime物理算子；最终构造按选中边展开并维持节点/深度上限。
- root slot恢复可能由NativeRuleFragment额外插入projection；enforcer自身不是Memo expression arity，必须在抽取时按其固定OrderSpec包LogicalOrder，且使用canonical→raw→实际layout的slot映射。需要显式记录每个最终logical node对应固定implementation，再生成builder路径recipes；辅助projection需登记，不得借助旧factory重选。逻辑诊断使用同一抽取结果但不分配物理算子。
- 建议下一接口从NativeRuleFragment的最终抽取node回调/选择图映射入手，避免另抄一套绑定/输出恢复算法；这是待测试的实现选择，不是已完成能力。collation enforcer目前未登记非空collation，不能假装这部分已支持；完成S4时须精确实现/验证原生collation归一与成本。
- 新源码事实：NativeRuleAdapter::NormalizeInput目前仅secure-view分析与scalar rewrite/constant-or-null，不调用LowerMandatoryAggregateRewrites或pre/post optimizer hooks。CostBasedOptimizer受控入口必须核对实际Planner/Binder前置合同，保留mandatory lowering/hook顺序，不能将NormalizeInput名字当作已覆盖全部必要阶段，也不能在winner后再跑旧完整RBO。
- 之后仍需CostBasedOptimizer(Binder&,ClientContext&)直接返回PhysicalPlan、前置覆盖检查/不静默回退、真实可执行incumbent/零预算/取消、physical_selection.test及aggregate_alternatives.test、聚合原位置/下推与物理算法联合竞争、多规模/选择率/类型/names/layout/nested/null/reuse、规划/执行/候选/上下文/内存记录、完整回归和最终whole-branch独立review。不要缩小目标或提前完成。
- 当前dirty/untracked CBO成果全部保留；不commit/push，不动zig-build。

## S4 BestPlan固定抽取与构造桥接

- 上一目标回合为progress（provider+资源边界+全默认回归）；本回合核对源码后实现NativePlanSelection，没有重复命名、已有S3搜索或provider。
- 新`native_plan_selection.hpp/.cpp`，`NativePlanSelection::Extract(memo,raw_root,best,provider,budget,binder)`返回NativeSelectedPlan{logical,recipes}。递归验证BestPlan每条child，按边展开blueprint，不按Group重新选表达式，不共享可变runtime节点；raw child group与源expression严格一致。全部mandatory work、query/provider/source版本验证、active-cycle/depth1000/node100000上限。
- Ruling：在NativeRuleFragment最终MemoBinding抽取增加ExtractNodeCallback，child映射后允许包装布局不变的LogicalOrder，绑定/类型（含collation）守卫；不另抄已有CopyNode输出恢复算法 — 保留原生成熟slot/ColumnBinding逻辑，确保每条BestPlan context固定 — 代价是最终抽取API增加可信callback，类型/布局不可改变，有显式非法修改测试。
- enforcer不伪装成Memo原节点：Bind跳过其额外arity但Index为对应MemoBinding保留完整选中链；Attach按内到外包固定LogicalOrder，key使用canonical→raw→实际layout映射，记录每个最终logical node的implementation。root自动恢复projection也登记。Collect DFS产出NativePhysicalPlanRecipe的完整路径；Extract本身没有PhysicalOperator分配，可用于同winner的逻辑诊断。
- 真实RED：selection_initial_red缺header编译；selection_provider_red中不同provider的本地相同ID被接受（2 passed/1 failed）。原GetVersion仅Memo版本不足隔离实现命名空间，现改为实例独立opaque代次，Memo变化mint新代次；recipe.memo_version仍真实Memo版本，相关identity测试相应保存两个不同版本字段。新增GetStatisticsVersion供抽取校验，不等于重新选方案。provider+selection17/471 GREEN。
- selection_execution_run为7/161 GREEN，含搜索1/32行实际Hash/NL winner、zero quota enforcer、typed alias/root恢复、未构造诊断不调用dependency callback（最终构造时真实错误传播）、malformed/stale/cancel与Memo/Binder销毁后的执行。
- selection_child_enforcer_run为7/229 GREEN：复制LIST列使父projection更宽，实际搜索选中child sort enforcer，最终native图保留固定child context；4条SQL×3次同图执行，包含nested/NULL/duplicate/filter/aggregate/order/limit/names/types/layout。零预算根sort仍单独覆盖；追加次排序键避免未指定tie顺序。追加非法callback修改types测试，Memo保持不变后正常抽取仍成功。
- 最终标准构建35151退出0。selection_verification.json为passed，session74142正常退出0：177个CBO/3270断言，完整默认9461 passed、218 skipped、19 partially，122秒；code/binary unchanged，format/diff通过，typos明确跳过。

### 下一恢复点：统一入口和联合搜索

- 当前无live build/regression。新增文件与全部CBO dirty/untracked工作保留；不commit/push，不动zig-build。下一步不要再实现一次NativePlanSelection/provider/builder；直接做CostBasedOptimizer入口与真实受控SQL。
- 必须新增`CostBasedOptimizer(Binder&,ClientContext&)::Optimize(unique_ptr<LogicalOperator>)->unique_ptr<PhysicalPlan>`，主流程先注册真正合法native seed，再NativeRuleSearch.Explore与SearchEngine联合搜索，最后NativePlanSelection::Extract+固定builder。Memo变更会使stats/provider epoch失效，需mandatory重建seed而不能复用旧BestPlan token或重置optional预算；zero quota已有真实graph执行证据，要带到统一入口。
- 明确支持域检查必须在进入新路径前选择旧入口或报告；禁止内部异常后默默fallback。preserve native metadata names/types/parameters/StatementProperties由现有Planner/PreparedStatementData负责。
- 本回合新增源码定位：Planner::Optimize在planner.cpp52起，负责RequireOptimizer、enable/debug disable policy、LowerMandatoryAggregateRewrites或旧Optimizer::Optimize、DEBUG Verify和RenderSQLExplain。ClientContext::CreatePreparedStatementInternal在client_context.cpp约363先logical_planner.Optimize，之后复制properties/names/types/value_map，再约379 PhysicalPlanGenerator.Plan；接入不能先跑完整旧RBO再声称新CBO入口。
- Optimizer::Optimize在optimizer.cpp603先mandatory aggregate lowering；619 pre_optimize_function；629 RunBuiltInOptimizers；631 optimize_function后hook；640 VerifyPlan。NativeRuleAdapter.NormalizeInput只secure-view+scalar，不覆盖mandatory lowering或这些hooks。统一入口需按原接口合同审计hook/disable/EXPLAIN/prepare边界，不能在winner后再跑旧RBO，未覆盖能力在进入前明确选择已有入口。
- 受控开发开关候选定位（仅只读尚未实施/裁定）：src/common/settings.json，scripts/generate_settings.py更新header/scopes/src并调用formatter。不要手改generated settings；如新增setting需检查生成器实际改动范围，手动定向formatter可显式skip缺失typos。当前没有新setting或主流程代码改动。
- 实际SQL链路目前通过测试prepared owner登记图实现，不是产品统一入口；仍欠physical_selection.test、aggregate_alternatives.test、原位置/下推agg+物理算法联合竞争、全部原S4退出门的资源/规划执行时间/候选上下文记录、阶段全回归与最终whole-branch fresh reviewer（仅S4全部完成后一次）。collation enforcer非空collation尚未登记，仍必须精确实现/验证，不缩小原scope或提前完成。

## S4 CostBasedOptimizer API和真正联合搜索

- 上一目标回合为progress（BestPlan桥接与全默认回归），本回合核对后新增cost_based_optimizer.hpp/.cpp与cbo_optimizer.cpp，全部标准CMake接入。未重复命名或重做已有provider/selector/builder。
- 核心接口CostBasedOptimizer(Binder&,ClientContext&)::Optimize(unique_ptr<LogicalOperator>)->unique_ptr<PhysicalPlan>，另有带options ctor和OptimizeLogicalForInspection；GetInfo返回本次结果/计费/选择/时间数据。class不可复制（保存自身validator/query refs）；方法重入检测覆盖选择与final native build，callback吞掉重入错误仍令外层失败。
- SelectPlan：CanOptimize纯能力前检→native LowerMandatoryAggregateRewrites→ClearDependencies→按enable/debug policy执行NativeRuleAdapter.NormalizeInput→native VerifyPlan→复检支持域→Memo/NativeStatisticsProvider/NativePhysicalCandidateProvider/SearchEngine→mandatory CreateIncumbent→NativeRuleSearch.Explore→同一SearchEngine Optimize（Memo变更触发原实现失效/mandatory新seed）→NativePlanSelection.Extract→native LogicalPlanVerifier。返回owned artifact后局部Memo/provider/SearchEngine已销毁，Optimize再进行唯一native builder实例化。
- 全程只有一个查询SearchBudget；normalization/seed/metadata/extraction计mandatory，不重置optional。实际没有incumbent时保留BudgetWithoutPlan vs NoFeasiblePlan不同结果并抛明确错误，不用旧RBO或PhysicalPlanGenerator普通dispatch救场。
- 新NativeRulePolicy{enabled,disabled} optional快照参数接入NativeRuleSearch，default不传保留旧调用行为。Core捕获enable/debug disable、disabled optimizer set、buffer manager max memory、scheduler threads，并校验变化；native资源上限clamp options资源。logical rules关闭不禁用原生physical cost候选竞争。
- Ruling：当前上下文若有已注册optimizer pre/post callback，CanOptimize=false，直接API报告unsupported；客户端后续必须前置选旧入口保留原hook时序，不能把hook挪到不符合合同的阶段或在winner后跑旧RBO — 未登记的callback输出可产生本有限闭环不支持的节点，不能假造覆盖 — 代价是这些上下文当前不走新API；本裁定不关闭原S4 hook/主入口边界退出门，整体audit仍需逐项核对。
- info定义：had_incumbent/incumbent_cost、search_finished/outcome/physical_built、实际改变Memo的logical/aggregate/join提交数及选中alternative、groups/expressions/final-epoch contexts（另initial contexts）、pruned/explicit optional+mandatory work、relative selected cost、implementation类别、core planning/native build ms。不是实际执行时间或精确峰值内存，后续仍须测量。
- 真实RED：optimizer_initial_red为缺header编译；API四项32断言首次GREEN，10,000 fact rows的聚合原位置/下推与physical候选联合搜索，实际selected_aggregate_alternatives>0且relative cost低于initial incumbent。
- 进一步native key profile测试optimizer_key_profile_red真正失败：1/32输入只按左侧算key work得2.0而非33。修为每个direct-column condition分别计左右输入，交换输入不再由单侧计费错误偏向大build。没有改变CostModel单位或宣称执行更快。
- optimizer_execution_run候选+API24项669断言GREEN；optimizer_boundaries_green为API11项218断言，覆盖zero/full quota原始/下推agg执行+names/types/null/duplicate dim key/3次同graph reuse（Memo/Binder/search会话先销毁）、逻辑诊断无factory callback、native final error/cancel、不支持window/hook前检、native hook旧路径仍一次执行、policy冻结和关闭逻辑规则仍物理竞争、metadata配置改变拒绝。
- 标准最终构建58934退出0。optimizer_verification.json为passed，session33501退出0：189个CBO/3495断言；完整默认9473 passed、218 skipped、19 partially，123秒；source+binary unchanged，format/diff通过，typos明确跳过。当前无live build/regression。

### 下一恢复点：客户端开发开关、PREPARE/EXPLAIN和受控SQL

- 不再重建Core API/selector/provider/builder；统一API已能联合规则与physical搜索并返回完整native PhysicalPlan，但目前测试仍直接登记到native prepared owner执行。src/main/client_context.cpp、Planner主调用和settings尚未改动；不能说开发开关、SQL主入口或完整S4已完成。
- 下一步按原合同实现受控主入口：ClientContext::CreatePreparedStatementInternal在约363先调用logical_planner.Optimize（完整旧RBO），再379 PhysicalPlanGenerator.Plan。新路径必须在旧RBO之前根据能力和开发开关选择，不能先旧优化再CBO；保持外层properties/names/types/value_map原生元数据流。
- Planner::Optimize保留mandatory lowering/disable policy、native hooks/DEBUG verification和RenderSQLExplain角色；新Core已完成mandatory prefix，不能再对同树运行旧Optimizer::Optimize。registered optimizer hooks当前能力前检拒绝，后续主路径可前置选择旧路径保留时序，整体S4 audit仍须核对具体合同，不得在内部失败后catch-fallback。
- 必须完整处理SQL PREPARE内inner planner/arena（plan_prepare.cpp）、EXECUTE复用或重绑定（Planner::CreateExecutePlan）、ExtractPlan的positional ref返回合同、EXPLAIN logical/physical/SQL/ANALYZE与不执行候选的同winner诊断。不要因普通SELECT接入就提前关闭这些门。原生prepare data-source always_require_rebind由旧Optimizer在PREPARE wrapper设置，接入时须保留该语义；当前测试用raw bound properties仅为固定图reuse验证，不是产品prepared策略实现。
- settings.json生成入口已定位：src/common/settings.json + scripts/generate_settings.py，生成settings.hpp、src/main/settings/autogenerated_settings.cpp和src/main/config.cpp。下一阶段新增debug开关/预算setting前先审计generator formatter范围，避免手改generated代码/无关文件；本轮没有setting更改。
- 后续仍需physical_selection.test/aggregate_alternatives.test通过真正受控SQL入口、多尺度/选择率/参数/类型/nested/null/reuse对拍、collation enforcer完整支持、真实规划/执行/候选/上下文/内存指标、格式/依赖/阶段全回归与最后一次whole-branch fresh reviewer。S4完整目标不缩小，不标complete。
- 保留全部dirty/untracked CBO成果，不commit/push，不动zig-build。

## S4 真实客户端开发入口

- 上一目标回合为progress（统一API+真实joint search+全默认回归）。本回合核对原生边界后添加真实客户端路由，没有重做Core或命名。
- 新debug_enable_cbo默认false、debug_cbo_budget默认300000（本地设置），通过src/common/settings.json及FORMAT_PYTHON=.cache/prepare-venv/bin/python python3 scripts/generate_settings.py生成。generator本身已支持skip-typos，仅格式化3个生成文件；git实际只改JSON/settings.hpp/config.cpp（generic autogenerated body无语义差异）。
- ClientContext.CreatePreparedStatementInternal在原logical_planner.Optimize前ShouldOptimize；eligible直接Core.Optimize，else旧入口，没有内部catch/fallback。ShouldOptimize要求开关、enable_optimizer且非debug_disable，输入/已注册optimizer callbacks能力前检。ExtractPlan同样走Core inspection再原native verifier/types/positional resolver。metadata names/types/value_map/properties保留原流程。
- Core新增SelectStatement处理native EXPLAIN/可缓存PREPARE包装，底层query仍只一次SelectPlan。EXPLAIN physical/all/analyze native typed factory保留固定子图；EXPLAIN SQL和optimized_only（非single-plan格式）直接生成原生LogicalColumnDataGet结果，不构造查询PhysicalOperator。LogicalExplain.CreateResult为共享native结果包装，CreateSQLResult复用；原生plain physical factory读取选定logical_opt快照，保留显示/SQL名字/allow_unsupported等native字段。
- PREPARE策略Ruling：仅可缓存/全绑定/无data-source rebind的子图走固定CBO inner arena；data-source PREPARE命令在入口前选既有路径以保留原read_databases+ContainsDataSource强制重绑定策略（其本就不构造query物理图），EXECUTE重绑定的fresh tree再CBO；已有可复用图的早返回保持原行为 — 避免篡改native准备/缓存契约 — 后续完整audit仍核对边界，不把此裁定作为删减原S4范围。Optimizer.ContainsDataSource共享提取仅替代原static同体函数，判定未改变。
- NativePhysicalImplementation新增EXPLAIN/PREPARE/COLUMN_DATA_SCAN仅final包装，provider不登记为Memo query实现。plan_prepare inner generator继承同selected_builder，独立PhysicalPlan/Arena并在selected时Root.Verify；legacy default不新增Verify行为。不会在inner planner重选已选算法。
- 真实RED：client_initial_red四项设置未知；设置+入口后3项通过1项EXPLAIN名称断言失败，实际text显示Nested Loop Join非枚举大写，修测试。观察到~0 rows后新增cardinality断言真正RED；NativeRecipe新增idx_t estimated_cardinality，Attach在owned nodes/enforcer/root helper保留selected估计（不改Memo、不把double不安全cast成idx_t），现在显示/构造都不遗失子图估算。
- client_extended_run：7项69断言GREEN，实际client NL与零预算Hash、same winner explain physical/SQL/analyze、cached prepare+参数更新、data-source rebind、ExtractPlan、unsupported window、native agg下推执行（>=2 hash groups）、optimizer hook前置旧路仍一次执行。
- post_bind dependency故障注入证明logical explain/SQL/ExtractPlan均0次query factory；physical explain原错误传播且1次调用，无隐式重试旧入口。
- 新真实SQL文件physical_selection.test及aggregate_alternatives.test通过开发setting运行。前者独立35断言GREEN；后者初始期望count漏算NULL payload可匹配行1101，实际1102已按数据修期望（不是产品修复）。覆盖主入口多算子、nested/NULL/duplicates、equal/range join、zero/full budget、prepare参数和数据更新、agg选择。
- Header settings变更首轮122 native/test units构建56177退出0；后续格式最终构建51878退出0。当前最终验证session21077，client_verification.json依次format/diff/全CBO/默认回归，source/binary identity。已见198 CBO/3650断言GREEN，默认回归运行中。期间不改code/test/binary。
- 下一步先等同句柄终态，不重启；然后build CLI target duckdb用于真正命令行开发setting验证。完整S4仍欠nonempty collation enforcer、更多格式/参数/边界/作用域审计、真实规划/执行/内存/候选context指标与整体fresh reviewer。原scope保持，不标complete。

### 客户端切片终态与本轮推进

- 上一目标回合仅确认不重复命名，为no progress；本回合重新核验session21077退出0以及client_verification.json的来源/二进制未变记录：198 CBO/3650断言，完整默认9482 passed/218 skipped（19 partially），122秒。
- CLI target duckdb标准构建session44042退出0；真实client_cli_smoke.log中完整预算单行表join选择Nested Loop Join、零预算Hash Join，sum(range(1000))=499500。range table function的未知统计不能与已知单行表的成本选择混为同一断言。
- 继续collation enforcer执行缺口。新增真实native对拍测试nocase/noaccent/组合排序、NULL/重复值、零预算及搜索对象销毁后三次执行；collation_red.log因nocase请求无法建立incumbent真正RED。provider及最终抽取将复用ExpressionBinder::PushCollation；不改命名，不扩大到分布式能力，不标S4完成。

- collation最终构建session72438退出0；collation_verification.json为passed，session49092退出0：199 CBO/3753断言、完整默认9483 passed/218 skipped（19 partially），123秒；format/diff通过，source/binary unchanged。编译器依赖审计14/14通过。
- 新measure_native.cpp外部测量程序链接当前共享库，不修改产品/测试入口；6独立进程（1000/10000/1000000行×预算0/300000），每组100次固定图执行并对拍。native_measurements.json记录Core规划/构造/候选/context/成本/执行/RSS/缓冲区。prepared释放后全部buffer回基线；RSS保留增长如实记录，不宣称精确独占峰值。
- 实测full选中下推模型成本更低但执行更慢（百万行中位5.625 vs 3.404ms），不将模型下降当作真实性能收益，不切默认开关；标定属于S6。
- client_boundaries.sql/log退出0覆盖额外EXPLAIN格式、参数类型变化、schema ALTER引发prepared新输出布局及disable gates；错误FORMAT SQL脚本保留first.log，修为原生EXPLAIN(SQL)。
- Ruling: TopN阶段按implementation_plan§8显式归S5、design最小范围order/limit为准；physical_capabilities对应标签澄清 — 清单通用标签不应扩大具体施工阶段 — 成本是当前不提供完整TopN竞争，不宣称覆盖。
- 审查前退出门逐项表已写S4验收；当前只剩最终fresh whole-branch审查及其重要问题修复/回归。保持目标active，不commit/push、不动zig-build、不重做命名。

- fresh whole-branch reviewer s4_final_review已启动，基线27798ef..当前工作树75个产品/测试文件，read-only；review_current_code.diff含dirty/untracked实际代码。审查途中已复现Important：duckdb_settings()的TableFunctionData不可复制，但结构gate放行后在snapshot报内部错。等待最终发现列表，之后单次fix pass，不提前complete。
- 为冻结资源设置，测量程序明确memory_limit=1GB、threads=1后由run_native_measurements.py重跑6×100次，session93143退出0。native_measurements.json现保存平台/逻辑CPU数及源码/库hash；百万行full中位5.865ms、zero3.471ms，释放后buffer全回基线。最新RSS末20次增长44–2168KiB，不宣称无进程内存保留。

## S4最终独立审查与单次修复阶段

- reviewer s4_final_review完成whole-branch read-only审查，75文件hash匹配，无Critical，4 Important；报告artifacts/s4/final_review.md。按实际影响均接受，不做第二轮重复审查；全部修复走TDD并完整回归。
- 4项均已真实RED：review_client_red.log 9项/2失败（duckdb_settings bind data复制、mandatory aggregate DAG边界）；review_ordering_red.log INTERVAL实际顺序错误；review_limit_red.log warning-as-error语句意外成功。另probe_enforcer_red.log为独立编译/执行链路确认INTERVAL错误。
- 修复实施：FunctionData.SupportsCopy显式能力，TableFunctionData默认false，TableScanBindData登记true，Core入口拒绝不具能力的扫描；不catch复制错误、不修改旧入口行为。原生mandatory aggregate callbacks（非state export）在进入前按未登记能力处理，保留旧入口正确lowering，S4基本SUM等聚合变换保持支持。
- 排序recipe将存放原生PushCollation对实际类型生成的不可变规范键（含默认/声明collation和INTERVAL等类型），最终只复制并映射ColumnBinding，不重新绑定；函数成本一致计入，provider/Core冻结default_collation。
- native OFFSET order warning提取为ValidateLimitOffsetOrder供旧planner和fixed builder复用，不重新选择LIMIT算法。
- 首次构建76758因自查发现新warning helper调用放在child声明之前，主动SIGINT Ninja并核验退出2后调整顺序；不是观察超时重启。格式后标准构建session60872正在运行（FunctionData虚接口改动触发394项），期间不修改受测源/测试/二进制。
- Final: Ruling: reviewer置于S5的完整operator/extension/table-function覆盖本轮不扩张，但入口放行的不支持数据由已接受发现2/3修复 — 符合finite S4与前置能力合同 — 成本是实验开关仍需前置旧路由，不能作为默认替换。
- Final: Ruling: 完整TopN及扩展spill/parallel recipes仍属S5/S6，S4保留已登记ORDER+LIMIT及H1保守实现 — binding实施方案明确阶段 — 成本是不宣称这些未登记算法已参与竞争。
- Final: Ruling: 记录的下推计划变慢不在本轮重新标定系数或默认开启；性能校准/默认切换归S6 — S4门是正确可执行闭环及真实指标 — 成本是当前模型可能选到较慢可行方案。
- Final: Ruling: 无实际多机runtime，本轮只登记H1，H>1保持不可执行/框架测试 — 遵循原生能力合同 — 成本是本阶段不提供分布式执行。

- 本目标回合核验60872仍live后持续等待同handle，最终构建394/394、退出0。针对性GREEN：review_client_green9项/80断言（两项入口修复）；review_ordering_green1项/136断言（INTERVAL、声明collation VARCHAR、默认collation嵌套VARCHAR[]、TIMETZ、BIT）；review_limit_green真实SQL1项/40断言（含预期warning-as-error）。
- 已启动完整verify_review.py，session40897当前live，source/test/binary冻结。当前CBO202项/3905断言GREEN；warnings_as_errors配置下3份真实CBO SQL文件/170断言GREEN。新编译器依赖审计17/17 passed，新增FunctionData、TableScanBindData与plan_limit检查。

### 修复阶段的完整回归失败与ABI纠正

- review_verification.json为failed（保留不覆盖）：CBO202/3905、warnings SQL3/170通过，但完整默认9488 passed、5 failed、211 skipped，120秒，5段错误。不是验收通过，不将单项GREEN冒充全门通过。
- 独立grammar和ART单测通过，但按失败批次复现时在quack_peeling（LOAD既有loadable_extension_demo后）SIGSEGV，review_abi_red_batch.log返回-11；证据指向新增FunctionData虚方法改变既有扩展vtable布局，而非CBO默认开关行为。
- 删除FunctionData/TableFunctionData的SupportsCopy虚方法与TableScanBindData override，function.hpp恢复与HEAD完全一致（git diff --exit-code为0）。复制能力改为TableScanFunction.SupportsBindDataCopy(BaseTableFunction const&)非虚静态服务，按两个原生回调身份登记独立可复制的TableScanBindData；CBO gate只接受已登记数据或无bind data扫描，未知表函数在入口前旧路由。无新class字段/虚槽、无Copy异常catch。
- review_abi_build.log，session27340为当前live标准重建；公共头时间戳回退触发重建，源/测试/二进制在构建与后续回归期间冻结。旧失败证据保留，新验证将记录review_final_verification.json/review_fixed_*.log。

## S4最终收口（2026-12-05）

- 本目标回合为progress：对完整默认暴露的ABI崩溃定位、撤回虚方法并改为静态原生能力登记，构建27340退出0；原失败批次42069退出0（9 passed/139断言、1缺LOCAL_EXTENSION_REPO跳过）。未改扩展pin/未重建扩展掩盖错误。
- 最终verify_review session71246退出0：review_final_verification.json为passed，CBO202/3905、warnings SQL3/170、完整默认9486 passed/218 skipped（19 partially），126秒；format/diff通过，全部变更产品/测试源及unit hash一致。compiler依赖18/18、ABI header范围审计通过。
- Final: fixed native key normalization — review_ordering_red INTERVAL逆序→202集合中的normalized type ordering覆盖5类实际执行；同一图三次复用，独立probe RED→GREEN，default collation改变旧recipe拒绝；whole suite9486passed。
- Final: fixed unsafe scan admission — review_client_red duckdb_settings复制报错→当前实际SQL成功；原生callback身份登记可复制TableScanBindData，无Copy catch/无新vtable槽；whole suite9486passed。
- Final: fixed mandatory aggregate admission — review_client_red approx_count_distinct/histogram后置CTE能力错→前置旧路由且结果3与{1=1,2=1,3=1}正确；whole suite9486passed。
- Final: fixed OFFSET warning contract — review_limit_red预期error却成功→physical SQL statement error匹配原生warning；warnings config3/170passed，CLI预期exit1；whole suite9486passed。
- CLI79791退出0；最终CLI普通预算NL/zeroHash、参数/EXPLAIN/schema变化、两个原入口失败复现全部通过。最终测量70937退出0，6进程×100次固定图执行/结果对拍/释放后buffer基线全通过；当前库hash匹配，最新百万行full5.716ms vs zero3.459ms，不宣称加速。
- S4验收逐项证据、审查及修复已记录，execution_plan的最后退出门已关闭。README/design/interface/implementation阶段状态同步。S5–S7未实施，默认debug_enable_cbo=false；保持cbo_20261204及全部dirty/untracked工作，不commit/push/清理zig-build或证据。

- 最终completion audit为passed：artifacts/s4/s1_s4_completion_audit.json，14项要求映射、78个变更产品/测试文件全部纳入最终hash，命名交付物齐全，S1–S4无未关闭必需项；最终源码/测试二进制/测量库hash一致。目标工具已返回complete；保留当前分支/工作区/证据。后续S5–S7未开始。
