from conan import ConanFile
from conan.tools.cmake import cmake_layout
from conan.tools.files import copy as conan_copy

class GBServer(ConanFile):
    name = "gbserver"
    version = "0.1.0"

    generators = "CMakeToolchain","CMakeDeps"
    settings = "os", "compiler", "build_type", "arch"
    # 仅 Linux 启用 mimalloc 全局接管：Conan 默认 mimalloc/*:override=False
    # （MI_OVERRIDE=OFF），静态库即使链接也不会覆盖系统分配器；开启后静态库
    # 在链接器层面定义 malloc/free/realloc 与 operator new/delete 覆盖 glibc，
    # 业务代码无需显式调用 mi_*。Windows 不引入 mimalloc，避免随 exe 分发 DLL。
    # 需要关闭时（如 ASan 构建）可命令行覆盖：-o "mimalloc/*:override=False"
    #
    # mongo-cxx-driver：polyfill=std 避开 Boost 依赖（C++17 即可）；mongo-c-driver
    # 关闭 snappy/zstd/icu/srv 以压缩源码构建耗时，只保留 basic 驱动 + OpenSSL 认证。
    default_options = {
        "mimalloc/*:override": True,
        "mongo-cxx-driver/*:polyfill": "std",
        "mongo-cxx-driver/*:shared": False,
        "mongo-cxx-driver/*:with_ssl": True,
        "mongo-c-driver/*:with_snappy": False,
        "mongo-c-driver/*:with_zstd": False,
        "mongo-c-driver/*:with_icu": False,
        "mongo-c-driver/*:srv": False,
    }

    def layout(self):
        cmake_layout(self)

    def requirements(self):
        self.requires("spdlog/1.15.0")
        self.requires("asio/1.38.2")
        self.requires("protobuf/6.33.5")
        self.requires("grpc/1.82.0")
        self.requires("openssl/3.0.13")        
        self.requires("zlib/1.3.1")           
        self.requires("async_simple/1.4")
        self.requires("concurrentqueue/1.0.5")
        self.requires("lua/5.4.6")
        if self.settings.os != "Windows":
            self.requires("mimalloc/2.1.2")
        self.requires("glaze/7.8.4")
        self.requires("pugixml/1.16")
        self.requires("sol2/3.5.0")
        self.requires("cxxopts/3.3.1")
        self.requires("hiredis/1.3.0")
        self.requires("libpq/17.7")
        self.requires("catch2/3.15.0")
        self.requires("cnats/3.12.0")
        self.requires("kcp/2.1.1")
        self.requires("etcd-cpp-apiv3/0.15.4")
        self.requires("argon2/20190702")
        self.requires("yaml-cpp/0.8.0")
        self.requires("mongo-cxx-driver/4.6.2")

    def build_requirements(self):
        self.tool_requires("protobuf/6.33.5")

    def generate(self):
        protobuf = self.dependencies["protobuf"]
        if protobuf:
            conan_copy(self, "protoc", dst=self.source_folder + "/tools", src=protobuf.package_folder + "/bin")
            conan_copy(self, "protoc.exe", dst=self.source_folder + "/tools", src=protobuf.package_folder + "/bin")