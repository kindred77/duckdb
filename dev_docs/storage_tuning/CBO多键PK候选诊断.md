# CBO多键PK候选诊断与绑定固定点修正

## 跳过无法产生结果的过滤去重与推导

2026-12-17，基于 d93fdc774d6，Windows Release。复用 PlanningCallbackProfiler 和下文固定命中数输入，临时标记 PushdownFilter、PushdownGet 和 TryPushdownInFilter。128 项重复组在 PushdownFilter 的 GenerateFilters 累计 14.123 ms，PushdownGet 中相同调用累计 13.994 ms，TryPushdownInFilter 全部累计 3.368 ms。计时含嵌套和日志成本，仅作定位。首次探针缺少 Optimizer 完整声明，补齐后 5 个诊断窗口通过，按源码哈希核对并撤下临时修改。

复核 FilterCombiner、GenerateEquivalentKeyFilters、ExpressionBarrier、CanMatchExpression 及原生绑定提取。原去重先遍历表达式判断安全、计算哈希并搬移列表，少于两项时没有重复项可删除。原等价推导先为可匹配的表达式建集合，再逐个查找来源键，equivalence_set_map 为空时查找必然失败。直接在这两个入口跳过无效工作。多个过滤条件的去重、非空映射的推导、后续回调、剩余条件顺序和映射清理不变。未新增缓存、分配或规划候选。回退只需撤销 filter_combiner.cpp 两处条件。

沿用 32768 行同一只读表与五查询，每轮 4 个组合，分别预热两遍、计时八遍。普通 ABBA 共 640 次计时，表内为 CLI 墙钟中位数，单位 ms。A 为撤下探针后的原代码，B 为两处条件。各轮校验全部输出和冻结输入。

| 路径及查询 | A1 | B1 | B2 | A2 |
| --- | ---: | ---: | ---: | ---: |
| Rocks CBO 小 OR | 36 | 33 | 32 | 36 |
| Rocks CBO 点查 | 7 | 7 | 6 | 7 |
| Rocks CBO 非 PK 列 length 条件聚合 | 7 | 6 | 6 | 7 |
| Rocks CBO IN | 128 | 86 | 86 | 130 |
| Rocks CBO IN 含 NULL | 127.5 | 85 | 85 | 131 |
| Native CBO IN | 28 | 20 | 20 | 28.5 |
| Rocks RBO IN | 3 | 3 | 5 | 3 |

B2 的 Rocks RBO 五查询均慢，保留该轮，另用同两套镜像只跑 RBO ABBA 共 320 次。Rocks 四轮均为 1/1/3/3/3，Native 四轮前三项均为 1/1/2，两条 IN 均为 3/2/2/3（按轮）。毫秒精度下未复现 B2 慢化，短查询不宣称稳定收益。

独立 A/B 各 15 项诊断核对规划工作量、组、表达式、上下文、规则调用数、读取方式和 relation_filter 生成器次数均一致。Rocks CBO IN 仍走 full，135 次 pushdown 窗口累计 44.633 → 15.956 ms，含 NULL 为 43.653 → 9.516 ms。该项与端到端计时分开。Native 同样受益，Rocks CBO IN 与 Native 仍有约 66 ms 差距。后续关注候选发布和不同键数下的实际页成本。

证据在 `F:/db_test_data/storage_tuning_20261213/evidence/pk_pushdown_20261217a`，含 pk_filter_a、pk_filter_b 六目标镜像，run.py、repeat.py、compare.py、rbo.py。pk_filter_green1 仅匹配两项 PK C++ 扩展测试，pk_filter_sql1 按通配路径补齐等价传播、重复过滤、IN 简化及 JOIN、已有过滤、正负零和 TRY 共七项 SQL。共 9 项通过，零跳过。核心 C++ 测试关闭，Linux 未测。

## 固定命中行数的 IN 长度对照

