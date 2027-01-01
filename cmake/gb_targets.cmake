include_guard()

# ============================================================================
# gb_targets.cmake — 模块归属自动发现 + 库/服务 target 辅助
#
# 约定（S10 起：源码里的模块声明即归属，CMakeLists 不再列源文件）：
#   - 接口单元：`export module gb.base.buffer;`
#   - 实现单元：`module gb.base.buffer;`
#   - target 用 MODULE_PREFIX 声明自己拥有的模块名前缀：
#       gb_add_library(gb_base MODULE_PREFIX gb.base)
#     匹配规则：模块名 == 前缀，或以「前缀.」开头
#     （所以 gb.assembly 同时拥有 gb.assembly / gb.assembly.script）
#   - 无模块声明的文件（服务 main.cpp 等）显式列在 SOURCES 里；
#     接口单元 .cppm 必须声明模块；任何模块文件命中 0 或 >1 个前缀时
#     configure 收尾阶段 FATAL_ERROR（避免静默漏编）。
#   - 逃生口：仍可显式列文件，如
#       gb_add_library(gb_x MODULE_PREFIX gb.x SOURCES extra.cpp CXX_MODULES p.cppm)
#   - 模块接口单元以 PUBLIC FILE_SET CXX_MODULES 声明，BMI 随链接关系传递给消费方。
# ============================================================================

# 解析源文件的模块名；无模块声明返回空串（全局模块片段 `module;` 不匹配）
function(gb_module_of_file path out_var)
    set(${out_var} "" PARENT_SCOPE)
    # 匹配 `module M;` / `export module M;` / `export module M : part;`（分片归主模块名）
    file(STRINGS "${path}" _lines
        REGEX "^[ \t]*(export[ \t]+)?module[ \t]+[A-Za-z_][A-Za-z0-9_.]*([ \t]*:[ \t]*[A-Za-z_][A-Za-z0-9_]*)?[ \t]*;")
    if(NOT _lines)
        return()
    endif()
    list(GET _lines 0 _first)
    string(REGEX REPLACE
        "^[ \t]*(export[ \t]+)?module[ \t]+([A-Za-z_][A-Za-z0-9_.]*)([ \t]*:[ \t]*[A-Za-z_][A-Za-z0-9_]*)?[ \t]*;.*$"
        "\\2" _name "${_first}")
    string(REGEX REPLACE ":.*$" "" _name "${_name}") # 分区 :part 归主模块名
    set(${out_var} "${_name}" PARENT_SCOPE)
endfunction()

