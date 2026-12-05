# S4 原生物理计划验收（已完成）

2026-12-05，`cbo_20261204`在当前Linux工作树完成有限范围S4验收：原生绑定树经联合搜索直接输出原生PhysicalPlan，真实客户端开发入口默认关闭；S5完整覆盖、S6时间成本校准/默认切换、真实多机运行时不属于此次完成范围。

最终证据为`artifacts/s4/review_final_verification.json`：202个CBO用例/3905断言、warnings_as_errors配置下3份SQL/170断言、完整默认9486 passed/218 skipped（19 partially），126秒，format/diff通过，source/binary unchanged。原失败版本`review_verification.json`保留，不能作为最终通过记录。18项编译器依赖与ABI范围审计通过；CLI和6组×100次最终库实测通过。4项独立审查Important已逐项RED→GREEN修复，无Critical、无延期Minor。

下文保存按施工顺序形成的历史切片及其当时边界；当前阶段结论以本文最终验收记录为准。

## 固定构造基础

`NativePhysicalPlanBuilder` 消费独占原生逻辑树及按路径固定的 implementation recipe。完整图先检查路径、唯一性、覆盖、节点类型/arity和算法能力；之后才由一个 `PhysicalPlanGenerator` 完成引用解析与物理分配。缺失映射报错，不落回旧算法选择。所有算子归属一个原生 `PhysicalPlan`/Arena。

- scan（仅无 child 的原生 GET）、dummy/filter/projection/order复用固定原生构造服务；scan保留原生依赖与filter/projection布局处理。scan是原生策略，未宣称静态指定ART/index分支；搜索侧全部分支属性/成本仍待后续登记。
- inner join登记直接column comparisons；hash要求equality，nested-loop要求原生IsSupported。固定左右输入，nested-loop按原生Extract/RestorePrunedJoinProjection恢复裁剪输出；不检查旧join算法阈值。
- grouped hash及ungrouped aggregate复用原生ExtractAggregateExpressions，保留sorted aggregate绑定/辅助projection和state ownership；不改选perfect/partitioned实现。hash group validity采用保守CAN_HAVE_NULL_VALUES。
- LIMIT选择serial streaming，拒绝percentage；不调用旧limited-distinct/batch/streaming策略选择。ORDER使用原生固定构造。其完整属性/成本与插入顺序能力须在native provider登记后共同验收。
- 保留原生root Verify、debug vector wrapper与CreatePlan wrapper的repeatability记录；构造期引用只在builder/generator中存在，返回物理图不借用Binder/Memo。

## 当前运行证据

`artifacts/s4/builder_initial_red.log`：初始测试缺builder头文件真实编译RED。标准构建成功；`builder_first_run.log`为2用例/7断言。

执行接入测试先误用private QueryResult.names（编译失败，改GetNames）；随后误以为EXECUTE包装PhysicalPlan地址恒定（运行失败）。本机旧Optimizer会强制data-source PREPARE重绑定；测试改为将原生bound properties及固定native graph登记到原生prepared owner，在collector hook中只观察同一Root身份，不重新构造。该调整属于测试接入，未更改产品prepared语义。`builder_frozen_execution_run.log`为4用例/198断言。

`builder_layout_run.log`为6用例/215断言：hash/nested-loop固定算法、左右输入与裁剪恢复；2个scan依赖；不完整/重复/错误路径及不合法hash算法拒绝；所有recipe预检先于dependency callback；真实interrupt传播；debug wrapper；3条SQL×2种连接算法×3次同图重复执行，含嵌套LIST、NULL、重复行、聚合、filter、order、LIMIT及结果names/types/layout。Binder已在执行前销毁。

最终格式/完整CBO/默认回归由`artifacts/s4/builder_verification.json`记录：passed。154个CBO用例/2560断言；默认回归9438 passed、218 skipped（19 partially），121秒，退出0，受测源码和二进制未变化。定向格式与diff check通过，typos明确跳过。native unity对象的依赖记录包含新builder实现/头文件与generator头文件，见`builder_native_dependencies.log`。固定构造基础切片已验证；完整S4仍未验收。

## 原生候选登记与搜索（当前切片）

