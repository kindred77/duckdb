# 累计 Delta 覆盖更新向量复用

2026-12-16，P0/P1 进行中；向量移动原型未接受，生产保留原合并路径，仅落地散写计数与既有探针扩展。继承[累计Delta写入工作量](累计Delta写入工作量.md)的全部格式、原子提交、版本与普通 Native 128MiB/原膨胀公式合同。

检索 StageGroupData、DecodeColumnPage、ScatterStorageColumn 和现有 wide_delta_write_probe_smoke：旧累计 Delta 完整解码后，总会再向新向量散写全部旧值。若本次位置均已存在，位置集合不变，原解码向量可直接作为合并接收器；新增位置仍走原扩展/散写路径。复用原 Vector 移动所有权，不新增缓存或编码格式。完整校验、输入覆盖、重新编码及逐字节相等省 PUT 保持，scratch 上界不降低。

先记录实际旧值/输入散写数量，并以已有三列 NULL/空串/长串/负零测试要求覆盖更新旧值散写为零，形成 RED；再修改接收器。沿现有宽表探针增加两项 CSV 计数，验证新增位置回退与覆盖更新，复用其同步写、全值/类型、旧快照、rewrite 和 reopen 校验。公共指标头改动须真实重建六目标；独占构建和测量，不并行运行其他测试。

产物根：F:/db_test_data/storage_tuning_20261213/evidence/delta_vector_reuse_20261216a。当前尚未验收；不宣称墙钟改善或整体对齐。只执行受影响定向与原受控小档，不重跑容量、600秒、公平性或全领域测试。

## 当前验证

red_build_01 六目标真实69步/154.212秒完成；公共 StorageWriteMetrics 依赖的生产模块及所有 Rocks 测试对象重建。第一次 red_01 在链接完成前错误启动，使用旧测试模块，已标 INVALID，不计证据；完成后 red_02 冻结通过检查并在新增断言 9==0 处准确失败。

原实现 control_a1 小档完整通过（1项27秒）：同值128行的旧值散写7164、输入2304；新位置128行同为7164/2304，新位置1行为7164/18，单列新位置128行为398/128。Prepare 的 mutation/serialized_bytes 仍分别为59/7136107、59/5356628、8/3063503、41/10029，不改变拒绝合同。

修改仅将完整解码的私有 Vector 在位置并集基数不增加时移动到 merged；基数增加仍原路径。green_build_01 六目标真实6步/25.104秒；green_01 为15项28秒、0skip、输入/模块冻结通过，覆盖原累计Delta/绝对ordinal、private及NULL、读资源、Prepare失败、宽值预算与staged SQL。受控宽表同夹具ABBA进行中，原生oracle、全值类型/旧快照/rewrite/reopen及读取控制均保留；尚未据计数或单轮时间宣称加速。

## 性能门与处置

同机同夹具 control_a1 → candidate_b1 → candidate_b2 → control_a2 均通过全12阶段、24条件聚合、同步提交、旧快照/rewrite/reopen 和冻结；每进程每查询2预热/4正常。两侧8个正常样本中位（微秒）：同值提交46077.5/56126；等长改单行142153/131845.5；PK读56202/63537.5；非PK条件聚合5841/10720.5。候选旧值散写7164→0，输入2304及全部Prepare mutation/bytes/准入结果与control逐项一致；新位置回退三档旧值散写7164/7164/398保持。

候选B2全进程WS峰321437696B低于A1的350429184B；这些含准备/oracle，不能分配为合并步骤成本。B2读取控制和同值提交一起变慢，不能凭墙钟猜测锁、I/O或原型本身，也不能用计数下降覆盖墙钟反证。当前没有充分证据排除可归因回退，向量移动未达到接受门，已从生产及新增断言撤下；完整candidate.patch、源/六模块镜像、RED/GREEN及四批原始证据保留F盘。

