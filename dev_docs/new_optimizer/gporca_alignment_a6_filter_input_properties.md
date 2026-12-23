# Task 8 / A6：原生过滤变换的显式输入性质

状态：**原生作用域接口已验证，Memo 性质派生与生产过滤规则局部化仍待完成**。本切片不关闭 Q16 完整搜索、原 DISTINCT/AVG 计划门或 Task 8–10。证据见[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_filter_input_properties_v1/result.json)及[原始记录](acceptance/artifacts/alignment/a6_filter_input_properties_v1/README.md)。

## 改动与边界

FilterPushdown 新增同步 RewriteWithProperties 入口，接收输入的保证谓词与 volatile 性质。回调只在本次 Rewrite 的栈作用域中有效；子工作器继承该作用域，正常返回或回调抛错都恢复之前的状态，后续普通 Rewrite 不继续访问提供者。不保留 setter 或长期持有的外部回调。

保证谓词仍通过现有 GuaranteedFilterSearch 的原生绑定映射、IsKeyConstraint 及 256 步限制处理，没有另一份 CBO 推导算法。CollectGuaranteedFilters 将这一原生服务公开给后续性质派生；回调可以明确接管某个输入并提供空约束集合，拒绝接管时临时结果被丢弃，继续原生遍历。结果是可靠约束的有界子集，空集合不是“没有其他约束”的证明。

非 volatile 回调值 false 是调用者对整个输入的正面证明；true 表示可能含 volatile，nullopt 继续检查普通节点自身表达式和孩子。作用域中未知扩展节点保持未证明，不能因为不透明叶没有表达式就获准裁剪求值。SEMI/过滤 MARK 的既有推导入口消费该服务；没有作用域回调的普通产品路径仍使用原来的检查。

## 验证

新增一项 C++ 回归覆盖五种模式：右侧保证与左侧非 volatile 证明产生左侧 k>=8 裁剪；未知左侧性质拒绝裁剪；显式空保证不产生裁剪；保证回调异常不修改 Memo、作用域恢复；父 Projection 下的子工作器继承回调并正确裁剪。四种正常模式各导出父查询和左输入，关闭重优化，核对完整结果及 NULL；它们是八次逻辑导出执行，不冒充新的固定成本物理图重放。五种模式都检查后续普通 Rewrite 不再调用提供者。

行为 RED 使用临时测试专用 SFINAE 入口：旧 API 缺少新入口时实际调用旧 Rewrite，再检查同样的保证读取、过滤生成和输入结果要求。四模式有效 RED 为九处失败；包含父 Projection 的最终五模式 RED 为十三处失败。临时入口已从最终测试删除，生产未增加兼容路径。中间两轮父 Projection 夹具分别触发 Memo 环和未匹配模式；首次实现验证还遗漏原生改写后的 ResolveOperatorTypes，只有产生新 Filter 的两个模式触发类型数检查。这三种夹具错误保留日志，均不计生产 RED。补齐与现有生产调用相同的类型解析后，五模式全部通过。

原生过滤测试 **26/26**、片段及相邻控制 **34/34**，五份公共 SQL 在默认及 warnings、serializer、disabled、verification_projection、verify_column_bindings 五种配置各 **5/5** 通过。完整 CBO 为 **711 通过/1 失败、0 跳过，172 秒**；唯一失败仍为 Q16 在原 300000 预算内完成搜索，剪枝开/关的四个完成/预算检查失败，固定根结果检查通过。原 DISTINCT 仍为 22 通过/1 失败（第431行），AVG 仍为 0 通过/1 失败（第38行），后续语句未验证。

20529 项源码与十个实际运行/runner 输入在所有验证阶段保持；运行文件前后完整字节哈希、各阶段状态及原有用户工作保持。五份源码的官方格式检查通过，缺失的 typos 工具明确跳过。这些证据绑定含原有修改的工作区，不能外推为干净提交树证明。

## 尚未完成

生产 native_relation_filter_pushdown 仍匹配完整 FilterRegion，本切片没有改成局部模式。后续必须将原生保证谓词、求值性质及列映射接入 Memo，明确递归派生、版本与依赖身份、预算/取消和子 Job 闭包；不能在只声明布局依赖的规则中偷偷读取这些性质。需要保留原合法候选域，做小空间闭包对照及固定候选执行，再关闭 Q16 原 300000 预算内的完整搜索门。

原 DISTINCT 第431行与 AVG 第38行、完整算子族/规则/入口迁移、Task 9 完整语义/配置/资源/生命周期、Task 10 成本及峰值校准、干净提交树独立构建/测试与最终 review 继续开放。产品预算、规则集合、成本系数、执行内核和默认启用策略不变。

## 发布集成

功能提交 `56d06a9024c` 后正常合并远程 `2cb31759e64`，无冲突。新增源码只有独立 Rocks 进程恢复测试脚本，其余为存储文档/证据；当前 Rocks 后端未配置，该脚本不属于本轮构建与测试命令。五份功能源码、十个运行输入的完整哈希和状态、原有用户工作保持；见[集成身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_filter_input_properties_v1/integration.json)。上文 711/1 保持绑定合并前验证纪元，不宣称执行过新增存储脚本。

## 后续接入检查点

[Memo 输入性质与局部过滤](gporca_alignment_a6_filter_memo_locality.md)已接入本页原生接口与不透明边界，包含有限等价别名、原生投影拆分固定点及较早驻留身份。完整CBO721通过/1已知Q16失败；CBO DISTINCT新增过滤计划误排名（总计21/2）与AVG继续开放。本页此前数字与范围保留原源码纪元，不改写为本轮结果。
