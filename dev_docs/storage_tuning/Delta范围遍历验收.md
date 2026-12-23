# Delta范围内顺序遍历验收

2026-12-14；P1/T3局部代表门通过，整体P0/P1/P2继续活跃。依据[Delta分项画像](Delta分项画像.md)位置构造为密集状态首项成本，复用现有Roaring，不修改原存储模型/格式/持久化、索引策略、事务/快照/可见性或资源权威。

原非索引读每个子范围遍历整条Delta记录并逐个Position(select)，然后丢弃范围外ordinal。现通过DeltaRecordView只读Positions引用，复用原生begin/move_equalorlarger和两次rank，定位当前范围及值页起止下标，只顺序遍历命中的位置；值下标仍是原记录内rank，绝对RG ordinal不变，原重复/乱序选择匹配、orders和散写保持。count为0时不计算范围尾部。旧遍历已替换；缓存索引和写入合并仍实际调用Position，故保留该API。

ScanReadMetrics新增两项uint64计数共16字节，随既有指标对象，A/B两侧使用同插桩；没有新增缓存、堆缓冲、队列或共享状态；局部原生迭代器借用本次回调内已拥有的不可变Roaring，既有positions工作空间/预算及输出owner不变。各调用独立，未引入跨节点身份/调度，未声称分布式验收。新增可选计数为ReadData遍历循环处理的ordinal和随机select次数，排除索引构造、Roaring内部seek/rank搜索工作和硬件load次数。关闭诊断不启动计时器。

## 正确性与实际构建

旧算法delta_range_walk_red_01真实RED：值/NULL先通过，dense读取2行却检查8个位置，sparse预期1却检查3。候选delta_range_walk_green_01为17项/19秒通过，0skip、冻结一致；包括跨Delta范围、范围内无更新、重复乱序、尾部、NULL、非零range/64K容器/uint32尾部位置-rank、private/late、hot/partial/资源、失败输出及原所有权保护。MSVC Release完整六目标加载链实际重编通过；核心C++单测开关关闭，未声称其覆盖；其他平台未测。

## 代表工作与正常耗时

全部数据位于F盘SATA HDD；源码/build在D盘NVMe。既有八查询五状态模式，单前台线程、Base worker关闭/手工落地，LSM保留；每run 545记录（500正常计时、45独立诊断）/80计划，全部值/类型/旧快照/维护门、冻结和CSV schema通过，无skip或采样上限命中。0.5秒进程族采样覆盖准备/oracle/两侧，不能冒充隔离查询RSS。

| 状态 | A ordinal检查 | B ordinal检查 | A随机select | B随机select | A位置构造ms | B位置构造ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| clean | 0 | 0 | 0 | 0 | 0.000 / 0.000 | 0.000 / 0.000 |
| sparse | 260 | 130 | 260 | 0 | 0.030 / 0.033 | 0.059 / 0.059 |
| dense | 532480 | 266240 | 532480 | 0 | 13.295 / 13.577 | 10.533 / 10.656 |
| hot_deleted | 540672 | 270336 | 540672 | 0 | 13.524 / 13.440 | 10.676 / 11.104 |
| rewritten | 0 | 0 | 0 | 0 | 0.000 / 0.000 | 0.000 / 0.000 |

以上为完整聚合的独立诊断，非正常计时中位数；非PK范围及低NDV分组亦具有相同ordinal/select下降。稀疏位置构造约30–33→59微秒（约+26–29微秒，约+80%–96%），保留该代价；没有按密度添加数据专用分支，正常sparse主要查询未见对应超噪声回退。

因首对的clean查询6/7及sparse查询7有毫秒波动，补平衡ABBA：before_01、after_01、after_02、before_02。A1/A2与B1/B2完整输入manifest逐项相同，重放保存的源码/六模块/配置且不构建，末尾逐SHA恢复B并刷新源码mtime，防后续旧对象误用。原始run、全部样本与控制波动保留，不能只选受益查询。

