# 180秒混合变更与九轮Native回收

2026-12-15。P0/T1 补充[三轮回收](Native持续回收验收.md)与原180秒持续变更之间的交叠缺口。仅扩展已有 Catch 夹具与 F 盘 runner，未改生产源码、格式、默认设置、预算或提交语义。组合原 stability 与 continuous 标志：同表双tablet、532480行、双SQL写者UPDATE/DELETE/小批写入及双读者，默认Base后台/GC保持启用；180秒内不早于1/21/…/161秒先Flush再启动9个独立Native horizon，每次仍1closure/128MiB输入/64MiBworkspace，每horizon最多64次。Native仍为测试显式调用。

真实测试bundle4步/44.716秒重建通过，原3-horizon小档控制1项/15秒、25条有效内存采样通过。新增正式组合窗口1项/326秒、0skip，driver327.774秒，冻结/CSV/每客户端每30秒进展验证均通过，544条内存采样完整、无采样错误与停止线触发。

| horizon | 调用数 | 实际closure | SST竞争拒绝 | 完成秒 |
| --- | ---: | ---: | ---: | ---: |
| 0 | 4 | 3 | 0 | 5.533 |
| 1 | 3 | 1 | 1 | 24.910 |
| 2 | 3 | 1 | 1 | 43.786 |
| 3 | 5 | 4 | 0 | 68.625 |
| 4 | 3 | 1 | 1 | 84.547 |
| 5 | 3 | 1 | 1 | 104.446 |
| 6 | 5 | 4 | 0 | 128.481 |
| 7 | 5 | 4 | 0 | 148.501 |
| 8 | 3 | 1 | 1 | 164.476 |

9轮共20次closure、5次已知SST竞争拒绝后取得进展；释放旧快照后又完成1次closure，最终has_more=false。原异常类型仍为OutOfMemoryException，但原文均为必要SST正被压缩，不能称内存不足。无生产重试或UNKNOWN改动。

两写者成功/拒绝分别430/264、245/439，未出现UNKNOWN或其他状态。拒绝原因为655次table write version changed、48次rowgroup was retired。每30秒成功数分别为67/89/68/86/60/60和49/30/40/31/31/64，最长无ACK间隔约4.678/8.170秒。两读流分别589/1060请求，每30秒均有完成。各horizon的SQL ACK墙钟交叠明细保存在检查点；不外推内部提交并行。

旧快照全值、当前全值和重开通过。24个退休Base文件在持快照期间存在，释放后由默认GC物理删除，退休字节81328787→0，仍有2个live文件。旧快照在182.619秒释放，284.699秒确认归零，约102.080秒；原120秒等待上限未改变。该清理时长保留为后续默认GC吞吐/调度归因依据，不以本次归零宣称长期债务收敛。

采样working set最大636952576B，操作系统报告的进程峰值working set最大652333056B；采样private bytes最大647712768B，峰值pagefile计量最大657289216B。host/native预留峰值分别1904387070/1358954496B，分别报告，不相加，也不等同RSS；本轮pending Base采样均为0。0.5秒外部采样仍有离散性，不能排除采样间瞬时峰值。

源码/六模块/cache/runner与manifest在 `F:/db_test_data/storage_tuning_20261213/evidence/native_stability_final_20261215a`，原始结果在 `runs/native_stability_{smoke,formal}_01`，小摘要见[检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/storage_tuning/Native%E6%8C%81%E7%BB%AD%E5%9B%9E%E6%94%B6%E9%95%BF%E7%AA%97%E6%A3%80%E6%9F%A5%E7%82%B9.json)。原三轮正式RSS明细缺陷的历史不改写，新窗口使用已修复验证器，原采样变量不会被horizon行覆盖。五个生产镜像逐SHA保持workspace_schema集成版本，仅测试bundle随夹具变化；没有重复完整容量、五状态或原四case。

本轮是3分钟受控证据，自动Native调度、长期LSM债务/空间收敛、更广熵/宽表/容量及关键路径最终对齐仍开放；默认GC在批量释放后的耗时应继续归因。P1/P2继续，Base缓存A/B、T4原职责和T6延期边界保持。

共享远端30c913f0a4a/425f8c1c6e2已审查合并：replxx的旧MSVC snprintf宏只在_MSC_VER定义时比较版本，Windows头守卫改用_WIN32，修正MinGW兼容；当前MSVC条件等价。六目标构建实际9步/13.519秒，仅replxx与program测试bundle重建；15项/8秒终端、预算及累计Delta相邻门通过、0skip、冻结不变。新源/六模块/cache/runner另归档native_stability_merged_20261215a；正式长窗仍绑定原模块，未因兼容守卫再跑180秒。未冒称MinGW或Linux运行。

正常push曾因共享分支前进被拒；已审查51980516092/dcebfea37e5并正常合并：物化CTE按BufferManager实际payload进位、完整allocation块计准入，固定必需/自适应条件内存及逻辑读写量责任保持。cost_model.hpp依赖闭包六目标13步/76.007秒真实重建，17项/15秒、0skip、冻结通过，含累计Delta及CBO实际源/列事实/staged/绑定/多tablet与CTE交换/缓冲退化/递归SQL。core C++仍OFF，不冒称远端71项core；源/六模块/cache/runner与对应CBO源另归档native_stability_cte_merged_20261215a，正式180秒窗口原身份不变，不重复长窗。
