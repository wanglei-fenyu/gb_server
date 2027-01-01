# Conan profiles（profiles）

一句话：**决定用哪个编译器、Debug 还是 Release 来构建**。`conan install` 必须用 `-pr=profiles/<名字>` 指定，
Linux 下尤其不能省（用来绕开 Conan 的一些已知问题）。

## 有哪些 profile

| 文件 | 编译器 | 用途 |
|---|---|---|
| `msvc_debug_pr` | MSVC 19.5（VS2026） | Windows Debug |
| `msvc_release_pr` | MSVC 19.5 | Windows Release |
| `clang_debug_pr` | Clang 22 | **Linux Debug（首选）** |
| `clang_release_pr` | Clang 22 | Linux Release |
| `gcc_debug_pr` | GCC | Linux Debug |
| `gcc_release_pr` | GCC | Linux Release |
| `clang_debug_full_pr` | Clang 22 | Linux Debug 全量变体 |

按编译器区分 Clang/GCC 与 Debug/Release，另含 `clang_debug_full_pr` 全量变体；依赖安装步骤见 `build.bat` 与 `docs/DEPLOY_GUIDE.md`。

## 怎么用

```bat
conan install . -pr=profiles/msvc_debug_pr --build=missing
cmake --preset conan-debug
cmake --build --preset conan-debug --parallel
```

`conan install` 会把生成的 `CMakePresets.json` 放到 `build/<config>/generators/`，
根目录的 `CMakeUserPresets.json` include 它。**生成的 preset 不要提交**。

## 与运行模式的关系

`MY_DEBUG_MODE` 由构建配置决定，进而影响 Lua 的默认行为：
Debug 默认 `watch=true, debug=true`（改脚本保存自动热重载、完整标准库）；
Release 默认 `watch=false, debug=false`（沙箱、需 GM 命令触发热重载）。
详见 [Lua 与热重载](../cpp_services/component/script/README.md) 与 [全局定义](../cpp_services/base/define/README.md)。

## 相关文档

- [构建脚本与流程](../cmake/README.md)
- [Conan 依赖清单](../conanfile.py)、[快速开始](../README.md)
- [运维手册（发布流程）](../docs/operations/README.md)
