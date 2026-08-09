cmake_minimum_required(VERSION 3.15)
add_definitions(-D_CRT_SECURE_NO_WARNINGS)
# 项目定义（必须在 def.cmake 之前，使 MSVC/WIN32/LINUX 变量生效）
include(cmake/def.cmake)
include(cmake/base.cmake)
project(GBServer)
list(APPEND CMAKE_PREFIX_PATH "${CMAKE_BINARY_DIR}/generators")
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
find_package(mimalloc REQUIRED)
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

if(MSVC)
    # cmake_minimum_required < 3.25 → CMP0141 OLD → MSVC Debug 默认无 /Zi /DEBUG
    # 显式补上编译 /Zi + 链接 /DEBUG，生成链接器 PDB（RSDS）供符号化
    if(CMAKE_BUILD_TYPE STREQUAL "Debug")
        add_compile_options(/Zi)
        add_link_options(/DEBUG)
    endif()
    # 强制 /EHa（异步异常展开）：SEH 翻译器（_set_se_translator）捕获 AV 依赖它；
    # 必须在 project() 之后 REPLACE——此时 CMAKE_CXX_FLAGS 才含 CMake 默认注入的 /EHsc，
    # 直接替换而非追加，避免 /EHsc 与 /EHa 共存产生 D9025 覆盖警告
    string(REPLACE "/EHsc" "/EHa" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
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

#test
add_subdirectory(test/server_test)
add_subdirectory(test/client_test)
add_subdirectory(test/db_test)
add_subdirectory(test/unit_test)
add_subdirectory(test/unit_tests)
add_subdirectory(test/kcp_listener_test)

# Game server processes
add_subdirectory(server/login_server)
add_subdirectory(server/gateway_server)
add_subdirectory(server/scene_server)
