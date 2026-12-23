# 连续只读输入与 LLVM 双入口实验

[专项入口](README.md) · [M0 对照](m0.md) · [432 条样本](https://github.com/kindred77/duckdb/blob/68e81607674c2a1fe4fcef6ab8322fc9731e4e45/dev_docs/self_evolution/m2_samples.csv)

## 范围与结论

以 3ae781a515a 加本次变更构建，Windows x64、MSVC 14.44 Release、Core Ultra 5 125H、单线程、LLVM 21.1.8。保留 debug_enable_cbo=false。实验直接使用 Catch 夹具构造的已绑定表达式和 DataChunk。JIT 只接入可选测试包，普通 SQL 还没有使用这些入口。

1. [Int32ColumnView](../../src/include/duckdb/selfevol/kernel/input/int32_column_view.hpp) 复用现有 FlatVector::GetData 的 const 重载。精确 INTEGER、Flat、长度一致、有效性掩码证明无 NULL、对齐且非空时借用。借用只覆盖同步调用，不跨批保存。其他表示返回空 optional，调用者可整批使用原生路径。未修改 Vector 公共接口。
2. [Lowering](../../src/selfevol/lowering/filter_lowering.cpp) 从绑定的 AND 提取 2 至 32 个有符号整数比较。上限是本次试验的代码规模保护。以规范内建比较核对绑定，支持重复列槽和非空常量，拒绝不支持的整个表达式。本轮测量时 FilterProgram 同时保存有序比较和槽绑定。后续已拆为 [Program 与 FilterBinding](seir.md)，本页数字仍对应拆分前的构建。
3. [编译器](../../src/selfevol/compiler/llvm/filter_compiler.cpp) 通过 LLVM C API 构建两个入口，验证模块、O2、再次验证、ORC LLJIT 链接和查找。短路版按项分支。全量版合并 i1 并对输出槽无条件写入，按布尔结果推进命中数。入口共享一个模块，输入借用、输出容量和命中数由 [TrySelect](../../src/include/duckdb/selfevol/compiler/compiled_filter.hpp) 检查。输出必须为独占且不与输入重叠的 SelectionVector。
4. [测试](../../test/selfevol/filter_baseline.cpp) 先验证原始指针相等、错误表示和长度拒绝，再比对完整行号。覆盖空批、短尾、重复列、常量、极值、NULL、Dictionary、Constant、输出容量不足。借用首轮 7,355 项断言，LLVM 轮 9,029 项断言，结果库均为 passed。

## 同进程计时

每种形态 128 个完整批加 17 行尾批，预热后正反交错八轮，每轮每种实现扫描八遍。单位为 ns/输入行中位数，含批次适配、入口与选择写入，不含编译和下游 Slice。列顺序均为短路 / 全量。全量版还改变了行号写入方式，未对汇编或硬件事件作因果归因。

| 行序 | 末两列值域 | 原生 | 复制后 C++ | 借用后 C++ | 借用后 LLVM |
|---|---:|---:|---:|---:|---:|
| 随机 | 2 | 10.50 | 21.60 / 12.94 | 12.51 / 3.90 | 14.39 / 3.47 |
| 分组 | 2 | 9.71 | 11.44 / 14.00 | 1.71 / 3.97 | 2.20 / 3.55 |
| 逆序 | 2 | 9.58 | 21.81 / 12.53 | 12.21 / 3.69 | 13.60 / 3.47 |
| 分布变化 | 2 | 9.75 | 17.06 / 12.95 | 7.03 / 4.07 | 8.55 / 3.52 |
| 随机 | 64 | 7.09 | 21.09 / 13.20 | 10.71 / 3.88 | 12.59 / 3.58 |
| 随机 | 1 | 10.14 | 20.91 / 13.19 | 10.98 / 3.87 | 12.37 / 3.63 |

借用减少六列合计 24 字节/行的暂存写入。分组数据的手写短路版比 LLVM 短路版快。随机与分组两种行序的 LLVM 胜者不同，测试依次显式调用各版本，未实现 M3 在线选型。

每组重新创建一个 LLJIT。双入口构建含两次查找，排除绑定分解与析构，六次分别为 85.9974、19.6071、22.5201、10.9764、21.6070、18.7020 ms。按随机值域 2 的 7.03 ns/行差额估算，首次约需 1,223 万行才能抵消构建，后五次中位数约需 279 万行。该估计假设总能选对入口且全部批可借用，未包含发布和验证。实际 SQL 适配率、编译预算、租约、并发和 Linux 还未验证。

## 本机复现

在 VS x64 开发环境，使用本地已核验的 LLVM C 头和匹配的动态库导入库。Windows 此轮使用 InkFuse 实验已有的 MinGW LLVM DLL，通过 C ABI 隔离，未跨 CRT 传递 C++ 对象。下例从 DLL 的 C 导出生成 MSVC 导入库，使用该 DLL 配套的运行依赖，路径按机器调整。

```powershell
$b = 'build/s0-msvc-release'
$l = 'C:/mywork/projects/cpp/inkfuse/build-win/orc-probe/mingw64'
$env:PATH = "$l/bin;C:/software/msys64/mingw64/bin;$env:PATH"
$names = objdump -p "$l/bin/libLLVM-21.dll" | ForEach-Object {
    if ($_ -match '\s(LLVM[A-Z]\w+)$') { $Matches[1] }
}
@('LIBRARY libLLVM-21.dll','EXPORTS') + $names | Set-Content build/m1-llvm.def -Encoding ascii
lib.exe /nologo /machine:x64 /def:build\m1-llvm.def /out:build\m1-llvm.lib
cmake -S . -B $b "-DSELFEVOL_LLVM_INCLUDE_DIR=$l/include" "-DSELFEVOL_LLVM_LIBRARY=$pwd/build/m1-llvm.lib"
ninja -C $b -j 4 shell test_loadable_extension yihudb_selfevol_tests_loadable_extension
```

沿用 [M0 的 run_tests 命令](m0.md)，核对返回库的 test_results。清空以上两个 CMake 变量并重新构建可恢复无 LLVM 的七路径测试。未设置时默认关闭。实验二进制 SHA256 如下。

- duckdb.exe 为 5CD8645FEE19BC1D429A8C2A851C157ED754564FE98897FC88F2981CF5D3C523
- 测试包为 B152649948E325F28F68AD88ED589183B1040933DB7D676FB7E1262221C5FFC9
