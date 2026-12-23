# NULL位图按字计数验收

2026-12-14。P1/T3当前格式内codec切片通过局部验收，整体P0/P1/P2继续active。见[检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/storage_tuning/NULL%E8%AE%A1%E6%95%B0%E6%A3%80%E6%9F%A5%E7%82%B9.json)、[实施方案](实施方案.md)。

最新主线窄投影画像supply_remaining_current_01通过：数值/文本ReadData28.111/54.280ms，认证10.517/22.671ms，解码4.410/10.053ms；版本Order初始化仅0.842/0.821ms。认证继续原生mbedtls SHA256，本片没有新增provider、改算法或省校验。

原DecodeColumnPageBuffer逐行读取一个validity bit累计NULL数；仓库PositionSetCodec已有std::popcount，Load<uint64_t>通过原生memcpy支持未对齐读取。候选先拒绝非零尾部padding，再对完整8字节word与余下byte做popcount，实际有效位数与row_count之差仍精确核对null_count。完整word始终在有效bitmap字节范围内，零行不读输入，bit数量不依赖机器端序；原反向NULL bitmap先规范化，损坏尾位在规范化前仍拒绝。标准库按平台选择实现，不新增自写密码学/位运算框架或强制CPU指令集。

NULL payload为零、字符串offset/NULL空payload、BOOL取值、编码/压缩/长度/预算等原校验全部保留。公开DecodeColumnPage仍在完整解码成功后替换输出；内部scratch契约不变。没有增加heap、cache、跨批状态或公共头，不改持久字节、过滤职责、Delta/delete bitmap、ordinal、快照、原子提交或资源配置。以2048行页为例，源码计数循环由2048次逐行bit探测变为32次完整word计数；这是算法工作量描述，不是allocator、硬件指令计数或固定CPU收益。

扩既有rocks_chunk测试：0/1/7/8/9/63/64/65/511/512/513/2049行，三种NULL分布，输入偏移0..7，validity/NULL两种bitmap约定，null_count有/无，错误count与非零padding均拒绝且原输出99不变。旧实现先通过，不伪造功能RED。候选完整加载链通过，31项定向相邻实际通过（21秒、0skip、冻结一致），覆盖Base/Delta类型与损坏、私有快照、保留输出、预付task/取消和预算。

## 窄投影平衡对照

同一test body、数据/配置及完整加载链；普通窗口不采画像。首A中段慢化，全部原生/预载控制与原始极值保留，未猜热/IO/锁原因或仅因慢标INVALID。补A1/B1/B2/A2，A2终态后逐SHA恢复完整B源码、测试、六模块和配置。

| 查询中位ms | A1 | B1 | B2 | A2 |
| --- | ---: | ---: | ---: | ---: |
| 数值Rocks | 60.590 | 51.904 | 42.466 | 43.279 |
| 数值Native | 9.736 | 10.497 | 8.962 | 9.104 |
| 数值预载 | 18.782 | 14.811 | 12.828 | 12.815 |
| 文本Rocks | 118.172 | 75.842 | 63.029 | 64.326 |
| 文本Native | 33.892 | 21.340 | 19.047 | 19.098 |
| 文本预载 | 14.029 | 8.566 | 8.131 | 7.970 |

B2/A2独立画像数值解码4.1105/4.4069ms、文本9.3473/9.8772ms；认证9.9826/9.9909和21.3517/21.4081ms，执行页/字节/结果不变。该相邻对控制接近，没有观察到可归因超噪声回退；但整个ABBA有过程漂移，不宣称稳定端到端加速，也不把前两run大差额归代码。原始样本、全部work字段、资源峰值和逐SHA在检查点。

## 当前五状态代表锚点

共享codec影响Base/Delta及维护，narrow clean不足验证全状态交互，因此复用既有八查询/五状态代表fixture补门。validity_count_five_states_01实际1项通过（98秒，外层99.926秒），545记录=500计时+45工作量；80份计划、值/含collation类型/旧快照及rewrite后读取、释放检查通过。实际计时状态为clean、sparse、dense、hot_deleted、rewritten；pending没有单列计时，不将准备阶段混入五状态时间。

F盘SATA HDD，热态、固定单前台线程、手工Base落地/关闭自动Base worker，Base压缩默认；不是生产默认并发/冷态/超RAM验收。整run采样working set峰值536.125MiB，包含两侧和准备，不是Rocks独占峰值；未触及8GiB sampled界限。

| 代表形状 | clean Rocks/Native ms | rewritten Rocks/Native ms |
| --- | ---: | ---: |
| 完整表达式聚合 | 89.612/24.881 | 93.393/26.271 |
| 非PK文本范围 | 76.570/7.332 | 78.173/8.017 |
| 低NDV分组 | 97.867/34.276 | 100.084/37.247 |
| DISTINCT/FILTER聚合 | 114.850/47.579 | 99.950/35.363 |

这是累计已接受优化及当前CBO版本的当前锚点，不将跨版本改善全归NULL计数，也不覆盖未接受BETWEEN/执行职责原型。全部八查询与五状态的样本和工作量在检查点，尚未逐产品关键路径对齐。下一优先处理认证/解码与供数剩余成本、T4非PK条件聚合及SQL变更扫描；P0持续拒绝/维护债务/多写者tablet与容量、P2和T7继续活跃，T6仍延期。

回退只需恢复原逐行NULL计数与尾位联合检查；两种格式及公开API不变。废弃循环已随本替代移除。原始run与源码/六模块/配置归档都留在F盘，不入库大产物。


切片提交b740f3b4486。合并远端8ba4c910cf3聚合键成本/共享sink判定后，完整加载链及22项存储/CBO/NULL边界/分组/统计SQL集成通过，0skip、冻结一致，六模块/配置单列归档；见检查点integration。原ABBA及五状态锚点保持独立切片身份，核心C++成本断言未启用/运行，不将集成门当作其验收。
