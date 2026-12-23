# 工作包证据与未决边界

[主清单与当前顺序](../../gporca_alignment.md#当前剩余事项的统一执行顺序) · [对齐资料索引](../README.md)

工作包编号与主清单一致。表内的验收条件和未决项继续保留。

## 各工作包的证据与未决项

以下按稳定编号引用。历史记录中的探索建议不自动启动工作，执行顺序以主清单为准。

| 编号 | 工作包 | 优先级 | 归属与旧序 |
| --- | --- | --- | --- |
| 1 | [探索生命周期与晚到绑定闭包](#1-探索生命周期与晚到绑定闭包) | P0 | A5 Task 8.1，旧 2 |
| 2 | [统一 Memo 性质和布局读取](#2-统一-memo-性质和布局读取) | P0 | A5 Task 8.2，旧 3 |
| 4 | [共享输入模式与公共子计划竞争](#4-共享输入模式与公共子计划竞争) | P0 | A5 Task 8.3，旧 4 → A5.6 E4 |
| 6 | [完成算子族、规则和入口迁移](#6-完成算子族规则和入口迁移) | P1 | A5 Task 8.5，旧 6 |
| 3 | [同算子公共子表达式消除与定价](#3-同算子公共子表达式消除与定价) | P1 | A5.6 E1–E3，含旧 5 的标量部分 |
| 5 | [聚合与标量工作量、等价规范化](#5-聚合与标量工作量等价规范化) | P1 | A5 Task 8.4，旧 5 余项及 A5.6 E5 |
| 7 | [按实测深化共享](#7-按实测深化共享) | P2 | A5.6 E6–E8 |
| 8 | [候选覆盖和剪枝证明](#8-候选覆盖和剪枝证明) | 随切片验证 | A6 Task 9，旧 7 |
| 9 | [产品、成本与资源验收](#9-产品成本与资源验收) | 接口稳定后 | A6 Task 9–10，旧 8 |
| 10 | [独立提交树构建与整体审查](#10-独立提交树构建与整体审查) | A5/A6 关闭前 | A6 Task 10，旧 9 |
| 11 | [来源、许可、平台和依赖](#11-来源许可平台和依赖) | 随切片登记，最后关闭 | A7，旧 10 |

### 1 探索生命周期与晚到绑定闭包

分派缓存已[按表达式校验共享资格](../a6/cte/admission.md#按表达式校验共享资格)。
[递归绑定共享模式](../a6/search/q16_physical_work_attribution.md#递归绑定共享模式)和[归并后复用未变化的绑定历史](../a6/search/q16_physical_work_attribution.md#归并后复用未变化的绑定历史)已接入。
[调度前检查不可变根属性](../a6/search/q16_physical_work_attribution.md#调度前检查不可变根属性)已验证。
[匹配时记录组签名](../a6/search/q16_physical_work_attribution.md#匹配时记录组签名)复用完整组依赖。
[已调度的根表达式直接进入匹配](../a6/search/q16_physical_work_attribution.md#已调度的根表达式直接进入匹配)。
[同组动态 Promise 与分段恢复的 72 种串行对照](../a6/search/late_binding_barrier_resume.md#动态-promise-和分段恢复的串行对照)通过。
[跨组归并与阶段规则切换](../a6/search/late_binding_barrier_resume.md#跨组归并与阶段规则切换)已覆盖完整阶段，[归并阶段的全部工作量停止点](../a6/search/late_binding_barrier_resume.md#归并阶段的全部工作量停止点)已与串行闭包对照。
[Join 候选发布后中断换阶段](../a6/search/late_binding_barrier_resume.md#已发布-join-候选后停止并切换阶段)已验证。
[发布后真实超时与八种连接树覆盖](../a6/search/late_binding_barrier_resume.md#join-发布后超时与连接树覆盖)已验证。
[换序归并后的不透明输入与展开绑定](../a6/search/late_binding_barrier_resume.md#换序归并后的不透明输入与展开绑定)已覆盖两个归并方向、逐个局部工作量停止点、候选换序发布及跨阶段去重。
[已有前序方案时的 Join 中断恢复](../a6/search/late_binding_barrier_resume.md#已有前序方案时的-join-中断恢复)和[三角连接及连续超时恢复](../a6/search/late_binding_barrier_resume.md#三角连接及连续超时恢复)已验证。
[Promise 中断后漏掉晚到候选](../a6/search/late_binding_barrier_resume.md#promise-中断时保留晚到规则和绑定游标)已修复。
[候选发布记录扩容](../a6/search/late_binding_barrier_resume.md#候选发布记录的扩容成本)已消除逐条搬移全部历史的开销。
[Promise 与绑定回调](../a6/search/late_binding_barrier_resume.md#promise-与绑定回调的只读检查)已共用 Memo 只读检查。
[宽输入在短阶段中恢复复核](../a6/search/late_binding_barrier_resume.md#宽输入在短阶段中恢复复核)已修复排队变换和晚到绑定重复检查同一前缀造成的停滞。
[物理实现任务的预算恢复](../a6/search/late_binding_barrier_resume.md#物理实现任务的预算恢复)已覆盖模板前缀、宽输入和多成员组。
[物理模板工厂跨阶段续跑](../a6/search/late_binding_barrier_resume.md#物理模板工厂跨阶段续跑)已覆盖原生过滤与聚合。
[同一阶段重试保留根任务](../a6/search/late_binding_barrier_resume.md#同一阶段重试保留根任务)已延伸到[定价及子任务恢复](../a6/search/late_binding_barrier_resume.md#定价及子任务恢复)。
[深层比较与依赖环检查](../a6/search/late_binding_barrier_resume.md#深层比较与依赖环检查)可在短阶段恢复。
[按来源读取实现和晚到补偿](../a6/search/late_binding_barrier_resume.md#按来源读取实现和晚到补偿)已覆盖混合优先级。
[来源索引的分配与遍历](../a6/search/late_binding_barrier_resume.md#来源索引的分配与遍历)已完成对照。
[派发后的规则复核](../a6/search/late_binding_barrier_resume.md#派发后的规则复核在短阶段恢复)已保留跨段进度。
[宽组连续变更](../a6/search/late_binding_barrier_resume.md#宽组晚到绑定期间连续变更)已逐对验证晚到绑定。
[部分发布后修订变化](../a6/search/late_binding_barrier_resume.md#部分发布后修订变化)已覆盖目标组归并、重试与 Promise 撤回。
[多节点候选的生成计费](../a6/search/late_binding_barrier_resume.md#多节点候选的生成计费跨阶段恢复)已支持分段恢复。
[原生 CSE 生成](../a6/search/late_binding_barrier_resume.md#原生-cse-在选定共享位置后恢复生成)已能在选定共享位置后恢复。
[宽输入列校验和索引](../a6/search/late_binding_barrier_resume.md#宽输入列校验和索引的分段恢复)已验证 257 列分段恢复。
[共享位置选择中断](../a6/search/late_binding_barrier_resume.md#同序宽输出与共享位置选择中断)已保留完整分析。
[宽投影从分析到发布](../a6/search/late_binding_barrier_resume.md#宽投影从分析到发布的分段恢复)已覆盖首尾共享和中间透传。
[密集投影的计数与位置选择](../a6/search/late_binding_barrier_resume.md#密集投影的计数与位置选择)已覆盖 128 列嵌套表达式。
[长碰撞链](../a6/search/late_binding_barrier_resume.md#密集投影的长碰撞链)已覆盖同哈希逆序匹配。
[宽聚合与重复 FILTER](../a6/search/late_binding_barrier_resume.md#宽聚合与重复-filter-的分段恢复)已覆盖分组与无分组。
[多分组键与聚合内排序](../a6/search/late_binding_barrier_resume.md#多分组键与聚合内排序)已覆盖 65 个分组键及空分组集。
[深层标量的判等计费](../a6/search/late_binding_barrier_resume.md#深层标量的判等计费)已覆盖两棵树合计超过一段。
[单棵标量树超过阶段预算](../a6/search/late_binding_barrier_resume.md#单棵标量树超过阶段预算)已覆盖 96 层和 128 个参数。
[标量分析的分配峰值与阶段超时](../a6/search/late_binding_barrier_resume.md#标量分析的分配峰值与阶段超时)已完成首轮对照。
[深层路径存储](../a6/search/late_binding_barrier_resume.md#嵌套标量的路径索引)已改为按节点保存父索引。
[宽参数临时峰值](../a6/search/late_binding_barrier_resume.md#标量遍历计数与路径缓冲复用)已通过两种预算下的资源对照。
[候选重写与登记](../a6/search/late_binding_barrier_resume.md#候选重写与登记)已验证暂停状态释放。
[聚合统计回调](../a5/aggregate/count_statistics_bounds.md#跨阶段恢复聚合统计)已支持列和聚合调用间恢复。
[单个聚合过滤表达式](../a5/aggregate/count_statistics_bounds.md#单个聚合调用内的递归恢复)已按子表达式恢复，[COALESCE 清理](../a5/aggregate/count_statistics_bounds.md#coalesce-参数清理)改为线性搬移。
[聚合统计的单输入片段复制](../a5/aggregate/count_statistics_bounds.md#单输入片段复制和形状检查)已支持阶段恢复。
[物化 CTE 列证明恢复](../a5/aggregate/count_statistics_bounds.md#物化-cte-列证明恢复)已覆盖聚合统计的直接别名。
[聚合函数重写恢复](../a5/aggregate/count_statistics_bounds.md#聚合函数重写恢复)已覆盖单输入链和多层投影。
[公共聚合跨阶段恢复](../a5/aggregate/common_aggregate.md#公共聚合跨阶段恢复)已覆盖宽投影和嵌套列引用。
[聚合输出裁剪跨阶段恢复](../a5/aggregate/aggregate_projection_slots.md#聚合输出裁剪跨阶段恢复)已覆盖 HAVING 和嵌套引用。
[DISTINCT 多分支跨阶段恢复](../a5/aggregate/aggregate_alternatives.md#distinct-多分支跨阶段恢复)已覆盖共享 CTE 和 NULL 分组。
[压缩候选的分组集检查](../a6/search/late_binding_barrier_resume.md#压缩候选的分组集检查)已按访问计费并在首次缺键时停止。
[压缩候选的跨阶段恢复](../a6/search/late_binding_barrier_resume.md#压缩候选的跨阶段恢复)覆盖排序、分组聚合和双输入比较连接。
[压缩器的宽列遍历与中断](../a6/search/late_binding_barrier_resume.md#压缩器的宽列遍历与中断)已消除三处嵌套查找。
[压缩投影的逐列恢复](../a6/search/late_binding_barrier_resume.md#压缩投影的逐列恢复)已覆盖绑定映射和输入输出表达式。
[双输入晚到绑定的闭包对照](../a6/search/late_binding_barrier_resume.md#双输入晚到绑定的闭包对照)已验证 72 种组合。
[宽列换序成员的绑定键恢复](../a6/search/late_binding_barrier_resume.md#宽列换序成员的绑定键恢复)已覆盖布局和统计依赖。
[重复表达式链的分段解析](../a6/search/late_binding_barrier_resume.md#重复表达式链的分段解析)覆盖暂停后再次归并。
[归并重建表达式索引](../a6/search/late_binding_barrier_resume.md#归并重建表达式索引)已移除逐成员扫描和索引备份。
[归并期间响应查询中断](../a6/search/late_binding_barrier_resume.md#归并期间响应查询中断)覆盖大组遍历、重建和索引发布前的取消。
[归并按需保存回滚状态](../a6/search/late_binding_barrier_resume.md#归并按需保存回滚状态)已去掉全 Memo 备份。
[按父依赖更新表达式索引](../a6/search/late_binding_barrier_resume.md#按父依赖更新表达式索引)已跳过无关组的哈希重算。
[多对父组的同余归并](../a6/search/late_binding_barrier_resume.md#多对父组的同余归并)在已处理的键仍有效时继续遍历。
[多层父组按需哈希](../a6/search/late_binding_barrier_resume.md#多层父组按需哈希)已取消稀疏路径的上层键预计算。
[Join 枚举复用扫描组](../a6/search/late_binding_barrier_resume.md#join-枚举复用扫描组)已移除每个候选的完整片段复制。
[有上限规则的候选发布](../a6/search/late_binding_barrier_resume.md#有上限规则的候选发布)已支持跨外层暂停恢复。
[Join 生成分段恢复](../a6/search/late_binding_barrier_resume.md#join-生成分段恢复)已覆盖划分到候选暂存。
[Join 准备分段恢复](../a6/search/late_binding_barrier_resume.md#join-准备分段恢复)已覆盖嵌套片段复制、布局和谓词排序。
[Join 枚举只读取绑定](../a6/search/late_binding_barrier_resume.md#join-枚举只读取绑定)已移除枚举建图期间的扫描基数回调。
[Join 建图分段恢复](../a6/search/late_binding_barrier_resume.md#join-建图分段恢复)已覆盖绑定校验、端点、谓词登记和普通建边。
[Join 区域遍历恢复](../a6/search/late_binding_barrier_resume.md#join-区域遍历恢复)已覆盖逐节点提取和逐关系登记，枚举跳过估算专用的等价闭包。
[Join 宽表绑定恢复](../a6/search/late_binding_barrier_resume.md#join-宽表绑定恢复)已覆盖分批归一化及布局移交。
[Join 条件与冲突分析恢复](../a6/search/late_binding_barrier_resume.md#join-条件与冲突分析恢复)已覆盖逐条件提取和逐算子冲突处理。
[Join 算子树恢复](../a6/search/late_binding_barrier_resume.md#join-算子树恢复)已覆盖节点访问、条件绑定及父节点登记。
[Join 后代区间与谓词归属](../a6/search/late_binding_barrier_resume.md#join-后代区间与谓词归属)已移除纯 INNER 冲突扫描，分批处理谓词归属。
[TopN 和单侧聚合片段恢复](../a6/search/late_binding_barrier_resume.md#topn-和单侧聚合片段恢复)已覆盖复制、捕获和暂存。
[集合操作片段恢复](../a6/search/late_binding_barrier_resume.md#集合操作片段恢复)已覆盖两个不透明输入的 EXCEPT ALL 和 INTERSECT ALL 聚合候选。
[TopKey 片段恢复](../a6/search/late_binding_barrier_resume.md#topkey-片段恢复)已覆盖普通键、派生键与无序分组 LIMIT。
[直接扫描下推恢复](../a6/search/late_binding_barrier_resume.md#直接扫描下推恢复)已覆盖 FILTER 到 GET 的全部及部分下推。
[宽谓词安全检查](../a6/search/late_binding_barrier_resume.md#宽谓词安全检查)已支持逐表达式根恢复。
[过滤区域安全属性恢复](../a6/search/late_binding_barrier_resume.md#过滤区域安全属性恢复)已覆盖跨组遍历。
[宽输入属性读取](../a6/search/late_binding_barrier_resume.md#宽输入属性读取)已覆盖布局校验与末列映射。
[谓词蕴含恢复](../a6/search/late_binding_barrier_resume.md#谓词蕴含恢复)已覆盖多层投影及等价成员。
[约束收集与去重恢复](../a6/search/late_binding_barrier_resume.md#约束收集与去重恢复)已覆盖多层输入、重复约束及缓存读取。
[列生命周期布局恢复](../a6/search/late_binding_barrier_resume.md#列生命周期布局恢复)已覆盖常规投影、聚合及连接候选。
[调试投影恢复](../a6/search/late_binding_barrier_resume.md#调试投影恢复)已覆盖合成投影及笛卡尔积。
[多输入过滤片段恢复](../a6/search/late_binding_barrier_resume.md#多输入过滤片段恢复)已覆盖集合布局和扫描复用。
[关系过滤规则恢复](../a6/search/late_binding_barrier_resume.md#关系过滤规则恢复)已接入合法性、属性准备和候选生成。
[回调完成与父任务唤醒时的截止检查](../a6/search/late_binding_barrier_resume.md#回调完成与父任务唤醒时的截止检查)已覆盖末次回调。
[宽依赖图的逐边恢复](../a6/search/late_binding_barrier_resume.md#宽依赖图的逐边恢复)已覆盖共享叶子和末分支回环。
[分段派发表达式任务](../a6/search/late_binding_barrier_resume.md#分段派发表达式任务)已覆盖排序与逐子任务挂接。
[物理候选的标量与子统计恢复](../a6/search/late_binding_barrier_resume.md#物理候选的标量与子统计恢复)已覆盖宽谓词和集合映射。
[宽物理请求与候选布局恢复](../a6/search/late_binding_barrier_resume.md#宽物理请求与候选布局恢复)已覆盖扫描、投影和 UNION ALL。
[排序补偿的分段恢复](../a6/search/late_binding_barrier_resume.md#排序补偿的分段恢复)已覆盖发现及模板准备。
[别名子请求恢复](../a6/search/late_binding_barrier_resume.md#别名子请求恢复)覆盖子组置换。
[统计列反向映射](../a6/search/late_binding_barrier_resume.md#统计列反向映射)覆盖父组置换。
[普通排序与 TopN](../a6/search/late_binding_barrier_resume.md#普通排序与-topn)已覆盖宽键和输出裁剪。
[分区排序来源](../a6/search/late_binding_barrier_resume.md#分区排序来源)已覆盖分支合并后的顺序恢复。
[规则适用性和绑定回调的期限检查](../a6/search/late_binding_barrier_resume.md#规则适用性和绑定回调的期限检查)已覆盖回调边界。
[候选发布前的额度和映射检查](../a6/search/late_binding_barrier_resume.md#候选发布前的额度和映射检查)覆盖直接提交和规则作业。
[绑定历史的分批发布](../a6/search/late_binding_barrier_resume.md#绑定历史的分批发布)已覆盖无候选的受限规则。
[历史归一化与增量哈希](../a6/search/late_binding_barrier_resume.md#历史归一化与增量哈希)已覆盖发布间隙的归一化。
[聚合形状校验与生成恢复计费](../a6/search/late_binding_barrier_resume.md#聚合形状校验与生成恢复计费)已对照分段与串行 GENERATE 用量。
[三单位阶段的规则访问与聚合合法性恢复](../a6/search/late_binding_barrier_resume.md#三单位阶段的规则访问与聚合合法性恢复)已覆盖公共聚合与列裁剪。
[两单位阶段的排队变换输入复查](../a6/search/late_binding_barrier_resume.md#两单位阶段的排队变换输入复查)覆盖 64 路输入和中途修订。
[探索输入与依赖登记](../a6/search/late_binding_barrier_resume.md#两单位阶段的探索输入与依赖登记)已覆盖两单位阶段的公共聚合与未用聚合裁剪。
[物理实现依赖登记](../a6/search/late_binding_barrier_resume.md#两单位阶段的物理实现依赖登记)已覆盖两单位阶段的宽输入和宽组。
[子请求与排序补偿](../a6/search/late_binding_barrier_resume.md#两单位阶段的子请求与排序补偿)已对照两单位阶段与连续成本搜索。
[可选种子计划](../a6/search/late_binding_barrier_resume.md#可选种子计划的深层子请求恢复)已消除深层分段恢复时的重复子请求。
[单单位原生候选准备](../a6/search/late_binding_barrier_resume.md#单单位原生候选准备)已覆盖宽布局、过滤、排序和多路 UNION ALL。
[字符串投影准备](../a6/search/late_binding_barrier_resume.md#字符串投影的扫描与物化估算恢复)已核对分段扫描和物化估算。
[选定成本恢复](../a6/search/late_binding_barrier_resume.md#字符串投影的选定成本恢复)已核对两单位阶段下的完整字符串投影搜索。
[排序强制算子](../a6/search/late_binding_barrier_resume.md#排序强制算子的选定成本恢复)已核对宽键完整搜索与行数变化时的重新登记。
[物化 CTE 生产端](../a6/search/late_binding_barrier_resume.md#物化-cte-的生产端存储估算恢复)已核对宽布局和跨块字符串堆恢复。
[CTE 消费端](../a6/search/late_binding_barrier_resume.md#cte-消费端的有序属性恢复)已核对跨组排序键映射和生产计划切换。
[生产端重排与投影布局](../a6/search/late_binding_barrier_resume.md#cte-生产端重排请求与选定投影布局恢复)已核对安全拒绝、列序交换和作业数。
[TopKey 来源容量](../a6/search/late_binding_barrier_resume.md#topkey-键类型与选定来源容量恢复)已核对嵌套类型、单来源和双来源分段搜索。
[Window 候选准备](../a6/search/late_binding_barrier_resume.md#window-候选的列布局与统计请求恢复)已核对宽列、交换列序和统计请求。
[函数统计传播](../a6/search/late_binding_barrier_resume.md#函数统计传播与窗口元数据恢复)已核对局部聚合与窗口传播、选定窗口输入的回调次数。
[Window 唯一键推导](../a6/search/late_binding_barrier_resume.md#window-唯一键推导恢复)和[分区检查](../a6/search/late_binding_barrier_resume.md#window-分区检查恢复)已通过单单位恢复对照。
[Window 属性与定价](../a6/search/late_binding_barrier_resume.md#window-属性传播与定价恢复)已验证固定输入下的全程终结。
[Window 查询中断](../a6/search/late_binding_barrier_resume.md#window-规划中断与查询超时)已核对分区回调边界。
[Window 分组阶段时限](../a6/search/late_binding_barrier_resume.md#window-分组的阶段时限)已核对重复暂停和恢复。
继续验证长回调内的超时响应、其余生成回调内部循环、Group/Expression Job、归并及规则历史。
[单单位调度与晚到投影定价](../a6/search/late_binding_barrier_resume.md#单单位阶段的调度与晚到投影定价)已覆盖两种根方案。
[Join 合法性与多候选发布](../a6/search/late_binding_barrier_resume.md#join-合法性与多候选发布的单单位恢复)已核对固定规则额度下的四表链。
[跨组归并后的物理竞争](../a6/search/late_binding_barrier_resume.md#跨组归并后的物理竞争)已核对三组投影的成本和列序。
[RowNumber 扫描生成](../a6/search/late_binding_barrier_resume.md#rownumber-扫描生成的单单位恢复)已核对单单位恢复和投影索引分配。
[共享聚合的单单位恢复](../a6/search/late_binding_barrier_resume.md#共享聚合的单单位恢复)已覆盖两种生产者布局。
[分区规则合法性与输入链恢复](../a6/search/late_binding_barrier_resume.md#分区规则合法性与输入链恢复)已覆盖小表拒绝及大表输入链。
[分区候选构造](../a6/search/late_binding_barrier_resume.md#分区候选构造的单单位恢复)已覆盖大表排序分支。
[分区范围计算](../a6/search/late_binding_barrier_resume.md#分区范围计算的单单位恢复)已验证全程单单位和多列选键。
[固定总预算下的探索依赖登记](../a6/search/late_binding_barrier_resume.md#固定总预算下的探索依赖登记)已核对分区发布临界点。
[按有序段归并分区统计](../a6/search/late_binding_barrier_resume.md#按有序段归并分区统计)已恢复三条查询的原预算覆盖。
[固定总预算下的实现依赖登记](../a6/search/late_binding_barrier_resume.md#固定总预算下的实现依赖登记)已核对多成员和多输入任务顺序。
[实现任务跨 Memo 修订恢复](../a6/search/late_binding_barrier_resume.md#实现任务跨-memo-修订恢复)已核对六处暂停及三类修订。
[共享分支匹配](../a6/search/late_binding_barrier_resume.md#共享分支匹配的查询中断)已验证取消及超时后的计划完整性。
[匹配阶段恢复](../a6/search/late_binding_barrier_resume.md#共享分支匹配的阶段恢复)已覆盖签名遍历和输出列匹配。
[表达式登记](../a6/search/late_binding_barrier_resume.md#共享分支的表达式登记恢复)已覆盖重复列换序和逐候选恢复。
[共享分支的哈希索引](../a6/search/late_binding_barrier_resume.md#共享分支的哈希索引)已验证逆序宽投影和哈希碰撞。
[连续修订](../a6/search/late_binding_barrier_resume.md#宽组晚到绑定期间连续变更)覆盖父子组依次扩展及部分发布时输入组归并。
[双绑定发布](../a6/search/late_binding_barrier_resume.md#部分发布后两个绑定的候选竞争)覆盖独立计划、重复计划和动态撤回。
[双输入逐次归并](../a6/search/late_binding_barrier_resume.md#双输入晚到绑定的闭包对照)已完成 768 组合的串行和穷举对照。
[双输入物理竞争](../a6/search/late_binding_barrier_resume.md#双输入候选进入物理竞争)验证逐轮根候选定价及剪枝胜者。
[四种连接图的闭包与定价](../a6/search/late_binding_barrier_resume.md#四种连接图的闭包与定价)已对照有向划分、成本记录与固定根执行。
[退役父节点的未展开输入](../a6/search/binding_history.md#退役父节点的未展开输入)已按原始绑定、类型和槽位复用同阶段历史。
[未命中统计边界的绑定历史](../a6/search/binding_history.md#未命中统计边界的绑定历史)沿用相同校验，保留实际读取的统计和过滤依赖。
[连续退役后恢复原输入](../a6/search/binding_history.md#连续退役后恢复原输入)按整条历史核对。
[双输入交错归并](../a6/search/binding_history.md#双输入交错归并与统计证明)按输入边区分统计读取。
[动态过滤输入](../a6/search/binding_history.md#动态过滤输入与隐式统计来源)已覆盖 CTE 生产者归并后的候选发布。
[Q16 产品候选图与成本重算](../a6/search/q16_physical_work_attribution.md#q16-产品候选图与成本重算)已核对 1274 条记录。
[固定子成本与剪枝下界的分段恢复](../a6/search/q16_physical_work_attribution.md#固定子成本与剪枝下界的分段恢复)已核对 24 路输入的预算、定价和胜者。
[成本计算中的中断与发布](../a6/search/q16_physical_work_attribution.md#成本计算中的中断与发布)已核对阶段超时、取消和同阶段重试。
[可选子计划的初始定价](../a6/search/q16_physical_work_attribution.md#可选子计划的初始定价)已核对超时不发布及恢复复用。
[成员游标与生命周期复核](../a6/search/group_exploration_completion.md#验证结果与生命周期复核)已验证初始调度和晚到收尾，原预算内完成。
[实现与优化任务的物理成员遍历](../a6/search/group_exploration_completion.md#实现与优化任务的物理成员遍历)已核对无子节点和失效模板的分段计费。
[连接上方的聚合与排序闭包](../a6/search/late_binding_barrier_resume.md#连接上方的聚合与排序闭包)已核对三表链、HAVING、完整排序与 TopN。
[聚合上方的双向窗口与排序](../a6/search/late_binding_barrier_resume.md#聚合上方的双向窗口与排序)已验证窗口逐阶段成本及分段恢复。
[连接聚合的双分支共享](../a6/search/late_binding_barrier_resume.md#连接聚合的双分支共享)已核对生产者绑定、两种交付策略和固定执行。
[双向窗口生产者与保留重复行的集合运算](../a6/search/late_binding_barrier_resume.md#双向窗口生产者与保留重复行的集合运算)已验证两种交付和重复行数。
[TopN 投影链的合法性恢复](../a6/search/late_binding_barrier_resume.md#topn-投影链的合法性恢复)已覆盖单单位恢复与危险投影拒绝。
[压缩物化规则的合法性恢复](../a6/search/late_binding_barrier_resume.md#压缩物化规则的合法性恢复)已核对排序、分组集和双输入连接。
[公共表达式分析与共享位置的单步恢复](../../plans/a5_6_expression_sharing.md#公共表达式分析与共享位置的单步恢复)已核对投影和聚合。
[聚合列统计证明的单步恢复](../a6/search/late_binding_barrier_resume.md#聚合列统计证明的单步恢复)已覆盖宽 CTE、AVG、DISTINCT 和过滤聚合。
[宽 AVG 交错发布后的物理成本图](../a6/search/late_binding_barrier_resume.md#宽-avg-交错发布后的物理成本图)已核对完整成本图和固定根。
[按发布顺序独立检查剪枝依据](../a6/search/late_binding_barrier_resume.md#按发布顺序独立检查剪枝依据)已覆盖手工枚举和连接搜索，并接入公共成本图。
跨算子覆盖与独立剪枝证明随第 8 项核对。

### 2 统一 Memo 性质和布局读取

[合并过滤区域遍历](../a6/search/q16_physical_work_attribution.md#合并过滤区域遍历)已验证。
[同序统计重映射已复用列数组](../a5/sharing/cse_planning_work.md#统计视图复用紧凑列映射)，[固定子计划的部分定价只复制关系统计](../a6/search/q16_physical_work_attribution.md#固定子计划定价的关系统计读取)。
[快照复用局部改写检查](../a6/search/q16_physical_work_attribution.md#快照复用局部改写检查)覆盖过滤、列裁剪、压缩和分区。
[SAMPLE 与 LIMITED DISTINCT 已减少统计复制](../a6/search/q16_physical_work_attribution.md#sample-与-limited-distinct-的选中统计)，[物理候选派生复用冻结列](../a6/search/q16_physical_work_attribution.md#物理候选派生复用冻结列)。
[相关查询按引用列读取外层快照](../a5/cte_and_correlation/outer_statistics.md#按引用列读取外层快照)已验证。
[代表扫描复用组统计快照](../a5/sharing/cse_planning_work.md#代表扫描的统计快照复用)已验证。
[子请求使用原始坐标](../a5/sharing/cse_planning_work.md#子请求坐标与投影定价)修复混合类型重排丢失种子。
[归并后按所需列集合复用上下文](../a6/memo/native_request_output_slots.md#归并后按所需列集合复用上下文)已验证。
[同源统计的校验和规范化](../a5/sharing/cse_planning_work.md#同源统计的校验和规范化)已验证。
[代表孩子的只读估计](../a5/sharing/cse_planning_work.md#代表孩子的只读估计)已覆盖宽输入，[代表输入复用组列快照](../a5/sharing/cse_planning_work.md#代表输入复用组列快照)已覆盖首末分组键。
[按属性传递方向构建槽位映射](../a5/sharing/cse_planning_work.md#按属性传递方向构建槽位映射)已覆盖重复列与父子组换序。
[组快照复用缓存的列元数据](../a5/sharing/cse_planning_work.md#组快照复用缓存的列元数据)已省去一次深拷贝。
[代表投影的输入版本校验](../a5/sharing/cse_planning_work.md#代表投影的输入版本校验)已覆盖同组新增候选和输入变化。
[过滤区域复用冻结的表达式列表](../a5/sharing/cse_planning_work.md#过滤区域复用冻结的表达式列表)已验证重绑与未重绑两条路径。
[代表过滤的基线统计](../a5/sharing/cse_planning_work.md#代表过滤的基线统计)已验证同一输入与独立输入。
[改写扫描的列快照](../a5/sharing/cse_planning_work.md#改写扫描的列快照)已去掉发布前的重复深拷贝。
[过滤输入能力检查](../a5/sharing/cse_planning_work.md#过滤输入能力检查)已在初始计划、模板与候选间复用。
[同序宽输出](../a6/search/late_binding_barrier_resume.md#同序宽输出与共享位置选择中断)已直接读取冻结绑定。
[成员换序输出](../a6/search/late_binding_barrier_resume.md#换序输出的分段恢复)已覆盖双向和连续归并。
[换序孩子的类型校验](../a6/search/late_binding_barrier_resume.md#换序孩子的类型校验)已覆盖修订后排序规则变化。
[归并后的输出绑定缓存](../a6/search/late_binding_barrier_resume.md#归并后的输出绑定缓存)已消除内部只读绑定副本。
[关联列作用域与嵌套排序规则](../a6/search/late_binding_barrier_resume.md#关联列作用域与嵌套排序规则)已统一登记、归并和性质读取。
[CTE 消费端统计重绑定](../a5/sharing/cse_planning_work.md#cte-消费端统计重绑定)已移除临时算子及二次关系统计复制。
[宽列统计继承](../a5/sharing/cse_planning_work.md#宽列统计继承)已复用聚合证明的列索引。
[过滤属性输出槽索引](../a6/search/late_binding_barrier_resume.md#过滤属性输出槽索引)已复用子输入的增量查找。
[关闭上拉后的约束读取](../a6/search/late_binding_barrier_resume.md#关闭上拉后的约束读取)已覆盖过滤和投影链。
[完美哈希分组键](../a5/sharing/cse_planning_work.md#完美哈希分组键的局部读取和范围移交)已复用输入依赖并移交私有范围。
[分组元数据](../a5/sharing/cse_planning_work.md#分组元数据的输入列与相关引用)已按分组表达式复制统计并延后相关引用的表号检查。
[选中聚合输入](../a5/sharing/cse_planning_work.md#选中聚合输入的快照复用)已按子组快照身份复用。
[代表输入](../a5/sharing/cse_planning_work.md#代表输入直接重绑到父算子)已合并统计重排和父算子重绑。
[有序输入的统计快照复用](../a5/sharing/cse_planning_work.md#有序输入的统计快照复用)已覆盖排序、窗口和带偏移的 LIMIT。
[选中输入直接按目标列复制](../a5/sharing/cse_planning_work.md#选中输入直接按目标列复制)已合并快照隔离和列重排。
[共享分支的输出绑定](../a6/search/late_binding_barrier_resume.md#共享分支的输出绑定)已合并重复读取并支持逐列恢复。
[共享聚合的生产者坐标](../a6/search/late_binding_barrier_resume.md#共享聚合的生产者坐标)已在匹配时按 Memo 原始布局逐列复核。
[分区与压缩规则](../a5/sharing/cse_planning_work.md#分区与压缩规则的统计读取)已避免为行数和排序前缀复制整组缓存统计。
[只读统计列](../a5/sharing/cse_planning_work.md#共享只读统计列与压缩恢复)已供压缩输入、排序前缀和物理候选共用。
[代表输入的关系域](../a5/sharing/cse_planning_work.md#代表输入的关系统计副本)已按原始绑定单独复制。
[列生命周期的别名槽位合成](../a6/search/late_binding_barrier_resume.md#列生命周期的别名槽位合成)已覆盖双向归并和单单位恢复。
继续核对属性来源、别名坐标、列生命周期、求值及恢复合同。
[无分组聚合候选的阶段恢复](../a6/cte/admission.md#无分组聚合候选的阶段恢复)已通过双分支完整搜索对照。
[DISTINCT 与分组聚合的阶段恢复](../a6/cte/admission.md#distinct-与分组聚合的阶段恢复)已覆盖五种查询。
[嵌套键宽度与多线程行组统计](../a6/cte/admission.md#嵌套键宽度与多线程行组统计)已通过小预算对照，[事务内行组与聚合状态回调](../a6/cte/admission.md#事务内行组与聚合状态回调)已核对单单位恢复、中断释放及重试。
[统计依赖的别名映射和输入登记](../a6/statistics/statistics_dependency_handles.md#统计依赖的别名映射和输入登记)已核对单单位恢复和串行工作量。
[规则检查点与统计服务共用槽位预算](../a6/statistics/statistics_dependency_handles.md#规则检查点与统计服务共用槽位预算)，已验证原序、反序及重复读取。
[过滤性质按成员和槽位恢复](../a6/memo/memo_property_handle.md#过滤性质按成员和槽位恢复)，已验证提前命中与完整遍历。
[物理候选的按需成员读取](../a6/memo/memo_property_handle.md#物理候选的按需成员读取)已覆盖唯一键、过滤能力和来源种子。
[共享聚合的输入布局和标量性质](../../plans/a5_6_expression_sharing.md#共享聚合的输入布局和标量性质)已接入表达式句柄和可恢复推导。
[共享聚合恢复归并前的分支列序](../../plans/a5_6_expression_sharing.md#共享聚合恢复归并前的分支列序)已验证左右分支换序和排序规则冲突。
[多层投影归并后的共享聚合](../../plans/a5_6_expression_sharing.md#多层投影归并后的共享聚合)已覆盖内部投影和同表号置换。
[聚合和过滤输入投影归并](../../plans/a5_6_expression_sharing.md#聚合和过滤输入投影归并)已验证两种共享布局。
[过滤输出归并](../../plans/a5_6_expression_sharing.md#过滤输出归并)已验证透传列置换和不等价分支拒绝。
[按原始成员匹配共享聚合](../../plans/a5_6_expression_sharing.md#按原始成员匹配共享聚合)已覆盖聚合输出换序并移除逐算子恢复逻辑。
[统计快照与搜索请求的布局校验](../a6/memo/output_layout.md#统计快照与搜索请求的布局校验)已统一搜索输入、CTE 和外层引用的校验。
[按槽位恢复组输出布局](../a6/memo/output_layout.md#按槽位恢复组输出布局)已覆盖表达式句柄、列生命周期及规则片段。
[过滤性质共享组输出布局](../a6/memo/output_layout.md#过滤性质共享组输出布局)已核对别名、缓存和修订变化。
[物理候选按需读取输入绑定](../a6/memo/memo_property_handle.md#物理候选按需读取输入绑定)已覆盖请求传递和聚合字符串计价。
[受限去重的候选和定价恢复](../a6/memo/memo_property_handle.md#受限去重的候选和定价恢复)已验证单步定价和统计快照变更。
[采样候选与选中输入树的分段恢复](../a6/memo/memo_property_handle.md#采样候选与选中输入树的分段恢复)已验证三种采样方法。
[分阶段扫描与普通过滤的定价恢复](../a6/memo/memo_property_handle.md#分阶段扫描与普通过滤的定价恢复)已验证多谓词分段搜索。
[集合运算按固定布局恢复定价](../a6/memo/memo_property_handle.md#集合运算按固定布局恢复定价)已覆盖两侧窗口和候选输入。
[相关 MARK 的分组与状态定价恢复](../a6/memo/memo_property_handle.md#相关-mark-的分组与状态定价恢复)已验证构建端替换。
[共享连接根的标量性质与分段预算](../../plans/a5_6_expression_sharing.md#共享连接根的标量性质与分段预算)已统一连接根和分支的求值屏障检查。
复制优化仅由新的热点证据启动。

### 4 共享输入模式与公共子计划竞争

[定长物化向量与有效位容量](../a6/cte/admission.md#定长向量和有效位的块容量)已核对，[跨块追加](../a6/cte/admission.md#按列向量跨块追加)已覆盖多列和宽批次。
[字符串描述符和外置数据](../a6/cte/admission.md#字符串描述符和外置数据)已纳入估算，覆盖[等长字符串的跨块分配](../a6/cte/admission.md#等长字符串的跨块分配)和[单条超块的独占分配](../a6/cte/admission.md#单条超块的独占分配)。
[多列混合长度的外置字符串](../a6/cte/admission.md#多列混合长度的外置字符串)已验证列换序与 LIMIT，[内联和外置混合](../a6/cte/admission.md#内联和外置字符串混合)已覆盖内联边界与跨块追加。
[普通和超块字符串混合](../a6/cte/admission.md#普通和超块字符串混合)按端点比例估计独占分配和普通块。
继续对齐 CTE 流式、缓冲、物化、重复执行和重扫的定价、准入与构造，[同一 Memo 内的重复聚合竞争](../../plans/a5_6_expression_sharing.md#同一-memo-内的重复聚合竞争)已覆盖二元 UNION ALL 同序输出、低内存回退和[同资源下的双向选择](../../plans/a5_6_expression_sharing.md#分组基数与共享选择)，[消费列重排](../../plans/a5_6_expression_sharing.md#按消费者恢复列序)已支持等宽双射，[消费列子集和重复列](../../plans/a5_6_expression_sharing.md#分组基数与共享选择)已支持纯列投影，已计入分批追加的初始化开销，已验证[跨层纯列消费](../../plans/a5_6_expression_sharing.md#跨层纯列消费)，[双侧完整读取实测](../../plans/a5_6_expression_sharing.md#双消费者完整读取的自适应执行)均物化，[提前停止与混合消费](../../plans/a5_6_expression_sharing.md#提前停止与混合消费)已核对生产行数，[交换读取与缓冲水位](../../plans/a5_6_expression_sharing.md#交换读取与缓冲水位)已核对整批读取和共享存储，[直接消费与混合读取](../../plans/a5_6_expression_sharing.md#直接消费与混合读取)已核对双直接和直接加缓冲。
[定长交换复制量](../../plans/a5_6_expression_sharing.md#定长交换复制量)已区分交换池与共享存储。
[可空字符串的交换与驻留采样](../../plans/a5_6_expression_sharing.md#可空字符串的交换与驻留采样)已核对 64 字节非内联值。
[等长可空字符串堆定价](../a6/cte/admission.md#等长可空字符串堆定价)已按非空比例估计普通块与独占块。
[直接聚合的共享输入定价](../a6/cte/admission.md#直接聚合的共享输入定价)已区分全直接与物化工作量。
[短前缀缓冲与混合交付定价](../a6/cte/admission.md#短前缀缓冲与混合交付定价)已核对单线程逻辑写入。
[长前缀与常量偏移的缓冲交付](../a6/cte/admission.md#长前缀与常量偏移的缓冲交付)已核对单线程标准批次。
[小批交叉连接的交付与候选保留](../a6/cte/admission.md#小批交叉连接的交付与候选保留)已验证。
[二元集合操作的共享聚合](../../plans/a5_6_expression_sharing.md#二元集合操作的共享聚合)已扩展到 EXCEPT ALL 和 INTERSECT ALL。
[多分支 UNION ALL 的共享聚合](../../plans/a5_6_expression_sharing.md#多分支-union-all-的共享聚合)已验证三支和五支。
[部分分支共享与组选择](../../plans/a5_6_expression_sharing.md#部分分支共享与组选择)已覆盖独立分支保留及稳定选择。
[共享聚合与非聚合独立分支](../../plans/a5_6_expression_sharing.md#共享聚合与非聚合独立分支)已验证常量、扫描和连接。
[共享聚合候选的行数排序](../../plans/a5_6_expression_sharing.md#共享聚合候选的行数排序)已覆盖大小表竞争及统计缺失。
[嵌套 CTE 的初始计划与排序回推](../a6/cte/admission.md#嵌套-cte-的初始计划与排序回推)已验证 16 层重复引用。
[连续延迟准入的嵌套种子](../a6/cte/admission.md#连续延迟准入的嵌套种子)已核对三档模型上限至 16 层。
[流式 LIMIT 与 UNION ALL 的交付批量](../a6/cte/admission.md#流式-limit-与-union-all-的交付批量)已核对单线程缓冲前缀。
[跨越首条生产流水线的长前缀](../a6/cte/admission.md#跨越首条生产流水线的长前缀)已验证两分支的单缓冲和混合读取。
[多分支流水线的交付成本](../a6/cte/admission.md#多分支流水线的交付成本)已核对三分支混合批量和四分支后续边界。
[首批偏移与缓冲前缀](../a6/cte/admission.md#首批偏移与缓冲前缀)已核对四种单线程计划。
[紧凑共享与独立聚合分支](../../plans/a5_6_expression_sharing.md#紧凑共享与独立聚合分支)已验证不同布局分支混排后的候选和执行。
[共享聚合的分支过滤](../../plans/a5_6_expression_sharing.md#共享聚合的分支过滤)已覆盖不同 HAVING、换序投影后的过滤和单侧过滤。
[按生产者位置识别聚合共享布局](../../plans/a5_6_expression_sharing.md#按生产者位置识别聚合共享布局)已核对等宽和仅输出键的分支。
[同一集合下的多组共享](../../plans/a5_6_expression_sharing.md#同一集合下的多组共享)已验证三组生产者与独立分支。
[共享组合的跨布局排序](../../plans/a5_6_expression_sharing.md#共享组合的跨布局排序)已核对节省量、同分和延迟发布。
[嵌套共享的 Memo 容量和深度](../../plans/a5_6_expression_sharing.md#嵌套共享的-memo-容量和深度)已覆盖三层共享、外层投影及消费端过滤。
[共享候选发布前的容量变化](../../plans/a5_6_expression_sharing.md#共享候选发布前的容量变化)已验证直接提交与中断恢复。
[共享候选生成后新增祖先](../../plans/a5_6_expression_sharing.md#共享候选生成后新增祖先)已核对深度边界。
[嵌套交叉连接的流式批次和右侧物化](../a6/cte/admission.md#嵌套交叉连接的流式批次和右侧物化)已验证单线程交付与阶段恢复。
[同一流水线内的不等宽批次](../a6/cte/admission.md#同一流水线内的不等宽批次)已核对窗口边界和剪枝。
[小批缓存与流式提前停止](../a6/cte/admission.md#小批缓存与流式提前停止)已核对单线程定长交叉连接。
[交叉连接输出的缓存类型检查](../a6/cte/admission.md#交叉连接输出的缓存类型检查)已验证投影前的嵌套列。
[交叉连接的短尾批与提前停止范围](../a6/cte/admission.md#交叉连接的短尾批与提前停止范围)已核对物化边界和独立分支。
[并发缓冲与依赖读者](../a6/cte/admission.md#并发缓冲与依赖读者)已核对双线程多路交付、交叉连接依赖及两种溢写路径。
[单读者并发预读](../a6/cte/admission.md#单读者并发预读)已区分已发布批次、待排序批次与读者持有的向量。
[嵌套交叉连接的读者依赖](../a6/cte/admission.md#嵌套交叉连接的读者依赖)已核对工作表与共享存储同时驻留。
[交叉连接构建端的列存储块](../a6/cte/admission.md#交叉连接构建端的列存储块)已核对构建块与 CTE 条件内存的分工。
[共享聚合上方的计算投影](../../plans/a5_6_expression_sharing.md#共享聚合上方的计算投影)已覆盖分支各自计算、换序与外层过滤。
[保留独立的嵌套集合分支](../../plans/a5_6_expression_sharing.md#保留独立的嵌套集合分支)已验证外层聚合共享与内层 EXCEPT ALL 共存。
[共享多层分组聚合](../../plans/a5_6_expression_sharing.md#共享多层分组聚合)已覆盖内层分组、输出换序及顺序敏感反例。
[嵌套集合的局部共享位置](../../plans/a5_6_expression_sharing.md#嵌套集合的局部共享位置)已核对内外四个生产者同时胜出。
[沿集合子边跨层共享聚合](../../plans/a5_6_expression_sharing.md#沿集合子边跨层共享聚合)已覆盖二元根下的嵌套 ALL 路径。
[多输入集合的共同祖先与候选排名](../../plans/a5_6_expression_sharing.md#多输入集合的共同祖先与候选排名)已覆盖局部重复组与跨层重复组并存。
[继续共享已改写集合中的剩余聚合](../../plans/a5_6_expression_sharing.md#继续共享已改写集合中的剩余聚合)已验证二路和三路集合中的三组连续共享。
[集合之间的投影与列绑定](../../plans/a5_6_expression_sharing.md#集合之间的投影与列绑定)已覆盖换序、计算与安全屏障。
[交叉连接构建端的整批和短尾批](../a6/cte/admission.md#交叉连接构建端的整批和短尾批)已验证缓冲窗口边界。
[重复短探测批的缓冲窗口](../a6/cte/admission.md#重复短探测批的缓冲窗口)已核对周期内切片和跨周期前缀。
[上层交叉连接的周期输入](../a6/cte/admission.md#上层交叉连接的周期输入)已覆盖单批构建端与首尾切片。
[嵌套生产者的读者归属与缓冲池](../a6/cte/admission.md#嵌套生产者的读者归属与缓冲池)已核对双层依赖和前缀隔离。
[保留嵌套集合运算上方的过滤](../a6/cte/admission.md#保留嵌套集合运算上方的过滤)已验证跨分支聚合共享。
[跨嵌套去重分组共享聚合](../a6/cte/admission.md#跨嵌套去重分组共享聚合)保留内层去重和外层重复行。
[保留集合上方的分组聚合](../a6/cte/admission.md#保留集合上方的分组聚合)覆盖 DISTINCT 参数及过滤。
[穿过连接定位集合输入](../a6/cte/admission.md#穿过连接定位集合输入)已验证列绑定和独立输入。
[在双侧集合输入的连接根发布共享候选](../a6/cte/admission.md#在双侧集合输入的连接根发布共享候选)已覆盖内连接和交叉连接。
[保留连接直接输入的投影绑定](../a6/cte/admission.md#保留连接直接输入的投影绑定)已验证两侧列序及混合输入。
[客户端选中连接共享聚合](../a6/cte/admission.md#客户端选中连接共享聚合)已验证预算和开关对照。
[连接两侧独立过滤与投影链](../a6/cte/admission.md#连接两侧独立过滤与投影链)已核对 HAVING 及客户端重放。
[外连接及半连接和反连接共享聚合](../a6/cte/admission.md#外连接及半连接和反连接共享聚合)已验证 NULL 和保留侧，[带过滤半连接和反连接的预算归因](../a6/cte/admission.md#带过滤半连接和反连接的预算归因)已定位到前沿扫描，[按可比较计划分组](../a6/cte/admission.md#按可比较计划分组)后两种剪枝模式均在原预算内完成。
[嵌套连接的直接聚合输入](../a6/cte/admission.md#嵌套连接的直接聚合输入)已验证固定执行，[按表达式校验共享资格](../a6/cte/admission.md#按表达式校验共享资格)后客户端选中共享计划。
[多批构建端叠加周期输入](../a6/cte/admission.md#多批构建端叠加周期输入)已覆盖等宽探测尾段。
[非相关 MARK 连接两侧共享聚合](../a6/cte/admission.md#非相关-mark-连接两侧共享聚合)已验证三值语义和客户端选优。
[多路 UNION ALL 的共享读者与保留内存](../a6/cte/admission.md#多路-union-all-的共享读者与保留内存)已对照三路和五路实际交付。
[比较连接两侧的缓冲读者与工作表](../a6/cte/admission.md#比较连接两侧的缓冲读者与工作表)已验证哈希及嵌套循环构建依赖。
[分组聚合直接交付与有序投影](../a6/cte/admission.md#分组聚合直接交付与有序投影)已核对混合读取和顺序求值。
[单读者全量缓冲与向量容量](../a6/cte/admission.md#单读者全量缓冲与向量容量)已核对全量过滤及字符串容量。
[区分独立构建输入与交换依赖](../a6/cte/admission.md#区分独立构建输入与交换依赖)已核对独立扫描和嵌套连接。
[独立交换的生产者链](../a6/cte/admission.md#独立交换的生产者链)已核对两层和三层独立输入。
[多列非相关 MARK 的共享候选](../a6/cte/admission.md#多列非相关-mark-的共享候选)已核对行比较与客户端选优。
[去重差集与交集两侧的聚合共享](../a6/cte/admission.md#去重差集与交集两侧的聚合共享)已验证连接路径及外层重复行。
[重复构建尾批的扫描方向](../a6/cte/admission.md#重复构建尾批的扫描方向)已核对等宽、两侧换向和上层切片。
待补其他小批来源、复杂依赖下的峰值及更一般的公共祖先。

### 6 完成算子族、规则和入口迁移

[常量 VALUES](../a5/family_audit.md#常量-values)及[含原生关系输入的动态 VALUES](../a5/family_audit.md#动态-values)已接入。
[主键查找与固定扫描入口](../a5/family_audit.md#主键查找与固定扫描入口)已核对，[三种扫描候选的成本排序与重放](../a5/family_audit.md#三种扫描候选的成本排序与重放)已通过受控对照，[RocksDB 同场验证](../a5/family_audit.md#rocksdb-同一主键过滤的三种扫描)通过，修复[主键查找保留输出](../a5/family_audit.md#主键查找的保留输出)。
规则 41 已覆盖二元 UNION ALL 下重复聚合。
[共享聚合按成员恢复查重](../../plans/a5_6_expression_sharing.md#共享聚合按成员恢复查重)已覆盖两种输出布局。
按活跃矩阵核对 Join、Aggregate、Order/TopN、SetOp、Window、Sample、TopKey、相关/CTE/递归、共享和扩展入口，逐项补齐规则 38、41 其余适用域。

### 3 同算子公共子表达式消除与定价

Projection、Aggregate 已接入共享候选，[Memo 直接登记](../a5/sharing/cse_planning_work.md)已减少临时组。
[排除无法成对的表达式](../a5/sharing/cse_planning_work.md#可见性检查排除无法成对的表达式)已减少计数工作。
[短串分段计时](../a5/sharing/cse_planning_work.md#短串落选候选的分段耗时)定位到统计推导和种子处理，[同一优化上下文复用种子的逻辑统计](../a5/sharing/cse_planning_work.md#同一优化上下文复用种子的逻辑统计)已通过定向检查。
[聚合候选复用输入列统计](../a5/sharing/cse_planning_work.md#聚合候选复用输入列统计)已降低必需工作量。
[外层共享后的内层求值域](../a5/sharing/cse_planning_work.md#外层共享后的内层求值域)已增加单层候选对照。
[代表投影复用组统计](../a5/sharing/cse_planning_work.md#代表投影复用组统计)已减少重复推导。
[聚合压缩和分区的根条件](../a5/sharing/cse_planning_work.md#聚合压缩和分区的根条件)已跳过不适用的规则，[无过滤来源的聚合绑定](../a5/sharing/cse_planning_work.md#无过滤来源的聚合绑定)已避免复制过滤片段。
[单行过滤绑定对照](../a5/sharing/cse_planning_work.md#单行过滤绑定对照)已消除仅由已有扫描条件触发的生成。
[物理候选只读表达式估计](../a5/sharing/cse_planning_work.md#物理候选只读表达式估计)已减少统计复制，[聚合准备耗时](../a5/sharing/cse_planning_work.md#代表输入与选中输入的聚合准备耗时)占增量约 13%–14%，[阶段切换追踪](../a5/sharing/cse_planning_work.md#阶段切换时的聚合种子)发现旧版本重复生成种子，已[推迟到刷新根组](../a5/sharing/cse_planning_work.md#后续阶段在刷新根组时生成种子)。
[客户端复测](../a5/sharing/cse_client_measurement.md#推迟后续阶段种子后的客户端复测)六组两轮均低于规划预警线，[单行投影的内存选择边界](../../plans/a5_6_expression_sharing.md#单行投影的内存选择边界)已覆盖两种剪枝模式，[分析与生成共用输入列索引](../a5/sharing/cse_planning_work.md#分析与生成共用输入列索引)已减少一次建表。
[索引复用后复测](../a5/sharing/cse_client_measurement.md#输入列索引复用后的客户端复测)中 Unicode 第二轮触发规划预警，[物理规划分段](../a5/sharing/cse_planning_work.md#索引复用后的物理规划分段)指向短串的候选准备与单行过滤的统计派生及过滤生成。
[组快照复测](../a5/sharing/cse_client_measurement.md#代表输入复用组快照后的客户端复测)两轮未重现预警，短查询相对开销仍高。
[投影种子复用](../a5/sharing/cse_planning_work.md#同一请求复用投影种子的准备结果)已减少正式准备工作，[普通模板与数据源请求](../a5/sharing/cse_planning_work.md#区分普通模板和数据源请求)已分开处理，[两轮复测](../a5/sharing/cse_client_measurement.md#投影种子复用后的客户端复测)仍有短查询相对开销。
[槽位映射合并后的复测](../a5/sharing/cse_client_measurement.md#槽位映射合并后的客户端复测)仍有短串和单行过滤规划开销，长串聚合收益变化集中在计算投影。
[共享规则根条件](../a5/sharing/cse_planning_work.md#共享规则绑定前的根条件)已减少无效绑定。
[根条件后的客户端复测](../a5/sharing/cse_client_measurement.md#共享规则根条件后的客户端复测)将短查询增量定位到物理规划，[候选构建分段](../a5/sharing/cse_planning_work.md#根条件后的候选构建分段)显示短串增量集中于统计估计，过滤还涉及下推重访。
[非代表成员的基线推导](../a5/sharing/cse_planning_work.md#非代表成员的基线推导)已按输入身份区分重复估计和输入变化。
[绑定常量的表示差异](../../plans/a5_6_expression_sharing.md#绑定常量的表示差异)已修复有符号零和嵌套区间误共享。
[聚合过滤槽](../../plans/a5_6_expression_sharing.md#聚合过滤槽的表达式身份)与 CSE 统一判等。
[完整聚合](../../plans/a5_6_expression_sharing.md#完整聚合的嵌套排序规则)检查参数、过滤和排序键中的嵌套排序规则。
[窗口分区、排序与求值槽](../../plans/a5_6_expression_sharing.md#窗口分区排序与求值槽)已统一判等。
已验证动态 ROWS 帧和参数内排序。
[RANGE 边界与易变排序键](../../plans/a5_6_expression_sharing.md#range-边界与易变排序键)已分离独立偏移量并保留端点转换。
[表达式屏障中的子树](../../plans/a5_6_expression_sharing.md#表达式屏障中的子树)已阻止跨屏障提取并保留外部共享。
[投影分支中的整批引用](../../plans/a5_6_expression_sharing.md#投影分支中的整批引用)已区分 COALESCE 首参数及后续切片。
[投影与条件筛选的布尔求值域](../../plans/a5_6_expression_sharing.md#投影与条件筛选的布尔求值域)已覆盖 AND、OR 投影及 WHEN 条件。
[嵌套布尔投影的求值与选择](../../plans/a5_6_expression_sharing.md#嵌套布尔投影的求值与选择)已覆盖单层和八层探针的剪枝对照。
[内联 FILTER](../../plans/a5_6_expression_sharing.md#无分组聚合的内联过滤条件)已排除仅靠 AND、OR 首项位置建立的共享候选。
[聚合快照复用后的客户端复测](../a5/sharing/cse_client_measurement.md#聚合快照复用后的客户端复测)两轮确认长串聚合与 Unicode 留出收益。
[首个 WHEN 的整批布尔求值](../../plans/a5_6_expression_sharing.md#首个-when-的整批布尔求值)已核对 NOT 和两种 NULL 检查。
[常量 NULL 向量](../../plans/a5_6_expression_sharing.md#常量-null-向量与函数参数短路)已覆盖原生 CSE 与 CBO 的参数短路。
[原生与 Memo 的条件求值](../../plans/a5_6_expression_sharing.md#原生与-memo-的条件求值)已核对 WHEN、FILTER 和投影的初始求值及第 26 批自适应换序。
[定长投影的中间向量](../../plans/a5_6_expression_sharing.md#定长投影的中间向量)已核对三层 sign 的独立和共享缓冲区。
[嵌套大小写转换](../../plans/a5_6_expression_sharing.md#嵌套大小写转换的字符串堆)已核对直接列输入及[连续转换](../../plans/a5_6_expression_sharing.md#连续大小写转换的输入宽度)的扫描、向量和字符串堆。
[聚合参数与过滤器](../../plans/a5_6_expression_sharing.md#聚合参数与过滤器的连续转换)已核对连续扫描及共享扣减。
[窗口阶段](../../plans/a5_6_expression_sharing.md#窗口阶段的连续转换)已核对连续转换的槽位计费及中断恢复。
[跨投影统计](../../plans/a5_6_expression_sharing.md#跨投影的大小写转换统计)已验证 ASCII 长度和 Unicode 上界。
[长度向量与共享字符串](../../plans/a5_6_expression_sharing.md#长度向量与共享字符串同时驻留)已核对相邻投影单线程及双线程驻留和受限重试。
[条件投影](../../plans/a5_6_expression_sharing.md#条件投影的结果向量)已核对 CASE 和 COALESCE 输出向量及字符串堆引用。
[纯引用投影](../../plans/a5_6_expression_sharing.md#纯引用投影的字典生命周期)已验证字典复用、替换及重置释放。
[跨流水线的条件内存](../../plans/a5_6_expression_sharing.md#跨流水线的条件内存)已区分投影峰值、输出存活量与持久分量。
[六类阻塞算子](../../plans/a5_6_expression_sharing.md#阻塞算子的执行与取消)已核对单线程、双线程、中断释放及固定树重试。
[单线程外排](../../plans/a5_6_expression_sharing.md#单线程外排的投影缓冲区)已核对实际磁盘占用及投影释放。
[分组聚合复用过滤槽](../../plans/a5_6_expression_sharing.md#分组聚合复用过滤槽)已覆盖普通与 DISTINCT 输入。
[聚合参数按物理槽识别重复计算](../../plans/a5_6_expression_sharing.md#聚合参数按物理槽识别重复计算)已核对同一聚合及不同聚合间的复用。
[按排序聚合的实际投影复用输入](../../plans/a5_6_expression_sharing.md#按排序聚合的实际投影复用输入)已覆盖参数兼作排序键和独立排序键。
[公共表达式分析与共享位置的单步恢复](../../plans/a5_6_expression_sharing.md#公共表达式分析与共享位置的单步恢复)已核对条件求值与多候选。
[E1–E3 同域清单已关闭](../../plans/a5_6_expression_sharing.md#聚合输入的整批计价)，含求值域、临时列和固定候选定价。
跨算子扩展归 #7，产品复验归 #9。
短查询归因已结束。

### 5 聚合与标量工作量、等价规范化

[同一绑定复用输入统计](../a5/aggregate/count_statistics_bounds.md#同一绑定的聚合输入统计)已验证。
[受限 DISTINCT 分组键定价](../a5/aggregate/limited_distinct.md#阈值处的分组键投影定价)已统一直接键的批次成本，原 DISTINCT 23 份普通 SQL 文件通过。
[按选中输入批量计算聚合工作](../a5/aggregate/limited_distinct.md#按选中输入批量计算聚合工作)已覆盖小批直接键和受限停止估算。
[切片输入的聚合批数](../a5/aggregate/limited_distinct.md#切片输入的聚合批数)已核对首批停止和完整读取。
[E5 限定域已关闭](../../plans/a5_6_expression_sharing.md#公共因子和等值传递)。
[聚合工作量及 AVG 原门](../a5/aggregate/avg_sum_cost_audit.md#聚合工作量及原门复核)保留实测误选和产品验收要求。

### 7 按实测深化共享

分别评估算子内临时槽、跨算子计算位置、标量 Memo。
每项提交实现与验收或同口径证伪记录，未决继续开放。

### 8 候选覆盖和剪枝证明

[剪枝前沿的成本下界检查](../a6/search/q16_physical_work_attribution.md#剪枝前沿的成本下界检查)已加入。
[三表链中断恢复](../a6/search/late_binding_barrier_resume.md#已有前序方案时的-join-中断恢复)覆盖两阶段和三阶段，16 种组合均通过两次固定计划执行，恢复 Join 的八组与无剪枝对照成本一致。
[三种扫描候选的成本排序与重放](../a5/family_audit.md#三种扫描候选的成本排序与重放)覆盖六种排序和两组能力与代价对照，剪枝开关两侧的胜者与成本一致。
[真实主键过滤](../a5/family_audit.md#rocksdb-同一主键过滤的三种扫描)覆盖命中、缺失与空值。
穷举对照子顺序、统计对、阶段、属性、归并与剪枝。
[原 Q16 两种剪枝模式和 DISTINCT 整份文件已通过](../a6/search/q16_physical_work_attribution.md#复用子组的列校验与输出收集)。
保留 300000 回归门，[物化 CTE](../a5/aggregate/avg_sum_cost_audit.md#物化-cte-的聚合输入非空性)已生成共享计数候选，[第 133 行的父前沿支配条件已核实](../a5/aggregate/avg_sum_cost_audit.md#投影中的批量引用与共享计数前沿)，[整数 AVG 共享终结精度已修复](../a5/aggregate/avg_sum_cost_audit.md#整数-avg-共享终结精度)，[固定宽度 DECIMAL 的舍入和溢出已修复](../a5/aggregate/avg_sum_cost_audit.md#固定宽度-decimal-的终结精度和溢出)，[固定计划平衡重放](../a5/aggregate/avg_sum_cost_audit.md#avg-固定计划平衡重放)发现大表共享 SUM 漏选，[定长投影结果已计入条件内存](../a5/aggregate/avg_sum_cost_audit.md#定长投影结果的条件内存)，[完美哈希更新与投影启动已分开计价](../a5/aggregate/avg_sum_cost_audit.md#完美哈希的有效性更新和投影启动)，继续校准并发与多状态成本，[逐条复验](../a5/aggregate/avg_sum_cost_audit.md#avg-文件逐条复验)的 12 条结果均正确，开发 CBO 仍有 12 条计划形状差异，[标量 AVG 固定回放](../a5/aggregate/avg_sum_cost_audit.md#单个标量-avg-的固定计划回放)支持保留原生路径，[无分组终结投影启动](../a5/aggregate/avg_sum_cost_audit.md#无分组整数-avg-的终结投影启动成本)已修正 128 行误选，[Join 枚举复用扫描组](../a6/search/late_binding_barrier_resume.md#join-枚举复用扫描组)已将链式穷举扩至五表。
[相同峰值的候选](../../plans/a5_6_expression_sharing.md#相同峰值的候选保留)已覆盖不同存活量和父预算反例。
[已选孩子的成本下界与生产者重优化](../a6/search/late_binding_barrier_resume.md#已选孩子的成本下界与生产者重优化)已核对五组连接查询和 CTE 反例。
随变更核对候选集合、胜者和安全剪枝依据。
回调与指针写入成本仅在影响决策的实测证据出现后校准。

### 9 产品、成本与资源验收

保留 wide_aggregate 的 CSE 规划预警，下一次产品验收按原门限复核。
验证 CBO、默认和配置路径、并行、取消、重绑定、错误恢复、峰值、spill、偏斜及 LIMITED_DISTINCT 停止位置。

### 10 独立提交树构建与整体审查

核对覆盖矩阵、旧代码退出、审查发现和最终远端。

### 11 来源、许可、平台和依赖

核对来源、声明、C++17、依赖闭包及目标平台。
默认切换另行决定。

## 已有切片证据与未决边界

以下各切片的预算结果对应当时的实现。Q16 原 300000 额度的两种剪枝模式均已通过，见[当前回归](../a6/search/q16_physical_work_attribution.md#sample-与-limited-distinct-的选中统计)。

[晚到绑定跨无关 Memo 修订继续收尾](../a6/search/late_binding_barrier_resume.md)在当前 Group Job 保留经验证的待处理成员和孩子闭包。局部交错的根任务执行 5→3。后续待派发窗口 4→3，同组并发请求的在途任务数 2→1。固定预算对照仍未通过，保留完整闭包与原预算门。

[初始表达式探索复用已完成的孩子闭包](../a6/search/expression_child_barrier.md)在所属组新增成员时保留已经验证的孩子闭包，初始表达式任务执行 4→3。

[ROW_NUMBER 扫描候选只构造一次](../a6/scan_filter/row_number_single_capture.md)移除了插入阶段的重做，并拒绝同类型列的错误置换。146 项定向及相邻检查通过。

[TopKey 候选只执行一次原生改写](../a6/scan_filter/top_key_single_capture.md)移除第二份片段、改写和候选捕获。聚合参数绑定数据复制 4→2，141 项定向及相邻检查通过，Q16 原预算门仍开放。

[从 Memo 读取物理候选的列坐标](../a6/memo/memo_slot_mapping.md)已验证恒等坐标无需构造数组，实际换序继续读取归并路径。完整 Q16 减少 8255 个可选生成工作单位，九项对照一致，原预算门仍开放。

[从选中孩子读取函数列统计](../a6/scan_filter/selected_function_columns.md)已在函数元数据准备和完美哈希范围判定中读取选定孩子的冻结列统计。完整 Q16 减少 5418 个可选生成工作单位和 17245 个必需工作单位，九项对照一致。

[聚合 FILTER 的状态更新与 DISTINCT 重放估价](../a6/aggregate/aggregate_filter_work.md)已按所选输入统计分离谓词求值、通过行更新和去重重放，8 项定向及相邻检查通过。

[普通哈希主表的键工作](../a6/aggregate/hash_grouping_key_work.md)按各分组集合的原始行和 DISTINCT 回灌行分别计价，并与执行共用普通 sink 的跳过判定。18 项定向及相邻检查通过，原计划门仍开放。

[周期键的采样偏差修复](../a6/aggregate/distinct_sample_phases.md)让分层采样位置随追加行变化，降低普通哈希聚合上游组数低估，5 项定向及相邻检查通过。局部状态量、归并扫描和重复状态的 combine 计价仍待校准。

[普通哈希聚合按 grouping set 估算容量](../a6/aggregate/hash_grouping_sets_memory.md)复用所选计划对各 set 的冻结组数，避免每张表重复使用全算子的总组数。17 项定向及相邻检查通过。组数估计已接入源键可空性，覆盖实际含 NULL、重复和空集合，17 项定向及相邻检查通过。

[统计来源登记前置修复](../a6/statistics/statistics_registration.md)已分离CTE登记与派生缓存，并保证登记失败后持续拒绝；其余统计生命周期根因与第1–6项继续开放。

[统计生命周期切片](../a6/statistics/statistics_lifetime.md)进一步接通组依赖失效、回滚实例身份和固定选择的实际来源证明；47项定向通过。该切片尚未处理来源登记全Memo扫描，后续见下方来源索引切片；完整第1–6项仍开放。

[CostContext复用身份切片](../a6/statistics/reused_statistics_identity.md)已拒绝12组错配帧，并保留合法重复复用；48项定向通过，完整CBO765通过/1个原Q16失败，完整第1–6项仍开放。

[物理候选按请求槽位校验](../a6/memo/native_request_output_slots.md)借用 Memo 输出布局，保留类型、collation 及完整候选输出。69 项定向及相邻检查通过。

[完美哈希聚合复用已传播的分组键范围](../a6/aggregate/aggregate_dense_range_reuse.md)消除了稳定直接键的重复统计读取。Q16 完整搜索可选工作 366651→361453，九项对照一致。

[聚合和 Window 按 Memo 列依赖准备函数统计](../a6/statistics/local_stat_columns.md)复用子统计请求的读取槽。Q16 完整搜索可选工作 361453→361090，九项对照一致。

[当前 Q16 物理候选工作归因](../a6/search/q16_physical_work_attribution.md)核实两种预算截断都已登记 728 个逻辑候选，物理准备和可选收尾解释约 5.2 万单位差额。优先减少这两处重复的布局读取及成本准备。

[当前Q16工作归因](../a6/search/q16_current_work.md)记录完整诊断533539工作及与前基线相同的打印候选/成本DAG；原300000门仍开放。回调外生成与上下文类工作占主要部分，继续第1/2项职责和流程改造，不以几个静态预检查代替。

[组级局部闭包证明](../a6/search/group_dependency_completion.md)已将探索完成依赖纳入Memo会话状态：无关变化保留局部EXPLORED，物理实现/优化请求仍失效，全局、动态与限额路径保守重试。定向73通过，最终完整CBO767通过/1个原Q16失败；Q16诊断536055工作，比前基线增加2516，打印图与成本DAG保持，无Q16提速声明。首轮SYSTEM SAMPLE固定种子比较曾失败、隔离及最终轮通过，其不稳定性继续跟踪。完整第1–6项保持开放。

[Memo表达式句柄与原生性质读取](../a6/memo/memo_property_handle.md)已替代保证谓词/hint/蕴含检查的只读树往返，冷读取无关函数状态复制1→0；原生树和Memo共享同一谓词推导算法。性质14项、原生37项通过，完整CBO768通过/1个原Q16失败；完整诊断535805工作，比前纪元减少250，打印图及成本DAG保持。其他规则/函数/成本准备的完整接口迁移及第1–6项继续开放。

[Q16细分归因](../a6/search/work_scope_attribution.md)已用scope及成功计数调用点核对：工作总量535805及九项打印对照保持，应用键60451 CONTEXT、统计键45728 CONTEXT、候选准备55063 GENERATE和最终化55314 GENERATE均有边界证据。准备中槽映射19004、输出列组装9932，据此推进下述组输出布局读取；调用次数不作为重复最终化的证明。完整第1–6项继续开放。

[组输出布局统一读取](../a6/memo/output_layout.md)已提供借用当前代表类型及原始绑定的Memo接口，原生准备与性质句柄共同消费，真实别名映射及结果复制仍计费。宽输出读取实际RED128→不超过64；20项定向、37项原生相邻通过。完整CBO769通过/2失败/0跳过：原Q16门及历史SYSTEM SAMPLE不一致；SAMPLE单项通过，关闭CBO的原生公共API控制20对中也有1对不一致，具体竞态仍开放。Q16完整诊断524976，比535805减少10829生成工作，九项打印图/成本对照保持。完整第1–6项继续开放。

[归并代表、历史规范化与坐标事实](../a6/search/binding_history.md)已实现：退役表达式保留代表链，成功绑定历史在完整规范化后整体替换；Memo维护父槽映射事实，供历史、借用布局及去重共用。真实RED为重复生成3→2及64列268 CONTEXT超过64上限；多级链、归并失败恢复、停止重试和新孩子控制通过。73项相邻通过，完整CBO772通过/1个原Q16失败。Q16完整诊断542005，九项打印图/成本对照保持，但比前纪元524976增加17029，不宣称提速；原预算两种剪枝及DISTINCT/AVG门继续开放。非恒等/opaque别名、阶段与完整闭包，应用/统计键及来源扫描的生命周期职责继续待办，完整第1–6项未关闭。

[应用依赖生命周期](../a6/search/application_lifetime.md)已区分本组成员与传递性质版本，保留无关变化下的应用签名，完成记录及生成历史补齐回滚实例身份。76项定向/相邻通过，完整CBO775通过/1个原Q16失败/0跳过。Q16完整诊断542005→536947、九项打印图/成本对照保持；原300000预算两种剪枝均仍耗尽，统计键、来源扫描、完整探索闭包与第1–6项继续开放。

[来源登记所有权与回滚发布](../a6/scan_filter/source_registry.md)已接入Memo实际来源索引，普通表达式变化不再触发全Memo登记扫描；补齐归并恢复的逻辑epoch通知与原生表查找回调后的发布检查。4项新控制、93项相邻通过，冻结780项分批结果779通过/1个原Q16失败/0跳过。原可选工作536947及原预算失败保持；受控旧登记方法的必需工作341808→329556。首次热中止中的TopKey取消间歇失败仍保留，孤立及分批通过不关闭该问题；统计键、完整接口和第1–6项继续开放。

[规则查询级统计服务](../a6/statistics/rule_statistics_service.md)已接通规则、生产物理候选与搜索共用的统计实例，移除压缩/分区/CTE键每绑定临时服务；历史命中前验证作用域，保留固定孩子统计与组统计隔离。4项新控制、111项相邻通过；冻结784项分批为783通过/1个原Q16失败/0跳过。Q16九项打印图/成本对照保持，必需工作329556→297563；原可选工作536947及300000门失败不变。统计键图遍历、原生准备往返、完整接口及第1–6项继续开放。

[范围分区只读Memo输入](../a6/scan_filter/partition_read_handle.md)已移除分区元数据准备中的绑定树复制，原生树与Memo表达式句柄共用范围算法，逐边转换选定孩子的别名列坐标。真实复制RED1→0，69项定向、原生快速4项/慢1项通过；冻结785项完整CBO为783通过/2失败/0跳过，保留原Q16预算及历史SYSTEM SAMPLE不一致。Q16九项打印图/成本对照、必需297563与可选536947工作保持；每绑定统计键、其余原生准备往返及完整第1–6项继续开放。

[统计历史的隐式来源实例](../a6/statistics/statistics_history_identity.md)已补齐：失败返回和异常回滚后，producer组/表达式数字ID复用但实例不同，旧历史不再跳过当前来源。真实RED仅观察7，修复后重读9；110项定向/相邻通过，冻结786项完整CBO为785通过/1个原Q16失败/0跳过。Q16九项打印图/成本对照保持，必需297563不变，可选536947→538765，上下文增加1818，不宣称提速；原预算、完整依赖生命周期及第1–6项继续开放。

[查询级统计依赖证明与类型化历史](../a6/statistics/statistics_dependency_handles.md)已完成切片验收：查询服务持有精确依赖证明，规则历史借用类型化引用，移除每绑定的规则层统计图序列化。真实RED为39项CONTEXT超过12上限；两个新增用例及112项相邻检查通过，完整788项为787通过/1个原Q16失败/0跳过。Q16九项图/成本对照保持，可选工作538765→498772（减少39993），必需297563→300207；原预算两种剪枝、DISTINCT431及AVG38仍失败。全局统计探索保护和完整依赖生命周期继续待办，不关闭第1/2项或完整第1–6项。

[统计探索完成的来源依赖](../a6/statistics/statistics_exploration_completion.md)已完成所列切片验证：完整规则应用提供统计来源证明，Memo会话持有辅助依赖并继承孩子/成员证明，复用前检查查询作用域及CTE实际定义所有者。两组真实RED分别为88项CONTEXT及查询结束未拒绝、存活producer下定义替换仍只读取7；最终新控制3项、相邻133项通过，791项完整CBO为789通过/原Q16与历史SYSTEM SAMPLE失败、0跳过。Q16九项图/成本保持，可选498772→492261、必需300207→308518，不宣称提速；原预算两种剪枝、DISTINCT431及AVG38仍失败。完整第1/2项及第1–6项继续开放。

[Memo回滚后的任务、状态与来源身份](../a6/memo/memo_revision_identity.md)已完成所列切片验证：Memo持有可随原子回滚恢复的当前状态revision，单调分配器不回退；任务、全局完成状态及请求共同消费该身份，统计快照继承实际CTE定义所有权。两种依赖模式10处实际RED已转绿，原失败归并保留请求合同不放宽；9项定向、135项相邻通过，完整792项为791通过/原预算失败、0跳过。九项图/成本对照及可选492261/必需308518保持，原预算两种剪枝、DISTINCT431与AVG38继续失败。其余生命周期与接口审计及完整第1–6项仍开放。

[物理配方回滚身份](../a6/memo/physical_revision_identity.md)已验证：实际seed配方在旧表达式退出且数字版本相同后仍被接受，两处RED转绿；配方共同登记/复用/读取、provider缓存及已有版本检查的读取/回调消费Memo revision。23目标构建、3项定向和116项相邻通过，完整793项为792通过/原Q16预算失败、0跳过；九项图/成本对照及可选492261/必需308518保持。原预算两剪枝、DISTINCT431/AVG38、包装器前置读取与完整第1–6项仍开放。

[回滚后排队的组任务](../a6/search/queued_group_rollback.md)已验证。组探索与组实现 Job 先核对原组身份，再解析当前归并关系。已删除与复用槽位的实际反例转绿，12 项定向和 85 项相邻检查通过，Q16 九项图与成本对照一致。表达式实例、完整探索生命周期及第 1–6 项仍开放。

[固定 CTE 模式与成本证据](../a6/cte/mode_evidence.md)实测直接转发、物化和混合三种固定根均承担同样的全量搬运及条件物化估计，直接转发连续三次工作表为零行。已明确候选、定价、准入与 Pipeline 构造共享模式合同的实施边界，第 3 项及其留出与峰值验证继续开放。

[CTE 固定物化合同](../a6/cte/fixed_policy.md)已接通严格内存请求中的明确物化选择。producer 与消费者上下文、定价、准入和构造共同消费模式；扫描统计保留原生行数上界。73 项定向、完整 795 项中 794 通过，唯一失败仍为原 Q16 预算门。自适应细分、重复执行、实际峰值、留出和原门继续开放。

[聚合参数及 FILTER 的投影工作](../a6/aggregate/aggregate_projection_work.md)已接通原生槽位共享规则。实际重复定价反例转绿，32 项定向及 4 份默认原生 SQL 通过。完整 796 项中 795 通过，唯一失败仍为原 Q16 预算门。状态更新、合并、终结工作与校准继续开放。

[无分组聚合的 FILTER 求值共享](../a6/aggregate/aggregate_inline_filter_work.md)已验证。普通内联 FILTER 按实际选择槽位计价，DISTINCT 筛选仍保留独立阶段。32 项定向、4 项原生 SQL 通过，完整 796 项中 795 通过，唯一失败仍为原 Q16 预算门。九项图对照一致，减少 154 项可选和 16 项必需工作，原门及状态工作与成本校准继续开放。

[无分组聚合的状态工作定价](../a6/aggregate/ungrouped_aggregate_state_work.md)已接通所选回调路径、普通和 DISTINCT 重放更新、指针写入、合并及终结。两条真实 COUNT 路径的成本差异已验证。33 项定向及 4 项原生 SQL 通过，完整 797 项中 796 通过，原 Q16 预算门仍失败。有分组状态工作、函数校准、留出和原门继续开放。

[有分组聚合的状态工作定价](../a6/aggregate/grouped_aggregate_state_work.md)已将 grouping set 的普通及 DISTINCT 更新、输出组终结和完美哈希的稠密状态工作接入共用模型。33 项相邻、5 项完美哈希及 4 项原生 SQL 通过。完整 CBO 为 797 通过、1 个原预算失败、0 跳过。诊断的根计划形状、最终选择与搜索工作量保持，已逐条解释成本变化。动态合并、启动阶段核算、校准、留出和原验收门继续开放。

[固定选择的投影输入布局](../a6/memo/selected_projection_layout.md)已移除仅用于定价的计划片段复制。归并别名、LIMIT 透传、列次序与类型继续参与原生投影省略判定。122 项定向及相邻检查通过，完整 CBO 为 798 通过、1 个原预算失败、0 跳过。九项诊断对照一致，可选工作减少 15872，必需工作减少 3306。原验收门和其余只读接口迁移继续开放。

[回滚后排队的表达式任务](../a6/search/queued_expression_identity.md)已按原始 Memo 成员身份校验探索、变换和实现任务。删除槽位抛异常与复用槽位误执行规则的反例均已通过。76 项定向及相邻检查通过，完整 CBO 为 798 通过、1 个原预算失败、0 跳过。九项诊断对照及搜索工作量一致。局部变换跨无关修订的重试、完整探索闭包和原验收门继续开放。

[跨 Memo 修订的局部变换任务](../a6/search/queued_transform_dependencies.md)已在源组性质和孩子探索状态仍有效时继续执行原任务。全局规则和孩子变化的对照仍由组任务重验。77 项定向及相邻检查通过，完整 CBO 为 799 通过、1 个原预算失败、0 跳过。九项诊断对照一致，可选工作增加 66，必需工作增加 5。组级闭包和原验收门继续开放。

[扫描列统计采集与冻结快照](../a6/statistics/shared_scan_statistics.md)让关系估计和 CBO 冻结元数据消费同次采集的原始列统计。47 项统计及相邻检查和 9 项带输入表函数检查通过，完整 CBO 为 801 通过、1 个原预算失败、0 跳过。九项诊断对照和工作量一致。只读扫描形状和原验收门继续开放。

[从冻结扫描布局派生统计](../a6/scan_filter/readonly_scan_shape.md)直接读取叶扫描的过滤和输出布局，回调继续使用独立的绑定数据。51 项 CBO 定向及相邻检查、147 项默认优化器关系统计与过滤检查通过，完整 CBO 为 802 通过、1 个原预算失败、0 跳过。九项诊断对照一致，必需工作减少 14，可选工作保持。完整原生统计接口和原验收门继续开放。

[从冻结布局派生结构唯一性](../a6/memo/readonly_unique_sets.md)移除了读取键证明所需的计划复制与空孩子节点，验证了投影映射、归并别名及裁列后的证据。32 项 CBO 定向及 116 项相邻检查通过，完整 CBO 为 803 通过、1 个原预算失败、0 跳过。九项诊断对照和搜索工作量保持。

[按需派生子组唯一键](../a6/memo/demand_unique_sets.md)由本地算子决定何时向 Memo 取子键。分组聚合的表目录读取由 1 次降至 0 次，投影保持一次并继续得到正确的键。完整 CBO 为 804 通过、1 个原预算失败、0 跳过，九项诊断对照及搜索工作量一致。其他原生性质和完整第 1–6 项继续推进。

[从 Memo 布局派生列裁剪](../a6/memo/column_lifetime_layouts.md)已消除无变化候选的计划复制，并验证宽布局的预算停止边界。该版本的完整 CBO 为 806 通过、1 个原预算失败、0 跳过，九项诊断对照一致，可选工作为 494294。

[从派生布局构造列裁剪候选](../a6/memo/column_lifetime_candidates.md)移除了变更候选的整段树复制与重新捕获。九项诊断对照一致，可选工作降至 473070，减少 21224。完整 CBO 为 807 通过、1 个原预算失败、0 跳过。原预算门和第 1–6 项整体验收仍开放。

[Group 探索收尾复用已完成成员](../a6/search/inflight_group_closure.md)验证了无关插入场景的孩子任务由 2 次减至 1 次，保留真实孩子变化和全局规则的重验。同步前完整 CBO 为 808 通过、1 个原预算失败、0 跳过。同步后 68 项定向通过，九项诊断对照和搜索工作量一致。

[Expression 探索跨无关修订收尾](../a6/search/inflight_expression_closure.md)由原 Expression 任务核对局部变换的完成证明并发布状态，避免 Group 再次调度同一个孩子。68 项定向检查通过，完整 CBO 为 808 通过、1 个原预算失败、0 跳过。九项诊断对照一致，可选工作增加 1 个上下文检查单位。

[Group 在成员探索排空后跨无关修订收尾](../a6/search/group_exploration_drain_completion.md)将无关插入场景的根 Group 任务从 3 次降为 2 次。87 项定向检查通过，Q16 九项完整搜索诊断对照一致；可选工作增加 13，原 300000 门在两种剪枝模式下仍失败。

[探索绑定历史按阶段隔离](../a6/search/stage_binding_history.md)让初始变换与晚到绑定都按实际阶段读写历史。95 项定向及相邻检查通过，Q16 九项诊断对照一致，原预算门仍开放。

[归并后的输入根算子类型](../a6/memo/opaque_region_root_type.md)使 `BINDING_REGION` 在实际类型变化时补齐绑定和候选，同类型仍复用。86 项定向及相邻检查通过，Q16 九项诊断对照一致，原预算门仍开放。

[Expression 在变换排队前复用已探索孩子](../a6/search/inflight_child_continuation.md)验证局部和全局父规则均可复用当前子组证明。69 项定向检查通过，完整 CBO 为 809 通过、1 个原预算失败、0 跳过。活跃候选与根计划一致，两处中间记录改用同一上下文中的同价候选。可选工作减少 677。

[全 Memo 探索恢复未完成的组调度](../a6/search/all_exploration_resume.md)补齐局部停止后尚未排队的组，晚到时复用仍有效的组证明。71 项定向检查通过，完整 CBO 为 811 通过、1 个原预算失败、0 跳过。根搜索的九项诊断对照与工作量一致。

[关系过滤改写读取冻结的比较基准](../a6/scan_filter/frozen_filter_observation.md)移除了绑定坐标保持时用于改写比对的额外表达式复制，保留列重排对照。82 项定向检查通过，完整 CBO 为 813 通过、1 个原预算失败、0 跳过。根搜索的九项诊断与工作计数一致。

[从冻结绑定判断过滤规则能否产生候选](../a6/scan_filter/filter_region_promise.md)让可判定无改写机会的绑定在复制原生片段之前结束。复杂扫描回调和不可见子组的谓词仍由原生改写消费。

[扫描改写直接比较冻结过滤谓词](../a6/scan_filter/frozen_scan_filter_observation.md)移除了构造片段后的第二份扫描过滤集合复制，并用固定扫描执行核对了谓词变化和文件信息变化两条候选路径。

[结构绑定键复用不透明子组依赖](../a6/search/binding_filter_dependencies.md)在构造绑定身份时收集过滤性质的叶子输入。两侧叶子的新增等价表达式均能使已收尾的规则重开。完整诊断减少 2392 个上下文工作单位，九项对照一致。

[统计依赖复用结构绑定遍历](../a6/search/binding_statistics_dependencies.md)从同一次绑定遍历收集统计依赖输入，保留原有的子组读取顺序和完成记录。完整诊断少 161 个上下文工作单位，九项对照一致。

[规则完成记录复用所属组版本](../a6/search/application_local_revision.md)让只读取当前逻辑子树的应用跳过无关 Memo 变动后的逐组校验。相关子组变化或归并仍按原读集比较，外部统计和显式过滤输入继续使用完整读集。

[原生过滤规则声明直接子组性质依赖](../a6/scan_filter/filter_child_properties.md)让过滤下推的规则应用和探索完成状态共用局部依赖。Q16 完整诊断减少 46953 个可选工作单位，两种原预算运行的逻辑部分已与完整诊断一致，物理搜索仍未完成。

[调度前复用已完成的子组探索](../a6/search/explored_child_admission.md)让父任务直接读取仍有效的孩子完成状态。完整诊断减少 8190 个可选工作单位，两种原预算运行已走完物理实现并进入表达式优化。

[冻结算子持有孩子统计列依赖](../a6/statistics/frozen_child_statistics_layout.md)让多个物理候选和优化请求共用标量读取及输出透传的列依赖。完整诊断减少 7092 个生成工作单位，九项对照一致；两种原预算运行均完成 48 个表达式优化任务。

[冻结算子共用标量性质分析](../a6/memo/frozen_scalar_properties.md)让孩子统计列、物理候选准备和 CTE 重排检查复用标量分析。完整诊断减少 5794 个生成工作单位，九项图和成本对照一致。

[片段复用冻结输出坐标](../a6/search/q16_physical_work_attribution.md#片段复用冻结输出坐标)使 Q16 两种完整诊断各减少 14834 个片段构造工作单位，计划与成本一致。原 300000 预算下分别建立 136 和 140 个优化上下文，完成门仍开放。完整诊断中开启剪枝多消耗 4245 个单位，剪枝计数为零。

[普通 CTE 请求中的自适应与固定物化候选](../a6/cte/policy_alternatives.md)已分别登记、定价并固定执行两种策略。57 项定向检查通过，完整 CBO 为 814 通过、1 个原预算失败、0 跳过。四种自适应运行形态的固定重放已覆盖缓冲路径，模式分价与实际峰值继续待验。

[外层 Pipeline 对自适应 CTE 模式的影响](../a6/cte/outer_pipeline.md)已用同一固定根重放直接转发、缓冲、直接转发。三次结果一致，工作表均为零行。该对照确定了自适应分价所需的外层消费能力输入。

[CTE 初始计划覆盖固定物化策略](../a6/cte/seed_policy.md)已验证普通请求可在零可选预算下得到支持批次索引的固定物化计划。46 项定向检查通过，完整 CBO 为 822 通过、1 个原 Q16 预算失败、0 跳过。

[分组哈希聚合的首批状态终结成本](../a6/aggregate/grouped_aggregate_startup.md)按原生输出向量拆分启动和总终结工作。58 项定向检查通过，完整 CBO 为 815 通过、1 个原预算失败、0 跳过。AVG 固定候选及原根搜索诊断对照一致。 串行普通哈希后来按第一个有输出的 grouping set 估算首批终结，固定候选和 14 项定向检查通过。

[普通哈希聚合的状态初始化成本](../a6/aggregate/hash_aggregate_initialize.md)按所选输出组估计基本初始化工作。实际执行的 grouping sets 回归覆盖四组状态，已验证启动及总 CPU 计价所用的初始化工作。多 driver、表周转、导入和分区合并仍待校验。

[普通哈希聚合的原生状态工作实测](../a6/aggregate/hash_aggregate_runtime_work.md)固定候选验证了串行、并行和强制导出的回调工作，并复现了周期键布局对基数采样的偏差。固定候选分别实测了原生与导入状态行的归并键查找及重复状态回调，确认了常规 row group 与向量级调度的差异。局部状态、导入和归并的生产计价仍待接入。

[所选分组键范围约束基数估计](../a6/aggregate/group_key_domain_cap.md)将原生键范围用于各 grouping set 的基数估计。固定聚簇输入从 4631 收紧到真实的 4096 组。提前停止的均匀输入估计及有序偏斜反例已测量，采样低估和偏斜校准继续开放。

前一Memo性质读取纪元见[Memo性质读取结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_memo_property_handle_v1/result.json)：完整CBO768通过/1个原Q16失败/0跳过，性质14项和原生37项通过。先前[固定统计复用身份结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_reused_statistics_identity_v1/result.json)保留其765/1及定向48项纪元；[统计生命周期结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_statistics_lifetime_v1/result.json)保留其47项及764/1纪元。原DISTINCT第431行、AVG第38行及失败后未执行语句继续开放。此前[组级逻辑性质结果](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_group_property_lifetime_v1/result.json)的独立14组串行失效模型、公共SQL默认/五配置保留原验证纪元，不改写为本次重跑；当前仍不属于全绿验收。

组级性质切片的[远程集成](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a6_group_property_lifetime_remote_integration_v1/result.json)无冲突：8项存储/测试源码变化未影响本切片输入及10个运行文件，六目标预演无构建工作，合并后5项定向通过；完整CBO与配置数字仍保留上述验证纪元。

前一局部函数统计切片的[远程存储并发集成](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/new_optimizer/acceptance/artifacts/alignment/a5_native_function_metadata_remote_integration_v1/result.json)无冲突：当时该切片输入及10个运行文件未变，六目标预演无构建工作，合并后5项定向通过；其完整CBO与配置数字保留对应纪元，不改写为当前切片重新执行。

既有条件内存排名修复已经恢复主样本共享收益，剩余留出与模式估价归 Task 8.3，见[CTE 准入](../a6/cte/admission.md)；AVG 已进入实际定价，剩余工作量描述与校准归 Task 8.4，见[AVG 审计](../a5/aggregate/avg_sum_cost_audit.md)。已修复事项不重新列为待定位问题。全族范围见[源码库存与缺口](../a5/family_audit.md)。
