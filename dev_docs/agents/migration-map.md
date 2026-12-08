# 原规范条款迁移映射

2026-12-08；来源：旧yihudb提交a81b9c398中的AGENTS.md及docs/agents/build-and-sites.md、env-and-key-files.md。E:/mywork/projects/cpp/yihudb是核对现场，不是新产品依赖；旧风险不因文档迁移被验收。

| 源规则组 | 处置 | 新位置/原因 |
| --- | --- | --- |
| 零：目标/通用性/先审计复用/结构性优化 | 保留 | AGENTS产品目标与架构，所有功能和工具适用 |
| 零/二：GPORCA决策/能力、translator机械映射 | 适配 | DuckDB规划入口/新CBO负责，后端统一报能力，不搬ORCA类型/注册表 |
| 零：自有Velox/GPORCA可改，上游非上限 | 适配 | 自有DuckDB通用改造，不带旧依赖 |
| 零：开发期不背旧兼容/fail-closed | 保留 | 内部格式，未知数据保持，不自动覆盖 |
| 零/六：不提前关闭、目标/验收/退出、独立遗留 | 保留 | dev_docs专项主跟踪/遗留，暂停不完成 |
| 零/四：收益不设倍数、资源成果/可控代价、已证方向 | 保留 | 性能验收/替代落地路径/当前环境可落地与平台继续补证 |
| 零/二：分布式/H=1/H>1/共享成本 | 适配 | 扩展合同，不预建未授权FE/运行时，不冒称分布式验收 |
| 零：Doris/StarRocks/Kudu/Iceberg参考与在线split | 保留 | 参考不是上限，身份和结构不阻断迁移 |
| 零：数据统计/缺失保底 | 保留 | footer/持久数据，不读外部开发TSV |
| 一：路径、all/dev/tests、vcpkg/静态glibc | 分拆 | 探测/代理构建保留；目标/CRT/标准适配新CMake，旧profile不迁 |
| 一：-j8、Ultra125H -j2、10850K热保护-j4 | 条件保留 | build-and-sites按真实CPU/介质套用，D盘现在SSD |
| 一/五：PDB与依赖闭包/ABI | 通用化 | 查真实flags/对象/头时间，不搬旧开关或专用脚本 |
| 二：DXL TopN/CTypeCapability/xform专用约定 | 历史实现 | 职责适配DuckDB/CBO，不保留不存在接口 |
| 三：原生跨平台/UTF-8/英文提交/注释无任务代号 | 保留/适配 | DuckDB tab/API风格，旧4/2空格规则不迁 |
| 三：docs/superpowers/dev_tasks/主分支yihudb | 适配 | 用户指定dev_docs和当前分支；不自动checkout/新建worktree |
| 三：显式stage、及时push、SSH、远端新口径/冲突 | 保留 | 当前分支授权，小批同步，禁止覆盖他人新提交 |
| 四：定向/同族、ABBA/噪声、证据/INVALID | 保留 | 新runner/临时数据，不搬旧集和工具 |
| 四：候选绝对差/相对差/噪声 | 适配 | 多维排序/热态保留；旧>1秒、1.2倍及200/300ms专用基线不硬套当前SSD，不作收益准入门槛 |
| 四：full必要性/影响面/记录/去重 | 保留 | 相应领域必要节点，不例行全量，旧目录/命令不迁 |
| 四/五：多重集忽略排序、旧parser/PG/REAL语义 | 历史限制 | 当前按DuckDB合同；不能因旧harness忽略ORDER BY就放弃排序校验，旧编号/数据特征不作前提 |
| 五：UAF/初始化/状态推进/预算/等待环 | 通用化 | 正确性/构建纪律；Datum、SwitchRewrite、Velox use_count细节不迁 |
| 六：唯一活跃入口/遗留/历史 | 保留/适配 | dev_docs专项，new_optimizer已有入口不强制改名或复制其进度 |
| 七/env：数百旧开关/SegmentV2/历史状态 | 不当当前合同 | 新表仅实际消费；旧状态保留源历史，迁机制重新审计 |
| Linux代理sanitizer安全纪律 | 原义保留 | 默认禁主动执行，不可替代才明确授权，遇拦截不规避 |

旧静态glibc/NSS/plugin发行、暂停专项P0/UNKNOWN/RSS负项和已证未落地方向留原活跃文档。更多类型/行存/分布式事务/FE按后续授权；具体待办在专项，不变成规范任务清单。

不复制旧测试数据/脚本、Velox/GPORCA工具、根CMake全局flags和旧独立vendor仓库规则。replxx/indicators/RocksDB后续按源码vendoring+完整许可提取，旧“独立Git维护”已被用户新口径覆盖。
