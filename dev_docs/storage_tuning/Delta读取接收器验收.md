# Delta 读取接收器减少临时缓冲

后续累计写已按[独立写入切片](Delta累计写接收器验收.md)验证，本文仍保留当时只改读取的原始边界和证据。

2026-12-15。P1/T3 的工作量切片，仅修改 ReadData 创建 Delta 解码接收器的一处构造器。累计写路径保持原样；原 table/tablet/RG/ordinal、格式、校验、bitmap、快照、owner、配额和默认值均保持。

## 实现与复用

复用已有 pending Base、synopsis 和统计读取使用的 Vector(type,nullptr)。原 make_uniq<Vector>(type) 会经 StandardVectorBuffer 为默认 2048 个元素分配数据缓冲；DecodeColumnPage 独立创建 staging 后以 ReferenceAndSetType 替换接收器，原缓冲没有承载任何解码数据。改为空缓冲接收器后，实际解码、类型/NULL/损坏检查与输出所有权都沿原实现，不新增缓存、常驻元数据或资源权威。

每次实际 Delta 页解码消除一份默认数据缓冲分配/释放及无用 buffer 对象。当前完整 VARCHAR 扫描的 260 次解码，对应约 8.125MiB 的原无用数据分配请求周转量；该值由实际解码次数与原生构造路径推导，不是实测分配计数、RSS、峰值或常驻内存降幅。保留的解码缓存命中没有新构造，不重复计算。

## 对前轮疑点的处理

[前轮评估](Delta临时向量评估.md)的“两处一起修改”候选没有通过验收，已恢复；原 B1 sparse 高基数分组约 82.8ms，而原 A1/A2 约 77.8/78.0ms，另有 B2/C 的 Native 与无 Delta 共同慢化。本页不删除这些结果，也不将其改写成通过。

复核原记录发现，B1 的查询6独立诊断 ReadData 为 48.042ms，原 A1/A2 为 48.129/47.323ms；但独立诊断不能从正常计时中位数中相减定位慢化。于是扩展原 rocks_pipeline_cost 的可选 operator_profile 诊断：使用已有 QueryProfiler 树，导出同次查询各算子的类型、时间、行数及查询墙钟。节点序号只在本次导出中有效，不输出或使用进程指针身份。

先做只运行查询6的隔离对照，再以 operator_profile_context 保留原0–7查询顺序、原准备和正常窗口，只在 clean/sparse 导出查询6；额外 Native/预加载诊断放在该正常窗口之后。sparse 后核验旧视图和资源释放，不进入 dense/hot/rewrite。原正常模式及67字段保持；F盘 driver 原有模式的环境表达式逐 AST 一致，只新增显式诊断 flag。

孤立查询与保留前序查询的原 A 均能出现 Hash 聚合波动，扫描约51ms；前序负载后的原 A 的 Hash 诊断约19ms，孤立原 A 约16ms。数据只表明扫描和聚合需要分别观察，未证明 allocator、CPU频率、IO或某宿主服务是唯一原因。算子时间是 Profiler 墙钟，不能当独占 CPU；本页不依赖算子之和等于完整查询时间。

## 同夹具、同核心的平衡对照

context A1/B1/B2/A2 各218条pipeline记录、18条非时间工作、32份计划和48条operator记录，全部完整值/类型/旧视图、CSV、输入冻结与停止线检查通过。A1/A2 输入逐哈希相同，B1/B2 输入逐哈希相同；四份计划逐字节一致，非时间工作逐项一致。A/B仅 storage_data.cpp 和两个 Rocks 镜像变化，测试源、driver、核心及其他模块相同。

查询6为 id%65536 分组并排序。正常四样本中位数（ms）：

| 状态 | A1 | B1 | B2 | A2 |
| --- | ---: | ---: | ---: | ---: |
| clean，无 Delta | 77.540 | 80.840 | 78.788 | 81.151 |
| sparse | 83.205 | 79.222 | 78.991 | 79.239 |

首对 clean 控制的慢化没有在平衡重放中与候选稳定同向出现；sparse 原先约5ms固定差异也未复现。相关样本区间及全部算子分项保存在检查点和原始 run，未删慢样本。不声明固定 SQL 加速，接受依据是无用分配真实消除，以及相关正确性、资源门和同上下文对照未显示可归因的超噪声回退。当前样本不能给可靠 p99 或完整生产配置尾延迟保证。

## 验证与边界

读取候选通过15项/16秒定向相邻门，覆盖原 Delta 页/位置/损坏、累计记录、NULL/类型、私有 lookup、部分读取、预算与失败输出。无诊断窄投影控制1项/21秒通过，恢复原flag为空、没有operator文件；474条PK/写入代表1项/19秒通过。候选生产源逐SHA等于前轮只改读取C的源，该C已通过原五状态全值门；此前C的性能共慢化仍保留，不能当本轮稳定速度证据。

最初 operator 导出测试编译失败，是把 Profiler 的算子引用键当数字；改为局部序号后重新构建通过，原 build_01 保留，不当生产 RED。A2后逐SHA恢复最终读取候选并刷新源mtime，六目标真实6步/25.532秒重建，最终小门10项/10秒、0skip、冻结通过，详见[检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/storage_tuning/Delta%E8%AF%BB%E5%8F%96%E6%8E%A5%E6%94%B6%E5%99%A8%E6%A3%80%E6%9F%A5%E7%82%B9.json)。原窗口仍绑定原镜像，不冒充最终重链镜像。

累计写解码接收器仍保留原构造器，后续独立验证DML成本；不将本次读取验收外推写路径。P0稳定性/容量、其余供数、非PK条件/聚合、PK/维护和最终对齐仍开放；Base缓存A/B、T4原职责及T6延期边界保持。

证据根为 `F:/db_test_data/storage_tuning_20261213`，原始 run 位于 `runs/group_operator_*`，隔离及context各自源/镜像归档于 `evidence/group_operator_*_20261215a`。诊断模式只属于现有测试夹具，没有新增生产SQL设置。


最终源/六模块/cache/三个driver另归档group_operator_final_20261215a。旧隔离模式的Native诊断在正常窗口之前，context模式移至窗口之后；两类窗口各自绑定版本，不声称夹具跨模式相同。

共享远端798232fa425/a1d854f662d/e1798cb2898已审查并正常合并：固定孩子定价只导出所需RelationStats，按原映射保留绑定/唯一键，派生接管已重映射输入并复用冻结只读列统计；可变关系统计保持独立复制和来源/版本/类型/collation校验。公共statistics_provider.hpp闭包六目标真实13步/75.690秒重建通过；group_operator_merge_green_01为17项/14秒、0skip、冻结通过，覆盖Delta/lookup资源与CBO实际源/列事实/staged/绑定和SQL多tablet。core C++仍OFF，不冒称远端71项core检查；源/六模块/cache及对应CBO源归档group_operator_merged_20261215a，存储及fixture源逐SHA保持R，原ABBA仍绑定原冻结模块，不重复性能窗口。
