# Delta 直接解码合并

## 合并期间借用新输入字符串

StageGroupData 持有 selected 到 EncodeMergedDeltaRecord 完成。原 ScatterStorageColumn 经 VectorScatterWriter 的字符串赋值复制非内联输入，接着编码再次复制到最终记录。旧页借用只覆盖了前一版本。现在用 ScatterDeltaMergeColumn 在已初始化的私有向量上按位置构建单元素 VectorWriter，直接 WriteStringRef，避免改变整个向量的长度。有效输入恢复有效位，NULL 覆盖继续写空。复用原类型注册和完整边界检查。固定宽度和普通散写仍走原 codec。保留完整旧页校验、原预算、位置集合、编码格式和提交语义。

Windows Release，基于 0aa833d3e95。F:/db_test_data/storage_tuning_20261213 下 evidence/delta_input_refs_20261217a 保存候选及驱动。原版镜像在 evidence/delete_phase_20261217a/delete_phase_restore，源清单核对一致。初始 A1 误用上一诊断驱动，缺环境变量，未启动测试。后改用 run_stage.py。测试首次构建误用 Vector 赋值，改用 Reference 释放输入。delta_input_refs_b02 六目标及 20 项通过。新检查覆盖字典输入、长中文与内嵌零、NULL 双向覆盖、压缩与普通旧页。普通页私有合并堆为空，通用散写堆仍持有长串，释放输入和覆盖旧页后最终编码仍可独立解码。

按 runs/delta_input_refs_ 后缀复核。compare.py a01 b1 b2 a2 每轮 320 个分段样本，每路径去掉首样本取其余七次中位。另用 merge.py ap1 bp1 bp2 ap2 核对每轮 32 次同值更新的 576 条合并事件，非时间字段逐条相同。每列和每轮独立计量，单位 ms。

| 轮次 | 单列 SQL 暂存 | 原生单列 | 全列 SQL 暂存 | 原生全列 | 同值更新每次输入散写均值 | 合并各段合计均值 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| A1 | 6.148 | 2.442 | 26.066 | 22.934 | 0.510 | 2.652 |
| B1 | 11.301 | 3.639 | 31.771 | 38.133 | 0.202 | 3.170 |
| B2 | 5.656 | 2.262 | 26.154 | 21.304 | 0.126 | 2.045 |
| A2 | 5.950 | 3.031 | 27.408 | 21.943 | 0.463 | 2.381 |

B1 在两种引擎均有慢样本。全列预编译暂存四轮为 24.914、46.155、24.713、24.740 ms，原生为 20.416、37.738、20.106、20.479 ms。保留反向结果。合并画像与普通 SQL 分开采集，确认输入堆复制消除及散写局部收益，未证实整体提速。

合入 c2bb404f883 后 delta_input_refs_merged 通过 21 项。随后统一类型注册检查，delta_input_refs_final 六目标及 21 项零跳过。最终镜像 bp3 另测输入散写 0.127 ms，合并各段合计 1.889 ms，非时间字段与 ap1 一致。该样本独立于上述四轮。

2026-12-16；P1-1局部资源/回归门通过，整体性能未对齐。[DML分段](DML暂存阶段画像.md)的单列128行Delta约2.522ms，完整解码/旧散写/编码各约0.4–0.5ms；原codec先生成旧向量并复制长串，再散写到合并向量复制一次。

检索ColumnCodec单注册表、DecodeColumnPageBuffer/DecodeValues、Native FlatVector Writer/ScatterWriter及ScatterStorageColumn。扩展同一个完整页解码入口，将每个源行直接写到显式目标位置；复用原固定值/字符串校验、解压和NULL位图归一化，不复制第二套codec，不引入借用字符串/owner接口。目标为调用者已准入的私有flat向量，完整位置映射提前验证，失败可修改私有工作区但不得发布。每个旧值仍完整解码、复制一次到合并向量，所有未覆盖旧值的损坏仍拒绝；新值保持原scatter，最终完整编码和字节相同省PUT保持。

不改table/tablet/RG/ordinal、Delta/bitmap/PK格式、synopsis/fence、重绑定、sync ACK/UNKNOWN或预算公式。原scratch和host准入保留，取消/异常不发布半批。H=1/H>1均是本地合并缓冲实现，不增加节点协议。回退为StageGroupData恢复旧DecodeColumnPage+ScatterStorageColumn。

证据根F:/db_test_data/storage_tuning_20261213/evidence/delta_direct_decode_20261216a，修改前已冻结before_image（efd2275d563源码及当前六模块）。先做同codec的值/位模式、NULL/空/NUL/Unicode长串、非单调/重复位置、压缩/原NULL位图、损坏及无效目标门；计数分配器对照两步旧解码证明省中间向量/载荷，不能只看内部scatter计数。方向为优化，无生产行为缺陷，不伪造旧版应失败的语义RED。