2026-12-17，8f84b38496f，Windows Release。复用 filter_hash 的 32768 行只读数据、同一 CLI 校验器和 history_bound_a3 构建，逐字节核对 exe、DLL、Rocks 扩展。单线程，CBO 预算 100000。普通执行每组两次预热、八次计时，四组 400 行输出和 160 次计时均通过。下表为 CLI 毫秒中位数，精度有限。

| 路径 | 小 OR | 点查 | length(value)>62 聚合 | IN 近连续键 | 同 IN 含 NULL |
| --- | ---: | ---: | ---: | ---: | ---: |
| Rocks RBO | 1 | 1 | 3 | 3 | 3 |
| Native RBO | 1 | 1 | 2 | 3 | 3 |
| Rocks CBO | 36 | 7 | 6 | 126 | 126.5 |
| Native CBO | 8 | 3 | 4 | 28.5 | 28 |

独立 15 项诊断中，Rocks CBO 的非 PK 列条件聚合读取 32 页，ReadData 1.812 ms，规划 3.755 ms。近连续 IN 读取 64 页，ReadData 1.861 ms，规划 117.733 ms。表有主键，非 PK 指条件列。这里只作现状归因，不能将诊断和普通执行相减，也未证明跨版本收益。

再做 21 项独立诊断。固定 13、17、19 三个命中键和 40000 一个未命中键，补齐时只重复 17 或追加从 40001 开始的不同未命中键。Rocks RBO、Rocks CBO、Native CBO 均逐项校验 count、非空数和字节和，输入冻结。下表只列 Rocks CBO，单位毫秒，时间窗口有嵌套，不能求和。

| 列表项数 | 补齐 | 读取 | 规划 | relation_filter 任务 | pushdown 调用累计 |
| --- | --- | --- | ---: | ---: | ---: |
| 4 | 无 | PK | 30.181 | 13.785 | 4.595 |
| 8 | 重复 | PK | 32.206 | 15.100 | 5.160 |
| 8 | 不同 | PK | 32.930 | 15.397 | 5.250 |
| 32 | 重复 | PK | 49.116 | 27.057 | 13.028 |
| 32 | 不同 | full | 65.337 | 34.810 | 16.111 |
| 128 | 重复 | PK | 113.240 | 72.367 | 43.332 |
| 128 | 不同 | full | 116.645 | 73.498 | 43.706 |

七条 Rocks CBO 均为 73 次规则任务、135 次生成器回调，Native CBO 均为 11 次规则任务。Rocks RBO 全部走 PK。固定四个不同键的重复组中，规划仍随列表项数增长。优先分解原生 pushdown 对相同 IN 表达式的重复处理，另查 32 和 128 个不同键的候选计价。保留完整候选、NULL 和残余语义，不据此强选 PK。

证据在 `F:/db_test_data/storage_tuning_20261213/evidence/pk_refresh_20261217a`。replay.py、sweep.py 生成原始窗口，summary.py、report.py、parts.py 复算。原始运行前缀 pk_refresh_17a。测量后快进至 dc509d2d7fa，新增局部重写安全检查续接，本表不覆盖该版本。

2026-12-16；P1/P2共同供数，进行中。当前69fafa33a21源码及dense_integrated_image模块，在原32768行只读pending Base数据复用五查询夹具：小OR、单点、非PK控制、128键IN、同列表含NULL。RBO/CBO各30行CSV全值与冻结通过，十份独立画像在F:/db_test_data/storage_tuning_20261213/evidence/pk_cbo_followup_20261216a。最初probe_spec引用旧归档中的额外测试源，在启动SQL前缺文件失败；v2改用真实当前仓库源做冻结输入，没有覆盖原run或数据。

RBO小OR/IN/含NULL均pk_lookup，实际probe4/129/129，Source约0.204/0.391/0.388ms；CBO对应均full，Source约3.333/3.395/3.375ms。单点两侧均lookup，非PK控制两侧均full。CBO小OR的physical_planner.total_time约93.55ms，包含搜索/计价等父阶段，不猜独占CPU或磁盘阻塞，也不把带画像时间当正常收益。CBO所选scan没有静态表过滤，条件留在上层；这不能证明没有生成过过滤或lookup候选。

