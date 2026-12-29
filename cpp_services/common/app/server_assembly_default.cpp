#include "gb_base_prelude.h"
import gb.base.config;
import gb.base.log;

#include "app/server_assembly_default.h"
#include "app/server_app.h"
#include "contracts/app_types.h"
#include "middleware/mongodb/mongo_config_loader.h"
#include "middleware/mongodb/mongo_manager.h"
#include "middleware/nats/nats_manager.h"
#include "middleware/postgres/register_postgresql.h"
#include "middleware/redis/register_redis.h"

#include <utility>

namespace gb::assembly
{

bool DefaultServerAssembly::OnPreInit(ServerApp& /*app*/, std::string& err)
{
    // MongoDB（可选）：配置了 mongodb.host 才建连；未配置（host 为空）时不建连，
    // Lua 侧仍可自行 mongo.Connect；连接失败则启动失败。
    std::string mongo_host;
    std::string mongo_err;
    if (gb::config::ConfigLoader::Instance()->GetString("mongodb.host", mongo_host, mongo_err, false) &&
        !mongo_host.empty())
    {
        gb::MongoConfig mongo_cfg;
        if (!gb::LoadMongoConfig(mongo_cfg, mongo_err))
        {
            err = "invalid mongodb config: " + mongo_err;
            return false;
        }
        if (!gb::MongoManager::Instance()->Init(mongo_cfg, mongo_err))
        {
            err = "mongodb init failed: " + mongo_err;
            return false;
        }
    }
    return true;
}

void DefaultServerAssembly::OnServicesReady(ServerApp& app)
{
    auto* loader = gb::config::ConfigLoader::Instance();
    std::string err;

    // NATS：所有 C++ 服务统一连接（外部依赖不可达只告警，不阻断启动）
    std::string nats_url;
    if (loader->GetString("nats.url", nats_url, err, false) && !nats_url.empty())
    {
        if (const int rc = gb::NatsManager::Instance()->Connect(nats_url); rc != 0)
            gb::log::Warn(std::source_location::current(), "ServerApp: NATS 连接失败 url={} code={}", nats_url, rc);
        else
            gb::log::Info(std::source_location::current(), "ServerApp: NATS connected url={}", nats_url);
    }
    else
    {
        gb::log::Warn(std::source_location::current(), "ServerApp: nats.url 未配置，跳过 NATS 连接");
    }

    // etcd：结构化注册（lease + keepalive + 组键），失败只告警
    std::string etcd_url;
    if (!loader->GetString("etcd.url", etcd_url, err, false) || etcd_url.empty())
    {
        gb::log::Warn(std::source_location::current(), "ServerApp: etcd.url 未配置，跳过服务注册");
        return;
    }
    gb::ServiceRegistry::Options opts;
    opts.etcd_url = etcd_url;
    opts.ttl_sec  = 10;
    if (!registry_.Start(opts, err))
    {
        gb::log::Warn(std::source_location::current(), "ServerApp: {}", err);
        return;
    }

    const APP_TYPE app_type = app.GetAppType();
    gb::ServiceInstance inst;
    inst.service  = AppTypeMgr::Instance()->GetAppName(app_type);
    inst.app_type = app_type;
    inst.instance = loader->InstanceId();
    // 分组与权重由启动参数声明：只有 game / gateway 参与分组；权重只有 game 生效。
    const bool grouped = (app_type == APP_GAME || app_type == APP_GATEWAY);
    inst.group = grouped ? app.Group() : -1;

    // 每个服务按 service_types.kinds 填齐自己的地址字段（统一为 host:port，
    // 与 Go 侧一致）；没有该类端点就留空串，不写假地址。
    auto fill_addr = [&](gb::config::EndpointKind kind, std::string& out) {
        // 未在 service_types.kinds 声明的端点直接留空（如 game 无 http），
        // 不做可选探测以免把「未声明」误报成配置错误日志。
        if (!loader->HasEndpointKind(static_cast<int>(app_type), kind))
            return;
        std::pair<std::string, std::string> ep;
        std::string ep_err;
        if (AppTypeMgr::Instance()->TryGetServerIpPort(app_type, kind, ep, ep_err))
            out = ep.first + ":" + ep.second;
    };
    fill_addr(gb::config::EndpointKind::Tcp, inst.tcp_addr);
    fill_addr(gb::config::EndpointKind::Kcp, inst.kcp_addr);
    fill_addr(gb::config::EndpointKind::Http, inst.http_addr);
    fill_addr(gb::config::EndpointKind::Admin, inst.admin_addr);
    // capacity 只对 game 有意义（玩家容量选址），其它服务保持 0，避免把
    // capacity_per_game 撒到 db / scene / gateway 上造成语义不一致。
    if (app_type == APP_GAME)
    {
        inst.capacity = app.Runtime().player_route.capacity_per_game;
        inst.weight   = app.Weight();
    }
    if (!registry_.Register(inst, err))
        gb::log::Warn(std::source_location::current(), "ServerApp: {}", err);
    else
        gb::log::Info(std::source_location::current(), "ServerApp: etcd registered {}[{}] group={} weight={} tcp={} kcp={} http={} admin={}",
                 inst.service, inst.instance, inst.group, inst.weight,
                 inst.tcp_addr, inst.kcp_addr, inst.http_addr, inst.admin_addr);
}

void DefaultServerAssembly::OnWorkersStarted(ServerApp& /*app*/)
{
    // 所有 shard 槽位登记完毕后再建立进程级 NATS 分片订阅，避免启动窗口丢消息。
    gb::NatsManager::Instance()->ActivateSharded();
}

void DefaultServerAssembly::OnStopEndpoints(ServerApp& /*app*/)
{
    // 阶段 1：先取消中间件在共享 IO 池上的异步连接/定时器等常驻工作，
    // 否则这些在途操作会阻止 IO 线程排干（直到超时强制停止，可能留下持锁线程）
    ::CloseRedisPool();
    ::ClosePgConnection();
    ::CloseMongo();
}

void DefaultServerAssembly::OnRelease(ServerApp& /*app*/)
{
    registry_.Stop();
    // 释放 NATS 订阅/处理器引用（此时各 Worker 已退出、Lua 状态仍存活）
    gb::NatsManager::Instance()->Disconnect();
}

} // namespace gb::assembly
