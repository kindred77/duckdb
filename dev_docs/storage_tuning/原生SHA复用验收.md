# 原生SHA256能力复用切片

2026-12-14，P1/T3历史接线切片；后续Windows默认成本进展见[默认SHA验收](默认SHA复用验收.md)。本页原成绩与默认Mbed边界属于该历史切片。完整证据与哈希见[检查点](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/storage_tuning/%E5%8E%9F%E7%94%9FSHA%E5%A4%8D%E7%94%A8%E6%A3%80%E6%9F%A5%E7%82%B9.json)，原始数据仍在F:/db_test_data/storage_tuning_20261213。整体关键路径对齐尚未完成。

## 实现与边界

Base原先直接调用MbedTlsWrapper，绕过宿主已有EncryptionUtil::Hash。现在从BufferManager所属实例的DBConfig取得已配置、声明支持SHA256的provider，并遵循debug_force_mbedtls_unsafe；未配置、不支持或强制Mbed时保持原实现。禁止调用可能自动安装/加载httpfs的GetEncryptionUtil。声明支持却调用失败时传播异常，不静默换实现。

writer/reader各持有一个原provider共享owner；writer既有控制预留覆盖指针，reader按sizeof实际计入原预算。元数据认证从同一实例取得能力。磁盘SHA256、32字节摘要、root/列目录/payload认证范围、文件字节、原模型、提交/UNKNOWN与资源权威均未改变。旧重复静态调用已替换，没有新增生产后端或默认设置。

系统CNG仅在Windows隐藏测试中通过现有动态库工具加载，用于验证能力与潜力；不成为产品依赖。每次独立hash状态，共享只读算法句柄；const输入按4KiB栈片复制、对象固定4KiB栈上限，总8KiB栈/调用，没有整页heap副本或线程状态池。310B是系统报告对象需求，不是OS总内存。生产provider内存仍属于宿主既有owner，本片没有新建缓存/资源权威。

## 验证与观测

- 真实RED为sha256_route_registered_red_02：已在实际实例注册支持SHA256的provider，旧Base调用仍为0。候选完整加载链真实重编base_file.cpp后，registered_green_02转GREEN。
- 相邻23项通过（已含该定向用例，不加总成24），另4项Base创建、恢复、迁移WAL与准入通过，均0skip、冻结一致。逐字同文件/跨实现读、支持与强制回退、payload/目录/root/recovery异常、旧输出保持、私有文件清理、共享元数据/所有权/预算边界覆盖。未运行全领域或sanitizer，核心C++测试未启用。
- kernel_02：空/abc独立金向量、边界长度及8偏移交叉核验、输入不变通过。72镜像窗口，每尺寸/后端6窗口、每窗16MiB。4K/16K/64K单次Mbed中位18.917/74.556/297.658微秒，实际含复制的系统方法13.271/52.288/208.209微秒；组件墙钟不能外推CPU/RSS或默认产品收益。

同配置正常查询ABBA如下，单位ms，数值和文本均扫描532480行；每run33记录、4计划、4份实际source观测。query0为数值，query1为文本。

| run | 数值Rocks/Native | 文本Rocks/Native | 完整投影认证诊断 |
| --- | --- | --- | --- |
| A1 | 41.938 / 9.044 | 62.624 / 18.048 | 31.311 |
| B1 | 39.484 / 9.033 | 56.893 / 20.025 | 22.231 |
| B2 | 48.342 / 10.873 | 68.586 / 22.166 | 22.205 |
| A2 | 41.911 / 9.021 | 66.770 / 18.762 | 31.305 |

A已有效注册provider但旧Base忽略它；B累计通过准备与测量调用15701次、103387596逻辑字节，含准备，不是单查询或物理IO。完整供数仍1040页/6807284B；数值/文本均520页（数值查询含两列），实际工作不省略。B2原生和preloaded控制一起慢化，B1文本独立诊断也有异常26.928ms，原始保留；接受共享能力接线与组件潜力，不报稳定固定SQL提速比例。无provider默认control数值42.403/9.083、文本64.579/18.648ms；数值/文本认证仍10.045/21.385ms。该run完整投影独立诊断56.698ms为孤立慢样本，不删除，也不凭它推断默认机制退化。

ABBA通过完整源码、测试、六模块和配置归档重放，重放期间不构建；最终逐SHA恢复候选。before_registered/after_registered_20261214a归档是有效A/B。此前错误夹具未把构造前config里的provider搬入实际实例，旧before_01不可作有效配置A；registered_red_01恢复源保留旧mtime，Ninja误沿用候选对象，归INVALID_SOURCE_BINARY，未从它启动性能。修正实际注册位置并触碰mtime、确认真实IO编译后重新取得上述证据。历史原始run全部保留，不救用无效结果。

## 继续推进

默认仍为原便携MbedTLS，默认SHA热点没有解决，不能宣称产品默认加速或与原生对齐。下一步在既有公共crypto实现内评估通用默认加速与跨平台保底，避免存储另建算法或简单替换默认factory影响原AES/扩展能力；补相应生命周期/并发和资源证据。T4范围职责仍待确认，T6仍延期，P0持续并发/更大容量与P2写入/维护继续活跃。


88b1be135d4独立提交后正常合并远端8039ee12b1d。完整加载链重建通过，sha256_route_merge_green_01实际17项通过/0skip/冻结一致，覆盖SHA路由、ANALYZE/源与规划事实、能力回放、行目标及5项聚合集合/统计SQL。集成源码/六模块/配置另存sha256_route_merged_modules_20261214a；原ABBA保持独立切片身份，不回填新CBO版本。
