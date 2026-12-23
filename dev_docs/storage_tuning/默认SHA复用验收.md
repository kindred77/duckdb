# 默认SHA256认证成本切片

## Base 目录原缓冲区认证

2026-12-17，93715c94d13。沿用[目录构建对照](Delta分项画像.md#base-目录校验省去临时编码)。bind37diag 在构造器内分段计时，去预热后六批中位数如下，单位 µs。打开项含 JoinPath，读取项含相邻解析工作。单独插桩轮有机器波动，只用于定位。

| RG 数 | 打开 | 文件长度 | 文件头 | 尾部 | 根读取 | 根认证 | 两列目录读取 | 两列目录认证 |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 132.92 | 6.00 | 5.65 | 2.97 | 2.36 | 4.72 | 5.13 | 4.60 |
| 128 | 96.22 | 3.02 | 4.44 | 1.60 | 2.75 | 68.53 | 3.03 | 3.19 |

复用宿主 EncryptionUtil::HashBuffer，限自有可写的根目录和列目录，覆盖写入、读取及未发布文件核验。Windows 系统单次调用可用时省去 HashSystem 分块输入复制。保留原 SHA256、后端选择、回退、预算、文件打开与逐次认证。写入数据页仍走原只读入口。测试检查目录调用次数、认证失败、配置切换、输入保持、文件逐字节及根摘要一致。

bind37micro 在同一进程每个长度做五轮 ABBA，每批 2048 次含 GetHashUtil，去首轮后取八批中位数。A 为 Hash，B 为 HashBuffer。每批核对摘要及原输入。89 和 176 字节分别为 1082 → 1080、1293 → 1297 ns，差异在噪声内。5200 和 20496 字节分别为 17401 → 17233、65982 → 64895 ns。仅记录本机局部成本。

构建测试 A 复用 bind36b 冻结二进制，B 为 bind37b。runs 内依次 bind36prev37、bind37b、bind37br、bind36post37，补反序 bind37r37s0、bind36r37s1、bind36r37s2、bind37r37s3。单 RG 每次元数据仍为 466 字节，128 RG 为 20786 字节。首轮 A 大目录中位 261.60 µs，批间 200.91–369.62 µs。反序大目录 197.50、192.21、194.67、190.56 µs，单 RG 123.07、116.95、123.29、118.14 µs。未证明整体构建或 SQL 稳定提速。单 RG 的主要成本仍是打开文件，保留原文件替换发现时机。

证据根 F:/db_test_data/storage_tuning_20261213，复算脚本 evidence/pk_dense_check_20261217a 下 bind37diag.py、bind37summary.py、bind37reverse.py、auth37.py。bind37green 定向 33 项通过。撤下探针并合入 50789695785 后，bind37restore 重建和 6 项定向回归通过，两轮均无跳过。

## 写入页认证对照

2026-12-17。BaseSegmentWriter::Append 的候选直接用 HashBuffer 认证自有编码页，目录和根摘要不变。候选 14 项通过，包括文件逐字节一致、认证异常不发布。宽表 wide_delta_write_probe_smoke 串行执行，四轮均重写 8160 行，操作状态和影响行数相同，各保留一次 dense_update 拒绝。布局 CSV 哈希相同，旧快照、重开、冻结、CSV 检查通过，未触发内存上限。

| 顺序 | A1 原版 | B1 候选 | B2 候选 | A2 原版 |
| --- | ---: | ---: | ---: | ---: |
| rewrite 耗时（ms） | 355.722 | 476.470 | 410.876 | 399.894 |

计时从事务开始到提交后检查原 RG 退役，含 StageCompaction、提交和快照检查。两次候选都超过原版区间，样本不足以判定认证本身变慢。撤回候选及专属断言，读取端不变。合入 08de4ab6570 后六目标重建，base_writer_restore_01 含 CBO 扫描竞争在内 15 项通过，零跳过。

证据根目录为 F:/db_test_data/storage_tuning_20261213。A 使用 evidence/base_lazy_workspace_20261217a/base_lazy_workspace_01，源清单与 e2e5e502747 工作区核对一致。B 及恢复镜像位于 evidence/base_writer_buffer_20261217a。按顺序查 runs/base_writer_buffer_{a1,b1,b2,a2} 的 proof.csv.wide_mutations.csv、proof.csv.wide_mutation_layout.csv 和 result.json。

2026-12-14，P1/T3当前Windows环境局部机制验收。证据见[检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/storage_tuning/%E9%BB%98%E8%AE%A4SHA%E5%A4%8D%E7%94%A8%E6%A3%80%E6%9F%A5%E7%82%B9.json)，原始数据在F:/db_test_data/storage_tuning_20261213。它接续[宿主能力接线](原生SHA复用验收.md)，不代表关键路径整体对齐。

## 公共机制与设计边界

新增DatabaseInstance::GetHashUtil(function)，SQL原生哈希函数与Base统一复用：既有强制Mbed设置优先，其次已配置且支持该函数的宿主provider，然后可用系统能力，最后原Mbed。GetMbedTLSUtil与GetEncryptionUtil的AES、加载/安装策略保持原样，纯哈希入口不触发扩展加载，也不占用DBConfig.encryption_util。删除原SQL重复选择与Base静态备用调用，保留单一选择入口。

本片仅接Windows已有系统SHA256。使用预定义只读算法handle，不维护全局可变provider池、线程缓存或退出析构；每次Hash独立上下文。能力探测失败、SDK无定义或上下文超过固定4KiB空间时保底Mbed；已报告支持后的实际Hash失败传播，完成摘要及正常销毁后才写调用者输出。其他平台继续便携实现；MinGW补同一系统库链接，尚未实机验证，不报其通过。Windows旧运行时无pseudo能力时的保底由能力分支保障，本机未实跑旧OS。

SHA256算法、32字节摘要、Base格式/root/目录/payload认证范围、table/tablet/RG/ordinal、不可变Base、PK/Delta/bitmap、提交/sync/UNKNOWN和预算权威全部保持。现有debug_force_mbedtls_unsafe是单行回退。H=1与未来H>1均在各执行节点本地计算相同摘要，没有RPC或新增跨节点身份。

## 小输入与资源

组件证据先发现系统固定开销使1/32B输入略慢，因此不足一个SHA256块（64B）沿用原Mbed；>=64B使用系统方法。按输入字节普适，不按SQL、函数调用文本或值内容分支。SQL的CryptoHashState还复用原便携state，避免短输入每次初始化/释放；大输入复用同一系统方法。

- 系统调用使用4KiB对象缓冲和4KiB输入片，const输入只做有界片复制，不整页heap复制，不用const_cast。退出包括异常时清除两块缓冲。8KiB仅是缓冲总量；本机真实HashSystem分配0x20B0=8368B栈帧，另有保存寄存器与系统被调函数开销。dumpbin确认独立非内联方法，短输入没有该大帧。按16个同时Hash估算仅该帧约131KiB，不声称是进程内存上限。
- 新默认factory使用原512B reader控制预留，并显式Take额外64B包络；writer原1024B控制和metadata控制预留覆盖。预留不是实际消耗；配置的共享provider没有被当作多个实际对象重复记账。产品配额没有上调。
- SQL每本地SHA状态增加一个固定wrapper，实际MSVC对象分配24B（不含allocator开销）；原便携state数量保持，生命周期归原FunctionLocalState。无保留输入、队列或增长缓存。
- 代价是系统路径按输入字节复制，另每次清除8KiB缓冲；完整投影1040 payload页约6.8MB输入，还对应约8.5MB缓冲清除，成本已包含在产品计时中。不能用“没有heap副本”声称没有复制/内存写入。

310B仅为原CNG探针查询的对象需求，不是OS总分配或默认provider的对象总量。早期新增selected/portable_state组件行误沿用此列，原始保留但不用于资源结论；后续仅修诊断字段，portable_state为0原生对象、未知selected留空，不重写旧样本。进程RSS为0.5秒采样的整个准备/查询过程，ABBA峰值约510–544MiB且区间重叠，不能归因到某个Hash或宣称稳定RSS改善。

## 验证与性能结论

完整加载链真实编译公共头依赖、Base和crypto对象。最初两个build分别因缺显式公共类型头和新增断言helper临时引用失败，未启动性能、不是运行RED；修正后通过。本片是公共选择/性能实现，未伪造旧行为错误的RED。已配置provider的真实RED→GREEN继承上一接线片。

最终生产实现26项定向/相邻通过：能力优先/强制保底、4线程独立状态、边界长度和8偏移、可复用state、逐字同文件/交叉读、损坏与失败输出不发布、私有文件清理、共享metadata/owner/预算、恢复WAL，以及SQL SHA256/SHA1/MD5。独立空/abc金向量及原组件跨后端一致性通过。未跑全领域、sanitizer或未启用的核心C++套件。

组件default_sha_states_02每尺寸32镜像窗、每后端4窗、单窗至多16384调用。1/32B真实selected_state中位0.3390/0.3374微秒，原便携state0.3376/0.3343；已移除原额外11/14ns初始化成本。4K/16K/64K selected_state13.584/52.990/211.684微秒，原便携19.043/74.507/295.802。组件并非独占CPU/物理IO/SQL端到端吞吐。

主ABBA保持同一候选源码/六模块，A为既有强制Mbed设置，B为默认。每run33记录、4计划、4份source观测，输入/配置/二进制哈希冻结一致；532480行，数值/文本各520页，完整供数1040页/6807284B，完整结果/类型/旧快照门保持。

| run | 数值Rocks/Native ms | 文本Rocks/Native ms | 完整投影认证诊断 ms |
| --- | --- | --- | --- |
| A1 forced_01 | 45.762 / 9.745 | 67.917 / 21.650 | 32.791 |
| B1 normal_01 | 44.112 / 9.800 | 61.101 / 21.409 | 22.357 |
| B2 normal_02 | 50.644 / 10.342 | 73.603 / 26.129 | 22.506 |
| A2 forced_02 | 45.109 / 9.707 | 67.377 / 21.121 | 31.445 |

B2原生/preloaded控制共同慢化，完整认证诊断却保持下降，原始全部保留；不报稳定固定SQL提速比例，也不凭墙钟推断CPU/IO或把事后进程空闲冒充历史无争用。接受当前系统能力和函数成本改善，整体端到端差距仍在。另default_sha_before_01为纯入口旧Mbed默认的独立参考，不与不同测试/二进制的ABBA混算。

默认八查询五状态门default_sha_five_states_01通过（112秒）：545记录=500计时+45工作量、80计划，全量/类型/旧快照、Delta/bitmap与rewrite/回收通过。clean完整聚合87.597/Native29.154ms、非PK文本范围72.472/18.567ms；这是本版本代表成绩，不能把跨版本差值单归本切片。pending没有单列计时；单前台热态/手工Base不代替默认后台并发、冷态、超RAM、多tablet或长期稳定性验收。

## 下一步

本机默认认证热点已有局部改善；其他平台/旧OS/更广并发能力仍活跃。继续按实际用户成本推进其余解码、字符串、供数/准备及非PK条件、聚合事实和DML扫描，P0持续写入竞争/容量及P2 PK/写入维护不关闭。T4过滤职责待确认、T6并行source延期不变。原始产物保留，逐关键路径对齐尚未达成。

参考：[Microsoft算法pseudo handle支持](https://learn.microsoft.com/en-us/windows/win32/seccng/cng-algorithm-pseudo-handles)、[CreateHash caller-owned对象与错误契约](https://learn.microsoft.com/en-us/windows/win32/api/bcrypt/nf-bcrypt-bcryptcreatehash)。


a6e58adec7e独立提交后正常合并远端725e2ba3617，完整加载链8步通过；default_sha_merge_green_01实际21项/27秒通过，0skip、冻结一致，覆盖纯哈希/Base、统计/源/行目标与CBO接线及三种哈希SQL、5项聚合集合/统计SQL。最终源码/六模块/配置另存default_sha_merged_modules_20261214a；生产Hash、Base和pipeline测试体逐SHA仍与计时候选一致，诊断对象列修正单列，CBO新模块身份不回填原ABBA/545记录。

## 下一P1：已拥有可写缓冲区的单次SHA入口（实施中）

最新next_supply_profile_01为23秒/33记录/65字段、冻结通过；数值supply_work ReadData96.216ms、认证39.699ms、解码22.916ms，先处理认证主成本，不优先仅约3.8ms的visibility选择数组。检索原EncryptionUtil::Hash/CreateHashState、WindowsSHA256Util、BaseSegmentReader::ReadPage与ObservedSHA256Provider：当前const入口为避免const_cast每次把输入分块复制至4KiB栈区并创建/结束/销毁hash。扩展同一provider接口HashBuffer（调用者提供可写buffer，合同仍不修改输入），默认适配原虚Hash，Windows在运行时可用时使用BCryptHash直接读原buffer。微软文档明确pbInput不修改，https://learn.microsoft.com/en-us/windows/win32/api/bcrypt/nf-bcrypt-bcrypthash 。函数动态解析，保留旧Windows/缺入口/大于ULONG输入及短输入原路径，不新增加载期依赖或const_cast；digest先写局部32B，成功后发布，原错误仍传播。Base只给已拥有payload分配使用新入口，metadata/Writer等const场景保持。无认证缓存、算法/格式或模型变化，不省略任何页校验；provider增加一个可空函数指针，无长期hash对象/跨查询状态。

先在新API/默认适配与buffer探针就位而Base尚未接线时执行原crypto测试，要求探针识别旧路径RED，再接Base GREEN；补边界/偏移/输入不变/并发及原失败保持。公共头需六目标真实重建，核心C++关闭不冒称已跑。当前旧A源/六模块/cache/driver归档hash_buffer_before_20261215a，A1沿用最新narrow；B两run和A2精确恢复重放验证正常SQL/API控制，不机械重跑180秒或全领域。若无可归因收益则保留原始结果，不能把BCryptHash名字当性能证据。

### HashBuffer局部验收结果（2026-12-15）

首个API构建因声明误放相邻CryptoHashState类而失败，已移回原EncryptionUtil，未保留错误声明。hash_buffer_api_build_02六目标实际87步/160.691秒通过（初始依赖计划108步）；新通用HashBuffer由默认适配调用原虚Hash，Windows函数通过GetModuleHandle/GetProcAddress解析，未使用const_cast、长期hash handle或线程全局缓存。单次入口仅在函数存在、输入64..ULONG_MAX且SHA256支持时使用；短输入/缺入口/其他function/超ULONG仍按原Hash路径，无新的失败回退政策。32B digest局部成功后才复制到输出，Base原Require/checksum与staging发布边界保持。provider仅增加一个函数指针；CNG内部管理临时工作，不宣称其零分配，未新增节点缓存或提高资源预算。

Base未接新入口时red_01真实失败：4次payload hash对应0次buffer调用，普通hash_buffer边界/并发用例已通过；RED源/六模块/cache另归档。随后只接自有payload.get()，base_build_01实际6步/19.182秒通过。green_01为15项11秒（Base/配置provider/损坏/SQL hash/多tablet等），owner_green_01为6项3秒（实际rocks_scan_metrics_visibility、共享句柄、页输出/cache/lifecycle）；首轮rocks_visibility筛选未匹配测试，不计为可见性覆盖，后轮真实tag补齐。新独立用例覆盖0/1/55/56/63/64/65/127/128/129/4095/4096/4097/16384/65536字节、8个偏移、portable/选中provider、MD5/SHA1默认适配及4线程重复SHA256，全部digest和原input逐字保持。原crypto门还验证file逐字一致、强制Mbed/不支持provider保底、失败不发布半输出和无残留新文件。retirement_smoke_01为3秒，双tablet SQL mutation_control_01为5秒，旧视图/Native/RG退役与重开通过；不重复先前60/180秒窗口。

Windows导入审计：BCryptHash当前运行时符号存在，dumpbin确认duckdb.dll无BCryptHash强导入，不增加旧Windows的装载期依赖。旧Windows/其他平台未实机运行，保留默认适配与原const路径，不宣称跨平台验收；需httpfs的加密WAL/数据库用例不在本次本机执行范围，未冒充其覆盖。核心C++门仍关闭。

正常narrow按A1/B1/B2/A2完成，各33记录/65字段/4源，完整结果/类型/维护旧视图门及冻结/CSV通过。A1采用next_supply_profile_01，A2直接精确恢复旧源/六模块/cache/driver而不构建，A/A2及B/B2输入映射精确相同，五条非时间work跨四run完全一致；结束已恢复B并逐SHA核对。

| 正常中位ms | A1 | B1 | B2 | A2 |
| --- | ---: | ---: | ---: | ---: |
| 数值SQL | 38.4745 | 37.7865 | 37.8770 | 38.2660 |
| Native数值 | 9.0510 | 8.9675 | 9.0460 | 8.9255 |
| 文本SQL | 48.4230 | 48.0965 | 48.0825 | 48.3970 |
| Native文本 | 18.4575 | 18.2475 | 18.5855 | 18.1680 |
| API供数 | 56.7275 | 55.1285 | 55.0720 | 55.7445 |
| 预载文本控制 | 7.4240 | 8.0990 | 8.0190 | 7.8975 |

正常差距较小，无固定加速比例声明；预载文本控制B抬升及Native波动完整保留，不删不受影响对照。独立诊断A1 ReadData/auth/decode为96.216/39.699/22.916ms，B1为53.397/21.963/12.592、B2为52.926/22.000/12.577、A2为53.045/22.294/12.604；A1所有阶段共同慢化，不能将39.7→22.0全部归因哈希。当前可接受依据是符合条件页少一次stored_length字节的用户层暂存复制与8KiB栈工作区/清零、正常对照无可独立归因显著回退，仍执行同一SHA256和每页认证；不将Base_bytes6807284直接冒充全部净IO/RSS/CPU节省。进程WS峰值A约480.87/483.96MiB、B468.95/480.05MiB，包含准备/oracle/双方，不宣称RSS或产品上限改善。

源与全部模块/driver、ABBA/导入审计在F盘hash_buffer_before/red/after_20261215a，仓库检查点owned_buffer保留小摘要。该局部切片不关闭认证/解码/供数、P1全量目标与非PK条件聚合、P0长期混合维护债务或P2；T4未决/T6延期仍保持。

推送前审查8d9adfe6372/11cba619607：CBO冻结统计复用原statistics内列数组，经GetColumns const引用读取，冻结时仍深复制统计/list元数据；选中子输入保留绑定/type/collation验证，验证后再导出可变副本，无storage/crypto变更。公共statistics_provider头改变，正常合并后重建六目标与CBO实际源/规划事实/ANALYZE/early-staged及HashBuffer/HashUtil/crypto小门；不重复已冻结ABBA、旧180秒或完整Base集合，原Hash源不变则正式成绩保留其身份。核心C++门关闭，不能宣称远端新增核心单测已本机执行。

合并后hash_buffer_merge_build_01六目标实际13步/74.182秒通过；merge_green_01为12项10秒/0skip、冻结通过，覆盖CBO实际源/固定点、规划/列事实、ANALYZE、early/staged与多tablet，以及原HashUtil独立state/强制能力、新HashBuffer、Base crypto。自身5个代码文件与正式B逐字相同，最新源/六模块/cache/driver及search_engine.cpp归档hash_buffer_merged_20261215a；新DLL再次确认无BCryptHash强导入，原ABBA保持其身份不重复。P0/P1/P2整体继续active。
