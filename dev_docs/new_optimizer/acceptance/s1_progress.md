# S1 执行记录

- 计划：`dev_docs/new_optimizer/implementation_plan.md`，仅执行 S1。
- 基线：`174e633a581d92e5a62e01cfc1dca4b3d41b744f`；分支 `cbo_20261204`。
- 状态：按用户收尾要求保存未完成检查点；S1 未验收，S2 未启动。
- 方法：executing-plans + test-driven-development；最终作一次独立整体审查。

## 执行切片与接口检查

1. 原生快照/列身份 → Memo：只保存独占原生节点局部状态，children 通过稳定 ID 连接；原生表达式使用节点级 Copy，不调用 LogicalOperator 的序列化 Copy。
2. Memo → 受控物化：支持节点的 traits 构造独占节点；bind data 使用原生复制合同，不以可序列化作为支持条件。
3. Merge → 索引/父节点/物化：显式校验输出 slot 映射、类型与重复绑定的一致性；canonical ID 与版本变化必须同步影响去重及父节点引用。
4. 往返 → 原生规划执行：在独立测试中导入/物化后调用原生物理规划与执行，生产规划入口保持原状。

## Ruling

- 复用用户专项分支和当前 checkout；记录统一留在专项目录，替代技能默认 worktree/临时 ledger 位置。
- 本次授权从 S0 扩展至 S1；不自动执行 S2–S7，也不接入生产 optimizer 开关。
- 先支持 dummy/projection/filter/cross product、普通 comparison join 与可安全复制的原生 scan。其余节点或尚不能完整复制的字段明确拒绝，不能静默丢弃或使用整树序列化兜底。
- 扫描保守保留 occurrence 身份；不根据表名/函数名将不同扫描位置合并。volatile/side effect 节点也必须保留 occurrence，不能由语义相似推出可共享求值。
- Materialize 返回 canonical group 的原生输出；被合并组到 canonical 输出的 slot 映射必须显式可查询，父表达式只改写相应深度零输入引用，相关作用域另行校验。

## 待验收

- [ ] 不变量白盒测试 RED→GREEN。
- [ ] 原生局部复制/不可序列化 bind data 与安全拒绝。
- [ ] 插入、去重、稳定 ID、合并、映射、索引更新、循环防护。
- [ ] 类型/绑定/嵌套类型/相关作用域/SQL 语义往返。
- [ ] 格式、构建、回归与独立最终审查。

## 收尾检查点

- 已编写 7 个白盒测试及 API/原生快照复制草稿；尚未实现 `memo.cpp`，未完成 GREEN 或整体审查。
- 实际新测试构建因缺少 Memo 头文件失败，日志已保留；不能将这一编译失败表述为行为测试通过。
- 按用户要求停止继续扩展实现，将所有未完成代码移到 [草稿目录](../drafts/s1/README.md)，保留原路径及构建接入补丁；两个产品 CMake 入口已撤回，产品源码与本轮开始前一致。
- 恢复工作从审查这些草稿、实现 Memo 主体及验证复制合同开始；不得将本次检查点当作 S1 完成。