复用NativeRuleSearch::GetRuleTriggers/GetCandidateRecords、Memo、NativePhysicalCandidateProvider和SearchEngine，先在现有产品测试bundle补可选候选诊断，明确记录scan_filter_pushdown是否合法/是否发射、各Get的冻结表过滤及lookup回调、物理候选工作量/成本。使用相同真实Rocks表/快照，保留普通候选，不强选路径或增加独立优化器。隔离单条规则的结果只证明该阶段能力，不冒充完整SQL搜索中已获选；若与SQL最终计划不同再检查阶段/预算或上层成本。

检索原GetLookupScan/PrimaryEqualities、Optional IN提示及rocks_scan_work的两遍页保守计价。原成本按每键最大页字节累乘，真实组批可共享页；这只是待查假设，不能尚未区分资格与选择就改系数。当前不改模型、持久格式、PK/Delta/bitmap、预算、sync ACK/UNKNOWN、T4职责或T6延期；Base缓存A/B及P0未决保持。不跑容量/600秒/全领域，核心C++ OFF，Linux未测。诊断与必要相邻先行，再依据证据实施通用修正。

## 输入校正与根因

初次候选/过滤探针没有运行NativeRuleAdapter::NormalizeInput，保留binder的常量CAST，表现为OR虽产生表过滤却不能提取PK、IN没有发射。该结果只说明原始绑定树，不作为生产根因；raw_binding_image与原始CSV完整保留。补齐原生规范化后，OR/IN均能生成合法lookup，隔离规则和实际SQL的差异进一步要求检查完整搜索，未据错误前提改资格或成本。

full_01复用现有全部规则注册、原100000工作预算、4096/剩余两阶段、incumbent及pruning，规划与实际探针相同的聚合SQL；本组没有CTE或待lower的输入节点。OR和IN各出现359个Get，其中358个有PK资格，但无lookup物理计价，结果均BUDGET_WITH_PLAN/100000；点查和非PK控制分别COMPLETED/6674、3343。所有变体的静态提示字节文本相同，没有因此认定表达式判等可以删减。

根因在Rocks CaptureStoragePredicates：即便编译得到相同谓词，也总安装新的RocksScanBind；NativeScansEqual有意要求扫描绑定共享同一个冻结调用，因而把每次回调视为扫描变化。保留OR/IN残余的过滤下推持续生成Get变体，工作预算先于lookup物理计价耗尽。修正仅在完整重新编译/校验后，以原CompiledStoragePredicates::Equals确认已有谓词相同，则保留原绑定；不同谓词仍重新安装。原null（未捕获）与非null空数组（显式不可编译/无可用谓词）不合并，不放宽NativeScansEqual、不删残余或降低完整校验、预算、源码冻结职责。没有存储模型或磁盘改变。

## RED、功能与搜索证据

在原rocks_scan_compiled_predicates扩展重复捕获的cow_ptr共享检查，identity_red_01旧实现精确失败于shares_with、冻结一致。还验证改变常量必须换绑定并与原changed签名一致；原自动/显式空、NaN、长文本与计费/取消门继续。fixed_green_01五项/4秒/零跳过通过；neighbors_01五项/28秒/零跳过通过，覆盖两PK类型、private/旧快照/冻结、staged、变长预算及输出owner。未伪造SQL语义错误作为RED。

fixed_full_01完整搜索：OR/IN各13个Get，其中12个有PK资格、12条lookup计价；均COMPLETED，工作分别33206/37905。OR选lookup，IN仍按原成本选普通扫描；点查/非PK控制仍6674/3343、原角色不变。测试对完整模式明确检查COMPLETED，不把预算耗尽但有原计划当通过。三组追加数据/源码清单前后SHA完全相同，原始/规范化/完整/修正镜像独立保留。

## 正常SQL与独立画像

