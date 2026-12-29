module;
#include <yaml-cpp/yaml.h>
#include <limits>

#include <string>
#include <map>
#include <set>
#include <utility>
#include <cstdint>
#include <asio.hpp>
#include <asio/error.hpp>
#include <vector>
module gb.contracts;
import gb.base.config;
import gb.base.misc;
namespace gb::net
{

namespace
{

template <typename T>
T Get(const YAML::Node& parent, const char* key, T fallback)
{
    YAML::Node v = parent[key];
    if (!v || !v.IsScalar())
        return fallback;
    try
    {
        return v.as<T>();
    }
    catch (const YAML::Exception&)
    {
        return fallback;
    }
}

std::string Describe(const MessageEntry& e)
{
    return "name=" + e.name + " segment=" + std::to_string(e.segment) +
           " index=" + std::to_string(e.index);
}

} // namespace

void MessageCatalog::Clear()
{
    stride_            = 0;
    entries_.clear();
    by_type_.clear();
    by_name_.clear();
    protected_.clear();
    blacklist_types_.clear();
    blacklist_segments_.clear();
}

bool MessageCatalog::Load(const std::string& path, std::string& err)
{
    Clear();

    YAML::Node root;
    try
    {
        root = YAML::LoadFile(path);
    }
    catch (const YAML::Exception& e)
    {
        err = "message_ids.yml 解析失败 (" + path + "): " + e.what();
        return false;
    }
    if (!root || !root.IsMap())
    {
        err = "message_ids.yml 根节点必须是映射: " + path;
        return false;
    }

    stride_ = Get<int>(root, "message_stride", 10000);
    if (stride_ < 2 || stride_ > 1000000)
    {
        err = "message_ids.yml: message_stride 非法 " + std::to_string(stride_) +
              "（应为 2..1000000）";
        return false;
    }

    if (YAML::Node prot = root["protected"]; prot && prot.IsSequence())
    {
        for (const auto& v : prot)
        {
            try
            {
                protected_.insert(v.as<uint32_t>());
            }
            catch (const YAML::Exception&)
            {
                err = "message_ids.yml: protected 含非整数值";
                return false;
            }
        }
    }

    YAML::Node msgs = root["messages"];
    if (!msgs || !msgs.IsSequence())
    {
        err = "message_ids.yml: messages 必须是序列: " + path;
        return false;
    }

    for (const auto& m : msgs)
    {
        MessageEntry e;
        e.segment      = Get<int>(m, "segment", -1);
        e.index        = Get<int>(m, "index", -1);
        e.name         = Get<std::string>(m, "name", "");
        e.proto        = Get<std::string>(m, "proto", "");
        e.transport    = Get<std::string>(m, "transport", "internal");
        e.app          = Get<std::string>(m, "app", "");
        e.subject      = Get<std::string>(m, "subject", "");
        e.group_scoped = Get<bool>(m, "group_scoped", false);
        e.deprecated   = Get<bool>(m, "deprecated", false);

        if (e.name.empty())
        {
            err = "message_ids.yml: 存在缺少 name 的条目";
            return false;
        }
        if (e.segment < 0)
        {
            err = "message_ids.yml: " + Describe(e) + " 缺少或非法的 segment";
            return false;
        }
        if (e.index < 1 || e.index >= stride_)
        {
            err = "message_ids.yml: " + Describe(e) + " 的 index 越界（应为 1.." +
                  std::to_string(stride_ - 1) + "）";
            return false;
        }
        const std::int64_t wide = static_cast<std::int64_t>(e.segment) * stride_ + e.index;
        if (wide < 0 || wide > static_cast<std::int64_t>(std::numeric_limits<uint32_t>::max()))
        {
            err = "message_ids.yml: " + Describe(e) + " 计算出的 type 超出 uint32";
            return false;
        }
        e.type = static_cast<uint32_t>(wide);

        if (by_type_.count(e.type))
        {
            err = "message_ids.yml: 编号重复 type=" + std::to_string(e.type) +
                  "（" + entries_[by_type_[e.type]].name + " 与 " + e.name + "）";
            return false;
        }
        if (by_name_.count(e.name))
        {
            err = "message_ids.yml: name 重复 " + e.name;
            return false;
        }
        by_type_[e.type]  = entries_.size();
        by_name_[e.name]  = entries_.size();
        entries_.push_back(std::move(e));
    }

    for (uint32_t t : protected_)
    {
        if (!by_type_.count(t))
        {
            err = "message_ids.yml: protected 中的编号 " + std::to_string(t) +
                  " 未在 messages 登记";
            return false;
        }
    }
    return true;
}

const MessageEntry* MessageCatalog::Find(uint32_t type) const
{
    const auto it = by_type_.find(type);
    return it == by_type_.end() ? nullptr : &entries_[it->second];
}

const MessageEntry* MessageCatalog::FindByName(const std::string& name) const
{
    const auto it = by_name_.find(name);
    return it == by_name_.end() ? nullptr : &entries_[it->second];
}

int MessageCatalog::SegmentOf(uint32_t type) const
{
    return stride_ > 0 ? static_cast<int>(type / static_cast<uint32_t>(stride_)) : -1;
}

bool MessageCatalog::ValidateRoutes(const std::set<std::string>& known_apps,
                                   std::string& err, int internal_segment_max) const
{
    // 每段位取第一条作为基准，后续同段位条目必须完全一致：
    // 段位路由规则（transport / app / subject / group_scoped）只能有一套。
    std::map<int, const MessageEntry*> first_of_segment;
    for (const auto& e : entries_)
    {
        if (e.segment < internal_segment_max || e.deprecated)
            continue;
        if (e.transport != "tcp" && e.transport != "nats" && e.transport != "direct")
        {
            err = "message_ids.yml: " + Describe(e) +
                  " 的 transport='" + e.transport + "' 非法（跨进程段位需为 tcp/nats/direct）";
            return false;
        }
        if (e.app.empty() || (!known_apps.empty() && !known_apps.count(e.app)))
        {
            err = "message_ids.yml: " + Describe(e) +
                  " 的 app='" + e.app + "' 未在 config.yml service_types 登记";
            return false;
        }
        if (e.transport == "nats" && e.subject.empty())
        {
            err = "message_ids.yml: " + Describe(e) + " 走 nats 必须配 subject";
            return false;
        }
        if (e.transport == "direct" && !e.subject.empty())
        {
            err = "message_ids.yml: " + Describe(e) + " 走 direct 时 gate 不转发，不能配 subject";
            return false;
        }
        auto [it, inserted] = first_of_segment.emplace(e.segment, &e);
        if (inserted)
            continue;
        const MessageEntry& a = *it->second;
        if (a.transport != e.transport || a.app != e.app ||
            a.subject != e.subject || a.group_scoped != e.group_scoped)
        {
            err = "message_ids.yml: 段位 " + std::to_string(e.segment) + " 内 " +
                  a.name + " 与 " + e.name +
                  " 的 transport/app/subject/group_scoped 不一致";
            return false;
        }
    }
    return true;
}

bool MessageCatalog::ApplyBlacklist(const std::set<uint32_t>& types,
                                    const std::set<int>& segments,
                                    std::string& err)
{
    for (uint32_t t : types)
    {
        if (protected_.count(t))
        {
            err = "blacklist: 编号 " + std::to_string(t) + " 属于 protected，禁止拉黑";
            return false;
        }
    }
    for (int seg : segments)
    {
        for (uint32_t t : protected_)
        {
            if (SegmentOf(t) == seg)
            {
                err = "blacklist: 段位 " + std::to_string(seg) +
                      " 含 protected 编号，禁止整段拉黑";
                return false;
            }
        }
    }
    blacklist_types_    = types;
    blacklist_segments_ = segments;
    return true;
}

bool MessageCatalog::IsBlacklisted(uint32_t type) const
{
    if (blacklist_types_.count(type))
        return true;
    return stride_ > 0 && blacklist_segments_.count(SegmentOf(type)) > 0;
}

bool MessageCatalog::IsProtected(uint32_t type) const
{
    return protected_.count(type) > 0;
}

} // namespace gb::net