当前交付只有两个每批散写计数和既有宽表Prepare CSV的两列，无每行计时/新缓存/新格式或行为变化。方向继续活跃：下一步复用既有ThreadCPUTimeNs/ProcessCPUTime及Prepare-ROLLBACK探针，独立定位Decode/旧值复制/Encode/Native准备的CPU及峰值，避免把sync/LSM等待当作复制成本。先确认其绝对成本与收益上限，再决定替代接收器；不重复相同ABBA求绿，不关闭累计Delta新位置写放大或既有P0/P1/P2待办。

集成前先审查远端3260a831e52的代表投影统计复用（无外部scope、canonical child身份/当前布局验证，保持保守回退）。正常合并后只补受影响存储与实际CBO SQL定向，原型四轮保持独立镜像身份，不重跑长窗/容量。

## 当前交付集成验证

计数与证据提交658bfe0d35b，正常合并远端为56b8092096f；六目标15步/77.041秒真实重编重链，未在链接完成前启动本轮验证。integrated_green_01 为12项21秒/0skip/冻结通过，含原累计Delta/NULL/Prepare失败及两PK类型、旧快照/保留输出、三source竞争和staged SQL；integrated_cli_01 原37项实际SQL（CTE计算/多消费者/NULL、RBO/CBO及统计关闭）全部通过并冻结。本机core C++仍OFF、Linux未运行，不引用远端统计单元为本机通过。

最终source/六模块/cache、统计源及三批构建日志分别归档integrated与build_logs。该生产版本保留原旧值散写路径；prototype的15项GREEN及四轮ABBA仅用于原型评价，未冒充最终优化验收。无需因集成无关统计改动重跑旧容量/长窗或重复本原型计时。

再次push因远端前进被拒，审查7e7efffeded与原压缩/分区资格条件一致后正常合并为3339bee6a29：只将无group、保序、grouping sets/functions等既有不适用条件前置root predicate，避免无效匹配。六目标8步55.329秒、3项12秒定向及37项实际CLI全部冻结通过；本机core C++仍OFF。源/模块另存aggregate_root_integrated，原型计时不变，不重复容量/长窗。

第二次push遇远端a42968ea6e7，审查AggregateFilterExtractor与原FilterPushdown职责后正常合并f1a2fd32d0f：无有效聚合FILTER的惰性region免建片段，原输入/不透明孩子谓词保持。六目标8步53.395秒、3项12秒/0skip及6项RBO/CBO实际SQL（全部FILTER、混合FILTER、输入WHERE+GROUP+HAVING）冻结通过；模块/源另存filter_integrated。本机core C++仍OFF，未重跑原型或容量。


## 下一步：Prepare-ROLLBACK CPU 诊断

复用原宽表write_probe与ThreadCPUTimeNs/ProcessCPUTimeNs，不在生产每行加计时。仅原测试环境值cpu启用，每种原Prepare案例2预热+8正常，分别测显式事务内SQL Stage（含绑定/规划/扫描/合并）、Prepare、释放Prepared+Rollback；这些窗口不包含sync提交，不以Stage总成本冒充纯Delta复制成本。原Prepare批指标与全值/旧快照/rewrite/reopen校验不变；后续原sync片段在此模式只作语义检查，不作为正常性能样本。CPU时钟精度可能使单窗口为0，聚合样本如实保留；进程CPU含后台线程，不能等同单调用CPU。

只运行既有8192行小档一次，确认主要成本后再决定是否需要生产函数级诊断或重新评估替代接收器；不重新跑旧ABBA/容量/600秒。测试bundle单目标重编，源/driver/模块冻结后独占运行；新增CSV用原F盘runner校验形状和各case/phase/sample完整性。旧模式只执行原一次probe且不调用CPU时钟。

probe_01已通过1项23秒/96条CPU窗口及原全值门：四档Stage中位29.594/22.203/6.799/26.811ms，Prepare6.451/4.626/1.648/0.046ms，Rollback0.592/0.820/0.259/0.033ms。CPU有15.625ms量化，单窗进程/线程可不同，保留原值，不能用0判无CPU。Stage包含SQL绑定/规划/扫描/Delta写，尚不能定位其中一项。为补这项具体缺口，复用CaptureStorageOperatorProfile，在每case第一个预热阶段单独采一次原Profiler，正式8轮前关闭；增加wide_stage_work CSV，不再造计数/画像通路。仅补同小档一次，测量与profile分列，不作为正常ABBA或纯复制结果。