公共头需真实六目标依赖闭包，之后Delta/partial/private/预算/owner相邻。复用原wide正常ABBA及同Stage诊断小档，保持全值/类型/旧快照/rewrite/reopen，单列改变、新位置、全列同值与读控制都保留；正常退化不能用少分配掩盖。融合后原DEBUG decode段包含直接散写，旧scatter段仅计指标更新，须按联合段解释，不跨口径单比decode。只因本机制变化补受影响小档，不跑P0容量/600秒或全领域；core C++ OFF及Linux未测保持。

## 定向及正常计时检查点

两次构建夹具编译错误保留（LogicalType枚举推导/most-vexing parse，随后CSV const缓冲不符合FileSystem::Write）；没有在失败构建后运行测试。最终六目标ready_build_01成功，前次公共头的真实重编闭包及剩余对象完成后最终6步22.289秒。delta_direct_decode_green_01共20项19秒、0skip/冻结通过。直接散写测试核对四类型、NULL/空/Unicode+NUL长串、负零/NaN逐字节重编码、非单调/重复位置、压缩/原NULL位图、越界/类型/常量目标/限额、被后续值覆盖的损坏旧NULL及空页；既有原始Delta、append、partial、私有暂存、同值省PUT和预算相邻保持。

64个8195B字符串页，计数分配器实测旧两步/直接分配14/7次、峰值2066432/1033216B，释放后均0。新目标在源编码销毁后保留完整值，借用生命期没有新增。数字是该分配器下解码/目标工作区峰值，不是进程RSS或所有资源额度。

原wide正常ABBA四轮均全值/旧快照/rewrite/reopen及冻结通过，全部准备批字节、mutation、准入及旧值/新值安装计数相同。各进程四查询中位us（同值autocommit、改变一行autocommit、PK、非PK聚合）：A1=85315/117632.5/9842/10653.5，B1=80237.5/162745.5/10862.5/5099.5，B2=66034/150030.5/6738.5/4955.5，A2=64527.5/150914/5481/4990。保留全部样本，不报告稳定墙钟收益；改变一行的B1及两侧漂移不足以直接宣布无回退，也不能凭既有历史WAL证据归因这批反向样本。

为处理此具体反证，复用原compare环境一次显式Stage/rollback ABBA（四case×SQL/PREPARE×Native/Rocks，各2预热+8正式；DEBUG关闭，首次画像另存且不计正式，CPU读取在墙钟窗口外）。有改变值/新位置/同值和Native公共SQL控制，无COMMIT/fsync窗口；保留320窗口/16画像与完整生命周期，核对正常暂存是否存在候选特有回退。它不替代上述同步提交反向样本，不重跑同一autocommit矩阵求绿，不提升预算或关闭持久性，结果见下。

## Stage 对照与落地边界

四轮Stage对照均完整生命周期、320窗口、8编译/16画像及冻结通过，29/29/29/30秒。每轮Rocks直接SQL四case中位ms：

| 轮次 | 全列128行改变 | 全列1行改变 | 单列128行改变 | 全列128行同值 |
| --- | ---: | ---: | ---: | ---: |
| A1 | 29.204 | 22.957 | 7.786 | 28.015 |
| B1 | 27.421 | 23.015 | 7.034 | 28.775 |
| B2 | 28.904 | 22.818 | 6.863 | 27.146 |
| A2 | 28.256 | 25.732 | 7.164 | 28.334 |

全部Native/PREPARE原始值在stage_abba.json及run CSV。保留反向：单列Rocks PREPARE中位A1/B1/B2/A2为6.801/6.758/7.188/6.741ms；B2比A2高约0.447ms，但该路径四进程正常样本范围6.118–8.631ms，其他轮次/直接SQL未重复候选特有退化，不据此宣称稳定PREPARE增益。32条直接SQL Stage累计线程CPU A1/B1/B2/A2=578.125/656.250/546.875/593.750ms，PREPARE=562.500/531.250/593.750/578.125ms；原生控制亦有波动，15.625ms量化不支持CPU下降结论。没有用CPU/Stage对照追溯解释原autocommit反向样本或删除它们。

接受本切片依据：完整语义/资源/损坏门及分配器下可复现的实际少分配、少复制；正常ABBA和受控Stage未发现可归因、重复的候选特有超噪声退化。仅接受当前小档的分配收益，不报告稳定SQL加速、整体对齐或原提交漂移已解决；更广分布/默认后台/尾延迟仍开放。