`physical_candidate.hpp/.cpp`接入标准CMake，提供`NativePhysicalCandidateProvider`。每个ID登记不可变的源expression、native implementation、补齐order与Memo版本，缓存按完整字段校验；查询/事务/Catalog过期或Memo更新后旧recipe拒绝取用。最终builder和provider共用`NativePhysicalPlanBuilder::IsSupported`的能力检查，不为试探方案创建PhysicalOperator。

- 支持已有固定构造范围的原生recipe：scan/dummy/filter/projection、直接列比较的合法inner hash/nested-loop、grouped hash/ungrouped aggregate、ORDER和serial LIMIT。相关表达式/positional refs/子查询、百分比LIMIT等未登记；这里不改变原S4阶段退出范围。
- required/derived采用canonical typed group slots；投影/filter/LIMIT的顺序映射保守透传，volatile/fallible表达式不推送新排序要求。join/aggregate不猜测输出顺序；每个child request固定完整输出列。单host SINGLE placement{0}，不虚构remote exchange或rewind/mark_restore。
- 无ORDER可由普通recipe提供时，登记同group的sort enforcer；它请求Any child并固定order参数。当前补齐器只登记空collation；显式SQL ORDER仍由原生逻辑节点执行，完整collation补齐和最终物化仍需后续闭环验证。已有逻辑ORDER满足要求时seed直接使用该节点，不额外嵌套排序。
- 使用S3 NativeStatisticsProvider/NativeCostModel，global/local rows在单host上显式相同；不按workers/hosts隐式缩放。状态大小仅读取原生AggregateStateInput/state-size callback，不初始化或finalize任何聚合状态。hash/buffer/sort/aggregate的额外payload/缓冲内存保留未知估计，不宣称精确内存上界或spill能力；当前threads=1是保守估价，不是修改原生runtime并行度。
- mandatory seed登记不消费optional quota；可选枚举/metadata映射/recipe注册按GEN收费，遇共享quota停止并返回complete=false。稳定绑定索引与反向slot映射避免宽投影反复扫描列。

### 实际失败及修复

- `candidates_initial_red.log`缺provider头文件编译RED；`candidates_first_build.log`为Hash(string)调用错误，修为原生bytes hash。
- `candidates_contract_red.log`两项真实运行失败：可用但未使用的外层绑定被误拒绝；已经有ORDER的seed重复加sort。修正后`candidates_contract_green.log`11项/419断言通过。
- `candidates_expiry_red.log`真实失败：事务结束仍可GetRecipe。增加native statistics生命周期检查后12项/421断言通过。
- `candidates_profiles_green.log`14项/452断言：1行与32行源的native join模型胜者不同；budget0..80、有序补齐/child映射、typed slot permutation、完整recipe身份和失效、unknown memory及取消、aggregate state与32/128列的线性登记工作。
- 接原生unknown-memory合同发现S3模型边界：未知rows估为0使保留内存被当作已知空，`candidates_zero_memory_red.log`真实失败。现在join的build、aggregate的groups、sort/materialize的输入rows未知时，独立保留memory_is_estimate，即使数值估算为0。已知空输入仍可行。`candidates_zero_memory_green.log`成本+候选29项/584断言通过。

最终格式/全CBO/默认回归由`artifacts/s4/candidates_verification.json`记录：passed。169个CBO用例/3037断言；完整默认回归9453 passed、218 skipped（19 partially），123秒，退出0。受测源码和二进制未变化，定向格式/diff check通过（typos明确跳过），Ninja依赖记录包含provider.cpp/.hpp、native builder header与cost_model.cpp。以上登记和模型选择尚未经完整BestPlan→最终构造的实际SQL链路验证，不将它当成S4可执行验收或性能收益证据。

## 完整BestPlan到原生构造（当前已验证切片）

`native_plan_selection.hpp/.cpp`新增`NativePlanSelection::Extract`，返回拥有原生逻辑树与固定路径recipes的`NativeSelectedPlan`。递归验证并保留每条BestPlan child context/implementation，按每条边展开blueprint；不以group-only selector代替固定选择，也不在runtime共享可变物理节点。正常节点转换为原始raw group坐标的MemoBinding；排序enforcer作为独立选中节点保留。

