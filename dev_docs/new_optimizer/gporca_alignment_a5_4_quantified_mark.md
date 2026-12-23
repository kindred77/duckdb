# A5.4：相关量词 MARK 的计数状态与选定统计定价

范围：原生 Hash Join 的相关量词分组状态；沿同一 Memo、Job、CostContext 与固定原生构造流程接入，不复制 COUNT 内核或另建相关执行器。

## 原生状态与能力边界

当 mark_types 比比较条件少一项时，原生 Hash Join 为每个相关键组维护 COUNT(*) 和 COUNT(value)，以区分空组、全 NULL 组及存在非 NULL 的组。此前 CBO 只接纳纯相关键 MARK，该额外状态尚未进入成本与资源描述，因此相关 =ANY/NOT IN 等仍被拒绝。

现在将原有内核中的两项内置聚合绑定提取到 BindCorrelatedMarkJoinAggregates；原生 InitializeHashTable 与 CBO 描述共用同一实现。内置函数仍从完全限定的 system catalog 解析，用户同名函数不会被误选。执行期保持原来的表达式 owner 和 GroupedAggregateHashTable；规划只创建绑定和布局元数据，不初始化执行哈希表或执行源。

固定构造只接纳 HASH、类型一致的 null-safe 相关键前缀，以及至多一个标准三值比较。Nested Loop、额外 null-safe 量词比较、不匹配类型、重复消除状态和超额条件继续拒绝，不将额外状态藏在普通 MARK 名义下。

## 选定输入、内存与工作

追加状态在已有 FinalizePlanCost 完整孩子统计对就绪后准备。右孩子 current 快照经原始槽映射重绑定，原生分组服务派生组数；不会重新读取 canonical group 代表统计代替选定输入。baseline 保持独立身份。

布局复用原生相关键、附加 HASH 列及两个 COUNT 状态；容量使用原生初始值、resize threshold 和容量方法，数据按原生 row block 大小向上取整，并计入 COUNT 结果向量及 validity。估计 global 与最多 local 哈希表并存的峰值；可变键堆沿用现有宽度代理。所有组数和并发复制数均为资源估计，不构成精确峰值或硬基数证明。

额外分组状态不借用主 Hash Join 的 spill 信用；require_known_memory 仍拒绝估计内存。CostInput 复用 aggregate_memory_bytes/groups/group_state_bytes，Hash Join 在既有状态之外加上该不可回收状态。工作量沿用原生聚合成本代理并加入分组查询工作，不计第二次外部孩子成本。成本校准仍归 A6。

## 验证方法

正常客户端用例包括 =ANY、NOT IN、<ALL、<>ANY，预算 0/300000 与线程 1/2。独立布尔 VALUES 真值表区分空组、全 NULL、NULL probe、无匹配相关键、NULL 相关键和非 NULL 匹配。完整 Planner Can/Should、真实 CBO 选择与普通预备图的物理算子序列一致，连续三次正常执行同一预备句；不手工安装替代算法。<ALL 是已有可执行控制，不能冒充本次新增能力。

成本控制用例在真实 NativePhysicalCandidateProvider/Engine 中，仅改变选定右侧的估计 NDV 1000/5000，baseline 为 10000、输入行数保持 10000。检查实际 finalized CostInput 与结果的组数、状态宽度、额外内存及无 spill 信用；一块原生 row block 的资源额度与严格已知请求均须拒绝。它是元数据/定价合同证据，不作为该合成估计变体的物理执行证据。


## 验证记录与剩余范围

- 首轮客户端检查发现 =ANY/NOT IN 的准入缺口；加入 <>ANY 和成本控制后，两项测试共 14 处失败（12 个客户端准入检查、两个成本控制无可执行方案）。<ALL 的四个组合此前已支持。
- 接入后暴露成本模型仍只允许 HASH_AGGREGATE 携带 aggregate_memory_bytes。新增独立模型测试再次复现该拒绝；现在仅额外允许有分组状态且两个 spill 标志均关闭的 HASH_JOIN，其他操作继续拒绝。
- 模型独立检查 8 字节固定状态 + 16 字节主 hash 状态 + 96 字节计数状态 = 120 字节，自身下界一致；119 字节额度拒绝，零状态宽度、两类 spill 标志及 Nested Loop 描述拒绝。
- 最终定向 6 项通过、0 跳过，包括 16 客户端组合的 48 次正常公共执行和两种选定 NDV 的成本控制。原生 any_all 与三个 MARK 关联 SQL 文件共 23 项通过、0 跳过；相邻 provider/cost/client/builder/statistics 等 104 项通过、0 跳过，计数重叠。

完整当前 CBO **624/624、0 跳过、158 秒**通过；198 份相关源码/测试、7 份运行文件及 26 份参考在最终验证期间保持一致，原有 43 份工作文件保留。见[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_quantified_mark_v1/result.json)与[身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_quantified_mark_v1/identity.json)。该身份是实际核对范围，不是完整构建依赖闭包。

本切片不关闭 Task 6 或 A5/A6。Task 6 仍需依据原始合同逐项核对相关服务、CTE、原生物化 owner 与实际重扫能力；全族/规则/入口迁移及旧接口退出归 Task 8，完整产品与配置、资源/语义及成本留出校准归 Task 9–10。不得将本切片的原生估计描述当作已校准的精确峰值或性能保证。

入口审计校正：原公共预备句测试的地址比较不能证明固定物理根，现明确保留原生重绑定并验证每次编译序列及结果，见[Task 8 入口审计](gporca_alignment_a5_mandatory_entry.md)。历史原始结果与哈希不改写，48 次公共执行不冒充固定图资源/性能证明。