neighbors_01补10项10秒/0skip/冻结，含PK页面和批取、私有回滚/旧快照、source预算/输出owner及不选中损坏Delta/压缩末尾损坏。最终只强化新测试：清零并释放编码源后逐值及逐字节重编码对拍；owner_build_01六目标6步20.126秒，owner_green_01四项2秒/0skip/冻结通过，分配计数仍14→7/峰值2066432→1033216B。final_candidate_image保存最终源/模块；其Rocks生产模块与正常/Stage所测candidate_image逐字节相同，原benchmark源码在before/candidate/final三者相同。summarize.py/verification.json校验全部八轮、准备批同一合同、测试产物与最终生产身份。两处轻微原有格式对齐随formatter保留，没有算法重排。

旧StageGroupData中的中间旧向量/两步旧散写代码已移除，通用DecodeColumnPage和ScatterStorageColumn继续服务其他现有调用；没有留下未接线的原型或借用通路。下一P1继续累计Delta剩余输入复制/编码及公共DML/共同供数真实差距，P0原公平性/容量、P1非主键表条件聚合和其余P2保持。core C++ OFF，Linux未运行。

## 共享集成

独立提交55a84dc3277正常合入远端3a5883ed57b为ef168ae7723：审查了staged filter能力检查按解析后的child group共享，正/负结论完成后发布，memo版本变化清空，预算停点保留未完成游标；原能力/成本竞争不变。公共search_engine.hpp真实六目标13步80.574秒重建，delta_direct_filter_merge_green_01十项12秒/0skip/冻结通过（含新codec/分配/partial/同值、staged计划/合同、PK冻结、工作量及nullable IN SQL文件），delta_direct_filter_merge_cli_01二十四项实际RBO/CBO SQL结果及冻结通过。

新源/六模块/cache及计价/引擎头另存integrated_image，原两组ABBA仍各绑定before_image/candidate_image，不重贴集成计时或重复八轮。core C++仍OFF，远端能力缓存单元未冒称本机执行，Linux未运行；原P0/P1/P2剩余队列保持。

## 合并期间借用旧字符串

2026-12-17。StageGroupData 的旧记录来自事务内前一版本或本地 PinnableSlice，二者均在新记录编码完毕后才允许释放。仅对新建私有向量、完整普通 VARCHAR 页和严格递增目标使用 WriteStringRef。空洞补 NULL，新值按原 scatter 覆盖。保留原偏移、NULL 位图和长度检查。压缩页继续复制，通用读取及部分 scatter 保持拥有数据。编码结果独立拥有字节，预算、原子域、格式和持久性不变。

根目录 F:/db_test_data/storage_tuning_20261213。A 为 evidence/update_ordinals_20261217a/update_ordinals_01，B 为 evidence/delta_string_20261217a/delta_string_01。冻结源码清单中 rocks_scan.cpp 仅换行不同。Windows Release 六目标构建及 runs/delta_string_01 定向 34/34 通过。含内嵌零、中文的长串在普通页合并后字符串堆为空，覆盖源页后重编码结果仍正确。另验压缩回退、NULL 覆盖、空串、空洞、非法偏移及重复目标。

runs/delta_string_{a1,b1,b2,a2} 四轮完整生命周期通过。准备批、准入、安装计数及 mutation 非时间字段一致。下表为每进程中位 ms，最后两列取自另一次 runs/delta_string_stage_{a1,b1,b2,a2} 的单列 128 行 PREPARE 暂存，各轮 320 窗口、冻结和内存检查通过。

| 轮次 | 同值提交 | 改一行提交 | PK | 非 PK 聚合 | Rocks 暂存 | 原生暂存 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| A1 | 76.602 | 151.905 | 6.684 | 4.683 | 6.399 | 2.184 |
| B1 | 74.099 | 142.238 | 6.604 | 4.561 | 11.107 | 3.819 |
| B2 | 74.409 | 131.508 | 6.853 | 5.067 | 9.969 | 3.969 |
| A2 | 62.194 | 157.121 | 6.750 | 4.740 | 7.038 | 2.127 |

改单行提交在两个 B 样本中均较快，同值提交交错。Stage 两轮 B 的原生耗时也上升，单列 Rocks/原生比依次 2.93、2.91、2.51、3.31。全列改变 128 行 PREPARE 的 Rocks 中位为 26.79、44.55、45.27、25.80 ms，原生为 20.34、38.26、36.21、20.23 ms。保留反向样本，仅确认私有堆复制消除，无法排除耗时回退。累计记录仍完整编码，后续按阶段复核，不据此宣告对齐。