CPU+profile小档profile_01一项22秒通过，96条CPU记录/4case算子与scan计数及全12阶段/24查询通过并冻结。下一步只补一次原非CPU write_probe 小档，核对单次Prepare/原16条正常计时仍存在且不生成CPU/profile文件，验证新增模式隔离；不作性能比较或重跑原容量。

legacy_probe_01原非CPU小档24秒通过；新增模式隔离待文件清单核对。profile_01提示尚缺同一次查询的规划/执行总阶段，不能用单次operator时间减正式中位数来推断缺口。将第一次预热的原Profiler设detailed并保存完整RenderProfile(json)，其余正常CPU窗口仍关闭Profiler；只补一次该诊断小档，保留全部早期版本，不拿不同画像轮次互相相减。后续从完整JSON离线归因，避免继续零散补画像。


## CPU 与完整画像结论（2026-12-16）

最终detailed_profile_01从独立final_image运行，1项29秒、96条正式CPU窗口、4份完整detailed JSON和各case算子计数通过；原12阶段全值/类型、24条件聚合、旧快照/rewrite/reopen与冻结/采样门保持。第一次profile预热与正式CPU时间分列；不将不同轮次或不同版本相减。正式8窗口Stage/Prepare/Rollback中位（ms）如下：

| 情况 | Stage（SQL完整执行、无commit） | Prepare | Rollback |
| --- | --- | --- | --- |
| 全列新位置128行 | 34.035 | 9.815 | 1.019 |
| 全列新位置1行 | 24.401 | 4.933 | 0.883 |
| 单列新位置128行 | 10.370 | 2.011 | 0.300 |
| 全列同值128行 | 29.861 | 0.045 | 0.038 |

同一次detailed同值画像：query总34.337ms；parser2.779ms、binding7.437ms（planner子项）、optimizer总6.150ms；UPDATE8.112ms、两PROJECTION合计3.699ms、TABLE_SCAN1.948ms。query.cpu_time为原Profiler算子和约13.778ms，不当OS实际线程CPU或端到端CPU。binding是planner子项、各optimizer项属于optimizer总，禁止重复相加。该数据证明完整Stage还包含显著公共解析/绑定/优化成本，不能把约30ms全部当成Delta编码；也不把单次预热画像当热态稳定速度。

原非CPU legacy_probe_01一项24秒通过，原Prepare四行/16正常样本保留，不生成wide_prepare_cpu或wide_stage文件。AST实算43个旧模式的归一化映射、参数和环境完全相同。生产五模块及CMakeCache逐SHA等于上一accepted filter_integrated，仅测试bundle变化；本轮没有改生产、格式或额度，不因其重跑全领域/容量/600秒。

F盘evidence/delta_prepare_cpu_20261216a保存最终源码/六模块/cache、driver、summary、patch和三次构建日志；各run各自原始数据保留。probe_01和profile_01是先前诊断版本，最终完整画像只绑定final_image，不冒称之前模块仍存。core C++仍OFF，Linux未运行。

下一优先动作：用原fixture和oracle补原生同SQL的显式Stage/rollback及同次完整画像，并核实Rocks PREPARE在原schema/快照/版本护栏下的复用行为。先区分两侧公共规划与存储差距，再选择通用机制；不按查询文本加特判，不放宽重绑定/冻结校验，不变更T4/T6及缓存边界。累计Delta旧值复制方向保持活跃，但约8ms UPDATE总时间不是复制本身的已证成本，先避免继续围绕小副本盲改。

诊断提交64538bbf6b6，推送前远端增加b664a826c42/ad25237dd57：审查后正常合并为b38165d2aa4，已应用scan predicates不单独触发region重写，原复杂callback/非leaf/输入谓词路径保留。六目标真实8步56.096秒，merge_green_01三项12秒/0skip及merge_cli_01六项RBO/CBO的FILTER/WHERE/GROUP/HAVING实际SQL全部冻结通过。本机core C++仍OFF，Linux未运行；新模块/源另存integrated，不重跑本CPU诊断或冒充新链接性能。


