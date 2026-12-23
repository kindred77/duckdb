# SAMPLE 接入边界

## 设计选择与约束

直接在 CBO 复制采样 lowering 会使 SYSTEM 行数采样的 rate、LIMIT、order/batch-index 门发生分歧，故采用共享原生描述/固定构造。仅开放单一采样方法或旧规划器整树回退不满足完整族接入。此为既有架构下的实现选择，未声称用户另行选择了 API。

SampleOptions::Equals 对两个无 seed 配置提前返回 true，不能直接用它定义 Memo 语义身份；必须显式保留所有字段，并把采样视为独立求值。即使有显式 seed，也不跨不同输入出现次数合并。样本估计不是准确成员集合或最大行数证明，不凭它推过滤、唯一性或重排。候选复制和统计不得调用 RNG。

## 验证结论

融合的 SYSTEM 百分比采样由表扫描执行。固定种子会禁用预取，不能据此把扫描线程上限设为一。独立的有种子流式采样仍受串行约束。并行验证按实际生产的行核对计数与总和，不假定不同调度下样本成员一致。

重绑定及序列副作用见 [预编译回归](../../../test/sql/sample/prepared_rebind_side_effects.test)，事务本地行号精度见 [行数回归](../../../test/sql/sample/system_rows_transaction_precision.test)。这些验证不涵盖统计分布、内存峰值和溢写。
