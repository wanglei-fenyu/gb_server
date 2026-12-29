module;
#include <glaze/glaze.hpp>
#include <charconv>

#include <string>
#include <vector>
#include <utility>
#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <asio/steady_timer.hpp>
#include <hiredis/hiredis.h>
#include <hiredis/async.h>
#include <memory>
#include <atomic>
#include <cmath>
#include <functional>
#include <unordered_map>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <async_simple/coro/Lazy.h>
#include <mutex>
module gb.middleware.redis;
import gb.base.define;
import gb.base.log;
import gb.net.base;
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

std::string SliceDirectory::HashKey(const std::string& cluster)
{
    return cluster + ":slices";
}

std::string SliceDirectory::Field(uint64_t slice_id)
{
    return std::to_string(slice_id);
}

uint64_t SliceDirectory::SliceIdFromField(const std::string& field)
{
    if (field.empty())
        return 0;
    uint64_t id = 0;
    const auto [ptr, ec] = std::from_chars(field.data(), field.data() + field.size(), id);
    if (ec != std::errc{} || ptr != field.data() + field.size() || id == 0)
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