复用原32768行READ_ONLY数据与原生oracle、五查询顺序，两轮预热/八轮正式；每run含Rocks/Native×RBO/CBO四case，每case100行完整CSV/40计时。ABBA均结果、数据/模块冻结通过，共640计时。CLI分辨率1ms；各格依次OR、单点、非PK控制、128键IN、含NULL IN，中位ms：

| run | Rocks CBO | Native CBO | Rocks RBO |
| --- | --- | --- | --- |
| A1 | 96 / 6.5 / 7 / 405.5 / 400.5 | 8 / 3 / 4 / 29 / 29 | 3 / 2 / 7 / 6 / 6 |
| B1 | 43 / 6 / 7 / 156.5 / 156 | 8 / 3 / 4 / 30 / 30 | 1 / 1 / 4 / 3 / 3 |
| B2 | 43 / 6 / 7 / 157 / 157 | 8 / 3 / 3 / 29 / 29 | 1 / 1 / 4 / 3 / 3 |
| A2 | 97 / 7 / 7 / 403 / 399 | 8 / 3 / 4 / 29 / 29 | 1 / 1 / 4 / 3 / 3 |

Native RBO依次A1=1/1/4/5/5、B1=1/1/2/3/3、B2=1/1/3/4/3、A2=1/1/4/5/5ms。A1 RBO两侧控制共同慢化，全部样本保留，不报RBO收益。CBO三个目标的两个B均低于两个A，单点/非PK及Native CBO控制没有同量级回退；本小档可接受稳定的CBO查询墙钟改善，不扩大为整个PK/关键路径对齐或独占CPU结论。

复用初始十份before画像：before_image的core/Rocks模块与初始dense_integrated_image逐字节相同，避免重复旧诊断。候选再采十份，全部完整CSV和冻结通过。CBO OR从full输出32768行变为lookup输出3行，4probe/1batch/0split；Source单次3.333→0.272ms。IN/含NULL仍full/32768行，本次主要降低它们的规划成本，不能报告少解码。候选五查询physical_planner父项约56.785/8.455/4.959/176.632/145.834ms，仅为独立诊断，不代替上表正常时间，也不当独占CPU。20份画像与四轮完整样本在summary.json/run文件。

analyze.py复算RED、十项不同相邻检查、640计时、20画像、搜索完成/资格/选择及全部源/模块/追加输入SHA。before/candidate的core DLL相同，仅Rocks回调三行和测试变化；已删除原无条件重复安装路径，保留诊断用于仍开放的多键计价。H=1已测，H>1没有新增协议或身份。

## 下一优先事项

本次绑定固定点修正局部及集成门通过。IN的保守两遍最大页/每键计价与真实组批共享页差异仍待按证据处理，不能强选；本小档CBO查询仍约43/157ms，而Native约8/29ms，差距显著。继续剩余规划/供数成本、复合/参数/批量JOIN及非主键条件聚合，原P0公平性/更广容量、缓存A/B、T4/T6及发布门保持，核心C++ OFF、Linux未测。

## 共享集成

独立代码016e03b9075，审查远端c2b51306fae的碰撞桶/聚合CSE跨阶段恢复后，正常合入4052cf00af5；保留拥有的FILTER路径和完整类型判等，不改存储资格。公共CSE/native_operator_view头六目标真实闭包重建，最终14步/100.445秒成功。integrated_green_01七项/6秒/零跳过通过，含完整四查询搜索COMPLETED、绑定身份及普通/staged/PK冻结源、实际expression_sharing/AVG SQL；integrated_cli_01二十四项RBO/CBO的投影、聚合、CTE、PREPARE重放通过。所有输入冻结，附加只读数据/源清单前后SHA一致，源/六模块/cache在integrated_image，analyze.py复算通过。

原正常ABBA与20画像仍绑定原before/candidate镜像；不将远端CSE变化混入本切片性能，不重复正常矩阵或P0长窗。本机core C++ OFF，远端宽聚合/分组集测试不冒称本机已执行，Linux未测。原P0/P1/P2剩余目标保持active。

