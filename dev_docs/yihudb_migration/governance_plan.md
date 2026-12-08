# 开发规范与迁移来源实施计划

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans or the user-selected superpowers:subagent-driven-development. Steps use checkbox (`- [x]`) syntax for tracking.

**Goal:** 将旧通用规范适配为新仓库可执行的开发规范，保留来源、未决和实际环境事实。

**Architecture:** dev_docs/agents存放产品通用政策，根AGENTS保留发现入口及DuckDB代码/API约定；不迁失效工具、数据和旧模块配置。

**Tech Stack:** UTF-8 Markdown，现有Git/文件系统；不新增文档框架。

**Spec:** [design.md](design.md)§2/3/9与[总体计划](implementation_plan.md)Global Constraints全部适用。

## Global Constraints

本计划继承总体计划全部约束；不得用文档迁移修改CBO专项状态、全局编译配置或启动构建。根AGENTS与产品政策明确职责/优先级，不能出现两份冲突权威。

## Review Focus

旧盘符误当新硬件、已失效工具命令、重复权威、旧任务进度冒充新验收、Linux sanitizer默认命令覆盖限制，均在G1逐项检查。

### G1：规范、现场和历史条款迁移

**Files:** 修改`AGENTS.md`；创建`dev_docs/agents/AGENTS.md`、`build-and-sites.md`、`env-and-key-files.md`、`migration-map.md`。

**Interfaces:** 根入口链接通用政策；政策链接实际构建现场和实际开关索引。来源为E盘AGENTS及docs/agents两附录，源commit a81b9c398；目标沿用DuckDB格式/原生接口。

- [x] 审计源各节，将每组条款标为保留/适配/历史/未决，写migration-map；引用原章节和处置原因，不搬整份旧开关表或旧full查询工具。
- [x] 编写产品规则：通用复用、分层与CBO决策、性能/资源取舍、目标平台、UTF-8、必要full、sanitizer限制、快照/预算/格式fail-closed、未决不提前关闭及FE可扩展结构；任务进度仍在专项，不写进AGENTS。
- [x] 现场文档记录D盘SSD/i9-9900K及探测方法、当前已核实工具路径和CRT/标准；历史其他环境保留条件/热保护，不写死盘符或假定MSYS是Linux。
- [x] env表仅列本迁移产品实际新增/消费项；尚未实现时明确无新增产品开关，不能把旧YIHUDB_*或未建lint脚本写为可执行门。
- [x] 根入口仅增加产品政策链接和冲突解释；DuckDB具体编码/Vector/test API规则保留。将sanitizer/full示例明确为参考能力，执行仍受新产品政策和用户授权约束。
- [x] 验证全部新文档UTF-8无BOM、相对链接存在，逐条对照来源映射，`git diff --check`为0；抽查不引用不存在命令。不为纯文档创建实现镜像测试或运行full。
- [x] 显式stage本任务文件及状态记录，提交`docs: adapt yihudb development policies for DuckDB fork`。完成仅代表规范迁移，剩余程序/存储仍活跃。
