# 首个完整 Base 批复用验收

2026-12-14。P1/T3 的一个代表切片通过，不代表 T3 或产品关键路径已对齐。完整身份、原始 run 哈希、全部查询中位数和预算状态见[检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/storage_tuning/Base%E6%89%B9%E5%A4%8D%E7%94%A8%E6%A3%80%E6%9F%A5%E7%82%B9.json)。

## 实现与原设计边界

复用 BaseSegmentReader/StorageBaseReader、ReadData staging 与原生 DataChunk::Move。首个有效 Base 已覆盖全部请求输出槽和投影、且返回独立 flat 向量时，直接转移向量并填写原 BaseOrder；省去第二轮逐单元版本比较和散写。ReadSelected 已按输出槽排列结果，稀疏、乱序及重复选择也可保持顺序；无 selection 时要求完整连续范围。部分范围/列、多个 pending 来源及后续 Base 保留原散写，之后 Delta/delete bitmap/最终输出压紧路径照常执行。

不修改 table/tablet/RG/ordinal、PK、Base/Delta/bitmap 的持久结构、提交/UNKNOWN、默认配置和资源权威。不跳过认证、目录证明匹配、覆盖检查或版本比较所需的后续来源。最终输出仍复制压紧，避免保留未选中行或被覆盖的字符串 arena 超出当前输出计费。没有新增全局缓存或延长解码页生命周期，原 staging 的初始缓冲在 Move 时释放，保留结果拥有独立输出。

初版仅接受无选择向量，定向断言发现公开完整扫描也传 selection，复用次数为零。F 盘 base_chunk_red_01/base_chunk_green_01 保留失败证据；最终按实际输出槽映射修正，不放宽值、顺序或工作量断言。

## 验证和代表结果

完整加载链构建 storage_tuning_base_chunk_packed_build_20261214a exit0。4项定向及65项相邻全部通过：乱序重复 probe、pending 部分来源回退、NULL、Delta 覆盖、删行原 ordinal、旧快照和保留输出；另覆盖列 Base 替换、单文件 fold、原 rewrite、四种存储类型和预算释放。未跑全存储领域。

F:/db_test_data/storage_tuning_20261213/runs 下 base_chunk_normal_01、base_chunk_diagnostic_01、base_chunk_operations_01 均 exit0、输入冻结一致、无8GiB采样上限触发。正常545记录（500计时与45工作量）、80计划；独立诊断565记录；写入/PK 418记录、6计划、17状态指标。正常计时500条均不采集阶段时钟。代表合同仍为单线程热态、关闭自动 Base worker/手工 FlushBase，LSM 正常运行。

| 状态 | 完整聚合前→后 ms | 本轮原生 ms | Base散写阶段前→后 ms | 复用单元 / 完成散写单元 |
| --- | --- | --- | --- | --- |
| clean | 140.297→122.013 | 25.790 | 17.274→0.926 | 1064960 / 0 |
| sparse | 140.066→124.225 | 25.008 | 17.496→0.960 | 1064960 / 0 |
| dense | 157.977→140.575 | 28.723 | 17.631→0.963 | 1064960 / 0 |
| hot_deleted | 159.836→140.513 | 26.967 | 17.747→1.015 | 1064700 / 0 |
| rewritten | 140.016→122.493 | 26.729 | 15.872→0.984 | 1064700 / 0 |

每状态260个完整批直接转移；物理解码仍1040页，clean有效载荷6807284B、rewrite后5589973B，均与前一画像一致。clean ReadData 121.293→102.579ms，payload认证仍31.533ms、解码15.477ms、reader输出复制9.316ms，说明认证和第一次组批仍是独立成本。五状态八查询正常中位数本轮均下降，但不把全部墙钟差值单因归给此优化：前一画像为10e1e48d54d加阶段计时，本轮为19deebac1ee加本切片，期间 Memo 的三处核心源码有变化；默认计时CBO关闭，保留实际版本/产物，不冒充单变量对照。省去真实散写由代码、计数和独立阶段诊断共同证明。

clean非PK范围107.100ms、低NDV分组128.353ms；rewrite后分别110.120/131.754ms，仍有较大差距。写入/PK未改持久路径：批8192行107.814/82.181ms、单行sync8.559/7.632ms、64行sync11.373/9.896ms（Rocks/原生）。前次64行两侧为9.922/8.542ms，本轮同步涨幅接近；单行两侧同步下降，保留HDD波动，不能归因Base批优化。SQL命中/缺失3.618/1.116ms、128重复/miss probe113.245ms；API单点/128 gather为0.144/0.389ms，层次分列，不宣称SQL点查已对齐。

双方完成536640行，主批Flush后pending=0，小批提交后320192B，live Base6892020B、retired=0；写入headroom峰53525344B/上限134217728B，拒绝0。采样进程工作集峰正常580.2MiB、诊断572.0MiB、操作432.5MiB；包含准备/oracle和双方，非单侧独占RSS；manager配额与采样RSS分列，不作内存下降结论。

## 后续与回退

移除 ReadData 的完整批转移分支及对应 has_base_values 记录即可回到原散写，不改磁盘格式。下一步继续分解 ReadData 其余准备/可见性/Delta/最终输出成本，并推进 T4 非PK条件与聚合可信事实对照；认证算法/格式不擅改。P0 默认后台维护/变更/并发/容量、T5 PK SQL与API差距、维护生命周期和T7正式对齐继续活跃；T6真正并行SQL source仍延期。


共享分支同步：审查并正常合入7ff6fe05931（Memo已探索子组复用，未改存储或规范），合并0c6f23c5fd5；完整加载链重建exit0，F盘base_chunk_memo_sync_green_01的9项SQL/统计/Base集成检查通过、冻结一致。性能原始产物仍对应19deebac1ee加本切片，未将合并后小集成门冒充新性能基线。切片提交ab7c9eddf40；总体目标继续active。