最终同步补记：审查并合入远端d118cb987d9的CSE子树计费/比较进度恢复，pk_cbo_followup_final_merge_build_01六目标重建、final_merge_green_01五项实际搜索/绑定身份/SQL检查与final_merge_cli_01二十四项RBO/CBO重放通过，输入冻结/零跳过；final_integrated_image独立归档。完整搜索COMPLETED检查保留，原正常性能仍绑定旧before/candidate模块，不重复ABBA，原P0/P1/P2继续。
## 剩余规划成本取证（2026-12-16）

后续搜索分项取证：复用CostBasedOptimizer既有入口计时、SearchScheduler任务类型与TimePoint，不引入新设置、规则或计价通道。DEBUG时在固定14类数组累计正常返回的job Execute调用（含yield），跨stage汇总；异常中断不报告成功完整画像。准备/导入/初始计划/搜索累计标记通过现有Logger输出，另记录选定图提取与诊断尾部；关闭DEBUG无任务时钟读取。仅借用同步SelectPlan栈内profile，不保留到查询执行或异步任务。搜索预算、调度顺序和候选集合不变。核心公共头改动影响搜索相关编译依赖；先真实重建六目标、既有完整搜索与实际SQL/相邻表达式共享门，不触发全套/长窗。

### 搜索任务与规则分项结果

后续内部归因：检索现有Profiler/TimePoint/Logger及Rocks私有PlanningCallbackProfiler，后者已有退出/异常路径计时而缺可变分段数。将其移到现有logging公共目录供core与adapter共享，保留原Rocks日志格式并删除旧头；不复制第二套实现。relation_filter生成器以五个累计标记覆盖CopyBinding、原事实/原节点准备、pullup、pushdown及结果比较，所有提前退出保留未到达标记0。阶段仍为嵌套墙钟，不与整体TRANSFORM任务相加；先实际SQL/Native同合同取证再决定优化，保持所有资格、预算和候选不变。公共头仅两处adapter及该core源直接引用，定向重建与既有八项门/实际重放即可，不触发全套或长窗。

产物在`F:/db_test_data/storage_tuning_20261213/evidence/cbo_task_profile_20261216a`。首轮类型汇总定位TRANSFORM后，继续按该任务已有request=rule_id累计；数组仅DEBUG时按已注册规则数一次定长分配，不随调用数增长。规则名从既有注册表只读查询，不另建规则映射。所有时间为正常返回的job调用墙钟，含yield、绑定校验、合法性、生成及发布；不是纯规则回调或独占CPU。任务互不嵌套，其内的Rocks回调不得再相加。规则分项合计与TRANSFORM类型的次数/纳秒完全一致。

| 查询/承载 | CBO规划total ms | 搜索ms | relation_filter调用/总ms | Memo组/表达式/上下文 |
| --- | ---: | ---: | ---: | --- |
| OR / Rocks | 41.112 | 40.191 | 73 / 23.489 | 58 / 256 / 50 |
| OR / Native | 5.855 | 5.406 | 11 / 2.989 | 8 / 39 / 6 |
| IN / Rocks | 146.105 | 144.651 | 73 / 102.858 | 58 / 256 / 50 |
| IN / Native | 20.175 | 19.198 | 11 / 13.367 | 8 / 39 / 6 |
| IN含NULL / Rocks | 145.226 | 143.731 | 73 / 101.970 | 58 / 256 / 50 |
| IN含NULL / Native | 20.015 | 19.024 | 11 / 13.228 | 8 / 39 / 6 |

relation_filter为注册规则`native_relation_filter_pushdown`，两侧均由相同CBO执行，Native持久表确认为BIGINT PRIMARY KEY/VARCHAR、与Rocks同SQL/同值。Rocks的准备/导入/初始计划合计OR约0.869ms、IN约1.393ms，诊断/提取尾部约0.052/0.061ms；主要差距已落在搜索，尤其该规则整体任务。首轮仅类型的IN诊断曾整体慢化至264.707ms，原始画像保留，不能用它宣称变快。后续应先区分该规则的绑定/过滤事实、片段复制及原生pullup/pushdown成本，核对58组中哪些是合法替代、哪些可能重复推导；尚不能据73次调用直接删除规则、限制候选或认定这些组冗余。

