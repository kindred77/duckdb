# A5.4：量词 MARK 与远程扫描工作接口的集成

状态：**合并后集成验证完成**。功能提交 `a5c59627a2b` 在合并前完成[624 项 CBO、23 项原生 SQL 及定向验证](gporca_alignment_a5_4_quantified_mark.md)；这些证据绑定原切片源码；本页以下结果另行绑定合并后的当前纪元。

远程 `cc6715257aec45a0d3b1194b92a55e472d8b4c05` 除禁用的 Rocks 存储改动外，还加入通用 `TableFunction::get_scan_work`、`TableScanWork`，并扩展 CBO scan 的定价输入与模型。正常合并提交为 `84928783abe`，三个共同修改的 CBO 文件自动合并无冲突，量词分组状态与扫描工作描述均保留。

本地 `table_function.hpp` 原有 bounded partition metadata 未提交改动与远程新增接口并存，未将本地改动提交到合并中。合并前保存原始字节和补丁，先在临时文件执行三方合并；逆向移除远程变化后逐字恢复原始本地文件，其余 42 份保护文件保持原 SHA。此处保护的是既有修改，不能再将整个头文件说成原始字节未变化。

通用表函数布局影响活跃核心 ABI，不能因 Rocks 开关关闭而跳过构建。沿用受控 `guarded_build.py` 完整重建本专项运行包，实际 406 个目标已全部构建通过，没有运行混合旧 ABI 的测试。

构建后冻结源码/运行文件/参考身份，定向 **6/6**、原生 MARK SQL **23/23**、完整当前 CBO **624/624、0 跳过、143 秒**通过，计数重叠。199 份相关源码/测试、7 份运行文件、26 份参考在每阶段前后均一致。原有 42 份文件保持原字节，另一份头文件保留原用户改动并可逆向恢复，未把该未提交改动纳入合并提交。见[结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_quantified_mark_scan_integration_v1/result.json)与[身份](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_4_quantified_mark_scan_integration_v1/identity.json)。身份是实际检查范围，不是完整构建依赖闭包。

前一纪元 624 门早于此次活跃接口及成本/provider 改动，故本次集成完整门有实际必要；没有因禁用扩展机械重复构建或测试。本结果不替代 A6 默认/配置、完整产品及性能门。Task 6 的旧 enforcer 退出和逐项关闭审计、Task 8–10 与 A5/A6 目标继续开放。


后续源码边界：远程 `065b3f5502c` 的 staged scan/filter 通用接口已正常合并为 `8c2ec512711`。其新增 `TableScanPlan`、冻结 scan_program、filter_scan_input 与 staged 成本/构造交接，涉及活跃核心；上面的 624 项结果不覆盖这次新合并。用户原有头文件改动再次经三方合并与逆向字节校验保留。下一轮将与旧抽象 enforcer 退出一并构建、验证，避免为同一共享头文件连续启动两轮大构建。当前尚未启动新构建或声称新接口验证完成。


后续更新：上述 staged 接口已与[旧 enforcer 退出](gporca_alignment_a5_4_enforcer_exit.md)一起完成 407 目标构建和完整当前 CBO 621/621 验证，0 跳过。此门证明通用核心合入及已有 CBO 范围，不能替代独立 Rocks staged 执行或完整 A6 产品门。
