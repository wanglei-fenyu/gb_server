module;
#include <source_location>
#include <sstream>
#include <utility>

#include <string>
#include <vector>
#include <memory>
#include <mutex>
#include <map>
#include <asio.hpp>
#include <asio/error.hpp>
#include <cstdint>
#include <functional>
#include <set>
module gb.server.db.core;
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
import gb.middleware.etcd;
import gb.middleware.postgres;
import gb.middleware.redis;
import gb.net.base;
namespace gb::db
{

namespace
{

std::string FormatWeights(const std::map<int, int>& weights)
{
    std::ostringstream os;
    os << "[";
    bool first = true;
    for (const auto& [group, weight] : weights)
    {
        if (!first)
            os << ", ";
        first = false;
        os << group << ":" << weight;
    }
    os << "]";
    return os.str();
}

} // namespace

std::map<int, int> GroupWeightsFromGames(const std::vector<gb::ServiceInstance>& games)
{
    std::map<int, int> weights;
    for (const auto& inst : games)
    {
        if (inst.service != "game" || inst.instance <= 0 || inst.group < 1)
            continue;
        const int w = inst.weight > 0 ? inst.weight : 1;
        weights[inst.group] += w;
    }
    return weights;
}

DynamicGroupRing::DynamicGroupRing(std::shared_ptr<gb::PlayerPicker>     picker,
                                   std::shared_ptr<gb::ServiceDirectory> games,
                                   int                                    virtual_nodes)
    : picker_(std::move(picker)), games_(std::move(games)), virtual_nodes_(virtual_nodes)
{
}

bool DynamicGroupRing::Sync(std::string* err)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!picker_ || !games_)
    {
        if (err)
            *err = "group_ring not initialized";
        return false;
    }

    const auto weights = GroupWeightsFromGames(games_->Instances("game"));
    if (initialized_ && weights == weights_)
        return true;

    if (weights.empty())
    {
        picker_->Clear();
        if (!weights_.empty() || !initialized_)
            gb::log::Info(std::source_location::current(), "DynamicGroupRing: 无在线 game，选组环已清空");
        weights_      = {};
        initialized_  = true;
        return true;
    }

    if (virtual_nodes_ < 1)
    {
        if (err)
            *err = "group_ring: virtual_nodes 非法 " + std::to_string(virtual_nodes_);
        return false;
    }
    std::string init_err;
    if (!picker_->Init(weights, virtual_nodes_, init_err))
    {
        if (err)
            *err = init_err;
        gb::log::Warn(std::source_location::current(), "DynamicGroupRing: 重建选组环失败: {} weights={}", init_err,
                 FormatWeights(weights));
        return false;
    }
    gb::log::Info(std::source_location::current(), "DynamicGroupRing: 在线 game 组权重变更 {}（virtual_nodes={}）",
             FormatWeights(weights), virtual_nodes_);
    weights_     = weights;
    initialized_ = true;
    return true;
}

std::map<int, int> DynamicGroupRing::Weights() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return weights_;
}

} // namespace gb::db