最终抽取复用NativeRuleFragment的绑定/输出恢复机制。新增仅用于最终抽取的node callback，在子绑定映射完成后包装固定LogicalOrder，并检查回调保持输出bindings/types（包含collation）。enforcer key按canonical→raw group→当前实际位置映射；root额外恢复projection也登记为固定recipe。抽取记录每个逻辑节点的implementation后生成有界DFS路径，只有显式调用NativePhysicalPlanBuilder才分配物理算子。

### 身份与错误边界

初版测试复现不同provider在相同Memo上注册本地ID后可以误混用（`selection_provider_red.log`，2 passed/1 failed）。现在`NativePhysicalCandidateProvider::GetVersion`使用provider实例独立的opaque代次；Memo变化时分配新代次，recipe自身仍保留真实Memo版本。选择图必须同时匹配实现代次、StatisticsVersion、源expression/group、enforcer合同与合法child arity；外来/过期/无效图拒绝，真实取消/构造错误独立传播。

### 当前证据

- `selection_initial_red.log`缺新header真实编译RED；修复provider身份后`selection_provider_green.log`为17项/471断言（包含既有候选测试）。
- `selection_execution_run.log`：7项/161断言，实际构造搜索选中的1行/32行join算法，零optional预算排序补齐，typed alias根输出恢复，未构造诊断不触发dependency callback，畸形/过期图与取消，以及Memo/Binder销毁后三次同图执行。
- `selection_child_enforcer_run.log`：7项/229断言。真实SQL投影复制LIST列导致行宽增加，搜索确实选择子节点sort enforcer、父projection；物理构造保留该固定子上下文并成功执行。另有零预算根enforcer、NULL/重复行/嵌套值、聚合/filter/order/limit和names/types/layout对拍，4条SQL各重复执行3次。排序增加payload次键，避免依赖相同主键行的未指定tie顺序。
- 新callback非法类型修改被拒绝，Memo快照保持不变，随后正常抽取成功；该用例在完整CBO中运行。
- `selection_verification.json`最终passed：177个CBO用例/3270断言；完整默认回归9461 passed、218 skipped（19 partially），122秒，退出0，受测源码/二进制未变。定向format/diff check通过，typos明确跳过。

当前实际执行通过向原生prepared owner登记选定图进行验证；它证明search→固定抽取→native builder→execution链路，但还不是完整CostBasedOptimizer主入口。尚未把NativeRuleSearch与物理搜索纳入统一查询入口，没有将此切片冒充聚合原位置/下推联合竞争或真实性能测量。

## 统一原生编译API与联合搜索（已验证切片）

`CostBasedOptimizer(Binder &, ClientContext &)`提供`Optimize(unique_ptr<LogicalOperator>) -> unique_ptr<PhysicalPlan>`及`OptimizeLogicalForInspection`。两者共用一次SelectPlan流程：输入能力检查、原生mandatory aggregate lowering、依策略执行原生scalar normalization、原生验证、Memo/native statistics/provider、初始合法incumbent、NativeRuleSearch、按上下文的物理搜索、固定NativePlanSelection抽取。统一查询使用一个SearchBudget，mandatory工作不消耗optional quota，既不执行候选，也不在失败后调用旧RBO/factory fallback。

选择后Session/Memo/provider在SelectPlan返回时销毁，随后Optimize才调用固定native builder；最终PhysicalPlan不借用搜索会话。逻辑检查返回同一选择流程产生的ColumnBinding原生逻辑树，不调用最终构造或dependency callback。

- NativeRulePolicy为enable/debug disable与disabled optimizer集合的查询快照；NativeRuleSearch可消费该快照，既有不传policy的调用保持原行为。native buffer memory上限和scheduler线程数捕获后约束资源，并在规划及构造返回前检查配置变化；变化/取消/native错误传播，不伪装budget失败。
- info记录初始incumbent、最终search outcome、实际提交logical candidates、aggregate/join候选及选中变换、最终epoch contexts（另记录initial contexts）、group/expression/pruning/显式work单位、relative costs、选定implementation类别，以及core规划和native build耗时。这些不等于执行时间、总CPU指令数或精确planner/runtime峰值内存。
- 未覆盖节点/作用域或不支持的native snapshot字段在CanOptimize阶段拒绝；直接API报告能力限制。当前注册optimizer pre/post callback的上下文也不登记为支持，保持旧入口执行其原生hook顺序，不能把移动/跳过hook当作CBO覆盖。客户端主流程尚未接入，后续必须在进入前按此能力选择路径，不能捕获内部异常后回退。

