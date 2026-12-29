# 构建脚本（cmake）

一句话：**CMake 的公共函数与编译选项**，`CMakeLists.txt` 会 include 这里两个文件。
改编译选项、加新目标时看这里。

## 目录里有什么

| 文件 | 作用 |
|---|---|
| `base.cmake` | 源文件收集与 DLL 拷贝：`collectHeadFiles`、`collectSrcFiles`、`collectAllSrcFiles`、`copy_dlls_to_target` |
| `def.cmake` | 编译配置：`CMAKE_CXX_STANDARD 23`、MSVC 的 `/utf-8` `/EHa` `/bigobj`、Linux/Clang/GCC 选项、`conan_link_libraries` 宏 |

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

## 每个可执行目标的标准套路

1. include `cmake/base.cmake` 与 `cmake/def.cmake`；
2. `collectAllSrcFiles` 收集 `cpp_services/common/` 下**全部** `.h/.cpp`；
3. `collectAllSrcFiles` 收集 `cpp_services/protobuf/` 生成代码；
4. `collectSrcFiles` + `collectHeadFiles` 收集目标自身目录；
5. `conan_link_libraries(target)`；
6. `copy_dlls_to_target(target)`（Windows 拷 DLL）。

产出的可执行文件：`gb_tests`（统一测试）与 `db_server`、`game_server`、
`scene_server`、`gateway_server` 四个服务进程；旧 `test/` 目录及其 6 个目标已删除。
登录服务已迁移到 Go（`go_services/cmd/login`）。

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
- **C++23 必需**，无编译器扩展；MSVC 需要 `/EHa` 和 `/utf-8`。
- **protobuf 在 Windows 用 DLL**：`PROTOBUF_USE_DLLS` 必须定义（各目标用 `add_definitions(-DPROTOBUF_USE_DLLS)`）。
- 所有二进制都会 glob 收集 `cpp_services/common/` 全部源码，**新增源文件后要重新跑 `cmake --preset`** 才会被纳入。
- Conan 依赖清单在 `conanfile.py`，profile 在 `profiles/`，见 [Conan profiles](../profiles/README.md)。

## 相关文档

- [项目快速开始与架构](../README.md)、[AGENTS.md](../AGENTS.md)
- [测试构建与运行](../tests/README.md)
- [运维手册（发布流程）](../docs/operations/README.md)
