# A5：聚合状态数不变时的无用投影清理

本切片继续 Task 8 的原生 UNUSED_COLUMNS 规则迁移，不关闭完整聚合族或 A5/A6。

## 真实缺口与实现

`SELECT k,a FROM (SELECT k,sum(v) AS a,k+100 AS unused FROM ... GROUP BY k)` 的公共 CBO 执行结果原已正确。独立原生 RemoveUnusedColumns 保留唯一 SUM 状态，将两层 Projection 的总槽数从 5 降为 4，输出绑定、INTEGER/HUGEINT 类型、包含 NULL 的三个完整元组保持一致。修改前，完整九组产品规则的探索和实际 SearchEngine 均完成，但没有对应的可定价裁剪候选；不是以静态模式猜测或错误结果代替候选 RED。

原 native_unused_aggregate 发布条件只接受聚合状态数下降，遗漏了本例原生裁剪产生的合法投影清理。现在以匹配片段内 Aggregate 状态和 Projection 输出槽总数严格下降作为有效进展。遍历继续使用真实生成 checkpoint；相同 Projection/Filter → Aggregate → opaque 输入边界、冻结 UNUSED_COLUMNS 策略、BINDING_LAYOUTS、求值发生身份/副作用保护、局部停止和完整候选发布均保持。没有第二套列裁剪算法，没有改动原生裁剪/统计服务、生产预算或强制成本赢家；旧计数 helper 已直接替换，不留下两套发布逻辑。

## 验证范围

原失败检查现确认真实定价含裁剪逻辑选择；按选定配方构造真实固定物理图，检查实际 PhysicalProjection 槽数，并对每个符合裁剪形态的固定根执行两次，核对全部类型、NULL 和完整元组。提取的固定逻辑选择还以关闭优化器的执行作独立语义对照；不以重新优化代替固定物理执行。

既有 57 项加新用例共 58 项定向/相邻检查通过，包含无变化不发布、冻结/独立策略、volatile、局部额度及恢复。此前四个完整九入口搜索语义范例的工作量仍为 654158、654158、2017528、13011，groups/expressions/records 也保持一致。高预算完整空间检查依然只证明测试范围，不能据此声称生产默认预算穷尽。

实际日志与来源身份见[验收结果](acceptance/artifacts/alignment/a5_aggregate_projection_slots_v1/result.json)。生产修改后 7 个目标重建通过；补充测试后两个目标重建通过。定向/相邻 **58/58、0 跳过、19 秒**；完整 CBO **669/669、0 跳过、171 秒**。公共 SQL 3/3，禁用优化器、warnings-as-errors、序列化配置各 3/3，原冗余排序门 1/1。原 AVG 第 38 行和 DISTINCT 两个计划断言保持失败，DISTINCT 21 通过/2 失败；失败后语句仍不算已验证。

803 份源码/测试（新增实际 PhysicalProjection 检查所用头文件身份）、8 个运行文件、26 份参考文件在验证各阶段保持一致，原有 43 份工作文件保留检查通过。仅新增 SQL 的 NULL 期望排序修正后重新冻结身份，C++ 及运行文件与 58 项检查保持一致。共享原生服务未改，沿用已发布的原生裁剪 24 项与聚合 206 项范围证据。格式检查通过。

## 继续保留的范围

此切片只补已匹配 P/Filter/Aggregate 片段中状态数不变的无用 Projection 槽。其他操作数清理、其他关系/消费者上下文、完整函数/类型/策略、内在 VOLATILE 聚合及全部规则/族/入口仍开放。AVG 盈利性与 DISTINCT 两个原计划断言继续保留；全产品及资源生命周期矩阵、框架穷举/剪枝、实际固定候选成本/资源/留出校准、最后整分支审计继续归 A6。
