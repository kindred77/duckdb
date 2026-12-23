# Task 8：mandatory aggregate 准备与实际 CBO 入口

状态：本切片已验证。Task 8 全族/规则/入口迁移与 Task 9–10 完整 A6 仍开放；不默认启用 CBO。

## 缺口与原生流程调整

旧客户端测试只比较结果，原生 fallback 也能通过。强化同一测试后，零/正常预算 × 普通/空/全 NULL 的六组合全部在完整 Planner 后的 CanOptimize 失败：histogram、mode、entropy 仍有 MANDATORY rewrite callback，而准备在该只读准入检查之后。

现在 FULL Planner 在参数和值映射完成后、最终验证前，复用原生 LowerMandatoryAggregateRewrites；BIND_ONLY 和参数未完成的计划不执行该准备。保持绑定后扩展和 decorrelation 的先后顺序，并用既有 BindSignatureState 检查准备前后的绑定签名。CanOptimize/ShouldOptimize 继续只读检查实际展开图，不执行回调或放宽未知能力。删除 CBO SelectPlan 中准入之后的滞后重复 lowering 调用；原生 Optimizer 的直接调用入口继续保留自身幂等准备。

这对齐语义准备先于物理搜索准入的流程；没有复制 GPORCA 依赖、强选算法或安装测试图绕过客户端。State export 仍沿原生规则处理；CBO 阶段预检仍早于其搜索元数据回调。

## 预备语句与证据校正

读取表的 SQL PREPARE 按原生合同要求重绑定，EXECUTE 可重新编译。最初固定根地址检查因此失败；不能通过清除 always_require_rebind 来让测试通过，也不能把分配器地址复用当作同一图的证明。

测试现在明确检查原生重绑定属性，每次正常 Execute 的物理序列匹配实际直接 CBO 构造，并核对独立常量 oracle。histogram 的频次为 2/1/1、mode 为 1、entropy 为 1.5；空与全 NULL 输入分别检查 0、NULL、NULL、0。六组合执行 18 次，另在两种预算下清空表后通过同一预备句核对完整空结果，共 20 次公共执行。

同文件既有相关 SQL 与量词 MARK 客户端测试的两处旧地址断言同步替换为原生重绑定合同检查，保留物理序列、完整元组和重复执行。对应历史文档撤回“固定物理根”表述；旧原始结果及哈希保留为历史记录。A5.4 独立选定图的真实固定构造/执行证据继续有效，公共预备句执行不充当那类证明。

## 验证与范围

| 门 | 结果 |
| --- | --- |
| 最终客户端定向 | 5/5，0 跳过，6 秒 |
| 默认原生聚合/Grouping Sets/State Export/List Aggregate | 204 通过、3 条件跳过，54 秒 |
| API，包含绑定签名、BIND_ONLY、预备语句及依赖 | 819/819，0 跳过，278 秒 |
| 禁用优化器配置 | 57/57，0 跳过，18 秒 |
| warnings-as-errors 配置 | 57/57，0 跳过，20 秒 |
| serializer 配置，覆盖调整后的验证位置 | 57/57，0 跳过，22 秒 |
| 最终完整 CBO | 622/622，0 跳过，160 秒 |

三个条件跳过为两个 longdouble 用例及一个依赖 TPCH 模板的用例，未计作通过，保留在后续完整平台/产品验收范围。API 首轮有五个旧 demo 扩展版本不匹配错误；仅按当前核心重建既有 loadable_extension_demo_loadable_extension 后，完整 API 门通过。后续 API 验证也须把该测试扩展纳入一致构建及运行身份，不能绕过版本校验。

最后只校正 CBO 客户端测试，生产源码与其他运行文件逐一核对不变，因此保留默认/API/配置各自的原始身份，不重复那些门。[结果及可逆身份差异](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_family_mandatory_entry_v1/result.json)、[最终身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_family_mandatory_entry_v1/identity.json)、[原始入口失败](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_family_mandatory_entry_v1/entry_red.log)。最终 serializer 门的 666 源码、8 运行文件、26 参考前后一致；此前各门的身份可由最终清单及差异记录精确还原。42 个原始工作文件字节不变，另一个用户头文件的原始改动经三次正常合并保留且可反向恢复。

[原始失败测试补丁](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_family_mandatory_entry_v1/red_test.patch)采用无上下文格式，在结果记录的 base_commit 上使用 `git apply --unidiff-zero`。本切片只关闭当前 mandatory 准备入口缺口，不关闭 Aggregate 全族、未知扩展回调或 Task 8；实际展开图超出已注册能力时仍按原有准入拒绝。
