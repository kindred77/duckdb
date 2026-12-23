# Task 8 / A6：不透明片段输入的语义边界

状态：**布局载体修复已验证；过滤规则局部化、Q16完成门与完整A5/A6继续开放**。基线`33717a1a402`；见[结果及身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_opaque_input_v1/result.json)、[原始证据](../../../acceptance/artifacts/alignment/a6_opaque_input_v1/README.md)。

## 实际问题及修复

NativeRuleFragment原先将不透明Memo子组变成LogicalEmptyResult以提供列布局。该节点虽然在候选捕获时会还原成原组，原生改写却会先把它解释为真实空表：投影、UNION ALL、EXCEPT ALL和INTERSECT ALL能把整个片段折叠为空，丢弃原输入边界。占位节点还会返回零基数，甚至能被直接物理化为空结果。

现在用内部NativeFragmentInput承载输出类型、列绑定和表索引。它复用原生LogicalExtensionOperator接口，提供稳定的类型/绑定验证身份，但没有注册为产品扩展或Memo中的真实算子；EstimateCardinality和物理构造显式拒绝，不能把布局变成零行证明或可执行输入。原片段的LogicalEmptyResult载体路径已移除，不保留双入口。

原生只读布局遍历和无待下推谓词的透传改写可以访问该节点；候选捕获仍必须按原对象身份、原布局和版本将它还原成准确的ExistingGroup。替换、复制、丢弃边界或改变布局继续被拒绝。真实LogicalEmptyResult仍作为原生算子支持，本修改不改变SQL空集语义。

## 证据及适用范围

两项新C++用例在旧实现上出现七处行为失败：两种投影和三种ALL集合操作错误折叠为空，以及虚假零基数和占位物理化。三种DISTINCT SQL形态有不同的Binder lowering，保留为阳性对照，不能写成另外三次失败。最初构建使用了错误的PhysicalPlanGenerator调用签名，修正为公开Plan入口后才记录行为RED；该编译错误不计生产RED。

修复后八种SQL形态全部通过：普通投影、带过滤投影，以及UNION/EXCEPT/INTERSECT各自ALL与DISTINCT形式；16次关闭重优化的导出逻辑执行核对INTEGER类型、NULL、重复次数与完整结果，原组引用保持。未知基数访问及占位输入物理化明确失败。当前全量还保留原有固定物理图和生命周期测试，但本轮16次导出执行不冒充新的固定成本图重放。

最终33项片段、扫描、布局、屏障及相邻控制通过；五份公共SQL在默认及warnings、serializer、disabled、verification_projection、verify_column_bindings五种配置下整份通过。稳定完整CBO为 **710通过/1失败、0跳过，183秒**，不是全绿；唯一失败仍为Q16在原300000预算内完成搜索的要求。原DISTINCT为22通过/1失败，仍在`distinct_aggregate_rewrite.test:431`；AVG仍在`avg_rewrite_profitability.test:38`失败，后续语句不宣称已验证。

20529项源码、十个实际运行/runner输入在验证各阶段保持，运行文件前后完整字节哈希及阶段状态一致，原有用户工作保持。两项源码的官方格式检查通过，缺失的typos工具明确跳过。产品预算、规则注册集合、成本系数、执行内核与默认启用策略均未修改。

## 后续局部过滤变换的合同

该载体只提供布局，不证明原组的谓词、volatile、可重复性、行数或资源上界。原生扩展节点的重复性分类仍保守，不能将该分类当作原组不可重复的证明，也不能据此缩小原始合法候选域。

现有关系过滤生产规则仍匹配完整FilterRegion，尚未改成对不透明输入做谓词推导。源码核对表明，GuaranteedFilterSearch会读取后代约束，Join过滤推导也会检查后代volatile；新局部入口必须明确声明并取得这些输入，或者通过经过闭包对照的子变换暴露它们。不能因为载体没有表达式就授予原组无副作用证明。

下一步继续依照原生语义建立局部过滤变换的输入/依赖与子任务流程，做候选覆盖、列映射、过滤屏障和求值次数对照。Q16完整搜索、原计划/成本门、全族/规则/入口、Task9完整配置/资源/生命周期、Task10成本校准及提交树独立构建与最终review仍按原计划保留。

## 发布集成

功能提交`52310e838bf`后正常合并远程`ee9cda51813`，无冲突。源码增量仅为未配置的Rocks存储与测试；本切片两项源码、十个配置运行输入的状态及原有用户工作保持，活跃CBO与配置构建输入不变。见[集成身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_opaque_input_v1/integration.json)。未为未配置扩展重复构建/测试，上文710/1继续绑定原验证纪元。

## 后续接入检查点

[Memo 输入性质与局部过滤](../scan_filter/filter_memo_locality.md)已接入本页原生接口与不透明边界，包含有限等价别名、原生投影拆分固定点及较早驻留身份。完整CBO721通过/1已知Q16失败；CBO DISTINCT新增过滤计划误排名（总计21/2）与AVG继续开放。本页此前数字与范围保留原源码纪元，不改写为本轮结果。
