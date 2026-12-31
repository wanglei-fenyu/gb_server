# 构建脚本（cmake）

一句话：**CMake 的公共函数与编译选项**，`CMakeLists.txt` 会 include 这里两个文件。
改编译选项、加新目标、加新模块时看这里。

## 目录里有什么

| 文件 | 作用 |
|---|---|
| `def.cmake` | 编译配置：`CMAKE_CXX_STANDARD 23`、MSVC 的 `/utf-8` `/bigobj`、Linux/Clang/GCC 选项、`conan_link_libraries` 宏、C++20 Modules 扫描开关 |
| `gb_targets.cmake` | target 辅助：`gb_add_library`（按 `MODULE_PREFIX` 自动收拢 `.cppm/.cpp`）、`gb_add_server`（服务 core/app/exe 三件套）、`configure` 收尾的模块归属校验 |

> S10 起删除了旧的 `base.cmake`（`collect*` / DLL 拷贝函数已无调用方），
> 业务 CMakeLists 不再逐个罗列源文件。

## 构建流程（Quick start）

```bat
:: Windows（需在 VS 的命令行环境，VS2026 默认不在 PATH）
install_deps.bat
conan install . -pr=profiles/msvc_debug_pr --build=missing
cmake --preset conan-debug
cmake --build --preset conan-debug --parallel
```

```bash
# Linux（务必带 profile，绕开 Conan 的一些问题）
conan install . -pr=profiles/clang_debug_pr --build=missing
cmake --preset conan-debug
cmake --build --preset conan-debug --parallel
```

产物在 `build/<config>/<config>/bin/`，库在 `lib/`。

### 两端常见报错

- **Windows：`Could NOT find mimalloc` / `find_package(mimalloc REQUIRED)` 失败**。
  mimalloc 仅 Linux 引入，`CMakeLists.txt` 已用 `if(NOT WIN32)` 守护；
  若仍报错，说明 `build/Debug/generators` 是旧 Conan 变体残留，重跑一次
  `conan install . -pr=profiles/msvc_debug_pr --build=missing` 即可。
- **Linux：`c++: error: unrecognized command-line option '-stdlib=libstdc++'`**。
  Conan 按 clang profile 在 toolchain 里注入该参数，但 `build/Debug/CMakeCache.txt`
  里记的却是 GCC（`/usr/bin/c++`，通常是换过 profile 或用过别的编译器留下的陈旧缓存）。
  清理后重配：`cmake --preset conan-debug --fresh`（或删除 `CMakeCache.txt` + `CMakeFiles/`
  再执行 `cmake --preset conan-debug`），确认缓存中 `CMAKE_CXX_COMPILER=/usr/bin/clang++-22`。
- **`Could not find toolchain file: generators/conan_toolchain.cmake`**：
  generators 目录被清掉了，先重跑 `conan install`，不要直接手工 `cmake -S/-B` 指定相对 toolchain。

## target 与模块归属写法

**约定：源码里的模块声明即归属**，CMakeLists 只声明 target 拥有的模块名前缀。

| 文件类型 | 源码头部 | 归属规则 |
|---|---|---|
| 接口单元 `.cppm` | `export module gb.net.io;` | 模块名等于前缀或以「前缀.」开头 |
| 分片接口单元 `.cppm` | `export module gb.net.io : http;` | 按主模块名（`:` 之前）归属，分片名不加进前缀 |
| 实现单元 `.cpp` | `module gb.net.io;` | 同上 |
| 非模块源文件 | 无模块声明（如服务 `main.cpp`） | 必须显式列在 `SOURCES` 或 `add_executable` 中 |

```cmake
# 普通库：自动收拢 cpp_services 下所有 gb.base.* 模块的 .cppm / .cpp
gb_add_library(gb_base MODULE_PREFIX gb.base)

# 服务：一次创建 gb_server_db_core / gb_server_db_app / db_server 三个目标
cmake_policy(SET CMP0144 NEW)
gb_add_server(db)
```

- `gb_add_library(name MODULE_PREFIX <prefix> [SOURCES ...] [CXX_MODULES ...])`：
  以 `PUBLIC FILE_SET CXX_MODULES` 注册接口单元（`BASE_DIRS` 统一为 `cpp_services`），
  MSVC 自动加 `/bigobj`，并调用 `conan_link_libraries(name PUBLIC)`。
  需要显式列文件时仍可用 `SOURCES` / `CXX_MODULES` 逃生口。
- `gb_add_server(<svc>)`：core 链接 `gb_assembly gb_proto`，app 链接 core，
  可执行目标只含 `main.cpp` 并 `conan_link_libraries(... PRIVATE)`。
- 新增文件/模块**不需要改 CMakeLists**：`GLOB_RECURSE CONFIGURE_DEPENDS` 会在下次构建时
  自动重跑 configure 并把新文件纳入对应 target。