## 原生与 PREPARE 对照计划（2026-12-16）

上一轮为有效进展：证明完整Stage包含公共SQL成本，而非纯Delta。继续复用原8192行宽表、同Native oracle、原四种patch及CPU/Profiler/全值验证。新增测试环境值compare，旧cpu/普通模式保持。每case四条路径：Rocks直接SQL、Native直接SQL、Rocks C++ PREPARE、Native C++ PREPARE；各2预热+8正式。PREPARE编译首次成本另列，不藏进执行收益；原catalog schema_version、语句、快照/表版本和重绑定机制不改。仅Rocks调用其原PrepareCommit，Native没有等价API，不填0伪装可比。

每路径首次预热单独detailed画像、正式前关闭；每次核对affected rows，首次事务内全列改后值与同case Rocks直接SQL逐值/类型核对，全部rollback，最后原全12阶段/24查询及旧快照/rewrite/reopen继续。诊断顺序不是版本ABBA，不据其单轮差额宣称稳定收益/整体对齐；prepared画像必须检查是否实际重用/重绑定，不能凭耗时猜测。原四行Prepare批指标/96条CPU记录保持，另存320条带path的窗口、8个首次编译及16份画像。只有benchmark bundle修改，无生产/格式/预算变更。

仅补此小档一次，所有产物F:/db_test_data/storage_tuning_20261213/evidence/delta_stage_compare_20261216a。构建/测量独占，先冻结源码/driver/六模块，补旧模式映射静态审计；必要时只因具体失败修复再跑，不重跑容量/600秒或旧ABBA。范围不足不关P0/P1/P2与原缓存/T4/T6待办。

compare_01首个冻结FAIL：全列128新位置暂存成功后，同事务全列SELECT在Storage scan Delta workspace处拒绝，未形成对照窗口，不计性能成功。原始数据/源/模块保留final_image（此名仅当时镜像名，不代表验收）。按P0前移排查，先在原错误补requested/page/used/limit数字，保持原128MiB与所有计算不变，补同小档一次定位真实拒绝边界；不缩窄全值校验、不扩大额度、不抹掉FAIL。该错误诊断触及storage_domain.cpp，按真实六目标重建并单列镜像。


### P0 原型：有界筛选输出与整页租约分离

workspace_01保留原FAIL，数字为requested1104764/page96437156/used133892140/limit134217728；其中当前页以外仍保留37454984字节。检索ColumnScanCursor::Step/Read、PublishScanOutput、VectorStringBuffer::CopyInternal：筛选后的dictionary/reference仍持完整页state/租约，后续页需要自己的解码峰值。复用原VectorOperations::Copy（字符串AddBlob深拷贝）、ReserveCursor、Reservation及ReadOwnerHolder，不另建缓存/额度池。

拟仅普通无row-target输出、含VARCHAR、页已消费完且行数小于物理页时，计算原4倍payload/256字节控制上界。只有新输出上界小于省下的旧页租约时才尝试复制；先同时准入新workspace与host保留，旧页及其任何外部引用继续持有原租约，实际深拷贝完成后才替换当前scanned。新输出不链接旧page parent；allocation不足保留原引用路径，取消/损坏不转成功。保留输出/取消不会提前返还额度。普通Native写128MiB/原膨胀公式与读取128MiB皆不变；固定宽度、全页、未读完页、row-target及staged路径不施工。现有scan_rows_copied改记真实复制行数，增加实际新租约字节，不能仍写0。

此为本地输出所有权实现，不改table/tablet/RG/ordinal、格式、可见性或读取谓词/残余职责，不涉及待决缓存A/B。H=1/H>1均限本地请求lease及复制缓冲，无跨节点身份或调度新增。额外复制峰值受原硬预算限制，空间收益须超过新增copy上界；墙钟/CPU代价需单列并补受影响读控制，不能单凭OOM变绿验收。

