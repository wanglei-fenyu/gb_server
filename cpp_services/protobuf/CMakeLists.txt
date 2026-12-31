# ============================================================================
# cpp_services/protobuf — protobuf 生成代码（独立静态库，非模块）
#
# 源文件：resource/proto/<domain>/*.proto（按功能域分目录，见 resource/proto/README.md）。
# 生成物按 domain 镜像在 cpp_services/protobuf/<domain>/<name>.pb.{h,cc}。
# 使用方以 include 根 cpp_services/protobuf 引入，例如：
#     #include "auth/auth.pb.h"
#     #include "session/session.pb.h"
# 重新生成：resource/proto/proto.sh（Linux）或 resource/proto/proto.bat（Windows）。
# 注意：生成物不进模块导出；新增/删除 proto 后需同步下面的源文件列表并重新生成。
# ============================================================================

set(GB_PROTO_SOURCES
    common/common.pb.cc
    auth/auth.pb.cc
    session/session.pb.cc
    route/route.pb.cc
    player/player_login.pb.cc
    player/player_offline.pb.cc
    player/player_data.pb.cc
    game/game_client.pb.cc
    scene/scene.pb.cc
    sidecar/messaging.pb.cc
)

add_library(gb_proto STATIC ${GB_PROTO_SOURCES})

# 生成物内部 self-include/import 使用相对 resource/proto 的虚拟路径（auth/auth.pb.h），
# 所以要以 cpp_services/protobuf 为 include 根；保留 cpp_services 以兼容旧式 protobuf/ 前缀。
target_include_directories(gb_proto PUBLIC
    ${CMAKE_SOURCE_DIR}/cpp_services/protobuf
    ${CMAKE_SOURCE_DIR}/cpp_services
)

if(MSVC)
    target_compile_options(gb_proto PRIVATE /bigobj)
endif()

conan_link_libraries(gb_proto PUBLIC)
