# 累计Delta写入的解码接收器

2026-12-15。P2/T5 当前格式内通用工作量切片，仅将 StageGroupData 的 `Vector old_values(selected.GetType())` 改为带 nullptr 的有类型空接收器。已验收的 ReadData 接收器本次不改，累计位置、merged/scatter、预算、编码/原子提交/UNKNOWN 和快照模型不变。

复用原 Vector(buffer_ptr)、DecodeColumnPage 与 ScatterStorageColumn：成功解码从独立 staging 完整 ReferenceAndSetType，旧接收器的默认2048元素缓冲从未被读取或写入，NULL/字符串owner随成功结果保留。失败仍从解码器抛出，不发布半批；不跳过任何格式或预算检查。没有新缓存、allocator替换、生产计数或镜像测试。

源码审计从 Vector::Initialize、CreateStandardVector 与 DecodeColumnPage 证明真实少请求一份未使用数据缓冲。原 `rocks_delta_read_resources` 先INSERT，再128次同事务单行VARCHAR更新，第一轮创建Delta，后127轮读取并合并旧页；当前2048×16B，每轮少请求32768B，累计4161536B（3.96875MiB）。这是源码推导的分配请求周转量，不是实测malloc次数、保留内存、峰值或RSS下降。

真实六目标6步/24.703秒重建后，29项/26秒、0skip、冻结通过，覆盖原Delta页/位置/损坏、四支持类型、NULL和部分覆盖、累计记录与读资源、快照/删除重插、批取、private late及预算。原实现的累计/资源门已在此前17项集成门通过，本次未改fixture；读取验收不代替该独立写入验证。

474条固定operations A/B均通过，全部非时间字段与计划一致，输入仅cpp与两个Rocks模块变化；该夹具仅INSERT/PK，对照不进入此次UPDATE累计分支。B部分PK及Native普遍慢、small_sync_insert_64 Rocks约9.966→55.893ms，原样保留，不当累计UPDATE回退或速度证据；没有以这些窗口声明SQL改善。

为补真正DML窗口，复用现成mutation_profile_smoke/rocks_1，32768行、双tablet、默认Base后台、单SQL写者及双读、原2秒窗口，运行B/A，不新增夹具或配置。A/B分别26/27事务，全部成功；逐语句UPDATE/DELETE影响行数、当前/旧快照全值和重开通过，输入同样仅上述3项变化。排除首次无旧Delta的更新后，UPDATE中位5.034/4.997ms、DELETE4.363/4.195ms、COMMIT47.060/47.4655ms。它是短窗语义与回退对照，实际完成次数由墙钟截止决定，不能当相同工作量吞吐或固定SQL增益。线程CPU样本存在15.625ms计量粒度，不能据短语句0值或总量推算分配CPU收益。

对照后逐SHA恢复B并刷新源码mtime，六目标6步/29.905秒真实重建；随后共享分支相邻集成门通过。A/B/final源码、六模块/cache、driver在 `F:/db_test_data/storage_tuning_20261213/evidence/delta_write_receiver_{a,b,final}_20261215a`，原始run为 `runs/delta_write_receiver_*`，小摘要见[检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/storage_tuning/Delta%E7%B4%AF%E8%AE%A1%E5%86%99%E6%8E%A5%E6%94%B6%E5%99%A8%E6%A3%80%E6%9F%A5%E7%82%B9.json)。不重复五状态/容量/180秒长窗：仅局部未使用缓冲的生命周期变化，原29项、真实短DML和未受影响INSERT/PK控制已覆盖；若新的具体矛盾再扩对应窗口。

P0 GC吞吐/长期维护债务/容量、P1共同供数与非PK条件/聚合、P2其余写入维护及发布对齐仍开放。Base缓存A/B、T4原职责与T6延期边界不变。

共享远端b5dd07baf3c/079e509f77c已审查合并：原生无分组聚合初始化成本补全全局/局部sink及DISTINCT回放，沿用原参与者估计，不改变执行策略。六目标8步/53.059秒真实重建；delta_write_receiver_merge_green_01为15项/17秒、0skip、冻结通过，含原累计/部分覆盖/资源/private late/预算及CBO实际源/列事实/staged/绑定/多tablet。core C++仍OFF，不冒称远端77项core；源/六模块/cache/driver与相关CBO源另归档delta_write_receiver_merged_20261215a，存储源逐SHA保持B，原DML短窗仍绑定原镜像，不重复旧180秒/容量。