先用原全列私有SELECT的FAIL作RED，同时新增直接source测试核对NULL/空/NUL+Unicode长串、output.Reset/EOF/关闭local与global后保留值及host占用不留整页。公共头方法新增需六目标真实依赖闭包重建。GREEN之后补既有source预算/owner/private/staged及受影响正常读对照；不跑全领域/旧600秒或容量全矩阵。


filtered_output_green_build_01公共头闭包69步/150.300秒。owner_green_01原profile source通过，但新owner夹具在事务外Catalog::GetCatalog取Domain触发ActiveTransaction内部错误，属于夹具错误，已补显式Begin/Commit包围；不记生产RED。原型compare_green_01越过原128行全列SELECT并完成该case四路径，后在changed_1的同事务全列PK SELECT发现另一个真实拒绝Lookup page exceeds workspace；FAIL与原型镜像保留，不缩列或改用scan绕过。

第二处检索LookupColumnsData/ReadData：该调用无ReadDataCache，每列Base/Delta解码与复制顺序执行，但仍按sum(rows*512+(16+4*m)*bytes)预留，Base也仍按sum((16+4*m)*bytes)累加。扩展此前已验证的普通读取生命周期算法：Base为sum((4+4*m)*bytes)+12*max(bytes)；Delta为sum(4*m*bytes)+max(rows*512+16*bytes)，m仍原重复ordinal倍数。保留所有resident批与gather输出/PK/metadata计价，无新增默认值/准入例外；仅无缓存lookup调用受益，不改cached/preflight/T4。对同一changed_1全列私有SELECT做RED→GREEN，补原PK批读/重复/NULL/预算/private相邻。


private_wide_lookup_green_build_01六目标9步52.452秒；private_wide_read_green_01为11项相邻通过，owner新测试的绝对manager baseline界限差72字节，受首次源初始化控制对象影响，不能将它当整页泄漏证据。改测同一retained.Destroy前后的释放量：至少释放实际compact租约，小于原64行字符串载荷（若仍持整页旧host租约会远超该界限）；同时保留全部值/类型与EOF/reset/关闭检查，不按观察值增加容差。

private_wide_compare_green_01从private_wide_read_prototype_image完成1项34秒，原四case/四路径/320窗口、8编译/16画像、全列事务内值对拍、原12阶段/24查询/旧快照/rewrite/reopen全部通过且冻结。原128行scan和1行PK两个FAIL均越过；仍为诊断，不能据其固定顺序声明稳定速度。下一步新owner释放量门及原budget/cancel/损坏/重复相邻，然后同夹具非CPU ABBA核对新增复制的真实成本，不把通过OOM当性能验收。


正常同夹具ABBA四批均通过。两侧8样本/q的中位（us）：同值65834/58148、改单列一行147409/159841.5、PK49848.5/47937.5、非PK聚合6457/10437.5。非PK旧A1/A2进程中位5.813/13.192ms，新B1/B2为10.469/10.351ms；旧进程漂移很大，但不能据此直接宣布无回退。clean画像确认新增397行复制/1249504字节新租约（非实际payload/RSS），其余五类clean查询0复制。

为处理这项具体反证，只复用旧read_control_abba与原实际CLI驱动，在原8192行/三次dense ACK后只读Delta现场做原query的READ_ONLY四进程控制，各2预热+8正常；没有本fixture的同步更新/LSM写入竞争。原值/native oracle与输入冻结保留。不重跑同一wide ABBA求绿；若静态对照仍有可归因回退，则继续改实现。最终将指标明确命名compact_output_reserved_bytes，避免把保留上界当实际复制字节，并把普通/非target适用条件加到cursor API内部；不改变已测正常路径的资格与计算。后两项补六目标构建与owner/相邻门即可，不因名称变化重复正常ABBA。

本轮两个P0读取修复、最终资源/owner/性能门与同SQL/PREPARE结论已汇总到[私有宽表读取容量](私有宽表读取容量.md)及检查点；本文件保留诊断过程与原型失败，不把先前向量移动未接受结论改写为已接受。
