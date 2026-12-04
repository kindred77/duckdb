# S1 未完成检查点

按用户收尾要求保留当前工作，尚未实现或验收 S1。此目录不参与产品构建。

- `src/`：Memo API、原生快照 API/复制实现及 CMake 接入草稿；尚无 `memo.cpp`，快照实现也尚未编译验证。
- `test/optimizer/cbo_memo.cpp`：7 个白盒测试草稿，涉及去重、输入顺序、关系身份、合并/循环、不可序列化扫描 bind data、重复输出及相关引用深度。
- `build_integration.patch`：本轮曾加入的两个 CMake 入口，现已从产品构建撤回。它不是可以直接应用并构建成功的完整补丁。
- `s1_red*.log`：首次 RED 证据，预期失败为缺少 `duckdb/optimizer/cbo/memo.hpp`；没有 GREEN 或新框架通过声明。

目录结构保留预期仓库路径。继续工作时应先审查草稿、实现 Memo 主体，再逐项恢复构建接入并完成 RED→GREEN。尤其需要核验原生状态的完整复制、扫描/volatile occurrence 身份、组合并后的 slot 映射、索引重建及循环/异常回滚；草稿不代表这些合同已实现。

产品源码已恢复本次开始前的内容，S0 原有验收证据保持原样。执行与决定见 [S1 记录](../../acceptance/s1_progress.md)。
