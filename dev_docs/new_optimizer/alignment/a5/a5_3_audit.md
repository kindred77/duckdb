# A5.3：子优化顺序验收核对

范围：Task 5 / A5.3。区分优化遍历次序与最终物理孩子位置，贯通 Seed、Expression Job、选定统计对与请求生命周期。本项不关闭 A5.4 的相关统计/CTE 原生服务，也不关闭 A5 全族迁移或 A6。

## 合同与实现

| 要求 | 当前实现与证据 |
| --- | --- |
| 明确优化次序并验证合法性 | `SearchCandidate::child_optimization_order` 表示物理槽位的排列；空值采用递增物理槽位。`GetChildOptimizationOrder` 拒绝长度错误、重复和越界；Seed 与 Job 在发出子请求前共用检查。 |
| 前序选择与物理位置独立 | 子请求接收完整物理槽向量，前序已选项非空，其余槽为空；`CostContext.children`、属性派生、定价和抽取始终按物理位置。共享同一个 group 也不依靠 group 身份猜测槽位。 |
| 前序变化使后缀重新请求 | Job 的 `depth`/`choices` 按优化次序管理，所选上下文按物理槽管理；回溯清除相应选择、移除后缀 choice，按新前序重新建立后缀请求。没有兼容旧追加前缀的第二套接口。 |
| 消费前序 current/baseline | 子请求可以传递所选 CostContext 的完整快照对，作为下一个请求键的输入。框架用例的两组快照为 10/100、20/200，左右次序均验证精确指针身份、后缀定价和旧 Seed 不变性；没有重新捏造请求快照。 |
| 原生算子提供顺序及请求 | Hash Join 声明 `{1,0}`，先优化 build/right；物理 build 槽仍为 1。其余算子保留自然次序和已有原生请求服务。普通 Hash Join 不因设置次序而宣称具备相关统计依赖。 |
| 共享、等待与恢复 | 实际原生 CROSS 的两个不同 Projection 共享 Dummy group。测试 provider 仅注入根的左右次序并观察请求，不替换原生成本或统计。共享 group 的探索/实现/优化任务各创建一次；两个探索 waiter 必须在依赖完成后恢复并完成。重复请求与被拒绝的环合并不追加工作或事件。 |
| 取消及完整发布 | 在两种次序的 Seed/可选 Job 已选首个孩子后取消。Seed 取消不发布父成本，可选 Job 取消保留已有完整 Seed；失败引擎拒绝重入，连接可以继续执行普通 SQL。此证据不替代 A6 的完整重绑定/恢复验收。 |
| 实际固定物理执行 | 原生固定 Join 根矩阵为关系数 2–8 × 三种预算，共 21 组、42 次执行；完整类型/元组多重集与实际固定根指针保持一致。7 组零预算明确检查实际 Hash Join 数量为关系数减一。 |
| 旧消费者退出 | 手动调用子请求的统计、候选及优化器测试均迁移为完整物理槽向量，保留原属性/统计断言；实际生产请求发起点仍只有 Seed 和 Expression Job，原生包装仅转发同一向量。 |

相关实现：[search_engine.hpp](../../../../src/include/duckdb/optimizer/cbo/search_engine.hpp)、[search_engine.cpp](../../../../src/optimizer/cbo/search_engine.cpp)、[physical_candidate.cpp](../../../../src/optimizer/cbo/physical_candidate.cpp)。

## 验证与适用边界

- [首个框架切片](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_3_child_order_v1/result.json)：左右顺序、零预算、剪枝、非法排列与后缀变化；2 个失败测试、110 处行为检查先 RED，修复后新增及相邻 90 项通过。
- [原生次序切片](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_3_native_order_v1/result.json)：原生 Hash Join 自然顺序的元数据检查先 RED；接入后真实 Seed/Job 请求的四种预算/剪枝组合及最终相邻 94 项通过，含固定根执行矩阵。
- 本轮只补已有合同的验证，3 项、10 个依赖/共享/取消组合通过，未修改生产逻辑。首次构建的 Catch 括号语法错误已修正，原日志保留；它不是行为 RED。
- 最终完整 `[cbo]` 集成门 **547/547、0 跳过，119 秒**，验证前后相关源码、运行文件和参考身份一致；Task 5 / A5.3 已验收。最终结果见 [收尾证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_3_task5_closure_v1/result.json)。

收尾门在运行前登记：A5.3 修改了所有 Seed/Expression 子请求形状、回溯和原生 Hash Join 次序，旧完整 543 门早于这些修改；90/94 相邻门不覆盖所有原生算子组合。因此在稳定代码上运行一次完整 `[cbo]`，不因验证用例新增而额外重复相邻门。该范围只含匹配的 C++ 与 CBO SQL，不代表全部 SQL、默认/配置、完整产品域或性能验收。

## GPORCA 对应与参考身份

- `CExpressionHandle::UlFirstOptimizedChildIndex` / `UlLastOptimizedChildIndex` 按 `Eceo` 确定遍历方向；`ComputeChildReqdProps` 仍以物理孩子索引计算要求。这里同样分离遍历次序与槽位。
- `CPhysicalHashJoin::Eceo` 明确右孩子优先，先优化 build 输入；DuckDB 复用自己的 Hash Join 原生配方与统计服务。
- `CPhysical::Eceo` 默认左到右；这里空排列采用递增物理槽位。`CPhysical.cpp` 的要求计算消费同一遍历次序。
- 本项参考身份为 4 个匹配 A0 的文件与 3 个后续实际读取快照。`CPhysical.cpp`、`CPhysicalHashJoin.h` 及本轮读取的 `CPhysical.h` 不在 A0 原冻结 73 文件中，单独登记字节指纹，不据此声称上游版本或完整实现等价。

收尾身份清单只冻结相关 84 份源码、7 份运行文件和 7 份参考；不是整个项目依赖闭包。原有 43 份工作文件必须保持原指纹。A5.4、A5.5、Task 8 全族迁移及 A6 继续按主计划推进。
