# Delta编码缓冲优化

2026-12-16，P1/T3/T5a，局部资源门通过。沿用原table/tablet/RG/ordinal、累计Delta、持久bitmap与不可变Base；不改格式、完整旧值验证、同步提交、UNKNOWN或原资源准入公式。

## 依据与复用

同SQL/PREPARE对照见[私有宽表读取容量](私有宽表读取容量.md)。Stage仍有存储侧CPU差距，但不能把公共解析/绑定/优化计时归为Delta成本。当前EncodeDeltaRecord先调用EncodeColumnPage分配/清零payload，再分配并清零完整record，最后复制payload并转换原NULL位图：两个payload相关分配、一次多余payload清零与一次整段复制。

检索并复用base_codec.cpp的类型注册表、ColumnPageDecodedSize、codec.encode，以及delta_store.cpp的原列页封装和test_scan_predicates.cpp已有计数Allocator。不另建类型编码器、缓存或资源权威。扩展公共编码入口以接受私有目的缓冲分配回调，测量一次后直接编码；原拥有式入口复用它并保留压缩路径。Delta将目的缓冲指向最终record内的payload，封装函数仅对完全别名跳过复制，原页头和NULL位图保持字节一致。失败只修改未发布私有内存。

## 验证范围与门

先加分配计数测试并在旧实现运行RED，再实现；计数仅覆盖传入Allocator，不冒称Roaring或全进程分配/RSS。覆盖UTF8、内嵌NUL、NULL、绝对位置、释放；原123字节golden、精确页上限、支持类型/dictionary/constant、损坏及累计更新相邻门复用现有测试。公共头变更真实构建六目标闭包。产物与基线放F:/db_test_data/storage_tuning_20261213/evidence/delta_encode_buffer_20261216a，冻结源/模块/driver后顺序运行。完整旧值比较及同值PUT省略条件保持。

正确性和预算门通过后，以实际分配/峰值与复制工作减少取证，并运行受影响宽表正常SQL及对照，调查可归因超噪声回退；不以一次墙钟或内部计数宣称SQL加速。当前不授权全领域或600秒长跑。原P0公平性、写入上限/容量、缓存A/B、T4职责及T6延期继续保留。

## 实现与验收

EncodeColumnPageInto测量一次、检查回调目的缓冲后复用原codec编码。原拥有式EncodeColumnPage沿用同一实现和原压缩逻辑；Delta只分配最终record，原32字节header全部显式写入，原列页64字节header仍完整初始化，payload只初始化一次。私有原页封装helper接受原拥有式视图或完全别名视图，完全别名跳过memcpy，原NULL位图翻转/尾位掩码不变。无新资源权威，H=1/H>1都是原本地请求预算；异常RAII释放未发布record。已替换的双缓冲通路删除。

- red_build_01的Vector::SetSize调用不存在，是测试编译错误，改用已有FlatVector::SetSize；red_build_02完成。allocations_red_01是有效RED：2次分配、峰值131246B，record65682B。
- green_build_01六目标实际依赖闭包末尾81/81，160.215秒通过。green_01为22项17秒、0skip、冻结通过；新样本分配1次、峰值65682B，减少65564B（约50%），销毁后live=0。仅计传入Allocator，非全进程malloc或RSS。有效容量不足时不写目的字节、超页上限不调用目的回调；原golden/NULL/UTF8+NUL/类型/常量与字典/损坏/页上限/累计更新/预算相邻均通过。core C++仍OFF，未运行Linux。
- 正常control_a1/candidate_b1/candidate_b2/control_a2均1项20–21秒通过，测试体逐SHA一致，四批完整值/旧快照/rewrite/reopen和冻结通过。每query每进程2预热+4正常，合并每侧8样本。四query旧/新中位ms：同值UPDATE65.820/50.993，单列变更131.301/114.391，PK50.219/67.147，非PK条件聚合5.215/5.720。每轮四query总和中位245.222/233.082ms。保留PK反向差异，不能用总时间或分配下降覆盖它，也不宣称稳定墙钟增益。

