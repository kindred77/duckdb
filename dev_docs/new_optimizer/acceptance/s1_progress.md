# S1 执行记录

- 计划：[原始实施方案](../history/implementation_plan.md)，仅执行 S1。
- 基线：`174e633a581d92e5a62e01cfc1dca4b3d41b744f`；分支 `cbo_20261204`。
- 状态：用户授权继续完成 S1，已恢复检查点；进行中，S2 未启动。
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
- 按用户要求停止继续扩展实现，将所有未完成代码移到 [草稿目录](../history/drafts/s1/README.md)，保留原路径及构建接入补丁；两个产品 CMake 入口已撤回，产品源码与本轮开始前一致。
- 恢复工作从审查这些草稿、实现 Memo 主体及验证复制合同开始；不得将本次检查点当作 S1 完成。

## 恢复实施

- 起点为检查点提交 `5d5214a88542edb39e3221dfb77829907ef682fc`，恢复源码和构建入口，保留原始草稿作为历史记录。
- 保持 S1 原有范围；Memo 只在测试中往返，不自动替换生产优化链。
- 主体初版已实现：原生 traits、稳定 ID、插入/去重、输出 slot 映射、带回滚的组合并/同余闭包与受限物化。尚待后续回归，不作完成声明。
- 第一份真实运行记录 `build/s1_tests_first.log` 为 10 个用例、9 通过/1 失败；原生 SQL/嵌套值往返通过，已规范化组跳过非法 mapping 校验被断言捕获。修正已写入源码。
- 发现增量构建不追踪 unity 包含的 `.cpp`：缓存 `CMAKE_*_CL_SHOWINCLUDES_PREFIX` 中文前缀乱码，实际 MSVC 输出与之不匹配，`build/s1_build5.log` 误报 no work。该次重复旧二进制测试不算新代码验证。
- 在任务专用 `build/s0-msvc-release/CMakeFiles/3.30.9/CMake{C,CXX}Compiler.cmake` 修复前缀为 `Note: including file: `，保留 before 文件；后续构建固定 `VSLANG=1033`，触碰两个 generated unity 文件强制一次重编译。正在执行 `build/s1_build_prefix.log`（session 20787），完成后必须检查 ninja deps 与源码变更干跑。
- 正在补充公开 Insert 返回稳定表达式 ID 的合同；测试已扩至 13 个，当前头文件仍只返回 GroupId，预期编译 RED。列置换、相关作用域新测试尚待实际运行；不能以首轮 10 个用例代表这些覆盖。
- 该 API 的编译 RED 已在 `build/s1_insert_api_red.log` 实际观察；现已改为 `MemoInsertion {group, expression}`，内部仍保留原边界所属组用于列映射。
- 英文前缀方案不可用：本机只有 `2052` 编译器语言资源，VSLANG=1033 仍回退中文。原始字节探针 `build/s1_prefix_probe.raw` 确认输出为 UTF-8，实际前缀是 `注意: 包含文件:  `；已据此修正两个 compiler cache，后续固定 VSLANG=2052，规则文件与 raw prefix 一致。`ninja -t deps` 已出现真实 `memo.cpp` 与头文件；英文方案日志仅属失败排查，不当作依赖修复成功证据。
- 最新测试已扩至 15 个，加入输入类型边界与拒绝不可复制 bind data。最新构建/运行 session 66286、日志 `build/s1_build6.log` / `build/s1_tests_guards_red.log`，仍待收口。
- 15 用例先观察到 scope/type/uncopyable 三项失败，修正后全绿；继而扩展至 21 用例并验证 opaque scan 拒绝、volatile 身份、深度/展开上限和稳定 ID；只读视图/API 返回表达式 ID 已落实。
- 独立整体审查提出三项 Important，已用四个实际失败断言重现并修正。25 用例、487 断言 GREEN，同一审查者定向复核确认三项关闭，见 [记录](../history/reviews/s1_code_review.md)。
- Ruling：Merge 映射从初稿 canonical 当前坐标统一为两个参数组的原始稳定 slot；表达式物化坐标与所属组代表坐标单独转换，避免非代表组/同余闭包混用布局。S1 尚处接口冻结阶段，此调整不改变用户 SQL API。
- Ruling：S1 GET traits 仅支持安全叶扫描，明确拒绝 table-in-out、opaque/live 状态；不能复制的 native bind data 在 Capture 即拒绝并回滚 Import，不以序列化兜底。
- 广泛回归 `[cbo],[optimizer]` 选出 480 个用例，单进程在记录第 257 项后长时间停留，已中止并保留 `build/s1_optimizer_regression.log`，不宣称全量通过；后续改用仓库并行 runner 和逐批超时以保留可定位结论。
- 最终格式化与构建后的 `[cbo]` 为 25 用例、487 断言 GREEN；source/binary identity、ninja deps 与修改真实 `.cpp` 的干跑重编译证据已记录到 `artifacts/s1/`。
- 默认无筛选列表共 9512 用例、不含 `.test_slow`。首次并行每批 1 用例在约 11% 时调整为仓库默认每批 10 用例，原始日志/中断状态保留，不声称该次完整通过。当前运行 `scripts/ci/run_tests.py --workers 4 --batch-size 10 --batch-timeout 180 --timeout-policy fail --max-retries 0 build/s0-msvc-release/test/unittest.exe`，session 2507，日志 `build/s1_full_suite.log`、结果 `build/s1_full_suite_result.json`。

- 最终广泛回归固定为 8 workers、batch-size 10、180 秒逐批超时且超时视为失败、无重试；启动 UTC 2026-12-04T10:01:14，结果文件 `build/s1_full_suite8_result.json`，原 4-worker 运行只作中断记录。此后不再因吞吐调整重启。

## 换机交接（用户要求停止回归）

- 用户要求先停止回归、换机器再推进，本轮不继续测试、不进入 S2。8-worker runner 及其测试子进程已停止。
- 当前成果：原生 Memo 实现、25 用例/487 断言专项 GREEN、最终 MSVC C++17 构建和独立审查三项问题关闭；源码/二进制身份与 S0 343 文件哈希核对通过。
- 默认 9512 用例回归尚未完成；中断日志/状态保存在 `artifacts/s1/`，不视为通过。S1 阶段验收仍有回归待办。
- 换机后从 `s1_memo.md` 的交接步骤恢复，重新构建和跑专项，再执行默认回归，完成后更新退出门；不要直接启动 S2。


中断前已出现待排查项：`COPY to remote storage does not check whether each output file exists` 因本机缺少匹配版本 parquet 扩展失败；`Metadata of a file for older versions has no next pointers into free blocks` 报断言失败（日志未给进一步异常）；`Malformed RLE batches fail before unchecked run access` 触发本轮 180 秒超时。后两项归因尚未调查，不能声称是既有问题或 S1 引起；按用户要求本机不再复跑，换机后应优先隔离。