### 实际证据

- `optimizer_initial_red.log`缺新头编译RED；首次API四项32断言通过，含10,000行fact聚合的原位置/下推与物理实现联合竞争，实际选中aggregate alternative且模型成本低于initial incumbent。
- `optimizer_key_profile_red.log`真实失败：1/32行join的key work只算左侧，2.0而非33。现在direct-column comparison按每个condition分别计算左/右输入键工作，交换输入不再由错误的单侧计费偏好大build；不改变CostModel单位或宣称时间标定。
- `optimizer_execution_run.log`候选+API24项669断言通过；`optimizer_boundaries_green.log`API11项218断言。统一API的zero quota原聚合和完整探索的下推聚合均实际执行，含NULL/重复dim key、names/types/layout，搜索/Memo/Binder销毁后各3次同图重复执行对拍。
- 包含budget without plan与complete infeasibility独立结果；逻辑诊断不触发dependency callback，最终构造错误传播；metadata callback修改配置被拒绝；冻结policy不随后续全局disable改变，关闭逻辑规则仍保留合法物理竞争；不支持的window/optimizer hook前置拒绝，旧路径hook仍执行；真实interrupt传播。
- `optimizer_verification.json`最终passed：189个CBO用例/3495断言；完整默认回归9473 passed、218 skipped（19 partially），123秒，退出0，source/binary unchanged。format/diff check通过，typos明确跳过。

该API已实现原生绑定树到原生物理计划的完整编译和联合竞争；目前仍以C++测试向原生prepared owner登记返回图进行执行验证，未接到客户端主路径的开发开关。PREPARE/EXECUTE/ExtractPlan/EXPLAIN的完整原生边界、受控SQL文件和实际规划执行/内存测量等退出门仍未完成。

## 客户端开发入口与原生语句边界（本轮实施）

新增生成式本地设置`debug_enable_cbo=false`和`debug_cbo_budget=300000`。由settings.json及原生generate_settings.py生成，generator只格式化settings header/config/autogenerated settings三个文件。ClientContext在完整绑定后、旧Planner::Optimize之前调用ShouldOptimize；支持查询直接使用CostBasedOptimizer，未覆盖节点/optimizer callbacks及disable模式在进入前选择既有入口。没有catch内部错误后转旧RBO。

```sql
SET debug_enable_cbo=true;
SET debug_cbo_budget=300000;
SELECT ...;
```

- ExtractPlan走同一选择流程的OptimizeLogicalForInspection，之后仍使用原生types/ColumnBindingResolver返回位置引用；语句names/types/value_map/properties仍由原生Planner/PreparedStatementData保持。
- 普通EXPLAIN的physical/all/单计划格式使用同一个固定胜者和原生显示factory；EXPLAIN ANALYZE使用选定物理子图运行。EXPLAIN SQL和optimized_only逻辑显示通过原生LogicalExplain的结果包装直接生成ColumnDataGet，不构造查询PhysicalOperator。SQL导出保留allow_unsupported_sql和sql_output_names合同。
- 可缓存且完全绑定的无数据依赖PREPARE子图使用相同selected builder，在独立inner PhysicalPlan/Arena中固定构造并Verify；外层Prepare仍归属外层Arena。未绑定/always-rebind/data-source PREPARE命令前置走既有原生路径，保留旧Optimizer对read_databases+ContainsDataSource的always_require_rebind策略。数据源EXECUTE重绑定后的原生查询树进入CBO；已有可复用物理图的早返回不重复搜索。ContainsDataSource仅提取为共享原生服务，原判定不变。
- NativePhysicalImplementation新增EXPLAIN/PREPARE/COLUMN_DATA_SCAN仅用于最终包装recipes，不作为Memo查询候选；不会用旧inner planner重选已选join/aggregate算法。

### 实际失败与证据

