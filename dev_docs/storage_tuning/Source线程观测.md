# Source 线程观测

2026-12-14；P0/T1 有界诊断及默认前台线程最小对照已完成，多客户端/容量基线尚未完成，CPU批窗口已补。前轮是实质进展：读取切片与干净主线锚点已push至bac2894ebb7；待确认原型仍在stash aa11804e749df43f4a623fa8f801f181a00860c4，未恢复。

检索确认现有 PhysicalTableScan::GetMetrics、OperatorMetrics::CreateCounterSource/SetCounterSnapshot、BufferAllocator 可复用。ThreadContext跟随任务而非固定OS线程，logger id为estimated CPU id，不能当实际source参与线程数。现有0.5s进程采样也不能单独归因10ms查询CPU，CPU与线程参与分别记录，不把等待时间或任务数冒充CPU并行度。

实现限定PhysicalTableScan内部、所有后端共用，不改变source调度/MaxThreads/过滤/存储合同，不启用延期T6。画像开启时按OS线程的惰性TLS唯一token观测，每个global source instance最多保留64个token；超过容量时报告下界及truncated标记，不能报告为精确计数。token仅进程内诊断，不作为持久/分布式身份。成功返回非BLOCKED且非空chunk才记产出线程；异常/等待/EOF参与线程单独计入。GetData重叠峰值包含等待，不代表同时执行CPU。

状态由global source拥有，固定观测payload经原BufferAllocator计入宿主memory budget，控制对象固定小尺寸；取消/异常用RAII退出active计数，释放随source生命周期。画像关闭不分配payload、不取token、不采时钟；预算不足保留后端原metrics并明确budget_unavailable，不以0冒充未测。不新增缓存、限流水位、生产开关或测量框架。

复用同源最大值/异源累加的CounterSnapshot保证多线程/EOF重复flush不重复计数；字段为每instance计数之和，instances>1时不当全查询去重线程数。backend_max_threads是后端上限，与实际线程数和GetData重叠峰值分别展示。每个普通对照查询须先验证instances=1、容量未截断、真实扫描行数，再解释线程结果。

验证先原产品Catch bundle中增加原生SQL source双线程确定性重叠/产出、重复观察和关闭画像测试，RED→GREEN；复用已构建bundle，不开启整个core C++测试。再原Profiler/Rocks source/取消/错误相邻门，最后既有narrow默认线程最小对照，正常窗口禁用画像。新CPU窗口需先检索原OS计量入口，不能用Windows std::clock或累计operator wall time当进程CPU。

观测payload分配后额外核对宿主已flush的小额计数，防止计数缓存尚未结算时使可选观测越过当前memory_limit；超限释放该payload并标未测。此为本观测自身准入，不改全局BufferAllocator策略或已登记NativeResources边界。

## 验证与本机结果

完整加载链通过。`source_threads_green_02`两项定向通过（1s），`source_threads_adjacent_green_01`十项相邻通过（10s），冻结输入一致。双线程供数、重复flush、画像关闭无token分配、零预算下保留后端metrics并标未测均通过。早期编译失败和预算测试设置错误保留在执行记录，不冒充行为RED；有效RED分别为双线程结果正确但缺观测字段，以及直接构造source在零预算时缺未测字段。64槽截断只完成实现审查，本轮没有运行65线程压力门。

复用既有pipeline窄投影夹具，每种设置各33条主记录+4条线程侧记录，正常计时不启用画像。两次run分别22/20秒，终态通过、输入冻结一致，实际Native与Rocks供数均532480行、单instance、无截断。画像payload每instance 544字节，按宿主预算计费，固定控制对象及已有Profiler快照map另有原生分配；不把544字节当全部RSS。

| 设置 / source | 数值：进入/产出/重叠峰值 | 文本：进入/产出/重叠峰值 | 后端上限 |
| --- | --- | --- | --- |
| threads=1 / async=0，Rocks | 1/1/1 | 1/1/1 | 1 |
| threads=1 / async=0，Native | 1/1/1 | 1/1/1 | 5 |
| 产品默认threads=16 / async=64，Rocks | 1/1/1 | 1/1/1 | 1 |
| 产品默认threads=16 / async=64，Native | 5/5/3 | 5/5/5 | 5 |

独立正常窗口的四样本中位（ms），单线程数值Rocks/Native为44.925/9.101、文本71.2185/18.039；默认线程数值44.0465/2.9175、文本73.9025/15.1835。每种设置仅一个进程，四样本不能外推p95或作为ABBA优化收益；画像只证实实际参与/产出和调用重叠，不能量化独占CPU、锁/IO等待或把全部差距归因并行。后台Base worker仍关闭且手工落地，因此这里只是默认前台线程最小对照，不是完整默认产品/维护/多客户端验收。没有实施T6。