验证：首次六目标13步/82.274秒，规则分项后再13步/81.710秒；最终8项/5秒、0skip，覆盖完整搜索、Rocks冻结/谓词、Native预算/扫描/表达式共享/AVG。Rocks/RBO及CBO十case、Native五case均精确结果且冻结；脚本重核外部只读数据及两套归档模块/源码，均通过。关闭DEBUG的正常四轮ABBA共640计时/1600行精确结果：

| 查询中位ms（OR/点查/非PK/IN/IN含NULL） | A1 | B1 | B2 | A2 |
| --- | --- | --- | --- | --- |
| Rocks CBO | 42/6/7/157/156 | 42/6/7/156/156 | 43/7/7/158/157 | 42/6/7/156/156 |
| Native CBO | 10/5/5/35/35 | 8/3/4/29/29 | 8/3/4/29/29 | 8/3/4/29/29 |
| Rocks RBO | 2/2/5/5/5 | 1/1/4/3/3 | 1/1/4/3/3 | 1/1/4/3/3 |
| Native RBO | 1/1/2/3/3 | 1/1/4/5/5 | 1/1/2/3/2 | 1/1/2/3/3 |

A为上一轮已归档模块，B为本轮模块；源码/模块/数据冻结，各轮两次预热及八次正式。A1与B1控制漂移、先行normal_01共同慢化保留，不报SQL收益；本轮仅完成定位。P0公平性/容量与非PK条件聚合等队列不降级，原设计/预算/默认/残余均未改变。

集成复核：本切片提交`a396f7e4586`后审查并合并远端`d664422b08d`的CSE超大标量树恢复/预付复制改写工作；合并`d2ab0ce3a97`无冲突，六目标实际9步/68.876秒。`integrated_green_01`8项/13秒、0skip，`integrated_cli_01`24项实际RBO/CBO SQL及`integrated_sql_01`五项CBO诊断通过并冻结。独立`integrated_image`保存该模块/源码身份；IN/含NULL仍58组/256表达式/50上下文、73次relation_filter约102.526/101.837ms。OR该轮约77.628ms、该规则44.256ms，点查8.620ms，非PK3.435ms；慢化原样保留，不以诊断重跑推断稳定性能或CSE回退。既有ABBA仍只支持其各自版本，不重跑原640计时/容量长窗；当前Linux及核心C++门未执行。

推送期间远端又增加`f86af18ecaf`的CSE参数路径索引及临时计数内存释放。审查后无冲突合并为`02eb18833df`，六目标实际8步/55.850秒；`final_merge_green_01`8项/14秒、0skip及`final_merge_cli_01`24项RBO/CBO实际SQL冻结通过。`final_integrated_image`另存最终模块/源码，`analyze.py`复核四套镜像及外部只读数据通过。未把此前模块性能归到本次合并，也未因模块更新重跑整套性能/长窗。

## 规则内部归因结果

后续Memo归因：检索既有Memo哈希/判等/输入重映射/组索引重建和当前计时帮助类。扩展同一帮助类的无日志累计模式，六个固定Counter由SelectPlan栈拥有并借给同步Memo；不引入查询上下文依赖、全局或逐调用日志。DEBUG时累计InsertEquivalentPlan、MergeGroups、RebuildExpressionIndex、HashGroupExpression、CopyOperatorWithRemappedInputs、GroupExpressionsEqual，含异常退出；最后统一输出六行。嵌套时间不相加，关闭DEBUG只保留空计数指针，不读时钟。Memo的1000/100000上限、算法、身份、回滚、预算与候选均保持；公共头影响搜索依赖，先真实重建六目标并定向/SQL门，不跑全套或长窗。

