# A5.4：CTE 原生工厂与实际内部搜索

状态：本切片已验证；Task 6 / A5.4、A5/A6 整体仍未完成。主入口 `CanOptimize` 的 CTE 拒绝保持，下面证明内部 Memo/Engine/Job/提取/固定执行链路。

后续更新（2026-12-10）：[选定物理上下文切片](gporca_alignment_a5_4_cte_properties.md)已接通 producer 的静态源声明与排序传播。
下面的统一未知/固定模式查询拒绝描述属于本切片当时的临时边界；有验证过的 producer 物理帧时现可派生已知声明，无帧时仍未知。
最终 fanout 模式的成本、资源及主入口待办继续有效。

## 实现

通过既有 `NativePhysicalCandidateProvider::State::Build` 注册物化 CTE 与非递归 consumer 工厂，复用候选、固定配方、最终定价和 Job。
显式优化顺序为 producer 0 → query 1；query 子请求将已选 producer 的 current/baseline 快照加入既有 `OptimizationInputs`，沿正常请求身份、验证及统计服务传播给各 consumer。
没有新增一套优化器或独立调度器；consumer 要求回推、producer 重优化仍是后续工作。

CTE wrapper 的输出、顺序与源属性来自 query 子树，按该孩子的稳定槽位映射。
CTE scan 的原生源顺序及 batch-index 能力依赖执行模式，保持未知，不套用普通 chunk scan 的声明。
精确 batch 请求因此拒绝；公共源能力查询接口在模式未固定时也明确拒绝。
独立拥有输出源的 Sort 等算子，即使孩子的源元数据未知，也能派生自身已知的源属性。

新增二元 `CostOperation::CTE`，producer 与 query 的子成本各累加一次；转移、存储和 payload 量使用 producer 行宽，输出基数来自 query。
当前仅是粗粒度物化估计，原生 materialized/streaming/hybrid 模式尚未作为选定并定价的替代实现固定。
候选显式设置 `memory_check_deferred`；payload 估计不含完整块/缓冲开销，不能当作内存上界或 spill 证明。严格已知内存要求继续拒绝。
模式选择、成本及资源合同仍须集成后才能接纳主入口，不能以本切片替代该项。

## 切片能力矩阵

| 能力 | 状态与证据 |
| --- | --- |
| 内部真实 CTE 搜索 | 零预算及 200000 预算均取得可执行固定选择 |
| 实际 Job 定价 | 正常预算的根 CTE Expression Job 到达 SELF_OPTIMIZED |
| 两 consumer 的统计人口 | 请求键分别指向同一已选 producer 的 current/baseline 快照 |
| 查询侧顺序与源属性 | Sort 输出三项顺序键、FIXED_ORDER 与 batch-index 保证传到 wrapper |
| CTE scan 源属性 | 保持未知；精确 batch 请求与未固定模式的能力查询拒绝 |
| 共享副作用及重复执行 | 序列每次 producer 执行四次，两个 consumer 共享；三次执行完整结果正确 |
| 内存拒绝 | 严格已知内存及零内存预算均不能取得方案 |
| 主入口、要求回推及 producer 重优化 | 未接通，继续保留待办 |
| 模式定价、重扫、CTE 依赖等待/恢复及取消/关闭 | 未完成，不由普通 Job 定价轨迹代替 |

## 验证

[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_search_v1/result.json)与[身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_cte_search_v1/identity.json)。

- 首轮两个测试共三处功能 RED：成本操作未实现、两预算均无 CTE 方案。补齐后通过。
- 源能力负回归在两个预算各复现一次错误声明，接口收紧后通过。一次字段名编译错误已纠正，不计功能 RED。
- 两预算 × 普通/序列 producer 四组合，搜索、选择、提取及原生固定构造均通过；binder/搜索对象释放后，每个固定根执行三次，共 12 次。
  每次比较独立 VALUES oracle 的完整五行、三列或五列，包含重复键和 NULL；序列依次使用 1–4、5–8、9–12，证明共享 producer 每行仅求值一次。
- 独立成本输入 producer 8 行 × 16 字节、query 5 行 × 8 字节，验证存储/转移为 128 字节、子成本为 2+3=5，输出仍为 5 行；下界不超过总成本，未知模式内存拒绝生效。
- 最终定向 2 项及相邻 170 项通过，0 跳过、17 秒（计数重叠）。范围覆盖 Memo、候选、选择/固定构造/提取/客户端、搜索 Job、成本/属性及子统计/CTE 输入。
- 125 源码、7 运行文件和 13 份既有参考在验证前后保持一致；原有 43 份工作文件保留，范围格式与 diff 检查通过。
  参考沿用此前实际读取快照，本批重新核对 producer/consumer 职责，不宣称完整依赖闭包或统一上游版本。
- 未机械重跑完整 CBO、默认/配置及性能门；Task 6 收尾与 A6 完整门仍有效。

## 后续

继续多 consumer 不同要求回推、producer 重优化与 CTE 依赖等待/恢复，集成原生执行模式、重扫物化属性、成本和资源所有权，并覆盖未知统计、资源拒绝及取消/关闭。
上述合同与实际执行证据齐备后再接通主入口。其他相关/递归/特殊入口、阶段策略、全族迁移与 A6 完整产品及成本校准范围不缩减。