- `client_initial_red.log`为4项设置不存在的运行RED；settings生成后首轮普通client/prepare/rebind测试通过。EXPLAIN断言最初误用枚举大写名；实际原生文本显示Nested Loop Join，已按原生显示修正测试。
- 查看显示发现已知单行输入仍为~0 rows，`client_cardinality_red.log`新增断言真正失败。现在immutable native recipe保存idx_t行数估计，固定抽取在owned逻辑节点/enforcer/root恢复projection设置selected cardinality，避免EXPLAIN父节点不递归估算子树而遗失统计；不修改Memo快照，也不把double饱和值不安全转换成idx_t。
- `client_extended_run.log`7项69断言GREEN：实际普通SQL选择NL、零预算Hash incumbent；同winner EXPLAIN physical/SQL/ANALYZE；缓存PREPARE及2/9/41参数值更新；数据源prepared在INSERT后重绑定；ExtractPlan和未覆盖window；真实selected aggregate包含至少两层HashGroupBy并执行；optimizer hook前置旧路径仍一次运行。
- post_bind注入会抛错的dependency callback：optimized_only、EXPLAIN SQL和ExtractPlan均成功且0次factory调用；physical EXPLAIN抛原错误且恰好1次，证明未从内部失败重试旧factory。
- 新增physical_selection.test和aggregate_alternatives.test直接使用设置通过真正客户端入口，覆盖scan/filter/projection/inner equality+range join、LIST/NULL/duplicates、ORDER/LIMIT、zero/full budget、prepared参数与数据变更、聚合原位置/下推结果对拍。aggregate语料初始count期望漏算NULL载荷的可连接行（1101，实为1102），测试期望按数据修正，不是产品补丁。

客户端切片的client_verification.json已为passed：全CBO198项/3650断言、完整默认9482 passed/218 skipped（19 partially），122秒；session21077退出0，source/binary unchanged。定向format及diff check通过。CLI target duckdb构建session44042退出0；client_cli_smoke.log通过真实命令行开发开关验证单行表join完整预算为Nested Loop Join、零预算为Hash Join，sum(range(1000))为499500。后续collation变更另行验证，不将此前快照结果作为新源码的验收。

## Collation排序补齐（本轮实施）

NativePhysicalCandidateProvider的sort enforcer现接受VARCHAR列的显式collation，复用ExpressionBinder::PushCollation生成原生标量表达式以验证名称/组合合法性；枚举转换函数并按输入行数计入额外CPU工作。非VARCHAR的显式collation仍不可行，原生绑定错误保留原错误。最终抽取在映射后的实际ColumnBinding上使用相同绑定服务生成排序键，输出类型和列布局保持不变；最终之前不分配PhysicalOperator。

`collation_red.log`中nocase要求无incumbent，是真实运行RED。初次对拍还暴露测试fixture沿用data-source prepared的always_require_rebind属性，EXECUTE会合法重编译并覆盖手工登记图；测试明确关闭这一fixture属性，并用result collector逐次断言实际图身份。产品PREPARE重绑定策略未修改。对拍增加显式binary次排序键，避免collation相等但原字符串不同的未指定tie顺序；SQL中的binary为关键字，使用带引号的collation名。

`collation_green.log`中nocase/noaccent/nocase.noaccent全部对拍通过（91断言）；加强图身份断言并格式化后，全CBO目前199项/3753断言通过，完整默认回归collation_verification.json已为passed：9483 passed、218 skipped（19 partially），123秒，source/binary unchanged。包括NULL、重复字符串、重音字符、DESC/NULLS FIRST、零optional预算、搜索/Memo/Binder销毁后三次复用。此记录不替代最终默认回归。

编译器实际依赖审计`client_dependency_audit.json`为passed：14项预期源码/头文件均出现在Ninja编译依赖记录，覆盖客户端、settings、Core/provider/selector、fixed builder、PREPARE/EXPLAIN及共享optimizer服务。

## S4退出门

本阶段全部退出门已关闭。一次whole-branch独立审查的4项Important已修复并完整验证，见本文最终验收；S5–S7仍未实施。

## S4当前实测与退出门核对（审查前）

使用artifacts/s4/measure_native.cpp，g++ -std=c++17 -O2，链接本次build/reldebug/src/libduckdb.so；每个规模/预算启动独立进程，threads=1、memory_limit=1GB，10个dimension keys，fact为i%10，SUM分组并排序。每组实际执行100次，逐次核对原生旧路径names/types/行数/值及选定物理图身份；搜索/Memo/Binder在执行前销毁。规划时间仅Core选择/抽取，不含parser/binder；native build另计；执行时间含本地prepared执行及结果物化，不含逐值比较。没有进行S6要求的ABBA标定。

