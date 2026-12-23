# yihudb迁移总体实施计划

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans for Native execution, or superpowers:subagent-driven-development only if the user selects it. Steps use checkbox (`- [x]`) syntax for tracking.

**Goal:** 迁移规范、MySQL程序与依赖，沿原存储设计完成已确认的Base文件/Delta RocksDB承载及DuckDB原生SQL、DataChunk和同catalog事务闭环；存储迁移不授权另行重构原设计。

**Architecture:** 每attached Rocks catalog一个Delta DB，提交关键状态共原子域；Base文件先持久化再发布manifest。当前不实现FE，保留职责/ID/版本扩展边界。原生DuckDB存储和另一CBO主线保持。

**Tech Stack:** DuckDB当前源码/C++17；需要span/stop_token的独立目标C++20；MSVC/一致CRT；RocksDB/replxx/indicators源码vendoring；原生Catch测试bundle和sqllogictest。

**Spec:** [统一设计](design.md)、[用户决策](decisions_and_open_items.md)、[源码审计](source_audit.md)。先读三者。此前讨论文件不是与当前设计并列的实现选择。

## Global Constraints

- Base仅独立不可变列式文件；Delta仅RocksDB，无封存Delta文件层。
- 每attached Rocks catalog一个Delta DB；Delta/PK/删除/可见版本/manifest/收据及本地catalog共原子域。
- snapshot isolation+读己之写、默认持久提交；未提交DataChunk不逐批安装；跨catalog沿用原生限制。
- 首批BIGINT/DOUBLE/BOOLEAN/VARCHAR、单列BIGINT/VARCHAR显式PK；Rocks CTAS明确拒绝；原生存储保持。
- 本轮不做FE/分布式运行时，不带GPORCA/Velox/旧translator、不迁旧测试数据/工具。
- D盘当前SSD；路径按实际探测，独立build、不重配CBO主线；重型-j8、无并行叠加构建/性能采样。
- 不启动Linux代理sanitizer，不例行full；验收按影响面定向、失败/UNKNOWN/未测平台如实保留。
- 关键格式/API选择先复用审计，不新增平行类型/表达式/计算/测试框架。

## Review Focus

- 查询后部才出错：不能因早期chunk已返回就发送成功结束；程序计划P2/P3覆盖。
- 同语句读写同表及PK删除再插入：不能Halloween或复活旧patch；存储计划S3/S5覆盖。
- Base文件写成但commit失败：不产生可见半事务，不误删UNKNOWN所需文件；S2/S3/S6覆盖。
- 长快照与compaction同时发生：manifest/Delta一致、旧文件仍在、预算不提前释放；S3/S6覆盖。
- 重定向/慢客户端/取消重用：stdout无终端控制码，内存有界、取消不打断下一query；P3/P4覆盖。

## 拆分与执行顺序

本任务包含可独立交付的子系统，分别有详细计划，避免把全部实施压成一次大改。

1. [规范与来源计划](governance_plan.md)：迁入适配后的规范及可发现入口，给出依赖/旧条款映射。
2. [MySQL程序计划](program_plan.md)：协议/终端vendoring→原生DuckDB server/client→会话/取消/流式验收。可在Rocks后端尚未完成时以原生存储独立运行。
3. [存储计划](storage_plan.md)：复用审计/格式合同→Base文件→Delta/manifest/事务→catalog/SQL→维护/资源与组合验收。

### 准备和隔离

- [x] 用户确认Native直接实施，并明确不用另开分支，在当前分支及时提交push；不再询问执行方式。
- [x] 按用户要求使用当前普通checkout/分支cbo_20261204，不建worktree；严格限定目录/提交，发现他人变更核对，频繁fetch合入远端。
- [x] 核对实际HEAD、源a81b9c398、三个vendor snapshot、VS/Ninja/Python/CRT和D盘空间；记录源码候选清单及许可，禁止静默更新第三方来源。
- [x] 源码目录尚无build，不把旧记录称为当前baseline；建独立Release配置，先记录shell/test runner定向基线。遇已有CBO失败分清归属，不自动修其语义或要求全量回归。

### 本分支当前测试入口事实

extension/extension_build_tools.cmake的duckdb_add_test_bundle接受SOURCES/LINK_LIBRARIES，输出test/extension/*_loadable_extension；test/CMakeLists.txt生成test/unittest.py/.bat，调用现有scripts/ci/run_tests.py；无须搬旧工具。计划中的`<build>`是实施时核实后的独立build绝对路径，先用`cmake --build <build> --target help`确认shell/test_loadable_extension及当前bundle目标。

通用验证命令：`python <build>/test/unittest.py --list-tests "[mysql_wire]"`先确认发现用例，再`python <build>/test/unittest.py "[mysql_wire]" --workers 1`；其他tag/SQL文件同理替换。启动前绑定源码/二进制/开关身份，保留结果与退出码；此计划未运行构建/测试，不记PASS。

### 进度、提交与完成

- [x] 每个任务完成自己的RED/实现/GREEN或范围匹配的文档检查，显式stage提交；不`git add .`，不纳入他人优化器变更。
- [x] 更新唯一主跟踪和验收证据；文档阶段不虚构性能/平台通过。程序与存储分别形成独立可运行成果，但总体目标保持。
- [ ] 最终按设计§10逐项核验，补同族与原生/CBO控制、资源和恢复证据，独立整分支review；已证方向未落地不得偷偷关闭。S2/S3阶段审查已完成，不能代替S6/S7最终门。
- [x] 用户已授权当前分支及时提交并push以尽早解决冲突；远端先fetch审查、同步后推送，不重置他人历史。

原“完成第1,2项，并完成验证”对应MySQL程序/终端依赖和开发规范迁移，已完成当前Windows检查点。S1—S3当前Windows阶段已完成，见[S3验收](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/yihudb_migration/acceptance/storage_s3.json)与[S2/S3整体审查修复](acceptance/storage_s2_s3_review.md)。S3包括原生事务facade、锁外批次准备、真实WAL IOStatus故障、目录持久化和规模预算边界；最终组合131项通过，唯一测试基线窗口修正后定向1项通过，未声称一次132项全绿。用户目标保持按优先级持续至S6，之后顺序进入S4、S5、S6；S4—S7尚未实施，不能把阶段证据冒充完整SQL后端、维护恢复或性能验收。

自检：设计§1/2/3/9由规范计划及P1负责；§4由P1—P4负责；§5/6由S1—S5负责；§7由S2/S4/S5负责；§8/10由S6/S7与P4负责。未决Base容器/API等是S1的具体交付，不允许用TBD占位后直接实现其消费者。
