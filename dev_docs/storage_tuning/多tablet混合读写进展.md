# 多tablet混合读写进展

2026-12-16，P0进行中。承接[debt发布进展唤醒](债务发布进展唤醒.md)，补其单tablet/双写宽表窗口未覆盖的真实TYPE rocksdb、双tablet、双写双读、UPDATE/DELETE与Base GC交叠。复用既有rocks_multiwriter_cost的mutation_tablets/rocks_2正式case、run_storage_check.py、收据/批不变量oracle、旧快照/重开全量核验和0.5秒采样，不新增生产代码或另一测试框架。

只运行一个60秒正式case：532480行种子、双tablet各一初始RG/独立Base，两个客户端互斥PK请求区间，每请求原64行范围内UPDATE/DELETE的完整事务，20ms think、每客户端最多4096请求，不重试测量事务；两读取流分别做全量按批分组和value LIKE条件后分组，保留原类型、count/sum(id)、值/NULL不匹配数和已确认/已拒绝事务可见性检查。并发读不是完整逐值oracle，停止后以实际ACK关系做完整值/类型及旧快照、重开核验。

原默认Base后台及RocksDB LSM后台开启；不调用显式Native回收，不手工flush/fold/rewrite/GC，不改原120秒drain/GC期限、SQL deadline或8GiB停止线。2秒smoke不足以保证覆盖debt阶段，因此不先重复smoke；既有7项debt/bitmap/GC/取消等门已在当前机制通过，本轮按剩余具体风险定向补60秒组合，不跑全矩阵、旧180/600秒或容量清单。

保留准备阶段的原有显式已知拒绝处理合同，准备不混入写窗口；本case活跃窗口的拒绝/UNKNOWN不隐藏。报告每客户端/每读流进展、拒绝原因、旧快照保护的退役文件与释放后物理删除、pending和资源采样。仅凭退役文件不能精确推算debt提交数/四次followup，本case无新增后台DEBUG，不冒充逐任务取证或同合同原生性能对照，也不替代宽表/更大容量与原600秒FAIL归因。

源/模块复用已验收after_image，先核对36项源身份与当前树一致；所有产物置F:/db_test_data/storage_tuning_20261213，run独立命名。运行期间不改冻结源码/模块/driver，不并行其他测试或构建；若失败保留现场并定位，不提高期限或重复求绿。

## 本轮结果

debt_wake_multitablet_mixed_01通过：1项/108秒、0跳过，driver110.088秒，源码/模块冻结一致、原CSV门通过。60秒为活跃窗口，准备/停止后核验/GC包含在整轮时间中，不据整轮秒数作性能倍率。没有源码/驱动变更或额外构建。

| 流 | 完成/ACK | 明确REJECTED | 前/后30秒进展 | 最长无ACK |
| --- | --- | --- | --- | --- |
| 写客户端0 | 99 ACK / 201请求 | 102 | 47 / 52 ACK | 7.105578秒 |
| 写客户端1 | 91 ACK / 203请求 | 112 | 57 / 34 ACK | 6.457458秒 |
| 全量分组读流0 | 204次 | 0 | 105 / 98次 | 不适用 |
| 非PK条件分组读流1 | 337次 | 0 | 169 / 167次 | 不适用 |

每读流另有1次在途查询于60秒之后正常完成（末点60.204/60.033秒），不硬截其结果或重复计入30秒桶。214次拒绝均为原保护：186次table write version changed、28次rowgroup was retired；无UNKNOWN/其他错误。并发中的全部原批不变量和已确认/已拒绝可见性门通过；停止后完整值/类型、原始旧快照、重开全量核验通过。此读流仍是有PK表的非PK列条件/聚合，不替代尚待后端确认的无主键表要求。

初始tablet1/2各RG1、独立Base对象264/265，物理文件3,444,655/3,445,323B。停止时16文件，活跃6,815,993B、退役48,023,085B，pending=0；旧快照保护14文件且均真实存在。释放旧快照后约5.006秒，退役字节归零、14个对应物理文件全部不存在、剩2活跃文件；原120秒期限未变。不将文件计数冒充debt发布次数或长期Native/SST净回收证明。

178条0.5秒目标采样、无观测错误；全轮采样WS峰值615,579,648B、private626,724,864B，未触发8GiB测试停止线。state中的native_reserved固定1,358,954,496B为原资源容量预留，host_reserved也不是RSS，均不与上述进程物理量混同。完整摘要在evidence/debt_progress_wake_20261216a/multitablet_summary.json，原请求/错误/配置/状态和数据留在独立run。

本门补齐当前机制下单机双tablet、双写双读及GC交叠的一个正式组合；不宣称长期公平性或关键路径性能对齐。原无trace600秒FAIL保持，宽表/更广熵与容量、无主键表、缓存/T4/T6边界及P1/P2继续。后续按已存同SQL/PREPARE/Stage CPU证据推进独立P1 DML合并与供数成本，不因每次提交重跑本60秒组合或无新机制时反复扩大P0长窗。

## 共享分支集成

随后审查并合并远端288487f94f7的CBO共享聚合紧凑producer候选：沿原认证保留branch layout与独立候选，直接列投影/重复槽位恢复与原occurrence/类型/版本证明保持，当前资格仍限原生Duck表，不扩Rocks支持域。合并HEAD5dcdf03d222，公共native_candidate_plan.hpp相关CBO对象真实重编，六目标8步/53.673秒构建成功。

multitablet_mixed_shared_checks_01的CBO竞争、PK/冻结PK、staged source、保留输出及原投影映射SQL文件共6项/21秒、0跳过通过；multitablet_mixed_shared_cli_01的24项实际RBO/CBO SQL精确结果通过，含原16项及32列重复输出、4/128分组、相同/重排消费者的8项，每项PREPARE后执行两次。均冻结一致。integrated_image保存模块/36项源身份，不能将它冒充前述after_image的60秒测量身份；存储生产实现本轮未修改，不重跑60秒或原长窗。core C++成本/固定候选测试开关仍OFF，Linux未测，不用CLI语义检查冒充其验收。

推送前再合并d19c85aa14e的7行CTE成本计价：只在非lower-bound且有原materialization block时按输入chunk数计vector/heap segment初始化成本，不改运行时准入。合并HEADc27e260d465，实际六目标8步/54.021秒重建；multitablet_mixed_cte_cost_checks_01的CBO竞争及投影映射SQL文件2项/2秒，multitablet_mixed_cte_cost_cli_01原24项实际SQL均通过、冻结一致。另存cte_cost_image，原60秒结论仍绑定after_image；未重跑混合读写或无关存储门，core C++新成本门仍未运行。

追加远端94dfa6203ac仅修改core C++ join探索/连续超时测试及优化器文档，已审查，不含生产路径；当前core C++开关OFF，该测试不在本机验收范围，不因它重复构建/运行存储或CTE检查。
