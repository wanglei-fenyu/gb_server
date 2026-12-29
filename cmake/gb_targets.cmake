include_guard()

# ============================================================================
# S1：C++ 库级 target 辅助函数
#
# 只负责把源文件打包成静态库、提供统一的 include 目录与第三方链接接口，
# 不改变任何源文件与编译选项。后续模块化阶段会按需收敛第三方链接依赖。
# ============================================================================
function(gb_add_library target_name)
    add_library(${target_name} STATIC ${ARGN})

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
