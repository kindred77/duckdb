# S6 依赖与来源审计边界

2026-12-07 的 v13 审计针对融合采样线程成本修正后的 Linux/GCC C++17 构建，核对了 Ninja 依赖、编译参数、ELF 动态依赖和已登记的第三方许可。该子集没有发现新增的 GPORCA 运行时依赖。

编译依赖不证明完整链接闭包、逐文件来源和衍生声明，也不覆盖所有发布载体及编译器平台组合。复核时使用[依赖检查工具](../../../scripts/new_optimizer/acceptance/artifacts/s6/audit_cbo_dependencies.py)及同一构建的外部指纹记录。
