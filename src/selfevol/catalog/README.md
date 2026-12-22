# catalog · 版本、快照与租约

从 [KernelCatalog](../../include/duckdb/selfevol/catalog/kernel_catalog.hpp) 和[版本实现](kernel_catalog.cpp)进入。[发布契约](../../include/duckdb/selfevol/catalog/publication.hpp)定义评估产物、资源限制、报告和复查窗口。

- Reserve 在锁内检查代次、过期、复用条件和活动槽位。预留期间读者只看到已发布版本。
- Publish 在同一把锁内复核代次、实例和版本号。成功时接管独立产物并递增代次。评估异常、超预算、拒绝或取消都由局部所有权释放预留。
- Capture 固定规划快照。Bind 校验所属实例、描述符身份和完整计算图。普通退役保留旧租约，隔离使旧租约拒绝执行。
- Review 按保留凭据和窗口序号拒绝过期反馈。保留凭据本身不延长机器码寿命。

显式维护 API 保持兼容，实际编排见 [maintenance](../maintenance/README.md)。[返回源码导航](../README.md)

目录仅持有 FilterExecutable 接口，重绑定保留原机器码，不调用编译工厂。显式回放窗口由维护层实现，目录仅保存其生命周期句柄。
