include_guard()

# ============================================================================
# C++ 库级 target 辅助函数（S1 建立，S4 起支持 CXX_MODULES 文件集）
#
# 用法：
#   gb_add_library(gb_x a.cpp b.cpp
#       CXX_MODULES
#       a.cppm b.cppm)
#
# 普通 .cpp 列在 CXX_MODULES 关键字之前；接口单元 / 分区接口单元列在后面。
# 模块接口单元以 PUBLIC FILE_SET CXX_MODULES 声明，BMI 随链接关系传递给消费方。
# ============================================================================
function(gb_add_library target_name)
    cmake_parse_arguments(ARG "" "" "CXX_MODULES" ${ARGN})
    add_library(${target_name} STATIC ${ARG_UNPARSED_ARGUMENTS})

    if(ARG_CXX_MODULES)
        target_sources(${target_name} PUBLIC FILE_SET CXX_MODULES
            BASE_DIRS
                ${CMAKE_SOURCE_DIR}/cpp_services/common
                ${CMAKE_SOURCE_DIR}/cpp_services/contracts
                ${CMAKE_SOURCE_DIR}/cpp_services/server/db_server
                ${CMAKE_SOURCE_DIR}/cpp_services/server/game_server
                ${CMAKE_SOURCE_DIR}/cpp_services/server/gateway_server
                ${CMAKE_SOURCE_DIR}/cpp_services/server/scene_server
            FILES ${ARG_CXX_MODULES}
        )
    endif()

    target_include_directories(${target_name} PUBLIC
        ${CMAKE_SOURCE_DIR}/cpp_services/common
        ${CMAKE_SOURCE_DIR}/cpp_services
        ${CMAKE_SOURCE_DIR}
    )

    if(MSVC)
        target_compile_options(${target_name} PRIVATE /bigobj)
    endif()

    # S1 先沿用全量第三方链接接口，保证与改造前单 target 编译环境一致；
    # 后续模块化阶段再按模块收敛（中间件五个 target 已独立）。
    conan_link_libraries(${target_name} PUBLIC)
endfunction()
