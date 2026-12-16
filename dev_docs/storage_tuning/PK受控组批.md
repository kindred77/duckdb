# PK受控组批

2026-12-16，P1/P2进行中，承接常量多键候选及Lookup单页输出复用。真正批取、CBO/JOIN/动态过滤仍开放；本项先修复已有SQL静态键集逐键调用LookupColumns，重复同页读取/bitmap及Native准备的已知成本。不改已确认table/tablet/RG/ordinal、Base/Delta/delete bitmap、快照、提交、格式、默认设置或资源权威。

检索复用LookupColumnsData的ResolveRows/LookupRowLocations原生MultiGet、每RG一次bitmap与页分组、ReadPageWorkspaceBound、StorageReadCapacityException、StorageReservation及SelectNativeRows。原公开StorageReadCapacityException专用于隐藏行目标的物理前缀，不改其职责；沿用已有CompactionInputCapacityException的私有分型模式，在storage_reservation.hpp增加StorageWorkspaceCapacityException，只标记明确的字节工作区超额，仍为INVALID_INPUT且原消息保持。共同Add/Reservation::Take及显式读元数据/页/Lookup累计预算使用该类型，原公式与普通异常不变。Lookup计算原输出payload时先按codec既有INT32_MAX格式上界计量，再走原请求累计检查，使合批输出超额同样有明确类型；不是提高实际预算。

保持原LookupColumns全批成功/完整结果语义，不新增部分结果API；SQL源按原STANDARD_VECTOR_SIZE、存储行容量及下游输出capacity取前缀。新增轻量内部rocks_lookup_batch.hpp，原规划成本模块不承载执行/重试；同一真实helper供SQL及低预算测试复用，不造模拟算法测试。它只捕获上述工作区异常，将probe数减半，失败批所有owner退出作用域后才能下一次；一键原错误直接抛出，损坏、取消、宿主OOM或原生背压不重试。原128MiB与全部预算公式保留，键向量准备借用捕获Value的字符串并在原host权威内单独有界计费，原先单键快路保持。

宿主余量不足以容纳原请求预算的预留与实际向量保守双份及小键向量时，尝试前直接退到原单键，避免等待/捕获宿主OOM作为拆批信号；并发竞争后真实OOM仍直接失败。原生部分选择后用既有VectorOperations::Copy压实选中输出，避免一个保留结果持有整批无关字符串；全选Move/Reference保持，零选释放并继续。两者属于新合批的资源保护，不引入产品阈值或新权威，不将预留称作RSS。

成功结果逐行核对positions单调/范围与真实PK值，完整批验证后才消费键和tablet进度。复用原生谓词/选择及投影，不能延用单行实现而漏掉批内残余过滤。primary_lookup_requests继续按实际成功处理的probe计数，另记真实batch与容量拆分数；无额外逐行时钟。

验证先在旧逐键路径增加计数及要求三键一批的工作量RED，另补两RG/300KiB请求的单键可行而聚合容量不足反例，验证只报告显式容量拆分。随后覆盖两PK类型、重复/miss/NULL、非PK残余、乱序投影/PK-only、双tablet/私有/旧快照、保留输出/取消/预算和分批EOF；Base与Delta可见性不变。当前可复用静态32768行READ_ONLY多键/单键/非PK控制及现有SQL replay driver做正常ABBA，独立Profiler检查实际批数与读取页数，不把带profile时间当收益。新机制若暴露具体问题再扩大对应窗口，不重跑旧五状态/容量/长窗。旧实现/六模块及所有大产物在F:/db_test_data/storage_tuning_20261213/evidence/pk_bounded_batch_20261216a，原Base缓存A/B、T4职责与T6延期边界不变。

旧实现red_01确实显示三键实际batch=3而非1；同轮容量夹具用一次两行Stage，实际未形成两个RG，错误前提保留，不计作容量RED。改为两次真实单行事务并显式断言两个RG后，capacity_red_02确认两次单键成功、合批出现Read page exceeds workspace（剩余38712B不足65536B固定页开销）。后续正确性门要求新私有容量类型及同一真实helper缩小为1、两键依序完整输出；NULL非法输入只尝试一次，不能吞成拆批。

