include_guard()

set_property(GLOBAL PROPERTY USE_FOLDERS ON)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)  # 防止使用c++20之下的编译器
set(CMAKE_CXX_EXTENSIONS OFF)        # 禁止使用编译器的扩展

set(CMAKE_VERBOSE_MAKEFILE ON)
set(CMAKE_CONFIGURATION_TYPES "debug;release") # 限定构建模式 统一跨平台大小写
set(CMAKE_POSITION_INDEPENDENT_CODE OFF)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(LINUX true)
endif()

# mimalloc 目标随 Conan 变体变化：Linux 静态 override -> mimalloc-static，
# Windows 共享 override + win_redirect -> mimalloc（间接加载 mimalloc-redirect.dll）
if(WIN32)
    set(GB_MIMALLOC_TARGET mimalloc)
else()
    set(GB_MIMALLOC_TARGET mimalloc-static)
endif()

# 用法：conan_link_libraries(target_name [PRIVATE|PUBLIC|INTERFACE])
macro(conan_link_libraries target_name)
    set(_link_type PRIVATE)
    foreach(_arg ${ARGN})
        if(_arg STREQUAL "PUBLIC" OR _arg STREQUAL "INTERFACE" OR _arg STREQUAL "PRIVATE")
            set(_link_type ${_arg})
        endif()
    endforeach()
    
    # 直接使用 target 链接（头文件和库会自动传递）
    target_link_libraries(${target_name} ${_link_type}
        asio::asio
        spdlog::spdlog
        protobuf::libprotobuf
        OpenSSL::SSL
        OpenSSL::Crypto
        ZLIB::ZLIB
        lua::lua
        ${GB_MIMALLOC_TARGET}
        async_simple::async_simple_header_only
        concurrentqueue::concurrentqueue
        glaze::glaze
        pugixml::pugixml
        sol2::sol2
        cxxopts::cxxopts
        kcp::kcp
        PostgreSQL::PostgreSQL
        cnats::nats_static
        hiredis::hiredis
        etcd-cpp-apiv3::etcd-cpp-apiv3
        grpc::grpc
        argon2::argon2
        yaml-cpp::yaml-cpp
    )

    # Windows mimalloc shared override：把 mimalloc*.dll 与 mimalloc-redirect.dll
    # 拷到 exe 同目录，确保 CRT malloc 被全局重定向（含多实例部署目录）
    if(WIN32)
        get_cmake_property(_gb_mi_vars VARIABLES)
        foreach(_gb_mi_var IN LISTS _gb_mi_vars)
            if(_gb_mi_var MATCHES "^mimalloc_BIN_DIRS_")
                foreach(_gb_mi_dir IN LISTS ${_gb_mi_var})
                    file(GLOB _gb_mi_dlls "${_gb_mi_dir}/mimalloc*.dll")
                    foreach(_gb_mi_dll IN LISTS _gb_mi_dlls)
                        add_custom_command(TARGET ${target_name} POST_BUILD
                            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                                "${_gb_mi_dll}" "$<TARGET_FILE_DIR:${target_name}>"
                        )
                    endforeach()
                endforeach()
            endif()
        endforeach()
    endif()

endmacro()

# 环境信息
message("CMAKE_SYSTEM_NAME: ${CMAKE_SYSTEM_NAME} CMAKE_SYSTEM_VERSION: ${CMAKE_SYSTEM_VERSION}")
message("CMAKE_VERSION: ${CMAKE_VERSION} CMAKE_CXX_STANDARD: ${CMAKE_CXX_STANDARD}")
message("CMAKE_BUILD_TYPE: ${CMAKE_BUILD_TYPE} CMAKE_GENERATOR: ${CMAKE_GENERATOR}")
message("CMAKE_CXX_COMPILER: ${CMAKE_CXX_COMPILER}")
message("CMAKE_CXX_COMPILER_ID: ${CMAKE_CXX_COMPILER_ID}")
message("CMAKE_CXX_COMPILER_VERSION: ${CMAKE_CXX_COMPILER_VERSION}")
message("CMAKE_CONFIGURATION_TYPES: ${CMAKE_CONFIGURATION_TYPES}")

if(MSVC)
    # 异常处理保持 MSVC 默认 /EHsc（不再做 /EHa 替换）
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /utf-8 /bigobj")
    # 第三方头文件（#include <>）的警告全部静音
    add_compile_options(/external:anglebrackets /external:W0)
    add_compile_definitions(_WIN32_WINNT=0x0601)
endif()

if(LINUX)
    add_compile_definitions(LINUX)
    
    # ========== 根据编译器类型设置不同的标志 ==========
    if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        # Clang 编译器标志
        set(CMAKE_CXX_FLAGS_DEBUG "-g -O0")
        set(CMAKE_CXX_FLAGS_RELEASE "-g -O2")
        set(CMAKE_CXX_FLAGS_ASAN "-g -Og -fsanitize=address -fsanitize-recover=address -fno-omit-frame-pointer -fsanitize=leak")
        string(APPEND CMAKE_CXX_FLAGS " -pthread -Wall -Wno-unused-variable -Wno-unused-but-set-variable -Wno-unused-function -Wunused-result -Wno-gnu-folding-constant")
    elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        # GCC 编译器标志
        set(CMAKE_CXX_FLAGS_DEBUG "-g -O0")
        set(CMAKE_CXX_FLAGS_RELEASE "-g -O2")
        set(CMAKE_CXX_FLAGS_ASAN "-g -Og -fsanitize=address -fsanitize-recover=address -fno-omit-frame-pointer -fsanitize=leak")
        string(APPEND CMAKE_CXX_FLAGS " -pthread -fcoroutines -Wall -Wno-unused-variable -Wno-unused-but-set-variable -Wno-unused-function -Wunused-result")
    else()
        message(WARNING "Unknown compiler: ${CMAKE_CXX_COMPILER_ID}")
    endif()
    
elseif(WIN32)
    # Windows 相关配置（暂未修改）
else()
    message(FATAL_ERROR "unsupportted OS")
endif()