F盘原始run为`runs/source_threads_single_01`和`runs/source_threads_default_01`；源/六模块/CMakeCache及哈希逐项归档在`evidence/source_threads_20261214a`。小索引见[检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/storage_tuning/Source%E7%BA%BF%E7%A8%8B%E8%A7%82%E6%B5%8B%E6%A3%80%E6%9F%A5%E7%82%B9.json)。旧driver归档后严格限制模式，已隔离未接受范围原型不恢复。回退为撤销本观测代码及对应夹具/测试，不改变存储格式、调度或语义。

## 查询批窗口的进程CPU计量

仅测试夹具扩展，不给生产路径增加OS计时。检索原Windows采样器`sample_scale_memory.py`后复用GetProcessTimes的kernel/user计量；POSIX使用getrusage，仅当前Windows实测。Profiler名为CPU的累计算子时间包含墙钟，不能代替OS进程CPU。

可选CPU模式限定现有narrow clean两形状。每个形状按Rocks/Native/预载/预载/Native/Rocks顺序执行6个窗口，每窗口64次。64份SQL AST解析和向量预留在窗口外；窗口内执行原Query/Complete并保留两标量聚合结果，之后逐结果核验值和含collation类型。无画像、oracle和比较成本，包含bind/plan/execute/materialization与循环/结果保留成本；没有复用prepared statement或偷减执行职责。64个小结果的生命周期有界，后续窗口前释放，不保留扫描大表结果。

侧文件`proof.csv.cpu_windows.csv`保存每批墙钟ns、kernel/user/process CPU ns、完成查询数64、每查询输入532480行和有效线程配置。计时包围一次顺序批而非将含准备的0.5s进程采样当单查询；CPU采样调用在墙钟边界之外，有微小边界误差。Windows返回单位100ns不等于计时精度，短批会量化；采用批量数据报告，不以单次查询CPU或少量样本p95定论。

process CPU包含本进程所有线程，仍可能有LSM/宿主后台工作，不能作为独占source CPU。CPU/wall大于1表示窗口内聚合CPU工作超过单核时间；小于1也不能仅凭此断言具体等待原因。source实际参与数由独立画像侧表给出，两种证据分别解释。Base worker关闭、手工落地、热态和小规模限制不变；不冒充完整默认后台/多客户端/容量验收。

CPU模式实测`cpu_windows_single_01`及`cpu_windows_default_01`均通过（44s/39s，冻结一致、0skip），每run原33条主记录、4条线程记录和12条CPU窗口，384次窗口查询全部核验。以下为同进程两个64查询窗口折算每查询的范围，单位ms，不是独立进程置信区间：

| 配置/路径 | 数值CPU | 数值墙钟 | 文本CPU | 文本墙钟 |
| --- | --- | --- | --- | --- |
| 单线程 Rocks | 43.46–43.70 | 43.59–43.60 | 70.56–70.80 | 70.56–70.66 |
| 单线程 Native | 8.79–9.03 | 8.89–8.99 | 18.55–18.80 | 18.42–18.90 |
| 单线程预载计算 | 12.70–12.94 | 12.75–12.80 | 8.30–8.79 | 8.20–8.93 |
| 默认线程 Rocks | 44.43–45.41 | 44.46–44.92 | 72.02–72.02 | 71.98–72.24 |
| 默认线程 Native | 10.50–12.45 | 2.73–2.76 | 44.43–57.13 | 11.31–14.55 |
| 默认线程预载计算 | 21.48–26.61 | 1.88–1.92 | 53.22–64.70 | 4.35–4.55 |

Rocks进程CPU/墙钟约1，结合独立source产出1线程，这组热态clean形状的主要差距应继续从CPU工作归因，不能无证据地归为磁盘/锁等待。默认Native与预载更低墙钟同时可能消耗更多总CPU，不能只报加速或把全部进程CPU算给source。数值/文本表达式计划与供数表示不同，预载不是可直接扣除的纯计算常数；不拿三条路径的差简单当存储独占CPU。下一画像仍优先已有payload认证/解码、准备与供数的通用成本，保留精确校验/预算/类型合同，不以本证据授权删校验、改编码或启用T6。

原采样的进程working set峰值约483.55/539.79MiB，包含setup/oracle/两侧数据/所有窗口，不是每后端RSS或新增64结果的独占成本。源码/六模块/配置归档`evidence/cpu_windows_20261214a`，与此前合并模块逐hash比较仅本次测试bundle变化，生产五模块不变。源码变更限原夹具的跨平台CPU读取、可选窗口和复用解析入口；Windows构建与两配置实际运行通过，POSIX仍待实测。未改生产源码无需重复上轮13项生产门或全矩阵；两模式覆盖原正常计时、画像、完整结果/类型和新增CPU窗口。