| fact行数 | optional预算 | Core规划ms | native构造ms | contexts | 选中下推 | 执行中位ms |
| --- | --- | --- | --- | --- | --- | --- |
| 1000 | 0 | 0.309 | 0.030 | 6 | 0 | 0.271 |
| 1000 | 300000 | 1.224 | 0.055 | 12 | 1 | 0.350 |
| 10000 | 0 | 0.398 | 0.042 | 6 | 0 | 0.307 |
| 10000 | 300000 | 1.201 | 0.062 | 12 | 1 | 0.402 |
| 1000000 | 0 | 0.351 | 0.037 | 6 | 0 | 3.459 |
| 1000000 | 300000 | 1.238 | 0.042 | 12 | 1 | 5.716 |

完整搜索在本语料选中下推并降低模型成本，但实际执行中位时间高于零预算原方案；百万行约5.716ms vs 3.459ms。当前相对成本没有时间标定，这些数据不支持默认切换或宣称加速。S6性能标定仍属后续阶段。

内存记录同时保存/proc/self/status的VmRSS、getrusage(RUSAGE_SELF).ru_maxrss及duckdb_memory缓冲区字节。它们分别包含进程映射/allocator保留、进程历史峰值及DuckDB缓冲区，不能互相替代，也不是精确的CBO独占峰值。100次执行末20次RSS范围每组增长44–120KiB，未声称RSS完全不增长；prepared graph释放后六组buffer bytes均精确回到各自基线。完整原始序列、库和测量源码哈希在native_measurements.json及measurement_*.json。

CLI边界补查client_boundaries.sql/log退出0：all/optimized_only、JSON/HTML/Graphviz/SQL显示，未绑定参数INTEGER→VARCHAR重绑定，prepared SELECT *经ALTER TABLE增加列后返回新布局，以及enable_optimizer/debug_disable_optimizer门。首次脚本误将EXPLAIN (SQL)写为FORMAT SQL而失败，保留client_boundaries_first.log；按原生已存在语法修正脚本，无产品修改。

Ruling: 物理能力表TOP_N的阶段标签按binding implementation_plan§8（window/TopN属S5）与design§133（S4必要order/limit）澄清；S4保留原生ORDER+LIMIT有限闭环，不把既有TOP_N输入标为支持 — 解决清单泛指阶段与具体施工范围冲突 — 若要求S4提供完整TopN竞争则仍需额外实现，当前不宣称已实现。

| S4要求 | 当前直接证据 | 结论 |
| --- | --- | --- |
| 原生最小节点/实现适用性与资源能力 | cbo_physical_candidates.cpp、cbo_physical_builder.cpp全部专项；native builder/provider共用IsSupported | 已验证 |
| query级seed、零预算/无计划/取消 | cbo_optimizer.cpp、cbo_physical_candidates.cpp；真实SQL预算0/300000 | 已验证 |
| 子上下文固定、最终才分配、单Arena/布局/依赖 | native_plan_selection.cpp、native_physical_plan_builder.cpp及图身份/根恢复/foreign provider测试 | 已验证 |
| Root.Verify/debug wrapper/repeatability/释放 | cbo_physical_builder.cpp；Memo/Binder销毁后三次执行；本轮100次固定图与释放后buffer基线 | 已验证 |
| 原生逻辑树直接返回完整PhysicalPlan/前置能力门 | CostBasedOptimizer及client_context真实开发入口；无内部catch-fallback | 已验证 |
| 同胜者逻辑诊断不构造候选 | dependency callback故障注入逻辑0次、physical1次；client及optimizer专项 | 已验证 |
| 联合竞争与多规模/选择率/types/nested/null/layout/重复 | physical_selection.test、aggregate_alternatives.test、cbo_plan_selection.cpp、cbo_optimizer.cpp及三规模实测 | 已验证 |
| collation enforcer | nocase/noaccent/组合、binary次键、NULL、零预算及三次图身份对拍 | 已验证 |
| 规划/执行/候选/context/内存/限制记录 | native_measurements.json，6进程×100次执行；范围/成本失配明确记录 | 已记录 |
| 全阶段回归/格式/依赖 | collation_verification.json passed：199 CBO/3753断言，默认9483 passed/218 skipped（19 partially）123秒；源/二进制未变；14项compiler依赖审计passed | 已验证 |
| 整体独立审查及重要发现修复 | final_review.md；4项RED→GREEN；review_final_verification.json；ABI批次复现后恢复通过 | 已验证 |