完整聚合正常计时中位数（ms），按A1/B1/B2/A2顺序：

| 状态 | Rocks | 原生 |
| --- | --- | --- |
| clean | 72.626 / 71.481 / 71.507 / 72.959 | 25.402 / 24.916 / 24.970 / 24.922 |
| sparse | 73.169 / 72.191 / 70.776 / 72.058 | 25.351 / 24.918 / 24.609 / 24.755 |
| dense | 93.910 / 89.737 / 88.981 / 93.210 | 25.802 / 25.929 / 25.920 / 25.892 |
| hot_deleted | 107.132 / 103.810 / 106.270 / 106.090 | 26.239 / 25.992 / 29.138 / 25.608 |
| rewritten | 80.621 / 79.477 / 81.125 / 80.536 | 27.008 / 26.515 / 25.984 / 26.347 |

不报固定SQL加速倍数或毫秒数：clean无Delta仍有波动；clean查询7 Rocks中位数92.676/95.381/93.234/89.007ms，native44.838/48.442/46.075/46.399ms，单次Rocks样本88.572–106.972ms。其ReadData独立诊断54.657/54.211/54.614/55.027ms稳定且该路径不进入新遍历，未证实存储回退；sparse查询7的慢样本和控制同样保留。真实ordinal/select工作下降、位置阶段改善与相关门支持局部接受，但不能据此宣称全部尾部或生产配置无回退。每查询4个正常样本不能给可靠p99。

本轮代表仍远未对齐：B1/B2 clean完整聚合71.481/71.507ms对原生24.916/24.970ms，非PK范围59.934/61.022ms对7.588/8.059ms。dense位置构造剩余10.5–10.7ms，包含选择匹配/vector增长/orders，不能把它归给已删除的逐位置select。后续按实际成本继续核实选择匹配和分配、Base认证/解码及其余准备开销，复用已有原语；不为当前查询加特例，不绕过损坏检测。P0持续写入/更大容量、P2 PK/写入维护与T7逐路径门仍开放，T4职责待确认/T6延期不变。

证据根F:/db_test_data/storage_tuning_20261213；A/B源码/六模块/配置归档evidence/delta_range_walk_{before,after}_20261214a。精确输入身份及摘要见[检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/storage_tuning/Delta%E8%8C%83%E5%9B%B4%E9%81%8D%E5%8E%86%E6%A3%80%E6%9F%A5%E7%82%B9.json)。回退仅恢复ReadData原非索引遍历；不涉及持久格式、数据迁移或产品配置。


合并远端94a2aa90b3e的R3构造器/公共计划辅助后，00d6184caab完整六目标加载链重建通过，delta_range_walk_merge_green_01共36项/43秒、0skip、冻结一致。追加统计/规划/ANALYZE/PREPARE和分组集、DISTINCT、LIMIT、UNNEST、集合运算SQL门；正式CBO入口仍走旧选中计划接口，本机未执行关闭的核心C++测试。合并后源码/六模块/配置归档delta_range_walk_merged_20261214a，存储与benchmark源码逐SHA与B一致；性能ABBA仍为合并前身份，不挪作合并后秒数。


远端再次前进到20150d4bad9，正常合并为e74d60800fb；完整六目标加载链通过，physical_plan unity对象实际依赖共享CBO/辅助头。delta_range_walk_wrappers_green_01为39通过/1 fixture缺失失败（47秒、0skip、冻结一致），原FAIL保留；未到TopN查询即失败，补F盘原仓库fixture并核对前后SHA后，delta_range_walk_topn_fixture_01单项通过（0秒测试/2.8秒驱动，0skip、冻结一致）。因此新增TopN/Prepare/物化CTE/Window四项均有实际通过证据，不声称40项在同一run全绿；39项不重复重跑。最新源码/模块/配置归档delta_range_walk_wrappers_20261214a，存储与benchmark源码仍逐SHA与有效B一致；性能保持原ABBA身份，整体目标继续active。
