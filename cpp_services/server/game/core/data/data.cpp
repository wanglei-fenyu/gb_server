module;
#include <bsoncxx/builder/basic/document.hpp>
#include <bsoncxx/builder/basic/kvp.hpp>
#include <bsoncxx/types.hpp>
#include <chrono>
#include <cstdint>
#include <exception>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <glaze/glaze.hpp>
#include <glaze/bson.hpp>

#include <stdexcept>
#include <optional>
#include <bsoncxx/array/value.hpp>
#include <bsoncxx/document/value.hpp>
#include <asio.hpp>
#include <asio/error.hpp>
#include <atomic>
#include <map>
#include <functional>
#include <memory>
#include <type_traits>
module gb.server.game.core;
import gb.base.config;
import gb.middleware.etcd;
import gb.middleware.mongodb;
namespace gb::game
{

namespace
{

using bsoncxx::builder::basic::kvp;
using bsoncxx::builder::basic::make_document;

int64_t NowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string PidKey(uint64_t player_id)
{
    return std::to_string(player_id);
}

PlayerDataResult ErrorResult(int code, std::string message)
{
    PlayerDataResult r;
    r.code    = code;
    r.message = std::move(message);
    return r;
}

// ============================================================================
// BSON 编解码（glaze）
//
// 读取时关闭 unknown-key 严格校验：文档里还有 player_id / created_at / updated_at / _id
// 等存储层字段，以及未来版本可能新增的字段；只取 PlayerData 声明的字段。
// 缺失字段由 glaze 保留结构体默认值（level=1, exp=0）。
// ============================================================================
constexpr glz::opts kPlayerDataReadOpts{.error_on_unknown_keys = false};

// ============================================================================
// 增量 diff：按字段名反射当前值与基线，只把变化的叶子生成 $set 项。
//
// 规则：
//   - 标量/字符串/枚举：字段路径 → 新值（顶层即字段名，嵌套结构用点号路径）；
//   - 嵌套结构体：递归展开，只有变化的叶子进入 $set（未变化的兄弟字段不写）；
//   - 容器（vector/map 等）不支持增量：整体替换语义需另外设计，遇到会在编译期报错，
//     提示扩展本函数（避免悄无声息地写错/漏写）。
// ============================================================================
template <typename T>
void AppendLeaf(bsoncxx::builder::basic::document& patch, const std::string& path, const T& value)
{
    using U = std::remove_cvref_t<T>;
    if constexpr (std::is_same_v<U, bool>)
    {
        patch.append(kvp(path, bsoncxx::types::b_bool{value}));
    }
    else if constexpr (std::is_enum_v<U>)
    {
        AppendLeaf(patch, path, static_cast<std::underlying_type_t<U>>(value));
    }
    else if constexpr (std::is_integral_v<U>)
    {
        if constexpr (sizeof(U) <= 4)
            patch.append(kvp(path, bsoncxx::types::b_int32{static_cast<std::int32_t>(value)}));
        else
            patch.append(kvp(path, bsoncxx::types::b_int64{static_cast<std::int64_t>(value)}));
    }
    else if constexpr (std::is_floating_point_v<U>)
    {
        patch.append(kvp(path, bsoncxx::types::b_double{static_cast<double>(value)}));
    }
    else if constexpr (std::is_same_v<U, std::string>)
    {
        patch.append(kvp(path, bsoncxx::types::b_string{value}));
    }
    else
    {
        static_assert(!sizeof(U),
                      "PlayerData 增量 diff 暂不支持该字段类型（容器等请扩展 AppendLeaf/DiffAggregate，"
                      "或确认字段是否需要持久化）");
    }
}

template <typename T>
void DiffAggregate(const T& current, const T& baseline, const std::string& prefix,
                   bsoncxx::builder::basic::document& patch, bool& changed);

template <typename T>
void EmitLeafField(const std::string& key, const T& cur, const T& base, const std::string& prefix,
                   bsoncxx::builder::basic::document& patch, bool& changed)
{
    using U = std::remove_cvref_t<T>;
    if (cur == base)
        return;
    const std::string path = prefix.empty() ? key : prefix + "." + key;
    if constexpr (!std::is_same_v<U, std::string> && glz::reflectable<U>)
    {
        DiffAggregate(cur, base, path, patch, changed);
    }
    else
    {
        AppendLeaf(patch, path, cur);
        changed = true;
    }
}

template <typename T, std::size_t... I>
void DiffFields(const T& current, const T& baseline, const std::string& prefix,
                bsoncxx::builder::basic::document& patch, bool& changed, std::index_sequence<I...>)
{
    // to_tie 需要非 const 引用；拷贝开销只涉及小结构体，且仅在落库时执行。
    T cur  = current;
    T base = baseline;
    auto cur_tie  = glz::to_tie(cur);
    auto base_tie = glz::to_tie(base);
    ((EmitLeafField(std::string(glz::reflect<T>::keys[I]), glz::get<I>(cur_tie), glz::get<I>(base_tie),
                    prefix, patch, changed)),
     ...);
}

template <typename T>
void DiffAggregate(const T& current, const T& baseline, const std::string& prefix,
                   bsoncxx::builder::basic::document& patch, bool& changed)
{
    DiffFields(current, baseline, prefix, patch, changed,
               std::make_index_sequence<glz::reflect<T>::size>{});
}

/// 完整字段写入文档（用于“文档尚不存在”的首次插入；语义等价于 $set 全量字段）。
template <typename T, std::size_t... I>
void FullFields(const T& current, bsoncxx::builder::basic::document& patch, std::index_sequence<I...>)
{
    T cur = current;
    auto tie = glz::to_tie(cur);
    ((AppendLeaf(patch, std::string(glz::reflect<T>::keys[I]), glz::get<I>(tie))), ...);
}

std::optional<bsoncxx::document::value> BuildSetDoc(const PlayerData& current,
                                                    const PlayerData& baseline,
                                                    bool force_full,
                                                    int64_t updated_at_ms,
                                                    bool& changed,
                                                    std::string& err)
{
    changed = false;
    err.clear();
    try
    {
        bsoncxx::builder::basic::document patch;
        bool any = false;
        if (force_full)
        {
            FullFields(current, patch, std::make_index_sequence<glz::reflect<PlayerData>::size>{});
            any = true;
        }
        else
        {
            DiffAggregate(current, baseline, "", patch, any);
        }
        if (!any)
            return std::nullopt;
        if (updated_at_ms > 0)
            patch.append(kvp("updated_at", bsoncxx::types::b_int64{updated_at_ms}));
        changed = true;
        return patch.extract();
    }
    catch (const std::exception& e)
    {
        err = std::string("build player_data patch failed: ") + e.what();
        return std::nullopt;
    }
}

} // namespace

std::string PlayerDataDb()
{
    return gb::config::ClusterScoped("game", '_');
}

bool ValidatePlayerData(int level, int64_t exp, std::string& err)
{
    if (level < 1 || level > 10000)
    {
        err = "invalid level (expected 1..10000)";
        return false;
    }
    if (exp < 0)
    {
        err = "invalid exp (must be >= 0)";
        return false;
    }
    return true;
}

bool EnsurePlayerDataSchema(std::string& err)
{
    auto* mgr = MongoManager::Instance();
    if (!mgr || !mgr->IsInitialized())
    {
        err = "mongodb not initialized";
        return false;
    }

    // createIndex 在集合不存在时会同时创建集合；唯一索引保证 player_id 不重复。
    MongoIndexSpec spec(make_document(kvp("player_id", 1)), "uniq_player_id", true, false);
    auto st = mgr->SyncCreateIndex(PlayerDataDb(), kPlayerDataCollection, std::move(spec));
    if (!st.ok())
    {
        err = st.message;
        return false;
    }
    return true;
}

// ============================================================================
// 内存态与 diff 辅助
// ============================================================================

void PlayerDataState::CreateDefault()
{
    current_  = PlayerData{};
    baseline_ = PlayerData{};
}

void PlayerDataState::LoadPersisted(const PlayerData& persisted)
{
    current_  = persisted;
    baseline_ = persisted;
}

bool PlayerDataState::Dirty() const
{
    return !ChangedPlayerDataFields(current_, baseline_).empty();
}

std::vector<std::string> ChangedPlayerDataFields(const PlayerData& current, const PlayerData& baseline)
{
    std::vector<std::string> fields;
    PlayerData cur  = current;
    PlayerData base = baseline;
    auto cur_tie    = glz::to_tie(cur);
    auto base_tie   = glz::to_tie(base);
    [&]<std::size_t... I>(std::index_sequence<I...>) {
        auto collect = [&]<std::size_t J>() {
            if (glz::get<J>(cur_tie) != glz::get<J>(base_tie))
                fields.emplace_back(std::string(glz::reflect<PlayerData>::keys[J]));
        };
        (collect.template operator()<I>(), ...);
    }(std::make_index_sequence<glz::reflect<PlayerData>::size>{});
    return fields;
}

bool EncodePlayerDataBson(const PlayerData& data, std::string& bson, std::string& err)
{
    bson.clear();
    err.clear();
    try
    {
        // 按值传参：glaze 的 bson 顶层要求对象/映射/数组，PlayerData 是聚合体。
        PlayerData copy = data;
        const auto ec = glz::write_bson(copy, bson);
        if (ec)
        {
            err = "encode player_data bson failed";
            bson.clear();
            return false;
        }
        return true;
    }
    catch (const std::exception& e)
    {
        err = std::string("encode player_data bson failed: ") + e.what();
        bson.clear();
        return false;
    }
}

bool DecodePlayerDataBson(const std::string& bson, PlayerData& data, std::string& err)
{
    err.clear();
    if (bson.empty())
    {
        err = "empty player_data document";
        return false;
    }
    try
    {
        PlayerData out{};
        const std::string_view view(bson.data(), bson.size());
        const auto ec = glz::read_bson<kPlayerDataReadOpts>(out, view);
        if (ec)
        {
            err = "invalid player_data bson";
            return false;
        }
        // 存档里可能包含旧值/损坏值：读出来先校验范围，绝不把非法值当默认值继续用。
        if (!ValidatePlayerData(out.level, out.exp, err))
            return false;
        data = out;
        return true;
    }
    catch (const std::exception& e)
    {
        err = std::string("decode player_data bson failed: ") + e.what();
        return false;
    }
}

bool BuildPlayerDataSetPatch(const PlayerData& current, const PlayerData& baseline,
                             std::string& bson, bool& changed, std::string& err)
{
    bson.clear();
    changed = false;
    auto doc = BuildSetDoc(current, baseline, false, 0, changed, err);
    if (!err.empty())
        return false;
    if (!doc)
        return true;
    const auto view = doc->view();
    bson.assign(reinterpret_cast<const char*>(view.data()), view.length());
    return true;
}

// ============================================================================
// MongoDB 实现
// ============================================================================

void MongoPlayerDataStore::Load(uint64_t player_id, Done done)
{
    auto* mgr = MongoManager::Instance();
    if (!mgr || !mgr->IsInitialized())
    {
        done(ErrorResult(2, "mongodb not initialized"));
        return;
    }

    auto filter = make_document(kvp("player_id", PidKey(player_id)));
    MongoFindOptions opts;
    mgr->AsyncFindOne(
        PlayerDataDb(), kPlayerDataCollection, std::move(filter), std::move(opts),
        [done = std::move(done)](MongoStatus st,
                                 std::optional<bsoncxx::document::value> doc) {
            if (!st.ok())
            {
                done(ErrorResult(2, st.message.empty() ? "mongodb error" : st.message));
                return;
            }
            if (!doc)
            {
                PlayerDataResult r;
                r.code   = 0;
                r.exists = false;
                done(r);
                return;
            }
            const auto view = doc->view();
            const std::string raw(reinterpret_cast<const char*>(view.data()), view.length());
            PlayerData parsed;
            std::string err;
            if (!DecodePlayerDataBson(raw, parsed, err))
            {
                done(ErrorResult(2, err));
                return;
            }
            PlayerDataResult r;
            r.code   = 0;
            r.exists = true;
            r.level  = parsed.level;
            r.exp    = parsed.exp;
            done(r);
        });
}

void MongoPlayerDataStore::SavePatch(uint64_t player_id, const PlayerData& current,
                                     const PlayerData& baseline, bool force, Done done)
{
    std::string err;
    bool changed = false;
    auto patch_doc = BuildSetDoc(current, baseline, force, NowMs(), changed, err);
    if (!err.empty())
    {
        done(ErrorResult(2, err));
        return;
    }

    // 无变化且不要求首插：不访问 Mongo，直接成功（changed=false）。
    if (!patch_doc)
    {
        PlayerDataResult r;
        r.code    = 0;
        r.exists  = true;
        r.level   = current.level;
        r.exp     = current.exp;
        r.changed = false;
        r.created = false;
        done(r);
        return;
    }

    auto* mgr = MongoManager::Instance();
    if (!mgr || !mgr->IsInitialized())
    {
        done(ErrorResult(2, "mongodb not initialized"));
        return;
    }

    const std::string key = PidKey(player_id);
    const int64_t     now = NowMs();
    auto filter = make_document(kvp("player_id", key));
    auto update = make_document(
        kvp("$set", patch_doc->view()),
        kvp("$setOnInsert", make_document(kvp("player_id", key),
                                          kvp("created_at", bsoncxx::types::b_int64{now}))));

    mgr->AsyncUpsert(
        PlayerDataDb(), kPlayerDataCollection, std::move(filter), std::move(update),
        [done = std::move(done), level = current.level, exp = current.exp, changed](
            MongoStatus st, MongoUpdateResult res) {
            if (!st.ok())
            {
                done(ErrorResult(2, st.message.empty() ? "mongodb error" : st.message));
                return;
            }
            PlayerDataResult r;
            r.code    = 0;
            r.exists  = true;
            r.level   = level;
            r.exp     = exp;
            r.created = res.upserted;
            r.changed = changed;
            done(r);
        });
}

} // namespace gb::game
