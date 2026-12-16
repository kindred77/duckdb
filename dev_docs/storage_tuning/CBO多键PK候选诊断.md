# CBO多键PK候选诊断与绑定固定点修正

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
