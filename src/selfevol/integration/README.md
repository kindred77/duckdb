# integration · 宿主接线

负责将查询和物理算子的状态绑定到执行入口。宿主持有调度权。这里不生成机器码，也不独立重选计划。

## 连接生命周期

宿主链接 duckdb_selfevol_support，启用 LLVM 时改为链接 duckdb_selfevol_llvm。在同一连接的查询之间创建 [SelfEvolutionSession](session.cpp)。以下示例仅观测。

```cpp
using namespace duckdb::selfevol;
SelfEvolutionSession session(con, {SessionMode::OBSERVE, 2});
auto result = con.Query(sql);
auto status = session.Status();
session.Stop();
```

- 默认 OFF 不注册状态，也不干预其他会话。OBSERVE 对过滤与投影开启观测，每条查询中过滤与投影各共享一份计时预算，零表示只计数。
- PUBLISHED_FILTERS 在规划时查找已发布的过滤内核，未命中继续原生执行。无 LLVM 时显式请求会报错。会话不启动维护、编译或候选发布。
- Status 报告配置、编译能力和本会话实际持有的绑定，不消费数据库级反馈窗口。已绑定不代表查询命中。
- 活动模式拒绝覆盖已有绑定。Stop 或析构仅移除本会话仍持有的状态，已准备的计划保留自己的租约。切换模式前停止原会话。

## 算子接线

- [filter_binding.cpp](filter_binding.cpp) 从连接状态取得过滤、计数、边界和扫描绑定。[filter_product.cpp](filter_product.cpp) 负责物理融合和宿主回退。
- [projection_binding.cpp](projection_binding.cpp) 匹配 ProjectionPlan 与内核并建立 ProjectionBinding。
- [scan_observation.cpp](scan_observation.cpp) 将原生扫描观测接入反馈，专用扫描执行见 [scan_selection.cpp](../runtime/scan_selection.cpp)。
- [maintenance_binding.cpp](maintenance_binding.cpp) 仅在可选 LLVM 目标中构建。按训练或验证阶段安装、撤销观测与已选版本，复用现有定价和版本捕获逻辑。维护调度见 [maintenance](../maintenance/README.md)。

[返回源码导航](../README.md)

[maintenance_binding.cpp](maintenance_binding.cpp) 负责维护回放中的定价安装、撤销和探测解绑。维护层选择阶段，宿主层管理连接状态。
