# Memo过滤判等复用

2026-12-16，P1共同规划成本局部门通过，专项整体继续。基于`2b7fe13f649`，沿用真实32768行只读pending Base的OR/点查/非PK条件聚合/128键IN/含NULL IN，与同字段同值Native PK表对照。没有改变存储模型、规则、搜索预算、候选、成本或默认优化器。

## 成本与方案

复用既有计时帮助类的累计模式，六个固定16B Counter由SelectPlan栈拥有，Memo只借用；关闭DEBUG不读时钟。映射kind 0–5为候选计划插入、组的合并、索引重建、哈希、输入重映射、判等。函数含退出/异常的累计墙钟相互嵌套，不相加冒充CPU。首编译因const访问计数器失败，修正为仅诊断数组mutable，失败run保留，没有放宽逻辑对象const。

IN首轮为：插入183次/63.211ms、合并31次/33.289ms、索引重建18次/32.467ms、哈希1527次/42.015ms、重映射2730次/27.315ms、判等1621次/18.518ms。重映射每次先复制算子及标量表达式；判等的原occurrence/来源/类型/子组检查全部保持。

叶节点借用原型未减少受测查询的复制：叶节点已由occurrence分支处理。该原型及专用判断已删除，保留candidate_image/formatted_image及15case原始反证，不作为收益或当前实现。

最终只复用过滤器判等读取。两侧都必须是单输入FILTER、原投影映射为空，且冻结的完整输入绑定等于当前canonical绑定，槽位个数等于绑定个数、每个槽位均为identity。原重映射会在此条件下把两侧空投影映射都展开为同长度identity；借用两侧原空映射比较的结果一致，所有标量绑定亦不变。随后仍执行完整OperatorParametersEqual和GetNormalizedOutputBindings；project_none、类型/完整collation、来源、occurrence和子组合同未删减。任何非identity、非空投影或其他算子沿原复制/重映射路径，不缓存值或归一化结果。

## 验证与结果

产物：`F:/db_test_data/storage_tuning_20261213/evidence/memo_publication_20261216a`，四套镜像（初始累计画像、未格式化/已格式化叶节点原型、最终identity过滤器）各自冻结。`analyze.py`/`summary.json`核验15case实际诊断的每种状态、各run输入/源/模块及外部只读数据。

| 受测查询 | 重映射原次数→新次数 | 其余Memo函数次数 | 搜索状态 |
| --- | --- | --- | --- |
| Rocks OR/IN | 2730→2456（少274次，约10.0%） | 相同 | work/group/expression/context相同 |
| Native OR/IN | 245→191（少54次，约22.0%） | 相同 | work/group/expression/context相同 |

独立before_full与green的四查询完整候选/成本/选择CSV逐字节相同，完整搜索均完成。identity生成后11项/7秒、0skip，覆盖Rocks谓词/冻结、完整搜索及Native预算、下推、CSE/AVG、固定关系、过滤区域、规则NULL/异常语义；已撤下叶原型的11项/15秒只保留其原版本证据。24项实际RBO/CBO SQL通过。

正常ABBA中位ms（五查询顺序OR/点查/非PK/IN/含NULL IN；各轮两次预热+八次正式，共640计时/1600行精确结果）：

| 承载/模式 | A1 | B1 | B2 | A2 |
| --- | --- | --- | --- | --- |
| Rocks CBO | 42/6/7/156/155 | 41/6/7/154.5/153 | 42/7/7/156.5/155.5 | 42/6/7/156.5/155 |
| Native CBO | 8/3/4/29/29 | 7.5/3/4/28.5/28 | 8/3/4/28/28 | 8/3/3/29/29 |
| Rocks RBO | 1/1/4/3/3 | 1/1/4/4/3 | 1/1/4/3/3 | 1/1/4/3/3 |
| Native RBO | 1/1/2/3/3 | 1/1/2/3/3 | 1/1/4/5/5 | 1/1/2/3/3 |

A为累计画像但未优化的diagnostic_image，B为identity_image。B2 Native RBO共同慢化及B2 Rocks CBO微小反向保留；接受实际少复制/重映射的工作量下降，不报稳定SQL或CPU提速，也不把DEBUG纳秒当正常性能。没有新增缓存或延长数据owner；原始表达式只在现有Memo快照生命周期内只读使用。

六目标重建分别记录memo_profile_build_01（const编译失败）、build_02（修正后）、memo_leaf_borrow_build_01、memo_leaf_borrow_format_build_01（仅续行缩进）、memo_filter_identity_build_01。最后一轮13步/82.731秒。所有测量顺序运行，未跑容量/600秒/全套或sanitizer；核心C++ OFF，Linux未测。

## 下一步

后续[Memo过滤哈希复用](Memo过滤哈希复用.md)已通过局部门：保留完整输入绑定证明及原投影索引验证，非空映射也可只读冻结谓词；Rocks OR/IN重映射2456→1977，完整搜索CSV仍逐字节相同。11项/0skip、24项实际SQL、独立诊断及正常ABBA冻结通过，控制反向保留。只是读取复用，不修改哈希组合、等价关系、候选或原设计；详细成绩及版本身份见独立记录。

集成：切片`7f4070243d5`后审查并合并远端`523eaae2f53`的CSE occurrence紧凑preorder链接更新，合并为`d52bb01b5e6`，无冲突。六目标实际9步/67.700秒，`integrated_green_01`11项/14秒、0skip，`integrated_cli_01`24项RBO/CBO实际SQL和`integrated_sql_01`五项CBO诊断均冻结通过。独立integrated_image保存源码/模块；最终完整搜索CSV仍与before_full逐字节相同，五项CBO的工作/图/上下文及六类Memo调用次数与identity_image一致，OR/IN仍2456次重映射。没有因模块更新重跑640正常计时/容量长窗，也没有将旧模块墙钟归到合并后。脚本核验35个CBO诊断窗口、五套镜像与外部只读数据通过。

Memo发布、哈希/判等及组重建仍有明显成本；本切片只减少部分过滤器复制，尚未对齐Native。继续按画像定位剩余重映射、哈希及重复原生pushdown，不改等价关系或删合法候选。P0公平性/容量、非PK条件聚合、其余P1/P2保持活跃。