# 扫描 cpp_services 下归属某前缀的接口单元 / 实现单元
function(_gb_sources_for_prefix prefix out_modules out_impls)
    # 每个调用目录都会登记 CONFIGURE_DEPENDS 监听：任一子目录增删文件都会触发重配
    file(GLOB_RECURSE _all CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/cpp_services/*.cppm"
        "${CMAKE_SOURCE_DIR}/cpp_services/*.cpp")
    set(_mods "")
    set(_impls "")
    foreach(_f IN LISTS _all)
        gb_module_of_file("${_f}" _m)
        if(_m STREQUAL "")
            continue()
        endif()
        set(_own FALSE)
        if(_m STREQUAL "${prefix}")
            set(_own TRUE)
        else()
            string(FIND "${_m}" "${prefix}." _pos)
            if(_pos EQUAL 0)
                set(_own TRUE)
            endif()
        endif()
        if(_own)
            if(_f MATCHES "\\.cppm$")
                list(APPEND _mods "${_f}")
            else()
                list(APPEND _impls "${_f}")
            endif()
        endif()
    endforeach()
    list(SORT _mods)
    list(SORT _impls)
    set(${out_modules} "${_mods}" PARENT_SCOPE)
    set(${out_impls} "${_impls}" PARENT_SCOPE)
endfunction()

function(gb_add_library target_name)
    cmake_parse_arguments(ARG "" "MODULE_PREFIX" "SOURCES;CXX_MODULES" ${ARGN})

    set(_mods "${ARG_CXX_MODULES}")
    set(_impls "${ARG_UNPARSED_ARGUMENTS}" "${ARG_SOURCES}")

    if(ARG_MODULE_PREFIX)
        set_property(GLOBAL APPEND PROPERTY GB_MODULE_OWNERS "${ARG_MODULE_PREFIX}=${target_name}")
        _gb_sources_for_prefix("${ARG_MODULE_PREFIX}" _found_mods _found_impls)
        list(APPEND _mods ${_found_mods})
        list(APPEND _impls ${_found_impls})
    endif()

    # 登记显式源文件（服务 main.cpp 等），供收尾校验豁免
    foreach(_f IN LISTS ARG_UNPARSED_ARGUMENTS ARG_SOURCES)
        get_filename_component(_abs "${_f}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
        set_property(GLOBAL APPEND PROPERTY GB_EXPLICIT_SOURCES "${_abs}")
    endforeach()

    add_library(${target_name} STATIC ${_impls})

    if(_mods)
        target_sources(${target_name} PUBLIC FILE_SET CXX_MODULES
            BASE_DIRS "${CMAKE_SOURCE_DIR}/cpp_services"
            FILES ${_mods})
    endif()

    if(MSVC)
        target_compile_options(${target_name} PRIVATE /bigobj)
    endif()

    # 继续沿用全量第三方链接接口，保证与改造前编译环境一致（中间件五个 target 已独立）
    conan_link_libraries(${target_name} PUBLIC)
endfunction()

# 服务三件套：gb_server_<svc>_core / gb_server_<svc>_app / <svc>_server
# 在 server/<svc>/CMakeLists.txt 调用：main.cpp 与服务根 CMakeLists.txt 同目录，
# core/app 模块目录及其分片子目录由 MODULE_PREFIX 自动收拢。
function(gb_add_server svc)
    set(_core gb_server_${svc}_core)
    set(_app  gb_server_${svc}_app)

    gb_add_library(${_core} MODULE_PREFIX "gb.server.${svc}.core")
    # core 只依赖 L0~L3 与生成 proto；L4 装配由 app 层引入（见 gb-layered-coding §4）。
    target_link_libraries(${_core} PUBLIC
        gb_runtime
        gb_mw_redis
        gb_mw_postgres
        gb_mw_nats
        gb_mw_etcd
        gb_mw_mongodb
        gb_proto
    )

    gb_add_library(${_app} MODULE_PREFIX "gb.server.${svc}.app")
    target_link_libraries(${_app} PUBLIC ${_core} gb_assembly)

    add_executable(${svc}_server)
    target_sources(${svc}_server PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/main.cpp")
    set_property(GLOBAL APPEND PROPERTY GB_EXPLICIT_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/main.cpp")

    if(MSVC)
        target_compile_options(${svc}_server PRIVATE /bigobj)
    endif()

    target_link_libraries(${svc}_server PRIVATE ${_app})
    conan_link_libraries(${svc}_server PRIVATE)
endfunction()

# configure 收尾校验：模块文件必须恰好命中 1 个 target，未声明模块的文件必须显式列出
function(gb_verify_module_ownership)
    get_property(_owners GLOBAL PROPERTY GB_MODULE_OWNERS)
    get_property(_explicit GLOBAL PROPERTY GB_EXPLICIT_SOURCES)

    file(GLOB_RECURSE _all CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/cpp_services/*.cppm"
        "${CMAKE_SOURCE_DIR}/cpp_services/*.cpp")
    set(_errors "")
    foreach(_f IN LISTS _all)
        gb_module_of_file("${_f}" _m)
        if(_m STREQUAL "")
            if(_f MATCHES "\\.cppm$")
                list(APPEND _errors "接口单元缺少模块声明: ${_f}")
            elseif(NOT _f IN_LIST _explicit)
                list(APPEND _errors "源文件既未声明模块也未显式列入 target: ${_f}")
            endif()
            continue()
        endif()
        set(_hits 0)
        foreach(_entry IN LISTS _owners)
            string(REGEX REPLACE "=.*$" "" _prefix "${_entry}")
            if(_m STREQUAL "${_prefix}")
                math(EXPR _hits "${_hits} + 1")
            else()
                string(FIND "${_m}" "${_prefix}." _pos)
                if(_pos EQUAL 0)
                    math(EXPR _hits "${_hits} + 1")
                endif()
            endif()
        endforeach()
        if(NOT _hits EQUAL 1)
            list(APPEND _errors "模块 ${_m} 命中 ${_hits} 个 target 前缀（应为 1）: ${_f}")
        endif()
    endforeach()
    if(_errors)
        list(JOIN _errors "\n  " _msg)
        message(FATAL_ERROR "模块归属校验失败：\n  ${_msg}")
    endif()
endfunction()

cmake_language(DEFER CALL gb_verify_module_ownership)