### 整体审查进行中

唯一fresh reviewer已启动（s4_final_review）。其已复现Important入口能力问题：`SET debug_enable_cbo=true; SELECT name FROM duckdb_settings() LIMIT 1;`在snapshot复制TableFunctionData时报内部错误，说明结构前检不足以证明bind data可复制。等待完整发现列表后统一RED→GREEN修复，不以已有绿色回归关闭S4。

## 最终验收与审查修复

1. 排序补齐：provider对实际SQL类型统一调用原生PushCollation，保存规范化键表达式；最终抽取只复制并映射ColumnBinding。覆盖INTERVAL、TIMETZ、BIT、声明/默认collation及嵌套字符串；未知/过期默认collation配置拒绝。此前独立probe的INTERVAL逆序已修正。
2. 扫描复制能力：TableScanFunction::SupportsBindDataCopy通过原生source/get_table_entry回调身份登记可独立复制的TableScanBindData；有bind data但未登记的表函数在客户端选择CBO前走旧入口。无Copy异常catch。首次增加FunctionData虚方法曾导致旧扩展ABI段错误，该方案已撤回：function.hpp与HEAD逐字节一致，现仅增加非虚静态服务，不改变现有对象/虚表布局。
3. 必需聚合改写：非state-export的MANDATORY rewrite callback尚不在有限S4登记域，进入前保留原生旧入口，避免将会展开CTE/DAG的输入先放行后报错。普通SUM等原位置/下推联合竞争不受影响；原生mandatory lowering本身未关闭。
4. LIMIT：提取共享ValidateLimitOffsetOrder供旧planner和fixed streaming builder调用，保留unordered OFFSET warning/error，不重走算法选择。真实SQL使用statement error有意验证warning-as-error合同。

真实RED证据为review_client_red.log（2项）、review_ordering_red.log、review_limit_red.log；首次针对性GREEN为client9/80、normalized key1/136、physical SQL1/40。修复中的首次全默认仍出现5段错误，review_abi_red_batch.log在LOAD既有扩展后复现-11；撤回虚方法后同批9项/139断言通过，1项因缺LOCAL_EXTENSION_REPO跳过。未通过重建扩展或跳过失败测试掩盖ABI问题。

最终标准unittest构建session27340退出0，CLI target duckdb构建session79791退出0。最终验证session71246退出0，review_final_verification.json为passed（202/3905、warnings SQL3/170、默认9486 passed/218 skipped19 partially、126秒）；18项compiler依赖及abi_scope_verification均passed。受测全部变更产品/测试文件均纳入最终哈希记录，CLI与测量后再次核对源码/单测二进制一致。格式定向检查使用原生formatter并明确skip-typos，不声称已运行缺失typos工具。

final_cli_smoke.log显示完整预算单行表join为Nested Loop Join、零预算为Hash Join；final_cli_gate.log中原报错duckdb_settings查询及approx_count_distinct/histogram均成功。final_client_boundaries.log核验EXPLAIN格式、参数类型重绑、ALTER后的prepared列布局、disable gates；final_cli_warning.log为预期exit1。probe_enforcer_green/probe_collation_version分别验证INTERVAL正确顺序和旧默认collation recipe失效。

最终native_measurements.json记录当前库/测量源码哈希、平台、threads=1、memory_limit=1GB、三规模×两预算各100次执行；全部值/元数据/物理图身份一致，plan释放后buffer回基线。百万行full中位5.716ms vs zero3.459ms，当前模型可选到实际更慢方案；默认开关保持false，S6仍须标定。RSS和缓冲区指标不混用，不声称进程RSS完全回收。

审查放弃裁定的四项范围由执行者明确保留到后续阶段：全operator/extension/table-function覆盖、完整TopN及扩展spill/parallel recipes、成本校准/默认开启、实际多机执行；本阶段没有把这些未完成项写成已完成。无延期Minor。保持当前分支和全部dirty/untracked证据，不commit、不push、不删除工作目录。
