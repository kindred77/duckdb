# S0 可运行基线协议

- 冻结日期：2026-12-04；冻结于当前源码第一次性能采样之前。
- 归属：[S0 验收](../acceptance/s0_baseline.md)、[实施方案](../history/implementation_plan.md)。
- 本语料验证入口、结果、计划及轻量性能基线，不替代 S5 全覆盖和 S6 产品性能语料。

## 配置与语料

后续在当前 Linux 机器重放或做 S6 采样时，先执行 [本机并发与温控要求](../hardware_safety.md)。温度达到警戒区间时不启动重负载；静置窗口不能替代温度检查。原始冻结数据和历史配置不追溯修改。

使用本分支源码构建的 C++17 优化 Release shell，记录 exe/DLL SHA256、版本和构建选项。参考构建仅链接 core_functions；Parquet/JSON/ICU 的运行验证不在本小语料内，不能凭它们的静态清单声称执行通过。选择 Release 是为测量优化执行性能，并避免 Windows PDB 自检/大型符号链接干扰；断言/RelWithDebInfo 与其他平台留在后续阶段验证。

固定 `threads=2`、`memory_limit='1GB'`、自动安装/加载扩展关闭。单机 H=1，worker=2，不将机器逻辑 CPU 数当作 hosts。数据由 [fixture.sql](../../../scripts/new_optimizer/baseline/fixture.sql) 生成：20 万 fact、1000 dim、100 small、32 tiny 和 1000 intervals，ANALYZE 后只读；不读取既有业务数据库，不下载数据或扩展。

[cases.json](../../../scripts/new_optimizer/baseline/cases.json) 为固定 11 个 case。q01–q10 分别覆盖小查询、过滤、三表顺序、聚合、范围 Join、双范围 Join、TopN、物化 CTE、嵌套类型和表函数。q11 在独立进程关闭 Join 顺序/方向优化，作为已有能力下的同语义控制方案；它不是新 CBO 性能结果，也不是在 SQLLogicTest 中循环切换 optimizer。

每个 case 使用一个 CLI 进程，先预热 2 次，再测量 7 次；在同一进程内再次预热 2 次并测量 7 次，形成两个 cohort。它们是同进程的重复测量窗口，不是进程重启或冷启动样本。每次记录结果与 JSON profile，另保存 EXPLAIN JSON。用独立 Python 整数算术 oracle 验证每一次结果；有序结果按顺序比较，保留重复行和 NULL 语义。

采样前用原生 `DESCRIBE` 校验固定列名、顺序和类型。CLI 将 `HUGEINT` 的值输出为十进制 JSON 字符串；只有已确认原生类型为 `HUGEINT/UHUGEINT` 的列允许按精确整数解析，原始结果保持原样。首次运行发现这一表示差异后补充了类型元数据与校验；SQL、数据规模、采样次数和比较门限未改变，前后语料哈希与 SQL/设置一致性见 [修订证据](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/s0/oracle_format_revision.json)。失败采样不并入有效基线。

实际采样前必须结束本阶段编译和测试，确认没有本任务并行构建，留出至少 60 秒静置窗口，再开始预热。运行和版本探测均加 `-no-init -no-agent`，避免用户初始化文件覆盖配置及 agent 环境触发启动诊断；不将编译并发期间的试运行计入有效性能样本。

## 指标定义

| 指标 | 定义和限制 |
| --- | --- |
| query.total_time | 本 CLI 路径在 parser 完成后启动，覆盖绑定/优化/物理规划/执行及其中埋点开销；不含此前 parser、CLI 启动/渲染或计时结束后的完整 profile 序列化/落盘。保留原始字段，不称纯执行或完整端到端墙钟。 |
| planner.total_time / optimizer.total_time / physical_planner.total_time | 分别保留，不把其中已有父/子 timer 再重复求和；统一 planning 指标只合成这三个经源码确认不重叠的顶层阶段。 |
| system.peak_buffer_memory | 原生 buffer manager 峰值，不等同进程 RSS；RSS 未采集时明确标未采集。 |
| system.peak_temp_dir_size | 原生临时数据峰值；不把内存内小语料“无 spill”当作 spill 能力验收。 |
| operator 树 / query.cpu_time | 保留物理形态、基数和计算时间以解释差异；CPU 时间不等同墙钟。 |
| shell_wall_seconds | 单个 shell 生命周期的外部耗时，含启动和预热；仅用于运行诊断，不用于查询性能比较。 |

若实际 profiler 未提供某指标，记录缺失并判定该指标未验证，不补零或从旧版本字段静默猜测。总查询时间与三个顶层阶段的覆盖关系以实际 profile 和源码为准，不虚构纯执行剩余时间。

## 比较门与噪声

S0 是同一版本 A/A 基线，没有新版本 B，故只记录噪声，不宣布优化收益。每 case 使用 7 次测量中位数，记录 MAD（中位绝对偏差）和两个 cohort 中位数差。

后续 A/B 在相同机器、语料、配置、预热和 profiler 模式下交替运行 ABBA；profiled 与非 profiled 结果分开比较。新入口接入后须重新确认计时覆盖与三个阶段不重叠，不能因职责搬迁而少计或重复计时。冻结本小语料的退化判断如下：

- 规划：B 中位数高于 A 超过 `max(20% × A, 0.5ms, 3 × A/A 噪声)` 时进入阻断调查。
- 总查询：超过 `max(10% × A, 2ms, 3 × A/A 噪声)` 时进入阻断调查。
- buffer 峰值：超过 `max(10% × A, 1MiB)` 时必须解释并验证资源预算；不能据 buffer 指标断言 RSS 无退化。
- 任一正确性失败、不可执行计划、不可控内存/取消行为均立即阻断，不以平均性能抵消。

噪声取 MAD 与 cohort 差中较大者。触发门限需受控复测后归因；不得简单平均所有 case 掩盖个别明显退化。门限是本微型基线的预警/阻断口径，不代替 S6 对代表性产品负载的完整性能门，也不把低于门限的差异声明为收益。

## 重放

在仓库根目录使用 [run_baseline.py](../../../scripts/new_optimizer/baseline/run_baseline.py)，显式传入当前源码 shell、全新的数据库路径、全新的输出目录和预期版本前缀。脚本不覆盖既有数据库或既有基线；失败保留原始输出和部分 profile，不写成功状态。

```powershell
python scripts/new_optimizer/baseline/run_baseline.py --shell build/s0-msvc-release/duckdb.exe --database build/s0-baseline-data/baseline-replay.duckdb --output build/new_optimizer/acceptance/artifacts/s0/runtime_replay --expected-version fc61e3e74b
```

`tools/shell/CMakeLists.txt` 将目标 `shell` 输出为构建根目录的 `duckdb.exe`；目标 `duckdb` 本身是库，不能将其构建成功等同 shell 已生成。最终位置仍以实际产物为准。脚本将 EXPLAIN 与所有原始 profile 留在输出目录，汇总各 case 的结果验证、阶段时间和 buffer 指标。
