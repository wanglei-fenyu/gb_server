# ============================================================================
# cpp_services/protobuf — protobuf 生成代码（S1：独立静态库，非模块）
# S9：include 路径收敛为 cpp_services，统一以 protobuf/msg.pb.h 引入。
# 生成物 msg.pb.h / msg.pb.cc 不入模块导出，使用方在 GMF/普通 TU 中 include。
# ============================================================================

add_library(gb_proto STATIC
    msg.pb.cc
)

# 消费方统一 `#include "protobuf/msg.pb.h"`；msg.pb.cc 自身 `#include "msg.pb.h"`
# 由同目录相对查找解析，不需要旧根目录 include 路径。
target_include_directories(gb_proto PUBLIC
    ${CMAKE_SOURCE_DIR}/cpp_services
)

if(MSVC)
    target_compile_options(gb_proto PRIVATE /bigobj)
endif()

conan_link_libraries(gb_proto PUBLIC)