Memo分项已定位IN哈希1527次约42.015ms、输入重映射2730次约27.315ms（嵌套），候选计划插入183次约63.211ms、18次索引重建约32.467ms。叶节点借用原型虽然通过11项语义门，但目标重映射仍2730次，未覆盖实际成本，已撤下全部叶节点特殊分支；原型及格式化镜像留F盘。后续[过滤判等复用](Memo过滤判等复用.md)只在两侧原空投影映射、完整输入绑定及identity槽位证明成立时借用冻结过滤器，保留原参数/输出判等及其余全部路径。实际重映射2730→2456，前后完整搜索CSV逐字节相同；正常ABBA无稳定SQL收益声明，详细证据见独立记录。原P0/P1/P2队列保持。

2026-12-16，基于`cf44bd0e289`继续取证。共享现有PlanningCallbackProfiler到`duckdb/logging/planning_callback_profiler.hpp`，删除旧adapter私有头；模板段数保留原两段Rocks日志格式，core生成器使用五段，事实键/发布使用零段总时长。只扩DEBUG取证，不改变原算法、规则资格、候选、预算、残余或事务/存储设计。

产物`F:/db_test_data/storage_tuning_20261213/evidence/filter_internal_profile_20261216a`。`sql_01`定位生成器外缺口，`sql_02`增加同一规则事实键/发布窗口；两轮各15个公共SQL case、60行精确结果及画像冻结通过。下表为第二轮累计墙钟ms：

| 查询/承载 | 生成器次数 | 片段复制 | 准备原节点/事实 | pullup | pushdown | 比较结果 | 冻结候选/清理尾部 | 事实键次数/ms | 发布次数/ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- | --- |
| OR / Rocks | 135 | 1.810 | 0.414 | 0.046 | 6.453 | 0.309 | 1.749 | 168 / 0.077 | 90 / 13.641 |
| OR / Native | 22 | 0.286 | 0.067 | 0.008 | 1.038 | 0.048 | 0.373 | 25 / 0.011 | 12 / 1.166 |
| IN / Rocks | 135 | 3.649 | 1.142 | 0.048 | 44.260 | 0.953 | 3.583 | 168 / 0.079 | 90 / 55.012 |
| IN / Native | 22 | 0.548 | 0.173 | 0.010 | 7.707 | 0.140 | 0.923 | 25 / 0.014 | 12 / 4.936 |

第一轮IN pushdown约44.036ms、复制3.834ms，生成器135次；两轮方向一致。每个生成器窗口有不同阶段，全部135/22次均达到第五标记。每个规则任务可处理多个binding，且发布还覆盖其他调度任务中的同步规则应用/续接，因此135次生成器、90次发布、上一轮73次TRANSFORM不是同一计数；禁止将这些窗口与任务父时间相加冒充独占CPU。pushdown亦可能嵌套事实回调；DEBUG日志写出开销不全在自身total内。当前只能定位到受测函数范围，不能将55ms全部宣称为某个Memo哈希或IO函数。

结论：下一优先细分候选发布中的Memo插入/归一化/判等及组的合并重建，并核对额外合法绑定与重复生成的界限；其次评估反复原生pushdown。事实键不足0.1ms，不据此新增事实缓存。普通候选及原完整校验保持，不通过减少搜索预算、限制候选或删规则求快。P0公平性/容量、非PK条件聚合及其余P1/P2继续。

验证：六目标14步/55.020秒，发布窗口补齐后8步/55.616秒；8项/5秒、0skip覆盖完整搜索、Rocks谓词/冻结及Native预算/下推/CSE/AVG，24项实际RBO/CBO SQL通过。四轮正常ABBA共640计时/1600行精确结果均冻结，A为此前最终集成镜像、B为本轮发布画像镜像：

| 中位ms（OR/点查/非PK/IN/IN含NULL） | A1 | B1 | B2 | A2 |
| --- | --- | --- | --- | --- |
| Rocks CBO | 44/7/7/160/160 | 43/6.5/7/161/159 | 42/6/7/156/156 | 51/8/7/163.5/160.5 |
| Native CBO | 11/5/5/36/35 | 15/6/6.5/52/52 | 8/3/4/30/30 | 8/3/4/29/29 |
| Rocks RBO | 1/1/4/3/3 | 1/1/4/3/3 | 1.5/1/4/3.5/3 | 1/1/4/4/3 |
| Native RBO | 1/1/2/3/3 | 1/1/2/3/3 | 1/1/2/3/3 | 1/1/2/3/3 |

