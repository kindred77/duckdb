# S0 执行记录

- 计划：[原始实施方案](../history/implementation_plan.md)，仅执行 S0。
- 日期：2026-12-04
- 分支与文档基线：`cbo_20261204` / `fc61e3e74b73244d68c29795d911be62215eeb92`。
- 产品源码基线：`27798ef82f0b356d1f0b8f352e1208db99b99483`；上述文档提交未改产品代码。
- 状态：S0 已完成验收；S1–S7 未启动。

## 工作与决定

- 复用用户已建立的专项分支和当前 checkout，不新建 worktree；只写本专项文档及必要的构建/验证产物。
- 本阶段为源码审计、合同定义及基线验证，不实施新 CBO，不以文档检查冒充产品测试。
- 专项全部记录留在本目录，替代技能默认的分散临时 ledger 位置。
- 规则、物理能力、框架依赖分别由独立审计任务编写，主任务负责入口合同、运行基线及综合验收。
- 初始现场仅有既有未跟踪 `third_party/my_gporca/`，不改动、不纳入本轮变更。

## 初始构建事实

- `build/`：Ninja、MSVC 14.44、Release、C++17；最初未找到当前构建的 shell/unittest 可执行文件。
- `cmake-build-debug-mingwgcc/duckdb.exe` 可启动，报告 `v0.0.1 ... e5901e0bba`，与当前产品基线不符；不用于当前源码性能或正确性验收。
- 默认 shell 环境未包含 `cl.exe`，当前 MSVC 构建需加载 Visual Studio developer environment。
- CIM 硬件查询在当前环境不可用；使用可访问的系统接口记录可验证信息，不推测机器配置。

## 完成条件

规则与能力清单完整、接口/迁移合同闭合、可运行基线与性能口径可复现、独立审阅通过后，才在 `s0_baseline.md` 逐项判定退出条件。构建失败、未测平台和未测指标必须明确保留，不能填写“全部通过”。

## 本轮进展与决定

- 规则清单覆盖 59 个 pass 调用点、53 种类型、39 个表达式规则；物理清单覆盖 67 个 case 和 54 个 plan 文件；迁移映射保存 56 个参考来源 SHA256。
- 旧 MSVC 缓存的 mold 配置使 CMake 自检失败。改用独立 `build/s0-msvc-release`，避免污染或清理既有历史构建。
- 独立配置的默认 Debug try_compile 触发 PDB C1902；指定 `CMAKE_TRY_COMPILE_CONFIGURATION=Release` 后配置/生成成功。不是跳过检测，也没有修改产品源码。
- 当前源码以 MSVC Release/C++17、core_functions、无 sanitizer 构建；起初并发 2，后以相同配置并发 4 续建成功。Windows Debug/RelWithDebInfo、其他扩展与其他平台未验证。
- S0 原生聚合回调审计纠正初稿事实：当前有 COST_BASED 框架接口，但没有内置 COST_BASED 注册案例。
- 独立合同审查的四项问题已写入接口合同：opaque post hook 保守重导入、callback child 选择映射/组合 recipe、mandatory seed 与可选预算分开、原生 adaptive 策略须声明分支/属性/成本。
- 有 post hook 的首次选择结果不能直接作为最终 incumbent；重新导入后先 reseed，可选搜索预算不重置。该选择增加扩展场景规划成本，避免遗漏原地字段修改和过期计划。
- 原有 benchmark 脚本不足以同时做源码身份、逐次结果和原生阶段 profile 验证，因此在专项目录增加最小 CLI 采集器；不是新 CBO 产品代码。独立审查修复 profiling mode 弃用警告、用户 init 污染和超时证据丢失，修复前相应断言失败，修复后当时的 10 个自测通过；此时数据库运行基线尚待构建。
- 11 个 case、数据规模、2×7 次采样及比较门限已在第一次数据库性能采样前冻结。原生 buffer 峰值和 RSS 明确区分，未测 RSS 不补数字。
- 首次干净构建在 core_functions holistic unity 单元失败（MSVC C2665）。源码 `mode.cpp:162/180` 使用的是合法 `nullptr`；根因是 MSVC 默认 `__cplusplus` 仍为旧值，使 `third_party/skiplist/Node.h:42–44` 定义 `nullptr` 为 NULL，并污染同 unity 文件内后续源码。
- 最小探针复现了两个失败断言；仅加 `/Zc:__cplusplus` 后编译通过（before=2 / after=0）。随后把该选项全局加入独立构建配置并一致重建，避免混用宏语义不同的旧对象；没有修改产品源码或生成的 unity 内容。
- 一致配置重建的首次命令为 `cmake --build build/s0-msvc-release --target shell unittest --parallel 2`，日志为 `artifacts/s0/build_standard_macro.log.gz`。此前 `build_clean.log.gz` 保留为失败证据，不能称为成功构建。
- 静态综合复核再次确认所有规则/物理分派归属、56 个来源指纹与 550 个本地链接；修正了实施计划状态旧文案及 secure view 权限分析与 pre hook 的时序。新增跨候选权限保存、post-hook 变更后缓存失效和未知边界保守处理合同，经复核无剩余静态阻塞，见 [审查记录](../history/reviews/s0_static_review.md)。
- 一致宏配置构建完成 177/480 后，因机器仍有约 19.6 GiB 可用物理内存，主动中断并以 `--parallel 4` 续建；同一目录、相同编译选项复用已完成对象，不是更换产品配置或忽略错误。余下 303 项全部成功，shell/unittest 已链接；新日志归档为 `artifacts/s0/build_standard_macro_parallel4.log.gz`。
- CLI 身份为 `v2.1.0-dev95016 ... fc61e3e74b`。14 个 C++ 用例与 5 个 SQLLogicTest 文件共 19 个用例、811 条断言通过，先列表确认非空再执行；未运行全量测试。
- CLI 显式使用 `-no-init -no-agent`。首次采样在 HUGEINT 的 JSON 字符串表示上被 oracle 中止，失败目录/日志完整保留，未与成功样本混用。补充原生 DESCRIBE 类型校验及精确整数转换后，13 项采集器自测通过；SQL/设置/采样次数/门限不变，有前后指纹证据。
- 再次静置 88.209 秒后，用全新数据库与 `runtime_verified/` 目录完成 11 case、198 次结果校验和 154 份 profile。q03/q11 的不同 Join 形态已由 EXPLAIN 和各自 14 个实际 profile 确认，结果相同；本轮 A/A 不声明新优化器收益。
- 大构建日志以可复核 SHA256 的 gzip 归档；不提交二进制、数据库或 build 缓存。最终指标、未测范围和退出门统一见 [基线验收](s0_baseline.md)。
- 静态与运行独立复核均通过；来源指纹、清单计数、文档链接和产品代码零改动检查通过，见 [最终核验](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/verification.json)。S0 收口，未启动 S1，未把原生基线结果表述为新优化器收益。
