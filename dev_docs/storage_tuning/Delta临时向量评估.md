# Delta 临时 Vector 分配评估

2026-12-15。P1/T3/P2 的历史取证切片：本页组合候选当时未验收并恢复原实现；后续仅读取接收器已独立通过[局部验收](Delta读取接收器验收.md)，累计写接收器仍保持原样。没有变更持久格式、原 table/tablet/RG/ordinal 模型、Delta/bitmap、默认值或资源权威。

## 已确认的重复工作

最新已有画像中，dense 完整聚合 Delta 位置约 3.05ms、值解码约 4.02ms，不能继续按已消除的 10ms 搜索成本归因。

ReadData 新建 Delta 接收 Vector、StageGroupData 解码旧累计 Delta 时，都先通过默认构造器分配 STANDARD_VECTOR_SIZE 数据缓冲。DecodeColumnPage 随后独立生成 staging，并以 ReferenceAndSetType 替换该缓冲，旧数据缓冲没有参与解码。已检索 Vector/StandardVectorBuffer 构造、EnsureDataAllocated、共享解码器及 pending Base/synopsis/统计调用；后三者已有 Vector(type,nullptr) 的无数据缓冲接收方式。

本次组合候选 B 只将上述两个构造器改为空接收器；隔离候选 C 只改 ReadData，累计更新恢复原样。不增加缓存、特殊数据分支或永久计数，不替换全局 allocator。实际 DecodeColumnPage、类型检查、NULL/损坏验证、输出 owner、缓存失效和原预算均保持。

三个含 Delta 状态的独立完整聚合均实际解码 260 个 VARCHAR 页。按当前默认 2048 元素、string_t 为 16B，B/C 可去掉的无用数据分配请求总量约 8.125MiB/次完整扫描；这是基于实际解码次数和原生构造路径推导的周转量，不是实测分配计数、RSS、峰值或常驻内存降幅。累计写路径的收益未单独量化。

## 实验与结论

原 A、新 B、B 重放、A 重放及只改读取的 C 共五个独立窗口，每个为既有八查询×五状态代表，545 条/67 字段、80 份计划、45 条非时间工作记录。全部值/类型/旧快照/维护门和输入冻结通过；五份计划逐字节一致，非时间工作记录逐项一致。A1/A2 全部输入哈希相同，B1/B2 全部输入哈希相同；A/B 仅 storage_data.cpp 及两个 Rocks 镜像变化，核心和其他模块不变。

组合候选通过 15 项/15 秒定向相邻门，覆盖累计 Delta、原页/损坏、NULL/类型、私有 lookup、部分读取、预算及失败输出。474 条 PK/写入代表检查通过（21 秒）。这些证明功能正确，不能替代性能验收。

| 正常窗口 | sparse 查询6 Rocks 中位 ms | sparse 查询6 Native 中位 ms | clean 查询0 Rocks 中位 ms |
| --- | ---: | ---: | ---: |
| A1 原实现 | 77.818 | 41.752 | 65.636 |
| B1 两处为空 | 82.825 | 39.710 | 66.481 |
| B2 原 B 镜像重放 | 150.271 | 77.550 | 119.504 |
| A2 原 A 镜像重放 | 78.012 | 42.503 | 66.463 |

查询6为 id%65536 分组，包含 count/sum/min(value) 和排序。B1 sparse 样本 81.53–85.87ms，两个 A 的样本为 77.19–78.79/77.02–79.51ms。该疑点没有被消除。B2 的无 Delta 查询及 Native 对照共同出现近两倍慢化，C 的 sparse 查询6同样约146.623ms且 Native 对照慢化，无法据这些窗口解释 B1 差异来自读取、累计更新、后续分配布局还是宿主波动。不凭累计进程 CPU 或服务名猜原因，也未修改宿主服务、线程或资源配置。

因此本轮不接受 B 或 C，不声明 SQL 加速或资源峰值改善。保留无用缓冲可消除的方向；下一步应在原 Profiler 中拆出查询6的 scan、hash 聚合、排序与输出，隔离准备阶段和实际查询，解释疑点后再验收。不机械继续重跑全部状态。

## 恢复与证据

A2 完成后，已逐 SHA 恢复原源码和两个镜像，刷新源码 mtime，再真实重建原实现，避免存储对象文件停留在候选。候选源码/镜像只保留在 F 盘归档，不在仓库保留废弃分支或开关；恢复后的检查结果登记[检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/storage_tuning/Delta%E4%B8%B4%E6%97%B6%E5%90%91%E9%87%8F%E6%A3%80%E6%9F%A5%E7%82%B9.json)。

根目录：`F:/db_test_data/storage_tuning_20261213`。原始 run 为 `runs/delta_empty_vector_*`；原 A、组合 B、隔离 C 归档分别为 `evidence/delta_empty_vector_{before,candidate,read_only}_20261215a`。原始结果不覆盖，不把功能 GREEN 写成性能通过。

整体 P0/P1/P2 仍活跃。Base 缓存读取语义、T4 原职责、T6 延期边界保持，本切片不重开资源复用决策。


原实现恢复后六目标实际6步重建通过，restored_green_01为10项/11秒、0skip、冻结通过；源码逐SHA与原A一致。当前源/六模块/cache/驱动另归档delta_empty_vector_restored_20261215a。

共享远端505f2ae9dde/bc9111f6044已审查并正常合并：已发布统计证明按性质纪元分段重验，探索完成任务保留当前规则/辅助来源位置，Memo或应用发布修订变化重建，整轮完成才发布。公共rule_registry.hpp/statistics_provider.hpp闭包六目标真实13步/77.573秒重建通过；delta_empty_vector_merge_green_01为17项/13秒、0skip、冻结通过，涵盖原Delta页/累计读资源、PK批读、CBO实际源/列事实/staged/绑定及SQL多tablet。core C++仍OFF，不冒称远端204项core检查；源/六模块/cache与对应CBO源归档delta_empty_vector_merged_20261215a，storage_data仍逐SHA为原A，两种优化候选均未落地，原窗口保持各自冻结身份。

共享远端f8ba9eaef39再次审查并正常合并：规则应用检查点按原组/槽/成员/过滤及统计证明位置继续重验，同一性质纪元保留进度、完整键完成才更新应用状态。rule_registry.hpp真实依赖闭包六目标8步/53.032秒重建通过；publish_merge_green_01为17项/14秒、0skip、冻结通过，core C++仍OFF。源/六模块/cache及CBO源另归档delta_empty_vector_publish_merged_20261215a；storage_data仍逐SHA为原A，候选未落地，前轮诊断身份不变。
