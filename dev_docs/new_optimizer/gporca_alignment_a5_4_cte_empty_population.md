# A5.4：固定 CTE 图的空人口、重复执行与所有权

更新：2026-12-10。状态：本边界已验证；Task 6 / A5.4 与完整 A5/A6 未完成，A5.5 已验收。

## 能力边界

既有原生 SQL 已覆盖空 CTE，但此前 CBO 固定图生命周期源始终产生 200000 行，不能证明同一已选择图在空输入前后正确释放人口。
本次仅扩展测试源和辅助函数，不改生产实现。源的规划期基数仍为已知估计 200000 或未知，运行人口在每次初始化时固定；
实际 0、2051、0 均低于冻结估计值，不在执行间修改元数据或触发重规划；不把估计当作真实人口或语义上界。

每个图都在释放 Memo、Engine、Binder 和 Planner 后执行，collector 核对始终为同一物理根。
三个原生模式分别验证空聚合的一行双 NULL、双排序 consumer 的空四列结果，以及聚合与排序 consumer 组合的空三列结果。
非空人口跨完整向量与尾批，核对独立整数求和、非 NULL 字节数和 literal 前两行的全部 consumer 元组。
这不把重复执行等同于通用 rescan/replay/mark_restore 属性支持；无原生能力的请求仍明确拒绝。

## 验证

| 项目 | 范围与断言 |
| --- | --- |
| 图组合 | 三模式 × 预算 0/200000 × 线程 1/2 × 已知估计/未知统计，共 24 图 |
| 固定执行 | 每图依次 0、STANDARD_VECTOR_SIZE+3、0 行，每个人口执行两次，共 144 次；本构建非空人口为 2051 |
| 正常入口 | 每组合另一次 debug_enable_cbo=true 的正常空输入查询，共 24 次；绑定树实际 CanOptimize/ShouldOptimize 均验证 |
| 规划/源求值 | 规划零初始化；每次查询只初始化一次 producer，输出人口准确，结束后 active=0 |
| 原生状态 | 模式、consumer 注册/解析状态及 working table 人口准确，最后一次空输入不保留旧行 |
| 所有权 | 结果与预备图释放后 BufferManager 回到固定图创建前基线；独立 oracle 在基线与 collector 安装前创建 |
| 旧辅助函数合同 | 默认源人口仍为 200000；未知统计标记和严格已知内存拒绝沿用既有检查 |

[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_empty_population_v1/result.json)与[身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_empty_population_v1/identity.json)。
新测试首次实际行为运行 **1/1、0 跳过、1 秒**；既有 CTE 联动 **37/37、0 跳过、13 秒**，范围不重叠，共 38 项。
159 份相关源码/测试、7 运行文件、21 参考在验证前后相同，原有 43 份工作文件保持；范围格式与 diff 检查通过。
相对 A5.5 验收纪元只改变本测试源码及 test bundle；没有新生产缺陷、生产修改或功能 RED。
首次构建后、行为运行前的 fixture review 修正了 oracle 查询不能放在固定根 collector 内的问题，未将其算作生产失败。

本次修改仅影响公共测试源/辅助函数，因此运行其 CTE 消费者，不重跑完整 CBO、默认/配置或性能门。
上述 38 项是本切片合并前的独立验证，不改写其身份与日志。随后远程通用 profiler ABI 更新触发重新构建与[完整 613 项集成验证](gporca_alignment_a5_4_cte_empty_integration.md)，对应新的源码/运行纪元。

## 剩余范围

本项补上空人口与模式所有权的具体边界，不独立关闭 Task 6。其余原生物化/重扫合同、相关与特殊形态及剩余生命周期须继续按原始要求审计。
Task 8 全族/规则/入口迁移与旧代码退出、Task 9–10 完整语义/资源/默认配置、成本/性能验收和最终整分支 review 保持开放。
