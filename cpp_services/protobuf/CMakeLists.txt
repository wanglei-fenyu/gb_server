# ============================================================================
# cpp_services/protobuf — protobuf 生成代码（S1：独立静态库，非模块）
# 生成物 msg.pb.h / msg.pb.cc 不入模块导出，使用方在 GMF/普通 TU 中 include。
# ============================================================================

add_library(gb_proto STATIC
    msg.pb.cc
)

target_include_directories(gb_proto PUBLIC
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_CURRENT_LIST_DIR}
)

if(MSVC)
    target_compile_options(gb_proto PRIVATE /bigobj)
endif()

conan_link_libraries(gb_proto PUBLIC)
