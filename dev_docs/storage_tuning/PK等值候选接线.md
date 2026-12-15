# PK等值候选接线

2026-12-15；常量等值候选局部门通过，整体SQL关键路径继续。依据SQL主键供数画像：现有索引批取约0.1ms量级，而SQL命中约2.9ms，SQL目前未提供索引访问候选。继续P2接线，保留普通/分阶段候选并由CBO比较成本；不改优化器默认、PK/bitmap/Delta/Base格式或事务设计。

检索复用：TableScanPlan冻结Bind及原生计划预检/构造、Rocks FrozenScanFilters及源事实缓存、StorageSnapshot::LookupColumns、原NativeCostModel和多tablet范围。缺口是缺乏明确PK候选角色、索引访问计价与相应执行入口，不借staged名称强选另一访问路径。扩展同族源计划回调/成本与既有源执行，不造独立执行引擎。

先加真实SQL RED（BIGINT/VARCHAR、命中/NULL payload/未命中、重复投影/count/参数重绑），保持完整原生oracle。后续实现常量必要等值资格、冻结验证、所有tablet访问、完整残余原生过滤及结果所有权；缺统计/预算/不合资格仍保留普通扫描。lookup API空非PK投影的旧默认全列语义保持；新源通过显式请求选项关闭扩展，PK-only仅取PK，仍读取原Base/可见性而非index-only。

初步验证范围：测试bundle RED；生产改动后六目标真实依赖构建，新增门及既有冻结/参数/私有视图/预算/bitmap/多tablet/行目标保底门。先有界功能和工作量，完成后再用现有operations模式补CBO口径；RBO原成绩单列，不以只开CBO的结果冒充当前默认改善。不跑600秒或容量全清单，T4原职责、缓存A/B和T6延期不越界。数据及原始证据放F:/db_test_data/storage_tuning_20261213。

RED记录：首档单事务32768行导入先触发原资源预算，不能作为访问路径RED；修正为1024行批次且未调预算，pk_sql_lookup_red_02真实复现结果正确但read_mode=full。RED源/测试模块归档evidence/pk_sql_lookup_20261215a/red。接线新增LOOKUP_TABLE_SCAN角色，复用原计划构造/冻结Bind和回调状态；基于原完整布局事实按tablet/投影最大列页及Delta块估计两遍读取，不将索引访问冒充Base读取。BIGINT/二进制VARCHAR必要常量等值先行，无rowid/动态/不稳定或可抛错原生条件；所有原生过滤保留。结果不借用批取缓冲逃逸，字符串深复制至原生输出后才释放原workspace。公共TableFunction/工作量头变化，需六目标真实依赖构建，不接受异常no-work。


同CBO回归取证补充：532480行operations的CBO模式已通过474条/独立画像，但不能与历史RBO直接比较；当前CBO命中约11.6ms，需区分既有CBO规划成本。复用原实际CLI收集器扩展通用sql_replay输入（既有模式保持），冻结各自匹配的exe/dll/rocks模块及同一持久32768行数据，READ_ONLY查询、相同CBO/预算/预热，按旧/新/新/旧四进程。用CLI原生.timer记录，逐条完整CSV核验，包含命中/未命中及Native点读/非PK扫描控制。3位小数计时分辨率有限，若落在噪声内只认工作量及无明显回退，不宣称稳定速度；25秒单进程边界不替代查询取消。该最小数据可能仍有已提交Pending Base，不冒充原532480行手工单Base同档；不新增框架或改生产默认，不再跑长窗/容量矩阵。

画像合同复核：原ScanReadMetrics不覆盖LookupColumns，不能把初始化的0值伪装成零解码。因此PK source仅输出既有StorageReadMetrics的独立rocks_scan.lookup字段、逻辑API请求数和原生行数，不输出不适用的rocks_scan.total。原normal/full/staged指标保持，诊断runner按实际访问角色验证。早期原型含不适用的total零值，原记录保留且不得用于解码下降结论。

完整投影边界：原型按旧空投影全列语义过取，可能使PK-only因不需要的大列触发预算。最终扩展ReadRequestOptions.lookup_all_values_when_projection_empty（默认true保留旧调用），新源明确false；沿原LookupColumnsData实现选择所需列，未新增读取通路。成本只计所需列；双tablet/8192B值门增加300KiB有界验证：默认全列拒绝，显式PK-only成功，未放宽预算。新源仍读原PK Base并校验返回PK/类型/位置，保留bitmap/Delta可见性，不是index-only。布局估计一次遍历配合列查找，避免逐列重扫；临时数组计入原workspace。H=1实现本地计划，H>1不注册新候选并保留既有通路，未做分布式验收。


