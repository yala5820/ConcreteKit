# ConcreteKit

ConcreteKit 是面向端侧设备的 C++17 Standard Agent SDK。客户工程在构建时选择组件，在应用入口显式装配。Phase 0 提供目录骨架、版本信息、离线测试和依赖检查，公开头统一使用 `<concrete/...>`，C++ 命名空间为 `concrete`。

## 目录

| 目录 | 用途 |
| --- | --- |
| `contracts/include/concrete/contracts/` | 按能力划分的公共契约及 SDK 版本头 |
| `runtime/` | `loop/`、`task/`、`scheduler/` 核心目录与可选组件 `pipeline/` |
| `api/` | 应用接入接口 |
| `modules/`、`adapters/`、`governance/` | 通用功能模块、平台适配与治理 |
| `cmake/`、`scripts/` | 构建选项、安装导出、源码依赖检查 |
| `tests/` | `support/` 离线 C++ 测试底座、组件冒烟测试与 `boundary/` 检查器自测 |
| `examples/` | 打印 SDK 版本的最小链接示例 |
| `templates/`、`evaluation/` | 预留项目模板与评测目录 |
| `docs/plan/` | 架构设计与开发计划 |

## 离线构建与验证

本机需有 C++17 编译器、CMake 3.20+ 和构建工具。以下命令使用 Ninja，测试使用宿主机 Python 3.7+ 标准库。

```sh
cmake -S . -B build -G Ninja -DCONCRETE_BUILD_TESTS=ON -DCONCRETE_WARNINGS_AS_ERRORS=ON
cmake --build build
ctest --test-dir build --output-on-failure
python3 scripts/check_boundaries.py --root .
```

每个冒烟程序只链接一个 SDK 目标。可用 `build/tests/ck_test_runtime --filter Runtime.Version` 按用例名子串筛选。边界脚本检查 SDK 各层的字面量 include、runtime 对 pipeline 的反向依赖，以及层级和模块环路。条件编译的各个分支均受检查，宏生成的 include 会报告文件和行号。

## 目标与裁剪

| CMake 目标 | 类型 | 依赖 |
| --- | --- | --- |
| `ConcreteKit::contracts` | 仅头文件 | C++17 标准库 |
| `ConcreteKit::runtime` | 静态库 | contracts、Threads::Threads |
| `ConcreteKit::runtime_pipeline` | 可选静态库 | contracts |
| `ConcreteKit::api` | 仅头文件 | contracts |

`CONCRETE_BUILD_TESTS`、`CONCRETE_BUILD_EXAMPLES`、`CONCRETE_BUILD_RUNTIME_PIPELINE` 默认开启，可分别关闭。将最后一项设为 `OFF` 会一并裁掉 pipeline 目标与安装头文件。`CONCRETE_WARNINGS_AS_ERRORS` 默认关闭。GNU 风格的 GCC/Clang 工具链可单独开启 `CONCRETE_ENABLE_ASAN` 或 `CONCRETE_ENABLE_TSAN`，两者默认关闭，需目标平台提供对应运行库。`CONCRETE_ENABLE_LLAMA_CPP` 默认关闭，预留给后续本地引擎适配。

使用 Android NDK、QNX 等工具链交叉编译时，可传入 `-DCMAKE_TOOLCHAIN_FILE=<工具链文件>`。只构建 SDK 时可同时关闭测试和示例。安装后，客户工程通过 `CMAKE_PREFIX_PATH` 指向安装前缀，即可使用同名目标。

```sh
cmake --install build --prefix "$PWD/out/sdk"
```

```cmake
find_package(ConcreteKit CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE ConcreteKit::runtime)
```