- **模块分片（partition）**：同一模块的多个 `.cppm` 可以拆成 `export module <主模块> : <分片>;`
  （例如 `gb.base.misc : atomic`、`gb.runtime.worker : thread_pool`）。约定一个模块独占一个目录：
  主接口 `<模块名>.cppm`、分片 `<模块名>-<分片>.cppm`、实现单元 `<模块名>.cpp` /
  `<模块名>-<分片>[-<描述>].cpp`；公共层模块文件平铺在模块目录内，`server/<svc>/core/` 与
  `server/<svc>/app/` 业务模块按分片分子目录（模块根只放主接口，`<分片>/` 子目录放该分片的 `.cppm` 与 `.cpp`）。
  分片与主接口单元一起进入同一个 target 的 `CXX_MODULES` 文件集；
  `gb_module_of_file` 会截掉 `: <分片>` 后按主模块名归属，因此不需要改 CMakeLists
  （`GLOB_RECURSE` 会收拢子目录中的文件）。
  注意每个 `.cppm` 的全局模块片段只写自己用到的头文件；MSVC 会为每个分片单独生成一份含全部 GMF 头文件的 BMI，重复照抄会让编译时间成倍放大。
- configure 收尾会校验：接口单元必须声明模块；每个模块文件必须恰好命中 1 个 target 前缀；
  `cpp_services` 下未声明模块的 `.cpp` 必须显式列入 target。不满足时 `FATAL_ERROR`
  并列出文件路径，不会静默漏编。
- `tests/CMakeLists.txt` 用 `GLOB_RECURSE CONFIGURE_DEPENDS` 收集 `tests/**/*.cpp`
  与 `tests/**/*.cppm`，新增用例无需改 CMake。
- `gb_proto`（`protobuf/<domain>/*.pb.cc` 生成代码，源 proto 按功能域分目录）仍由 `cpp_services/protobuf/CMakeLists.txt`
  手工 `add_library` 声明，不属于模块发现范围。

产出的可执行文件：`gb_tests`（统一测试）与 `db_server`、`game_server`、
`gateway_server`、`scene_server` 四个服务进程。登录服务已迁移到 Go（`go_services/cmd/login`）。

## mimalloc 接管（仅 Linux 开启）

`conanfile.py` 仅在非 Windows 平台引入 `mimalloc/2.1.2`，并默认 `mimalloc/*:override=True`；
全目标静态链接 `mimalloc-static`，业务源码零显式 `mi_*` 调用，无额外运行文件：

- Linux：静态库 `alloc-override.c` 在链接器层面定义 `malloc/free/realloc/calloc`
  与全套 `operator new/delete`，覆盖 glibc / libc++。
- Windows：不引入 mimalloc，使用系统 CRT 堆，避免随 exe 分发 `mimalloc*.dll` /
  `mimalloc-redirect.dll`（POST_BUILD 拷贝只在目标链接时触发，DLL 缺失后纯增量
  编译不会补拷，运行期易出现加载失败）。

验证（Linux）：`nm --defined-only build/Debug/Debug/bin/gb_tests | grep -E ' [TWD] (malloc|free|realloc|calloc)$'`
应能看到 mimalloc 的定义，`nm -u` 不应再出现 `malloc@GLIBC`。

ASan 等 sanitizer 构建需要关闭覆盖：`conan install ... -o "mimalloc/*:override=False"`。

> 为什么不采用 `/FI mimalloc-override.h` 全局宏替换：实测 Windows 与 UCRT 的
> `<corecrt_malloc.h>/<stdlib.h>` 声明冲突（C2375 重定义），Linux 下 asio 的
> `std::free` / `std::aligned_alloc` 会被宏改成 `std::mi_free` / `std::mi_aligned_alloc`
> 而编译失败。

## 几个必须知道的坑

- **`CMakePresets.json` 由 Conan 生成**到 `build/<config>/generators/`，`CMakeUserPresets.json` 只是 include 它。
  **不要把生成的 preset 提交进仓库**；没跑 `conan install` 前 preset 不存在。
- **C++23 必需**，无编译器扩展；MSVC 保持默认 `/EHsc`，全局加 `/utf-8 /bigobj`。
- **protobuf 为静态链接**（`PROTOBUF_USE_DLLS` 不再定义）；按域 `#include "auth/auth.pb.h"`、
  `#include "session/session.pb.h"` 等，include 路径由 `gb_proto` 的 PUBLIC include
  （`cpp_services/protobuf`；并保留 `cpp_services` 兼容旧路径）传递。
- 模块文件按源码声明自动归属（见上节）；**改模块名或换前缀需手动重跑一次 configure**，
  新增/删除文件则会自动触发重配。
- Conan 依赖清单在 `conanfile.py`，profile 在 `profiles/`，见 [Conan profiles](../profiles/README.md)。

## 相关文档

- [项目快速开始与架构](../README.md)、[AGENTS.md](../AGENTS.md)
- [测试构建与运行](../tests/README.md)
- [模块化迁移记录](../docs/modules/MIGRATION_PLAN.md)
- [运维手册（发布流程）](../docs/operations/README.md)
