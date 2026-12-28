#include "middleware/etcd/slice_directory.h"

#include <glaze/glaze.hpp>

#include <charconv>

namespace gb
{

uint64_t SliceId::Compose(SliceType type, uint64_t scope, uint64_t local)
{
    return (static_cast<uint64_t>(type) << (kScopeBits + kLocalBits)) |
           ((scope & kScopeMask) << kLocalBits) |
           (local & kLocalMask);
}

SliceType SliceId::TypeOf(uint64_t id)
{
    return static_cast<SliceType>(id >> (kScopeBits + kLocalBits));
}

uint64_t SliceId::ScopeOf(uint64_t id)
{
    return (id >> kLocalBits) & kScopeMask;
}

uint64_t SliceId::LocalOf(uint64_t id)
{
    return id & kLocalMask;
}

bool SliceId::IsKnownType(uint32_t type)
{
    return type >= static_cast<uint32_t>(SliceType::WorldRegion) &&
           type <= static_cast<uint32_t>(SliceType::Match);
}

std::string SliceDirectory::Key(uint64_t slice_id)
{
    return std::string(kKeyPrefix) + std::to_string(slice_id);
}

uint64_t SliceDirectory::SliceIdFromKey(const std::string& key)
{
    const std::string prefix(kKeyPrefix);
    if (key.size() <= prefix.size() || key.compare(0, prefix.size(), prefix) != 0)
        return 0;
    const std::string tail = key.substr(prefix.size());
    if (tail.empty() || tail.find('/') != std::string::npos)
        return 0;
    uint64_t id = 0;
    const auto [ptr, ec] = std::from_chars(tail.data(), tail.data() + tail.size(), id);
    if (ec != std::errc{} || ptr != tail.data() + tail.size() || id == 0)
        return 0;
    return id;
}

bool SliceDirectory::Encode(const SliceRoute& in, std::string& out)
{
    out.clear();
    return !glz::write_json(in, out);
}

bool SliceDirectory::Decode(const std::string& json, SliceRoute& out)
{
    auto parsed = glz::read_json<SliceRoute>(json);
    if (!parsed)
        return false;
    out = std::move(*parsed);
    return out.slice_id > 0 && out.scene_instance > 0 && !out.kcp_addr.empty();
}

void SliceDirectory::ApplyPut(const std::string& key, const std::string& value)
{
    const uint64_t id = SliceIdFromKey(key);
    if (id == 0)
        return;
    SliceRoute route;
    if (!Decode(value, route) || route.slice_id != id)
    {
        // 非法值或键与值里的片 ID 不一致，等同删除，避免脏归属留在快照里。
        routes_.erase(id);
        return;
    }
    routes_[id] = std::move(route);
}

void SliceDirectory::ApplyDelete(const std::string& key)
{
    const uint64_t id = SliceIdFromKey(key);
    if (id != 0)
        routes_.erase(id);
}

void SliceDirectory::Clear()
{
    routes_.clear();
}

const SliceRoute* SliceDirectory::Lookup(uint64_t slice_id) const
{
    auto it = routes_.find(slice_id);
    return it == routes_.end() ? nullptr : &it->second;
}

int SliceDirectory::PickIndex(uint64_t slice_id, const std::vector<SceneCandidate>& candidates)
{
    if (candidates.empty())
        return -1;
    return static_cast<int>(slice_id % candidates.size());
}

const SceneCandidate* SliceDirectory::At(const std::vector<SceneCandidate>& candidates, int index)
{
    if (index < 0 || static_cast<size_t>(index) >= candidates.size())
        return nullptr;
    return &candidates[static_cast<size_t>(index)];
}

} // namespace gb