green_01十项/20秒通过。补外置Base和资源边界时contract_build_01因仓库禁止对DuckDB异常使用THROWS_AS而C2338失败，未运行旧模块；改为既有ExceptionMatches后重建成功。contract_green_01两项通过、一项新Base夹具失败（事务外访问catalog，ActiveTransaction错误），仅补该测试的合法事务边界；base_fixture_build_01后contract_green_02三项/14秒、0skip、冻结通过。覆盖真实私有/pending及外置Base两状态、两PK类型、RBO/CBO、残余LIKE、准备语句/更新/删除/旧快照及双tablet冻结source；实际三键一batch、一个Base范围。容量helper已证300KiB合批缩为1、16MiB宿主余量直接原单键、宿主OOM/NULL/取消只尝试一次且不拆批；相邻读写/维护预算门继续。

正常受控窗口复用同一32768行READ_ONLY数据及原生oracle，在原多键/单键/非PK三查询上增加128个不同键（含重复17及缺失40000）的IN聚合，双方相同逻辑值/NULL/结果，检查实际选择资格，不强选PK路径。两轮预热、八次正常样本，ABBA独立进程；附加规模用于暴露真实组批收益/成本接线边界，不替代旧反例。独立profile只做两侧多键/IN供数的模式、batch/页/行数证据。所有run独立F盘目录、源/模块/driver冻结；本轮不再运行旧474条写入矩阵，因为成功读路径之外仅改变明确预算异常的内部类型，原提交/INSERT算法没有变化，相邻真实容量/失败不发布门覆盖类型传播；出现具体回归再扩大。

## 验收与剩余

adjacent_01十五项/19秒、0skip、冻结通过，覆盖原Lookup owner/大串覆盖压实、累计Delta读取/写入、Base元数据/late/flush选择预算、pending准入、compaction失败不发布及fold容量恢复。六目标真实依赖重建green_build_01为51步/145.694秒，后续资源/夹具增量成功；编译失败、夹具失败及原始RED均保留，无失败构建后运行旧模块。

正常四轮均完整结果/冻结通过，各侧80行结果/32次计时；Rocks四查询中位ABBA为2/1/4/5、1/1/4/5、1/1/4/5、2/2/5/7ms，Native为1/1/3/4、2/1/4/5、1/1/2/3、1/1/2/3ms。小键集两次B均1ms、两个A均2ms，其他路径未见同向可归因回退；Native B1及Rocks A2波动原样保留，毫秒精度不外推倍率或尾延迟。正常数据是pending Base只读小档，不称外置Base大档或原生对齐；不拿进程启动时间当收益，未新增RSS节省声明。

独立profile_before_image/candidate_image各两项通过且冻结。小OR四个去重probe、三行输出，两侧均PK lookup；原三次命中各读一个范围，合批为一个实际batch/0split，Base范围3→1、解码页6→2、逻辑payload219468→73156B、Delta范围3→1，最终gather均0（前切片已有）；source单次诊断441.8→306.4us只作归因。这里payload包括原pending承载，不冒充文件系统实际IO。128不同键IN两侧仍full扫描32768行后输出128行，正常5–7ms没有组批收益；尚不能区分候选资格、重写后的输入形态与成本选择，下一分别核验，不能将它宣称为已接线/已对齐。

当前接受仅已有合法静态键集的真实有界组批、复制/选择与原资源/错误合同，非所有IN、CBO或JOIN。下一优先诊断128键IN及CBO候选生成/资格/成本，继续动态过滤、批量JOIN，以及P0公平性/容量和P1 DML/非主键表条件聚合；原缓存/T4/T6边界保持。数据/源码/六模块/补丁/normal_abba.json/profile_summary.json均在F盘专项证据目录；本机core C++ OFF、Linux未运行。

## 最终复核与主线集成

独立提交1f507b051f8后审查并正常合入远端158ee85ac20/c068fa358f6为b22188c7137：Memo输入前缀只在同版本继续，版本变化重置；物理模板不完整时不发布部分模板，原阶段预算/中断与插入验证保持。六目标八步真实重建78.675秒。最后仅将宿主余量查询移入多键分支、删除源入口与helper重复的取消检查（helper每次尝试仍检查），单键不额外读取host余量；无查询/结果/预算/批取资格变化，原计时仍绑定before_image/candidate_image，不重贴到最终模块。

final_build_01六目标真实增量26.980秒，final_01六项/17秒、0skip及resume_cli_01二十四项实际RBO/CBO SQL均冻结通过；最终源/六模块/源码身份在final_image，完整差异含新header及合并Memo源在final_source.patch。未重复正常ABBA/容量/长窗；原128键IN未受益及所有P0/P1/P2未决保持。
