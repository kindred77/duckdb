# 完整选择的 Delta 位置映射

2026-12-17，P1/T3、T4。沿用原 ReadData、Roaring、选择和散写语义。无产品配置、格式或存储模型变化。

## 定位和实现

默认页 4096 行的流水线夹具共 532480 行。完整 SQL 扫描也传入可见 ordinal 数组。仅在没有选择向量时预留位置数组的首版没有覆盖它。保留 delta_reserve_a1/b1/b2、delta_reserve_neighbors_01，未采用该版单独的性能结论。

ReadData 在原元数据准入后检查槽数等于 count，且每个输入 ordinal 等于 first + slot。满足条件时每个 ordinal 已证明在范围内，省去构建和检索 selected_order。复用原无选择路径的 ordinal 减 first，利用已计算的两次 rank 差为本段位置精确预留容量。没有选择向量也复用准确预留。只要存在缺行、重复、乱序或选择缓存需要原索引，就保留原校验、排序和重复散写。Base 仍使用原选择，Delta 记录和值页检查、可见性、目标身份、owner 和原预算均不变。没有新缓存、常驻状态或并发额度。回退可还原 storage_data.cpp 本次差异及新增比较次数断言。

## 验证

定向 direct_slots_red_01 在连续选择 4–9 上原有 10 次匹配比较，新增零匹配断言失败。修正后 direct_slots_neighbors_01 共 11 项零跳过，包括密集、稀疏、跨页、重复、乱序、缺行、事务私有数据、预付费页面、延迟读取和预算。等长重复选择 4,5,6,7,7,9 仍按槽验证值。

基于 8f88950d3e2 加相同测试，Windows Release 六目标 direct_slots_a_01、direct_slots_b_01。F:/db_test_data/storage_tuning_20261213/evidence/delta_reserve_20261217a 保存 direct_a、direct_b、direct.patch、run.py、analyze.py 和 direct_summary.json。设 DUCKDB_STORAGE_TUNING_IMAGE 为对应镜像，run.py 新运行名 default。runs/direct_slots_ 后缀 a1、b1、b2、a2 依次执行。每轮 [rocks_pipeline_cost] 通过、545 条记录、冻结与 CSV 检查通过，同侧输入哈希相同，四轮计划逐字节相同，除 delta_selection_comparisons 外非时间列完全一致。该比较计数只含匹配搜索，不含新增的逐槽身份判断。

以普通列 value 范围过滤后 count、sum(id)、sum(length(value)) 为例，阶段列来自独立诊断，SQL 为去首样本后三次中位，单位 ms。

| 密集更新 | 匹配比较 | 选择顺序 | Delta 位置 | Rocks SQL | 原生 SQL | 预加载计算 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| A1 | 532220 | 1.25 | 2.61 | 62.37 | 8.39 | 4.93 |
| B1 | 0 | 0.52 | 1.40 | 61.39 | 7.96 | 5.00 |
| B2 | 0 | 0.51 | 1.41 | 61.38 | 7.93 | 5.15 |
| A2 | 532220 | 1.41 | 3.12 | 74.26 | 9.09 | 6.01 |

密集组仍访问 266240 个 Delta ordinal。热点删除组匹配 532096→265984，位置构造 A 2.65/3.10、B 2.04/2.02ms，非完整页仍实际走选择路径。稀疏范围 SQL A 52.35/63.22、B 53.20/52.91ms，不能宣称每轮都快。A2 的原生和预加载对照也变慢，接受可归因的工作量下降，不以总体墙钟差作为收益。八个 SQL 覆盖普通列等值、范围、复合过滤、聚合、分组和 DISTINCT，夹具带主键，未覆盖无主键表。

B1 密集范围 ReadData 54.97ms，其中 Base 认证 22.02、Base 解码 9.65、Delta Get 1.10、记录解码 1.38、值解码 3.92、散写 1.32。继续优先分析已有认证与解码路径。保持校验强度和已有缓存边界。Linux 未测。
