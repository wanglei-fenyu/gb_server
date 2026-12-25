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

## 每个可执行目标的标准套路

1. include `cmake/base.cmake` 与 `cmake/def.cmake`；
2. `collectAllSrcFiles` 收集 `src/` 下**全部** `.h/.cpp`；
3. `collectAllSrcFiles` 收集 `protobuf/` 生成代码；
4. `collectSrcFiles` + `collectHeadFiles` 收集目标自身目录；
5. `conan_link_libraries(target)`；
6. `copy_dlls_to_target(target)`（Windows 拷 DLL）。

产出的可执行文件：`gb_tests`（统一测试）与 `login_server`、`gateway_server`、
`scene_server`、`db_server` 四个服务进程；旧 `test/` 目录及其 6 个目标已删除。

## mimalloc 接管（已开启）

`conanfile.py` 默认 `mimalloc/*:override=True`，业务源码零显式 `mi_*` 调用，两端全局接管：

| 平台 | Conan 变体 / 链接目标 | `new/delete` | C `malloc` |
|---|---|---|---|
| Linux | `shared=False, override=True` → `mimalloc-static` | 静态库 `alloc-override.c` 定义全套 `operator new/delete` 覆盖 libc++ | 静态库定义 `malloc/free/realloc/calloc` 覆盖 glibc |
| Windows | `shared=True, override=True, win_redirect=True` → `mimalloc` | `src/misc/mimalloc_new_delete.cpp` 在唯一编译单元引入 `<mimalloc-new-delete.h>` 全局重载 | `mimalloc*.dll` 导入的 `mimalloc-redirect.dll` 重定向 CRT `malloc/free/realloc` |

`src/misc/mimalloc_new_delete.cpp` 用 `#ifdef _WIN32` 守护：Linux 下静态库已定义
`operator new/delete`，重复定义会报 `multiple definition`；所有目标都 glob 收集
`src/` 全部 `.cpp`，因此 Windows 下无需业务文件引入即可自动生效。它引入的 `mi_*`
调用同时保证 exe 导入表包含 `mimalloc*.dll`，从而让 `mimalloc-redirect.dll` 被加载。

Windows 下 `conan_link_libraries` 会把 `mimalloc*.dll` 与 `mimalloc-redirect.dll` 拷到 exe 同目录，
`tools/gen_deploy.py` 生成多实例部署目录时也会一并拷贝；Linux 静态链接无额外运行文件。
`win_redirect` 要求 MSVC 动态运行时 MD/MDd（见 `profiles/msvc_*_pr`）。

验证（Linux）：`nm --defined-only build/Debug/Debug/bin/gb_tests | grep -E ' [TWD] (malloc|free|realloc|calloc)$'`
应能看到 mimalloc 的定义，`nm -u` 不应再出现 `malloc@GLIBC`。
验证（Windows）：`dumpbin /IMPORTS build/Debug/Debug/bin/gb_tests.exe` 应包含 `mimalloc-debug.dll`，
且 exe 同目录存在 `mimalloc-debug.dll` 与 `mimalloc-redirect.dll`。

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
- 所有二进制都会 glob 收集 `src/` 全部源码，**新增源文件后要重新跑 `cmake --preset`** 才会被纳入。
- Conan 依赖清单在 `conanfile.py`，profile 在 `profiles/`，见 [Conan profiles](../profiles/README.md)。

## 相关文档

- [项目快速开始与架构](../README.md)、[AGENTS.md](../AGENTS.md)
- [测试构建与运行](../tests/README.md)
- [运维手册（发布流程）](../docs/operations/README.md)
