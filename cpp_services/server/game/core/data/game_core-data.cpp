module;
#include <bsoncxx/builder/basic/document.hpp>
#include <bsoncxx/builder/basic/kvp.hpp>
#include <bsoncxx/types.hpp>
#include <chrono>
#include <cstdint>
#include <exception>
#include <string>
#include <utility>

#include <stdexcept>
#include <optional>
#include <bsoncxx/array/value.hpp>
#include <bsoncxx/document/value.hpp>
#include <asio.hpp>
#include <asio/error.hpp>
#include <atomic>
#include <map>
#include <vector>
#include <functional>
#include <memory>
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

int64_t ReadInt(const bsoncxx::document::view& v, const char* key, int64_t fallback)
{
    auto it = v.find(key);
    if (it == v.end())
        return fallback;
    switch (it->type())
    {
    case bsoncxx::type::k_int32:  return it->get_int32().value;
    case bsoncxx::type::k_int64:  return it->get_int64().value;
    case bsoncxx::type::k_double: return static_cast<int64_t>(it->get_double().value);
    default:                      return fallback;
    }
}

PlayerDataResult ParseDoc(const bsoncxx::document::value& doc)
{
    const auto view = doc.view();
    PlayerDataResult r;
    r.code   = 0;
    r.exists = true;
    r.level  = static_cast<int>(ReadInt(view, "level", 0));
    r.exp    = ReadInt(view, "exp", 0);
    return r;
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
            try
            {
                done(ParseDoc(*doc));
            }
            catch (const std::exception& e)
            {
                done(ErrorResult(2, std::string("parse player_data failed: ") + e.what()));
            }
        });
}

void MongoPlayerDataStore::Save(uint64_t player_id, int level, int64_t exp, Done done)
{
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
        kvp("$set", make_document(kvp("player_id", key),
                                  kvp("level", bsoncxx::types::b_int32{level}),
                                  kvp("exp", bsoncxx::types::b_int64{exp}),
                                  kvp("updated_at", bsoncxx::types::b_int64{now}))),
        kvp("$setOnInsert",
            make_document(kvp("created_at", bsoncxx::types::b_int64{now}))));

    mgr->AsyncUpsert(
        PlayerDataDb(), kPlayerDataCollection, std::move(filter), std::move(update),
        [done = std::move(done), level, exp](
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
            done(r);
        });
}

} // namespace gb::game