B1 Native共同慢化和A2 Rocks OR慢化均保留，不报稳定SQL/CPU收益或所有控制零回退。`analyze.py`/`summary.json`核对30诊断窗口、原Rocks日志格式、两套模块/源码镜像、各run冻结及外部只读数据通过；只作归因，不跨版本宣称性能。Linux/核心C++未执行，没有重跑容量或600秒窗口。

原完整搜索探针在搜索后额外调用候选回调，不用于实际SQL回调次数或时间归因。本轮沿用公共SQL重放、只读32768行数据及既有DEBUG Logger/Profiler，在真实规划窗口记录lookup与work回调。lookup的p0为资格/冻结表达式及键集准备累计时间，p1含工作量估算；work的p0含缓存查找/事实捕获，p1再含列解析/工作区准备；total为整个回调。各标记均为入口起累计纳秒，未到达标记为0；lookup包含work，禁止相加冒充独立CPU。拒绝/异常退出也记录，日志写入失败不覆盖查询结果。关闭DEBUG不启动时钟、不格式化消息。原缓存、成本、资格、格式与预算保持。

定向验证覆盖原编译谓词、lookup冻结及完整搜索；实际SQL覆盖OR、128键IN、点查和非PK条件聚合，先预热再独立诊断，日志与正常计时分开。仅作成本归因，不宣称性能提升；不重跑容量或600秒公平性窗口。产物继续放F盘独立目录，后续依据测量再决定算法改动。

本轮完成：六目标实际8步重建24.758秒，3项谓词/SQL/lookup门及1项完整搜索均通过、0skip。`planning_callback_sql_01`因Shell默认日志sink不可查询而失败，原run保留；v2在开启日志前显式选memory sink，`planning_callback_sql_02`十个case、40行精确结果/十份画像通过。诊断产物及独立模块/源码镜像在`F:/db_test_data/storage_tuning_20261213/evidence/planning_callbacks_20261216a`，`analyze.py`/`summary.json`核对源/模块/只读数据哈希及回调格式，不使用额外手工调用候选的旧探针作为实际SQL耗时。

| 实际CBO SQL | physical_planner父阶段ms | work次数/总ms | lookup次数/总ms |
| --- | ---: | ---: | ---: |
| 小OR | 43.017 | 71 / 0.640 | 12 / 0.140 |
| 单点 | 11.259 | 43 / 1.198 | 7 / 0.143 |
| 非PK length条件聚合 | 3.522 | 20 / 0.473 | 4 / 0.003 |
| 128键IN | 144.199 | 71 / 0.615 | 12 / 0.658 |
| 同IN含NULL | 143.022 | 71 / 0.609 | 12 / 0.660 |

work包含首次事实捕获；IN的p0累计约0.432ms，后续列准备约0.059ms，整个work仍约0.615ms。lookup的p0键集/冻结准备约0.457ms，total约0.658ms。嵌套时间不相加，记录为墙钟而非独占CPU；Logger写出成本亦不全部包含于total。即使整体消除这些回调，其上限仍远小于IN父阶段约144ms，不能据此优先新增元数据缓存或改变lookup成本。下一细分CBO搜索、表达式处理及其余候选构建；尚未将差额定位到某个具体函数。

关闭DEBUG的`planning_callback_normal_01`四case、400行/160计时通过，正常中位Rocks RBO五查询1/1/4/3/3ms、CBO43/7/7/155/155ms，Native RBO1/1/2/3/3ms、CBO8/3/4/28/28ms。个别CBO计时慢化保留；只作可运行性及量级核对，没有用单轮代替ABBA宣布增益/零回退。全部冻结输入（含外部只读数据）在完整搜索门后复算仍一致；Linux及核心C++门未执行。P0公平性/更广容量、其他P1/P2与原设计边界保持。
