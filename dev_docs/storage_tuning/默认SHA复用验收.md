# 默认SHA256认证成本切片

2026-12-14，P1/T3当前Windows环境局部机制验收。证据见[检查点](默认SHA复用检查点.json)，原始数据在F:/db_test_data/storage_tuning_20261213。它接续[宿主能力接线](原生SHA复用验收.md)，不代表关键路径整体对齐。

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
