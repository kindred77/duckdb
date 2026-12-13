# Source 线程观测

2026-12-14；P0/T1 有界诊断及默认前台线程最小对照已完成，多客户端/CPU窗口/容量基线尚未完成。前轮是实质进展：读取切片与干净主线锚点已push至bac2894ebb7；待确认原型仍在stash aa11804e749df43f4a623fa8f801f181a00860c4，未恢复。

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

F盘原始run为`runs/source_threads_single_01`和`runs/source_threads_default_01`；源/六模块/CMakeCache及哈希逐项归档在`evidence/source_threads_20261214a`。小索引见[检查点](Source线程观测检查点.json)。旧driver归档后严格限制模式，已隔离未接受范围原型不恢复。回退为撤销本观测代码及对应夹具/测试，不改变存储格式、调度或语义。
