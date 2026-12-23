# Base回收成功后的进展唤醒

2026-12-15。P0/T1，针对[180秒组合门](Native持续回收长窗验收.md)中释放旧快照后24个退休文件约102秒清空的后续定位。该旧成绩仍绑定旧版本，本次不推算新版本24文件或长期债务成绩。

复用原 BaseMaintenance、StorageDomain::Reclaim、ReclaimFiles/完整回收保护与调度器 more 信号。原 RunFiles 每轮 Reclaim(1)，成功删除文件后走完目录却在 EOF 返回 false，丢掉已完成的进展；单domain无其他工作时 Loop 等1秒，Pending/Files/L0/Debt四阶段轮转，连续文件约隔4秒处理。候选仅保存原返回计数，并在同一 EOF 返回 reclaimed>0，原 Complete/Loop 提前推进下一正常轮转。单次记录额度仍为1，phase顺序、1秒空闲周期、资源权威、文件/pins/horizon/引用认证、提交/UNKNOWN与停止检查均保持；没有增加线程、批额度、默认值或绕过保护。无实际回收时仍原等待，异常由原Work处理；成功清理缺失文件的元数据同样属于实际进展。下一轮仍按原domain/显式维护轮转，不连续独占同一文件阶段。

检索并复用现有Seed/Rows/FlushBase/force rewrite、BaseMaintenance及Catch/F盘runner。原组合窗口同时含180秒写入和Native，不适合单独定位空闲调度；新增隐藏小档仅生成8个真实退休Base，2列8行，同一旧快照保护所有退休文件，注册真实后台（threads=1、async_threads=0），先验证保护/旧值，释放后只每100ms检查文件存在性，无手工Reclaim；最终当前全值/live文件与重开验证。原实现与候选fixture/core/driver逐SHA相同，输入仅base_maintenance.cpp与两个Rocks模块变化。此补充不新增生产计数/设置或平行框架。

| 8文件窗口 | 原实现 A | 候选 B |
| --- | ---: | ---: |
| 释放到退休文件归零 | 31.435744s | 24.363927s |
| 首文件进展 | 2.937321s | 3.044571s |
| 后续7间隔中位 | 4.057650s | 3.054048s |

本窗口少约7.072秒（22.5%），与7次后续间隔各少一个原1秒空闲等待一致；首文件控制接近。100ms轮询及文件Sync有观测粒度，表中小数不代表更高测量精度。没有声明物理删除IO变快、SQL速度或吞吐倍率，也没有以重跑24文件推算产品上限。机制是已确认工作继续通过原调度信号推进，不是仅凭单条墙钟归因；无需机械重跑原326秒/容量/完整五状态或ABBA。

A 1项/35秒，B及相邻31项/125秒、0skip、冻结通过，涵盖共享文件最后引用、回收pins/认证/损坏、DROP、后台无worker落地/重开/read-only排除、显式维护合并/并发停止/UNKNOWN、压力与表定义等待。另原mutation_profile_smoke/rocks_2双写双读短混合1项/4秒、冻结及CSV通过；不把2秒负载窗口当长期稳定性。每个GC窗口8个物理文件按次归零，旧快照和重开值保持；native预留两侧均1358954496B，host预留在离散进展点分别另记，不当RSS或峰值比较。新增控制只增加调用内计数变量，无新常驻资源。

夹具首次两次编译失败保留：未限定的StorageOptions类型名冲突，以及FileSystem::Write要求可变缓冲而局部string为const；修复仅fixture，第三次4步/43.846秒构建通过，不当产品RED。候选生产函数六目标6步/20.062秒真实重建。证据在 `F:/db_test_data/storage_tuning_20261213/runs/base_gc_progress_*`，A/final源码、六模块/cache/runner身份分别归档 `evidence/base_gc_progress_{a,final}_20261215a`，小摘要见[检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/storage_tuning/Base%E5%9B%9E%E6%94%B6%E8%BF%9B%E5%B1%95%E5%94%A4%E9%86%92%E6%A3%80%E6%9F%A5%E7%82%B9.json)。

P0长期混合维护债务/自动Native调度、更广容量仍开放；本次没有证明所有SST历史字节擦除。P1供数/DML与非PK条件/聚合、P2写入维护和发布对齐继续，原Base缓存A/B、T4与T6决策边界保持。