为调查PK反证，复用既有实际CLI/同一8192行三次dense ACK后的只读现场，新增PK与非PK两个对照：每query四进程ABBA各2预热+8正常。readonly_control_01漏-unsigned导致未加载，非产品FAIL；control_02实际查询成功，但PK预期误用了更新前值，按原fixture的dense assignments核实应为17/65538/-8.5/true，对现有输出、stderr、timer和冻结复核存reviewed_result.json，不重跑求绿。PK四进程正常中位均5ms；非PK依次5/8/4/4ms（CLI精度1ms），仍有共同波动。

进一步mixed_profile_01使用原现场四份独立副本，原同值UPDATE→单列UPDATE→PK，每进程六轮，原profiling JSON共72份；只作诊断，不混为正常SQL样本。CLI不输出UPDATE Count，原检查器期待Count而失败，实际均exit0/无stderr、PK全值及18个timer正确；现有产物复核存reviewed_result.json，无重复计时。去前两轮后，旧A1/A2的PK query中位69.814/72.831ms、ROCKS_SCAN3.553/4.907ms、physical_planner父项63.395/66.570ms；新B1/B2对应71.156/70.160、3.689/4.818、64.233/64.038ms。子项create_plan仅约0.018ms。差距主要在两侧共同规划父项，不能把父项当编码CPU或未经取证称为IO等待。

当前未观察到静态PK固定回退或混合画像中的候选特有扫描慢化，接受实际分配/峰值/清零/复制减少的局部切片；正常混合分布差异保留，不宣称零代价或整体对齐。下一步细分SelectLookupScans中的原get_lookup_scan/get_scan_work等规划供数成本（PhysicalPlanGenerator::Plan在ResolveAndPlan的create_plan计时前调用），沿用原合法候选/成本/版本/预算，不直接跳过它。普通128行Native写入拒绝、P0公平性/更广容量继续开放。

所有短run名称以delta_encode_开头，模块分别control_image/candidate_image；summary.json、mixed_profile_summary.json保留逐进程及正常样本，不改写旧产物。回退为恢复旧拥有式payload编码及复制，无格式迁移。

## 共享集成

独立提交f6fd6b1e7dd；审查并正常合并远端dfcafc27af3/1ebb723a832为acadc43566d。远端仅扩展原CTE字符串堆成本估计：最短内联/最长外置时按端点分布估计外置比例，均值仍验证原scan人口；不改运行时准入。merge_build_01六目标8步52.374秒真实重编/重链；merge_green_01为7项19秒/0skip/冻结，含新编码资源/容量边界、compact owner、CBO源竞争/PK、同值Delta及AVG SQL文件。core C++仍OFF，不冒称远端241项core或Linux验收。

merge_cli_01的生成脚本经PowerShell管道丢失Unicode，中文成问号，预期字节数不匹配，是输入夹具错误；修为SQL chr(20013)，merge_cli_02两个实际CLI用例通过/冻结，覆盖RBO/CBO、12字节内联/258字节外置、带/不带过滤的物化CTE，每个PREPARE执行两次，完整结果字节/字符聚合正确。无新性能计时；集成源/六模块/cache单列integrated_image，原ABBA仍绑定原模块。

普通push被共享分支前进拒绝后，审查并正常合并eab42252fe3/de768287c7f为22e66603290：CTE专用超块堆新增混合频率及普通值长度估计/校验，保留运行时准入；后一提交仅探索停止后的Join closure/winner新鲜度测试和文档。公共cost_model.hpp真实闭包六目标14步85.076秒重建，oversized_merge_green_01为7项20秒/0skip/冻结；oversized_merge_cli_01四项RBO/CBO实际CLI通过，除原内联/外置外补12字节与300000字节超块混合、过滤/不滤、同PREPARE各两次，完整字符/字节聚合正确。core C++仍OFF，不声称新core单测本机执行；模块另存oversized_integrated_image，未重复性能/容量/长窗。
