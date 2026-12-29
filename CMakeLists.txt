cmake_minimum_required(VERSION 4.2)
add_definitions(-D_CRT_SECURE_NO_WARNINGS)
# 项目定义（必须在 def.cmake 之前，使 MSVC/WIN32/LINUX 变量生效）
include(cmake/def.cmake)
include(cmake/base.cmake)
include(cmake/gb_targets.cmake)
project(GBServer)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
list(APPEND CMAKE_PREFIX_PATH "${CMAKE_BINARY_DIR}/generators")

# 构建元信息：git 短哈希（/version 端点输出；取不到时为 unknown）
execute_process(COMMAND git rev-parse --short HEAD
                WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
                OUTPUT_VARIABLE GB_GIT_SHA
                OUTPUT_STRIP_TRAILING_WHITESPACE
                ERROR_QUIET)
if(NOT GB_GIT_SHA)
    set(GB_GIT_SHA "unknown")
endif()
add_compile_definitions(GB_GIT_SHA="${GB_GIT_SHA}")
# 包含自定义函数和配置

# 引入 Conan toolchain
if(EXISTS ${CMAKE_BINARY_DIR}/generators/conan_toolchain.cmake)
    include(${CMAKE_BINARY_DIR}/generators/conan_toolchain.cmake)
    message(STATUS "Loaded Conan toolchain")
elseif(EXISTS conan_toolchain.cmake)
    include(conan_toolchain.cmake)
    message(STATUS "Loaded Conan toolchain from root")
endif()


# 查找所有 Conan 依赖包（全局，子目录共享）
find_package(asio CONFIG REQUIRED)
find_package(spdlog REQUIRED)
find_package(protobuf REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(ZLIB REQUIRED)
find_package(lua REQUIRED)
# mimalloc 仅 Linux 引入（见 conanfile.py / cmake/def.cmake）；Windows 不依赖，
# 否则干净环境（无残留 Conan 生成器）下 find_package 会直接失败
if(NOT WIN32)
    find_package(mimalloc REQUIRED)
endif()
find_package(async_simple REQUIRED)
find_package(concurrentqueue REQUIRED)
find_package(glaze REQUIRED)
find_package(pugixml REQUIRED)
find_package(sol2 REQUIRED)
find_package(cxxopts REQUIRED)
find_package(kcp REQUIRED)
find_package(PostgreSQL REQUIRED)
find_package(Catch2 REQUIRED)
find_package(cnats REQUIRED)
find_package(hiredis REQUIRED)
find_package(etcd-cpp-apiv3 REQUIRED)
find_package(gRPC REQUIRED)
find_package(argon2 REQUIRED)
find_package(yaml-cpp REQUIRED)
find_package(mongoc REQUIRED)
find_package(mongocxx REQUIRED)

if(MSVC)
    # cmake_minimum_required < 3.25 → CMP0141 OLD → MSVC Debug 默认无 /Zi /DEBUG
    # 显式补上编译 /Zi + 链接 /DEBUG，生成链接器 PDB（RSDS）供符号化
    if(CMAKE_BUILD_TYPE STREQUAL "Debug")
        add_compile_options(/Zi)
        add_link_options(/DEBUG)
    endif()
    # 保持 MSVC 默认 /EHsc（C++ 异常处理）：
    # 代码库没有 _set_se_translator/SEH 的使用，/EHa 无实际收益；
    # 默认 /EHsc 避免 D9025 覆盖警告，且对 C++20 modules 兼容性更稳
    # MSVC 不接受 -fPIC（Conan 工具链可能开启）
    set(CMAKE_POSITION_INDEPENDENT_CODE OFF)
    # 从所有标志变量中彻底清除 -fPIC（覆盖 CMAKE_*_INIT / find_package 注入）
    foreach(flags_var CMAKE_CXX_FLAGS CMAKE_C_FLAGS
                      CMAKE_CXX_FLAGS_DEBUG CMAKE_C_FLAGS_DEBUG
                      CMAKE_CXX_FLAGS_RELEASE CMAKE_C_FLAGS_RELEASE
                      CMAKE_CXX_FLAGS_MINSIZEREL CMAKE_C_FLAGS_MINSIZEREL
                      CMAKE_CXX_FLAGS_RELWITHDEBINFO CMAKE_C_FLAGS_RELWITHDEBINFO)
        string(REPLACE "-fPIC" "" ${flags_var} "${${flags_var}}")
    endforeach()
endif()

# 定义全局编译宏
add_compile_definitions(
    # PROTOBUF_USE_DLLS  # 静态链接 protobuf 时不需要
    USE_STANDALONE_ASIO
    ASIO_STANDALONE
)

# 设置静态库和动态库的输出目录
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/$<CONFIG>/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/$<CONFIG>/lib)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/$<CONFIG>/bin)

#tools
add_subdirectory(tools/luasocket)

# C++ 公共库 target（S1：只建库与链接边界，源码仍为 include 模式）
add_subdirectory(cpp_services/common)
add_subdirectory(cpp_services/contracts)
add_subdirectory(cpp_services/protobuf)

# 独立测试与基准目录（单元测试 / 微基准 / 宏基准 / Lua 绑定测试）
add_subdirectory(tests)

# C++ game server processes (cpp_services/server/)
add_subdirectory(cpp_services/server/db_server)
add_subdirectory(cpp_services/server/game_server)
add_subdirectory(cpp_services/server/gateway_server)
add_subdirectory(cpp_services/server/scene_server)
