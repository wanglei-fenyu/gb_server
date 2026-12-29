#include "gb_base_prelude.h"
import gb.base.config;

#pragma once
// ============================================================================
// tests/common/config_fixture.h — 统一配置体系的测试夹具
//
// 在临时目录里写 config.yml 与 .env，并把 ConfigLoader 指过去；
// 析构时恢复为项目自带的 resource/config 配置并清理临时目录。
// ============================================================================
#include "common/test_common.h"


#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

namespace testutil
{

class ConfigFixture
{
public:
    ConfigFixture(const std::string& yml, const std::string& env)
    {
        dir_ = std::filesystem::temp_directory_path() /
               ("gb_cfg_fix_" +
                std::to_string(static_cast<long long>(
                    std::chrono::steady_clock::now().time_since_epoch().count())));
        std::filesystem::create_directories(dir_);
        yml_path_ = (dir_ / "config.yml").string();
        env_path_ = (dir_ / ".env").string();
        WriteYml(yml);
        WriteEnv(env);
        loader_ = gb::config::ConfigLoader::Instance();
        loader_->SetPaths(yml_path_, env_path_);
        loader_->SetInstanceId(1);
    }

    ~ConfigFixture()
    {
        // 复原到项目自带配置，避免单例残留影响其它套件
        const auto root = ProjectRoot() / "resource" / "config";
        loader_->SetPaths((root / "config.yml").string(), (root / ".env").string());
        loader_->SetInstanceId(1);
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    void WriteYml(const std::string& content) const { Write(yml_path_, content); }
    void WriteEnv(const std::string& content) const { Write(env_path_, content); }

    bool Load(std::string& err)
    {
        loader_->SetPaths(yml_path_, env_path_);
        return loader_->Load(err);
    }

    gb::config::ConfigLoader* Loader() const { return loader_; }

private:
    static void Write(const std::string& path, const std::string& content)
    {
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    }

    std::filesystem::path       dir_;
    std::string                 yml_path_;
    std::string                 env_path_;
    gb::config::ConfigLoader*   loader_ = nullptr;
};

/// 最小可用配置：端口分块参数 + 服务类型表 + 实例表 + 常用段；测试可整体替换或字符串追加。
inline std::string MinimalConfigYml()
{
    return R"yml(bind_ip: "${GB_BIND_IP}"
port_stride: 100
port_bases:
  tcp: 11000
  http: 20000
  admin: 30000
  go_http: 18000
service_types:
  1: { name: db,      kind: cpp, kinds: [tcp, http, admin] }
  2: { name: game,    kind: cpp, kinds: [tcp, admin] }
  3: { name: scene,   kind: cpp, kinds: [tcp, admin] }
  4: { name: gateway, kind: cpp, kinds: [tcp, admin] }
  5: { name: login,   kind: go,  kinds: [go_http] }
  6: { name: mail,    kind: go,  kinds: [go_http] }
  7: { name: chat,    kind: go,  kinds: [go_http] }
instances:
  db:      [1]
  game:    [1]
  scene:   [1]
  gateway: [1]
  login:   [1]
  mail:    [1]
  chat:    [1]
admin:
  token: "${GB_ADMIN_TOKEN}"
pgsql:
  host: "${GB_PG_HOST}"
  port: "5432"
  user: "fys"
  password: "${GB_PG_PASSWORD}"
  database: "mydb"
redis:
  host: "${GB_REDIS_HOST}"
  port: "6379"
  password: "${GB_REDIS_PASSWORD}"
session:
  ttl_sec: 86400
log:
  level: info
  dir: logs
  console: true
  async: true
  max_size_mb: 100
  max_files: 10
lua:
  watch: false
  debug: false
  dir: ../script
)yml";
}

inline std::string MinimalEnv()
{
    return R"env(GB_BIND_IP=127.0.0.1
GB_ADMIN_TOKEN=0123456789abcdef
GB_PG_HOST=192.168.31.186
GB_PG_PASSWORD=pg-test-secret
GB_REDIS_HOST=127.0.0.1
GB_REDIS_PASSWORD=redis-test-secret
)env";
}

} // namespace testutil