## 局部门结果与限制

新增LOOKUP_TABLE_SCAN保留TABLE_SCAN/STAGED_TABLE_SCAN，由现有CBO提供器/成本模型竞争；普通GET绑定有必要PK等值、完整稳定原生过滤、原BIGINT/二进制VARCHAR类型及有界可信布局时才提供候选。参数在规划捕获时冻结，绑定校验仍共用原函数/列/投影/类型/过滤/依赖与active-facts合同；rowid、动态/多列过滤、不稳定或可抛错条件及不可捕获事实保留普通合法路径。原键编码器验证SQL常量是否在既有1024B索引合同内，过长比较回退，不变成SQL错误；空字符串以optional工作请求区分0B键和未请求估计。

执行沿原StorageSnapshot::LookupColumns逐tablet读取；完整残余原生过滤保留，PK/类型/位置不匹配拒绝，批取聚集时字符串已复制入独立向量，扫描按投影引用这些向量，释放批取元数据后保留结果缓冲区。原先再写入输出缓存的实现会在重置时破坏已返回的向量，见[保留输出修复与回归](../new_optimizer/gporca_alignment_a5_family_audit.md#主键查找的保留输出)。没有数据/索引/bitmap/事务格式变化，没有重试或资源放宽。PK-only显式投影避免读取未请求值；旧API默认空投影仍全列。旧精确扫描指标不覆盖批取，最终分开报告lookup的原API页/字节与成功逻辑请求数，不把未采集字段记作零工作。

pk_sql_lookup_projection_green_01：9项/17秒、0skip、冻结通过，覆盖两类PK的命中/NULL payload/未命中、重复投影/COUNT、PREPARE不同参数、私有更新回滚、提交更新/删除/重插及旧快照、RBO保底；独立冻结门覆盖改变key/projection拒绝、双tablet（仅第二个命中、实际请求2）、8192B输出跨EOF/状态释放保持、低内存失败后不能恢复，以及300KiB显式PK-only成功/默认全列拒绝。相邻门含staged候选、local owner、ANALYZE、原PK pin与CBO固定点。实际SQL/原生调用覆盖，不当作核心C++成本/搜索全套验收；该开关仍OFF。

公共TableFunction/工作量头改动已真实重编依赖：green_build_02最终278步/526.362秒；后续ReadRequestOptions追加兼容默认选项真实69步/145.895秒，完成接线后11步/48.202秒；六目标始终包含exe/dll/扩展和两个测试bundle。green_build_01因uint32/uint64 MaxValue模板不匹配失败，修正后保留日志。早期夹具单事务32k超预算、跨两数据库写事务及外层stdout GBK编码错误均已分开记录；没有改产品预算/单库事务规则或覆盖原run。projection_build_01仅完成请求选项声明/默认实现，辅助编辑脚本断言中断，projection_build_02才完成源/成本/测试接线，二者不混为同一阶段证据。

532480行原operations夹具新增仅PK读段CBO开关（写入/后续API仍原方式）：pk_sql_lookup_cbo_01与独立指标合同pk_sql_lookup_metrics_01各474正常记录/14组及6份执行后树通过。第一档命中Rocks/native约11.600/1.599ms、未命中10.241/1.483ms、128行LEFT JOIN86.882/46.313ms；不能与旧RBO2.9/0.4ms作实现A/B。查询0确实pk_lookup、原生只滤1行，查询2仍为普通/上层原生过滤，不宣称批量关联完成，也不把规划总差额全归某一步。初始全列SQL/API兼容和独立指标均保存各自模块身份。

为核对同CBO回归，复用实际CLI收集器增加通用sql_replay：旧匹配模块取自wide_variable_20261215a/projection_merged，新模块匹配当前源码；同一32768行持久数据、READ_ONLY、CBO/100000预算、2预热+4正常、旧/新/新/旧。每组8正常样本、逐条完整CSV、数据和模块冻结通过；执行后另存两份计划，旧为full、新为pk_lookup。CLI real计时分辨率1ms：命中均3ms，未命中旧5.5/新6ms且都落在旧5–6ms范围，Native点读均2ms、非PK扫描均8ms；无可归因超噪声回退，不宣称稳定速度收益。第一旧进程冷启动不能与其余进程比较。此小档仍是已提交Pending Base，不冒充原大档单外置Base；只作为回归/路径证据。

CLI seed第一档漏-unsigned在LOAD处失败，第二档exit0生成数据但CHECKPOINT输出Success与检查器预期空输出不符；原FAIL保留、reviewed_result.json逐项复核，后续48行/每进程完整结果验证实际数据，没有重跑CREATE覆盖。原型total零计数不用于解码收益；新lookup读仍可能解码原页，不能从旧base_rows_decoded2048与新不适用字段推导零解码。

证据F:/db_test_data/storage_tuning_20261213：runs/pk_sql_lookup_*，归档evidence/pk_sql_lookup_20261215a/{red,first_candidate,pre_merge,final,build_logs}，正常样本与摘要summary.json、CLI输入cli_*.json。后续仅诊断指标/投影语义/布局扫描变化保持独立构建和模块身份；未机械重复ABBA/600秒/容量全矩阵。

## 共享分支后续合并门

已审查48d73c44eb7之前的共享CBO切片：dense COUNT/整数终结计价、保留投影来源、减少sample/limited-distinct统计副本、仅分离引用外层列、CSE可见性不足两次时省去计数及搜索阶段测试。与本候选的独立索引工作量字段共存，不能覆盖任一方成本/能力。合并后真实六目标依赖重建，定向本9项加source/facts相关门，实际CLI复用cte_stats（37项）覆盖RBO/CBO聚合、CTE/参数/相关子查询/错误恢复，另跑新投影28项只在实际未知项需要时补；不自动重跑大容量或长期公平性。成本数值/搜索C++开关OFF的缺口明确保留。

剩余：默认RBO SQL访问能力/规划开销，IN/多键与JOIN批取成本/资格，动态过滤/T4边界，缓存A/B及T6延期。此候选不是整条PK路径对齐，更不关闭P0原无trace公平性失败与更广容量/长稳、P1非PK条件/聚合或P2写入维护。


合并门完成：独立实现f5c749684b5。第一组共享切片合并07d1bbb7653，实际22步/116.316秒重建，15项/26秒、0skip/冻结，37项实际CLI及旧/新执行后profile角色验证通过；新源只有lookup专属指标，未输出不适用的scan.total。后续又审查并合并ee9e332e594之前统计来源/seed/聚合输入复用、声明列槽到上下文规范化及CTE flat向量/validity/next-fit块计价为6d57465e37c。保留双方索引/聚合/CTE计价，真实六目标13步/80.471秒重建，pk_sql_lookup_context_merge_green_01为15项/26秒、0skip/冻结，pk_sql_lookup_context_merge_cli_01实际37项/冻结通过。最终模块、配置、相应源码和CLI归档context_merged，构建日志build_logs；原型/正常A/B/早期CBO大档仍保持各自身份，不改写成最终合并性能。

最后的Touched-line格式调整只涉及空白，合并构建已真实覆盖。两个新公共请求/候选字段及原核心聚合/CTE结构的实际编译闭包均已重建，不以no-work证明ABI。核心成本/搜索C++仍OFF；未宣称远端Linux测试或整体验收。正常CLI计时精度/样本范围不足稳定速度声明，当前可核验收益是访问能力与避免旧逐行存储谓词路径、完整投影及预算正确性；尚不宣称整段解码消失、规划成本消失、默认SQL提速或整体对齐。

正常push遇共享分支继续前移而被fetch-first拒绝；已审查d4dd3326d92的CTE字符串描述符/等长heap计价并合并为ea9e96e1877，未覆盖双方改动。真实六目标8步/53.371秒；4项PK/冻结/事实相邻门8秒、0skip/冻结，既有cte_stats实际37项通过，另用通用sql_replay补CBO/RBO各一项4096行/64字符物化CTE，完整分组值/类型通过。模块及相应collector独立归档string_cte_merged，旧正常计时身份不改；成本数值C++/Linux仍未在本机运行。

发布前又正常合并60a53891dce的等长字符串heap按整串分块修复，30b0efe9063已成功push。六目标8步/53.033秒真实重建，pk_sql_lookup_cte_boundary_merge_green_01两项PK/冻结门6秒、0skip/冻结通过；pk_sql_lookup_cte_boundary_merge_cli_01为两优化器的64/1000字符物化CTE共4项，含跨块长串的完整min/max、长度总量、行数/ID总量/类型，均通过。最终模块cte_boundary_merged独立归档，既有15/37项门仍保留对应集成身份；无新的性能结论或整体完成声明。
