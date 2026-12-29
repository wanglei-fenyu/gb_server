// ============================================================================
// tests/unit/middleware/service_directory_test.cpp — 线程安全服务目录快照单测
// ============================================================================
#include "common/test_common.h"

#include "middleware/etcd/etcd_manager.h"
#include "middleware/etcd/service_directory.h"

#include <string>
#include <vector>

using gb::ServiceDirectory;
using gb::ServiceInstance;

namespace
{

std::string JsonOf(const std::string& service, int app_type, int instance, int group,
                   int load = 0, const std::string& tcp = "")
{
    ServiceInstance inst;
    inst.service  = service;
    inst.app_type = app_type;
    inst.instance = instance;
    inst.group    = group;
    inst.tcp_addr = tcp;
    inst.load     = load;
    std::string out;
    REQUIRE(gb::EncodeServiceInstance(inst, out));
    return out;
}

} // namespace

TEST_CASE("service_directory 快照排序与过滤", "[unit]")
{
    ServiceDirectory dir(gb::ServicePrefix("game"));
    dir.ApplyPut(gb::ServiceKey("game", 2), JsonOf("game", 2, 2, 1, 30, "10.0.0.2:11201"));
    dir.ApplyPut(gb::ServiceKey("game", 1), JsonOf("game", 2, 1, 2, 10, "10.0.0.1:11200"));
    dir.ApplyPut(gb::ServiceKey("gateway", 1), JsonOf("gateway", 4, 1, 1, 0, "10.0.0.3:11400"));

    // 顺序：按 group → service → instance
    const auto all = dir.Instances();
    REQUIRE(all.size() == 3);
    CHECK(all[0].service == "game");   // group=1, service 字典序 game < gateway
    CHECK(all[0].group == 1);
    CHECK(all[0].instance == 2);
    CHECK(all[1].service == "gateway");
    CHECK(all[1].group == 1);
    CHECK(all[1].instance == 1);
    CHECK(all[2].service == "game");
    CHECK(all[2].group == 2);

    // 按服务过滤
    const auto games = dir.Instances("game");
    REQUIRE(games.size() == 2);
    CHECK(games[0].instance == 2);
    CHECK(games[1].instance == 1);

    // 按组过滤（不限服务）
    const auto group1 = dir.Instances("", 1);
    REQUIRE(group1.size() == 2);
    CHECK(group1[0].service == "game");
    CHECK(group1[1].service == "gateway");

    // 服务 + 组
    const auto group2_games = dir.Instances("game", 2);
    REQUIRE(group2_games.size() == 1);
    CHECK(group2_games[0].instance == 1);
    CHECK(dir.Instances("gateway", 2).empty());
}

TEST_CASE("service_directory 增删改实时反映到快照", "[unit]")
{
    ServiceDirectory dir(gb::ServicePrefix("gateway"));
    dir.ApplyPut(gb::GroupKey(1, "gateway", 1),
                 JsonOf("gateway", 4, 1, 1, 0, "10.0.0.1:11400"));
    auto gates = dir.Instances("gateway", 1);
    REQUIRE(gates.size() == 1);
    CHECK(gates[0].tcp_addr == "10.0.0.1:11400");

    // 同 key 重写只更新不重复（扩缩容 / 地址变化）
    dir.ApplyPut(gb::GroupKey(1, "gateway", 1),
                 JsonOf("gateway", 4, 1, 1, 0, "10.0.0.9:11400"));
    gates = dir.Instances("gateway", 1);
    REQUIRE(gates.size() == 1);
    CHECK(gates[0].tcp_addr == "10.0.0.9:11400");

    // 新增第二台
    dir.ApplyPut(gb::GroupKey(1, "gateway", 2),
                 JsonOf("gateway", 4, 2, 1, 0, "10.0.0.9:11401"));
    CHECK(dir.Instances("gateway", 1).size() == 2);

    // 非法值等同于下线
    dir.ApplyPut(gb::GroupKey(1, "gateway", 2), "broken");
    CHECK(dir.Instances("gateway", 1).size() == 1);

    // 删除（etcd 租约过期 / 实例下线）
    dir.ApplyDelete(gb::GroupKey(1, "gateway", 1));
    CHECK(dir.Instances("gateway", 1).empty());

    // 清空
    dir.ApplyPut(gb::GroupKey(1, "gateway", 1),
                 JsonOf("gateway", 4, 1, 1, 0, "10.0.0.1:11400"));
    dir.Stop();
    CHECK(dir.Instances().empty());
}

TEST_CASE("service_directory 未连接 etcd / 空前缀时启动失败", "[unit]")
{
    std::string err;
    ServiceDirectory empty("");
    CHECK_FALSE(empty.Start(err));
    CHECK(err.find("前缀") != std::string::npos);

    ServiceDirectory dir(gb::ServicePrefix("game"));
    if (!gb::EtcdManager::Instance()->IsConnected())
    {
        err.clear();
        CHECK_FALSE(dir.Start(err));
        CHECK(err.find("etcd") != std::string::npos);
        CHECK_FALSE(dir.Started());
    }
}
