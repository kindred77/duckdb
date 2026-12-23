# S1：DuckDB 原生 Memo 验收

当前执行导出 API 已升级为 `ExtractLogicalPlan(group_or_expression, Binder &, SearchBudget &)`，返回请求的原始语义 slot 顺序与独立实例绑定；无上下文的 canonical 检查复制为 `CopyRepresentativePlan`。下文的最初 S1 验收记录为历史接口，当前边界与后续验证见 [接口合同](../reference/interface_contracts.md#2026-12-06-memo-执行导出边界)。

- 分支：`cbo_20261204`；实施起点：`5d5214a88542edb39e3221dfb77829907ef682fc`。
- 状态：阶段验收完成；已在 Linux 补齐 C++17 reldebug 构建、专项及完整默认回归。原 Windows 中断记录保留。
- 范围：原生 Memo、快照、身份/输出映射和受控物化；生产优化链未切换，S2 未启动。
- [执行记录](s1_progress.md)、[阶段计划](../history/implementation_plan.md)、[接口合同](../reference/interface_contracts.md)。

## 实现与边界

新增模块位于 `src/include/duckdb/optimizer/cbo/` 和 `src/optimizer/cbo/`；通过现有 object/unity 构建接入。表达式、逻辑节点、FunctionData、Catalog 引用、LogicalType、ColumnBinding、容器和所有权设施全部使用 DuckDB，未复制 ORCA operator/MD/GPOS 代码。

`NativeOperatorSnapshot` 消费原生节点，保留局部参数并拆出 children；通过逐字段构造和原生 Expression/FunctionData/TableFilter Copy 获得独占物化节点，不调用 LogicalOperator 的序列化 Copy。CaptureOperator 先验证局部复制可用性，不能复制的 bind data 原样报错，InsertLogicalPlan 回滚本次已插入内容。

已支持 dummy scan、projection、filter、cross product、普通 comparison join 和安全叶扫描。缺少 traits 的类型、join filter 构造状态、表入表出 GET 及含 opaque/live 状态的扫描明确拒绝；这不表示其余算子已完成迁移。scan 和 volatile/side effect 局部节点保留独立 occurrence，Merge 不得改变求值 occurrence 集合或相关引用作用域。

## S1 API 合同

| API | 当前语义 |
| --- | --- |
| `Memo(maximum_depth, maximum_nodes)` | 默认深度 1000、组/单次物化节点上限 100000；都是显式边界，不能当 S2 搜索预算或墙钟 deadline。 |
| `InsertLogicalPlan(unique_ptr<LogicalOperator>) -> GroupId` | 输入为一个查询作用域内、尚未 positional binding 的合法原生树；检查支持范围、解析类型，再按语义导入。失败撤销本次新增组/表达式及索引。 |
| `NativeOperatorSnapshot::CaptureOperator(...)` | 输入须已解析类型；返回只读局部快照与独占 native children，便于适配器分开提交。 |
| `InsertGroupExpression(snapshot, child_groups) -> MemoInsertion` | 同时返回 canonical GroupId 和稳定 GroupExpressionId；输入 child ID 的原边界须与快照的 bindings/types 一致。 |
| `ResolveGroup(group)` | 返回当前代表组；ID 是会话内强类型索引，不跨 Memo/查询复用。 |
| `MergeGroups(left, right, right_to_left_slots)` | 调用方已证明关系等价；映射按两个参数 ID 的原始逻辑 slot 给出，空映射表示原始 slot 恒等对应。内部转换至 canonical 当前布局后再合并；重复合并须与已建立的列关系一致。验证类型、双射、重复绑定、scope、occurrence、循环；失败恢复别名/映射/索引。 |
| `GetOutputBindings(group)` / `GetOutputSlotMapping(group)` | 前者为 canonical 实际原生输出；后者将所请求原始组的 slot 映射到该输出，涵盖别名链及子组布局变化。 |
| `ExtractLogicalPlan(group)` | 物化 canonical 组自身的原始代表表达式及其子组，返回独占原生树，按映射改写本层深度零引用/投影 map；不进行成本选择。 |
| `GetGroupExpressions(group)` / `GetOperatorSnapshot(id)` / `GetChildGroups(id)` | 取得组内稳定表达式 ID、只读局部 payload 和原边界 child ID；快照不是可供旧 mutable pass 操作的完整树。 |
| `GetVersion()` | 插入或成功合并后递增；失败合并不改变逻辑版本。内部 binding epoch 单独控制布局缓存失效。 |
| `GetGroupCount()` / `GetExpressionCount()` | 已分配稳定 ID 的数量；合并后保留旧组作为别名，不代表 canonical 组数量。 |

S2 使用表达式 ID 枚举、原生视图、child ID 及显式输出映射，不依赖 vector 地址或树指针。对外结果 names/types 仍由原生 Planner 保留；ExtractLogicalPlan 的 canonical 输出与原输入不同时，调用方必须使用 GetOutputSlotMapping，不把映射丢掉。

## 验证

`test/optimizer/cbo_memo.cpp` 使用 `[cbo]`：当前 25 个用例、487 条断言通过，包含估计字段不影响去重、输入顺序、扫描/volatile occurrence、不同深度相关引用、typed slot 置换及传递、非代表表达式同余闭包、128 组反复分配/合并、非法映射回滚、深度/展开限制、不可序列化与不可复制 bind data、安全拒绝 opaque/table-in-out scan 状态，以及空 occurrence 的共享 DAG 展开上限。

独立测试数据库的 pre-optimizer hook 执行树→Memo→原生树，Memo 随即销毁，再由原生优化/物理规划执行。过滤、自连接、嵌套 struct/list/NULL 各重复三次，显式验证 hook 执行次数和组数，保留公开列名。这是受控测试接入，未注册生产新优化器选项。

曾出现三个真实拒绝条件缺口（scope、输入类型、不可复制 data），均先观察失败再修正并通过。首轮已规范化组绕过 mapping 校验也有 RED→GREEN 记录。完整结果与尚未执行范围在最终收口时补齐。

独立整体审查的三项重要发现已通过回归关闭，见 [审查记录](../history/reviews/s1_code_review.md)。其中公开 Merge 的坐标合同由初稿 canonical 当前输出调整为参数 ID 的稳定原始 slot，同余闭包单独对齐表达式实际物化布局；这两种坐标不再混用。Occurrences 按组缓存并以饱和式展开节点计数约束共享 DAG，而不仅限制收集到的 token 数。

## MSVC 增量构建证据

本机原缓存的 include 前缀乱码，Ninja 未追踪 unity 包含的 `.cpp`，导致一次源码修改后的构建误报 no work。该次旧二进制结果不计入修正验证。原始字节探针确认实际输出是 UTF-8 `注意: 包含文件:  `；任务专用 compiler cache 与生成规则按该值修正，VSLANG 固定为 2052（本机仅装中文资源，1033 会回退）。Ninja deps 已显示新增 `.cpp`/头文件，后续源码和头文件修改均触发真实重编译。

这是本机任务构建目录修复，不是产品 CMake 语言标准或执行行为修改。新建构建目录应在 compiler detection 阶段核实原始前缀与规则一致，不能只看构建退出码。Windows Release/C++17 已实际运行；其他平台、断言/sanitizer 配置尚待对应证据，不外推通过。

## 退出门

- [x] Memo 不变量和原生往返测试通过且有最终日志。
- [x] 源码格式与增量依赖检查通过。
- [x] 独立整体审查的重要问题关闭。
- [x] 广泛回归实际执行并记录完整结论。
- [x] 文档、源文件/二进制身份和未测范围一致。

## Linux 续做验收

新机器在 `build/reldebug` 使用 GCC 13、C++17、RelWithDebInfo 和 core_functions/parquet/json/icu 构建，692 步编译及默认 all 测试扩展目标均退出 0。交接中的 8 个源码/构建文件哈希全部相同；615 条 C++ 命令都使用 C++17，真实 Memo 源码/头文件依赖和临时修改源文件 mtime 的干跑重编译已核实。

`[cbo]` 25 用例/487 断言通过；历史 remote COPY、旧格式 metadata、malformed RLE 三项分别以 10、240、75 断言通过。仅说明本机未复现，不据此判断 Windows 失败归因。

默认回归最终退出码 0，9309 个用例通过、218 个 require 跳过、19 个部分跳过，耗时 124 秒；8 workers、每批 10、600 秒超时视为失败、零重试。原首次失败暴露缺少测试扩展和继承代理 URL 的环境问题，完整保留失败记录；补齐默认 all 目标，在任务子进程中移除代理变量后，34 个 HTTP 定向用例/2959 断言以及全量默认回归通过。未修改产品 HTTP 行为或放宽测试。

原始日志、命令、编译/二进制身份、跳过明细和失败记录见 [Linux 证据](artifacts/s1_linux/README.md)。该验收覆盖当前 Linux 配置和历史 MSVC 专项范围，不外推 sanitizer、强制断言、全部扩展或其他平台通过。用户已授权后续按顺序推进至 S4。

## 换机续做

用户要求停止本机回归并提交推送。默认测试集列出 9512 个用例，最终 8-worker 运行已中断；没有完整通过结论。原始中断日志与状态见 [证据目录](artifacts/s1/README.md)。此前单进程优化器测试和调整并发前的运行均为中断记录，不能累计为一轮全量通过。

1. 在新机器检出本专项分支，按原生构建方式生成 C++17 reldebug/等效测试二进制；核对构建日志和 unity 源文件依赖。本机 `build/s0-msvc-release` 仅是历史任务目录，不要求复制。
2. 运行 `build/reldebug/test/unittest "[cbo]"`，核对 25 用例/487 断言；Windows 使用实际生成的 `.exe` 路径。
3. 执行 `python scripts/ci/run_tests.py --workers 8 --batch-size 10 --batch-timeout 600 --timeout-policy fail --max-retries 0 build/reldebug/test/unittest`，可按新机器容量调整 worker；不添加筛选即默认可见测试集。目录/平台导致的 require 跳过须记录，超时不得算通过。600 秒是仓库 runner 默认超时，新机器不必沿用本机的 180 秒。
4. 留存新源码/二进制身份、构建及完整回归结果；如有失败先隔离定位，再更新本页退出门和阶段状态。其他平台与 sanitizer 配置未验证。S2 尚未启动。


中断前已出现待排查项：`COPY to remote storage does not check whether each output file exists` 因本机缺少匹配版本 parquet 扩展失败；`Metadata of a file for older versions has no next pointers into free blocks` 报断言失败（日志未给进一步异常）；`Malformed RLE batches fail before unchecked run access` 触发本轮 180 秒超时。后两项归因尚未调查，不能声称是既有问题或 S1 引起；按用户要求本机不再复跑，换机后应优先隔离。
