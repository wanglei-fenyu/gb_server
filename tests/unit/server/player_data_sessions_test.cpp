#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

import gb.server.game.core;

// ============================================================================
// tests/unit/server/player_data_sessions_test.cpp — 玩家数据缓存/写队列状态机
//
// 用 fake store 手动控制 Load / SavePatch 的完成顺序（含乱序、旧回调晚到），
// 覆盖：并发加载合并、旧加载/旧保存不落到新 epoch、旧 epoch 请求被拒、
//       epoch 精确淘汰、写串行与合并、失败回退与继续、加载失败可重试。
// ============================================================================

using namespace gb::game;

namespace
{

/// 手动完成的 fake store：记录每次调用并把 Done 留给测试决定何时、以何结果触发。
class ManualStore : public IPlayerDataStore
{
public:
    struct LoadCall
    {
        uint64_t player_id{0};
        Done     done;
    };
    struct SaveCall
    {
        uint64_t   player_id{0};
        PlayerData current;
        PlayerData baseline;
        bool       force{false};
        Done       done;
    };

    std::vector<LoadCall> loads;
    std::vector<SaveCall> saves;

    void Load(uint64_t player_id, Done done) override
    {
        loads.push_back(LoadCall{player_id, std::move(done)});
    }

    void SavePatch(uint64_t player_id, const PlayerData& current, const PlayerData& baseline,
                   bool force, Done done) override
    {
        saves.push_back(SaveCall{player_id, current, baseline, force, std::move(done)});
    }

    void CompleteLoad(std::size_t index, int code, bool exists, int level, int64_t exp)
    {
        REQUIRE(index < loads.size());
        auto done             = std::move(loads[index].done);
        loads[index].done     = nullptr;
        REQUIRE(done);
        PlayerDataResult r;
        r.code    = code;
        r.message = code == 0 ? "" : "mongo load failed";
        r.exists  = exists;
        r.level   = level;
        r.exp     = exp;
        done(r);
    }

    void CompleteSave(std::size_t index, int code, bool created, bool changed)
    {
        REQUIRE(index < saves.size());
        auto done             = std::move(saves[index].done);
        saves[index].done     = nullptr;
        REQUIRE(done);
        PlayerDataResult r;
        r.code    = code;
        r.message = code == 0 ? "" : "mongo save failed";
        r.exists  = code == 0;
        r.level   = saves[index].current.level;
        r.exp     = saves[index].current.exp;
        r.created = created;
        r.changed = changed;
        done(r);
    }
};

/// 同步 Post：存储回调在 CompleteX 里内联执行（与真实 Worker::Post 的线程归属语义一致，
/// 只是不跨线程；多个回调的顺序仍由测试控制）。
std::shared_ptr<PlayerDataSessions> MakeSessions(std::shared_ptr<ManualStore> store)
{
    PlayerDataSessions::PostProvider provider = []() -> PlayerDataSessions::Post {
        return [](std::function<void()> fn) { fn(); };
    };
    return std::make_shared<PlayerDataSessions>(std::move(store), std::move(provider));
}

struct GetRecord
{
    PlayerDataEntry* entry{nullptr};
    int              code{-2};
    std::string      message;
    int              calls{0};

    PlayerDataSessions::GetDone Make()
    {
        return [this](PlayerDataEntry* e, int c, const std::string& m) {
            entry   = e;
            code    = c;
            message = m;
            ++calls;
        };
    }
};

struct SetRecord
{
    int         code{-2};
    std::string message;
    int         level{0};
    int64_t     exp{0};
    bool        created{false};
    bool        changed{false};
    int         calls{0};

    PlayerDataSessions::SetDone Make()
    {
        return [this](int c, const std::string& m, int l, int64_t e, bool cr, bool ch) {
            code    = c;
            message = m;
            level   = l;
            exp     = e;
            created = cr;
            changed = ch;
            ++calls;
        };
    }
};

/// 加载并完成一次已存在存档的 Get，返回后缓存里是该 epoch 的已加载条目。
void LoadExisting(ManualStore& store, PlayerDataSessions& sessions, uint64_t epoch, int level,
                  int64_t exp)
{
    GetRecord rec;
    sessions.Get(1001, epoch, rec.Make());
    REQUIRE(rec.calls == 0);
    const std::size_t load_index = store.loads.size() - 1;
    store.CompleteLoad(load_index, 0, true, level, exp);
    REQUIRE(rec.calls == 1);
    REQUIRE(rec.code == kPlayerDataOk);
    REQUIRE(rec.entry != nullptr);
    CHECK(rec.entry->epoch == epoch);
    CHECK(rec.entry->exists);
}

GamePlayer MakePlayer(uint64_t player_id, uint64_t epoch)
{
    GamePlayer p;
    p.player_id     = player_id;
    p.username      = "u" + std::to_string(player_id);
    p.epoch         = epoch;
    p.group         = 1;
    p.game_instance = 1;
    p.gate_addr     = "127.0.0.1:11401";
    return p;
}

} // namespace

TEST_CASE("player_data_sessions: 并发 Get 合并为一次加载，命中缓存不再打存储", "[unit][game][player_data]")
{
    auto store    = std::make_shared<ManualStore>();
    auto sessions = MakeSessions(store);

    GetRecord a;
    GetRecord b;
    sessions->Get(1001, 7, a.Make());
    sessions->Get(1001, 7, b.Make());
    REQUIRE(store->loads.size() == 1); // 同一 epoch 的并发 Get 只发一次 Load
    CHECK(a.calls == 0);
    CHECK(b.calls == 0);
    CHECK(sessions->Peek(1001) != nullptr); // 加载中的占位条目

    store->CompleteLoad(0, 0, true, 12, 345);
    CHECK(a.calls == 1);
    CHECK(b.calls == 1);
    CHECK(a.code == kPlayerDataOk);
    CHECK(b.code == kPlayerDataOk);
    REQUIRE(a.entry != nullptr);
    REQUIRE(b.entry != nullptr);
    CHECK(a.entry == b.entry);
    CHECK(a.entry->epoch == 7);
    CHECK(a.entry->generation > 0);
    CHECK(a.entry->write_version == 0);
    CHECK(a.entry->exists);
    CHECK(a.entry->state.Current().level == 12);
    CHECK(a.entry->state.Current().exp == 345);
    CHECK(sessions->Size() == 1);

    GetRecord hit;
    sessions->Get(1001, 7, hit.Make());
    CHECK(hit.calls == 1);
    CHECK(hit.code == kPlayerDataOk);
    CHECK(hit.entry == a.entry);
    CHECK(store->loads.size() == 1);
}

TEST_CASE("player_data_sessions: 旧 epoch 加载晚到不得覆盖/串给新 epoch", "[unit][game][player_data]")
{
    auto store    = std::make_shared<ManualStore>();
    auto sessions = MakeSessions(store);

    GetRecord old_get;
    GetRecord new_get;
    sessions->Get(1001, 7, old_get.Make());
    REQUIRE(store->loads.size() == 1);

    // 加载期间新 epoch 到来：旧等待者立即按 Stale 失败，新 epoch 另发加载。
    sessions->Get(1001, 8, new_get.Make());
    REQUIRE(store->loads.size() == 2);
    CHECK(old_get.calls == 1);
    CHECK(old_get.code == kPlayerDataStale);
    CHECK(old_get.entry == nullptr);
    CHECK(new_get.calls == 0);

    store->CompleteLoad(1, 0, true, 20, 200);
    CHECK(new_get.calls == 1);
    CHECK(new_get.code == kPlayerDataOk);
    REQUIRE(new_get.entry != nullptr);
    const uint64_t new_generation = new_get.entry->generation;
    CHECK(new_get.entry->epoch == 8);
    CHECK(new_get.entry->state.Current().level == 20);

    // 旧加载随后才完成：结果被丢弃，不覆盖 epoch=8 的条目，也不会再回调旧请求。
    store->CompleteLoad(0, 0, true, 5, 5);
    CHECK(old_get.calls == 1);
    CHECK(old_get.entry == nullptr);
    const PlayerDataEntry* current = sessions->Peek(1001);
    REQUIRE(current != nullptr);
    CHECK(current->epoch == 8);
    CHECK(current->generation == new_generation);
    CHECK(current->state.Current().level == 20);
    CHECK(current->state.Current().exp == 200);
    CHECK(sessions->Size() == 1);
}

TEST_CASE("player_data_sessions: 旧 epoch 的 Get/Set 被拒且不影响新缓存", "[unit][game][player_data]")
{
    auto store    = std::make_shared<ManualStore>();
    auto sessions = MakeSessions(store);
    LoadExisting(*store, *sessions, 8, 20, 200);
    const PlayerDataEntry* before = sessions->Peek(1001);
    REQUIRE(before != nullptr);

    GetRecord stale_get;
    sessions->Get(1001, 7, stale_get.Make());
    CHECK(stale_get.calls == 1);
    CHECK(stale_get.code == kPlayerDataStale);
    CHECK(stale_get.entry == nullptr);

    SetRecord stale_set;
    sessions->Set(1001, 7, 99, 999, stale_set.Make());
    CHECK(stale_set.calls == 1);
    CHECK(stale_set.code == kPlayerDataStale);
    CHECK(stale_set.level == 0);
    CHECK(stale_set.exp == 0);

    CHECK(store->saves.empty());
    CHECK(store->loads.size() == 1);
    CHECK(sessions->Peek(1001) == before);
    CHECK(before->epoch == 8);
    CHECK(before->write_version == 0);
    CHECK(before->state.Current().level == 20);
    CHECK(before->state.Current().exp == 200);
}

TEST_CASE("player_data_sessions: 淘汰只匹配对应 epoch（旧 epoch 离线不清新缓存）", "[unit][game][player_data]")
{
    auto store    = std::make_shared<ManualStore>();
    auto sessions = MakeSessions(store);
    LoadExisting(*store, *sessions, 8, 20, 200);

    // 旧 epoch（如延迟到达的离线通知）不得淘汰新 epoch 的缓存。
    CHECK_FALSE(sessions->Evict(1001, 7));
    REQUIRE(sessions->Peek(1001) != nullptr);
    CHECK(sessions->Peek(1001)->epoch == 8);
    CHECK(sessions->Peek(1001)->state.Current().level == 20);

    // 精确匹配才淘汰。
    CHECK(sessions->Evict(1001, 8));
    CHECK(sessions->Peek(1001) == nullptr);
    CHECK(sessions->Size() == 0);

    // epoch==0 表示无条件淘汰（兼容未携带 epoch 的旧通知）。
    LoadExisting(*store, *sessions, 9, 30, 300);
    CHECK(sessions->Evict(1001, 0));
    CHECK(sessions->Peek(1001) == nullptr);
}

TEST_CASE("player_data_sessions: 加载期间被淘汰后，晚到加载不得复活条目", "[unit][game][player_data]")
{
    auto store    = std::make_shared<ManualStore>();
    auto sessions = MakeSessions(store);

    GetRecord rec;
    sessions->Get(1001, 7, rec.Make());
    REQUIRE(store->loads.size() == 1);
    const uint64_t old_generation = sessions->Peek(1001)->generation;

    CHECK(sessions->Evict(1001, 7));
    CHECK(rec.calls == 1);
    CHECK(rec.code == kPlayerDataStale);
    CHECK(rec.entry == nullptr);
    CHECK(sessions->Peek(1001) == nullptr);

    // 旧 Load 晚到：不得重新插入/返回条目。
    store->CompleteLoad(0, 0, true, 12, 345);
    CHECK(sessions->Peek(1001) == nullptr);
    CHECK(sessions->Size() == 0);
    CHECK(rec.calls == 1);

    // 之后的请求重新加载，使用新 generation。
    GetRecord again;
    sessions->Get(1001, 7, again.Make());
    REQUIRE(store->loads.size() == 2);
    REQUIRE(sessions->Peek(1001) != nullptr);
    CHECK(sessions->Peek(1001)->generation != old_generation);
    store->CompleteLoad(1, 0, true, 3, 30);
    CHECK(again.calls == 1);
    CHECK(again.code == kPlayerDataOk);
    REQUIRE(again.entry != nullptr);
    CHECK(again.entry->state.Current().level == 3);
}

TEST_CASE("player_data_sessions: 加载失败不缓存，下一次请求可重试", "[unit][game][player_data]")
{
    auto store    = std::make_shared<ManualStore>();
    auto sessions = MakeSessions(store);

    GetRecord first;
    sessions->Get(1001, 7, first.Make());
    REQUIRE(store->loads.size() == 1);
    store->CompleteLoad(0, 2, false, 0, 0);
    CHECK(first.calls == 1);
    CHECK(first.code == kPlayerDataStoreError);
    CHECK(first.message == "mongo load failed");
    CHECK(first.entry == nullptr);
    CHECK(sessions->Peek(1001) == nullptr);
    CHECK(sessions->Size() == 0);

    GetRecord second;
    sessions->Get(1001, 7, second.Make());
    REQUIRE(store->loads.size() == 2);
    store->CompleteLoad(1, 0, true, 4, 40);
    CHECK(second.calls == 1);
    CHECK(second.code == kPlayerDataOk);
    REQUIRE(second.entry != nullptr);
    CHECK(second.entry->state.Current().level == 4);
    CHECK(second.entry->state.Current().exp == 40);
}

TEST_CASE("player_data_sessions: 无存储实现时返回 store_unavailable", "[unit][game][player_data]")
{
    auto sessions = MakeSessions(nullptr);
    GetRecord get;
    sessions->Get(1001, 7, get.Make());
    CHECK(get.calls == 1);
    CHECK(get.code == kPlayerDataStoreUnavailable);
    CHECK(get.entry == nullptr);

    SetRecord set;
    sessions->Set(1001, 7, 5, 10, set.Make());
    CHECK(set.calls == 1);
    CHECK(set.code == kPlayerDataStoreUnavailable);
    CHECK(sessions->Peek(1001) == nullptr);
}

TEST_CASE("player_data_sessions: 写请求串行合并，旧保存不覆盖新值且各自回包", "[unit][game][player_data]")
{
    auto store    = std::make_shared<ManualStore>();
    auto sessions = MakeSessions(store);
    LoadExisting(*store, *sessions, 7, 1, 0);

    SetRecord s1;
    sessions->Set(1001, 7, 5, 10, s1.Make());
    REQUIRE(store->saves.size() == 1);
    CHECK(store->saves[0].current.level == 5);
    CHECK(store->saves[0].current.exp == 10);
    CHECK(store->saves[0].baseline.level == 1); // 基线是上次成功落库值
    CHECK(store->saves[0].baseline.exp == 0);
    CHECK_FALSE(store->saves[0].force);
    CHECK(sessions->SaveInFlight(1001));
    CHECK(s1.calls == 0);
    CHECK(sessions->Peek(1001)->write_version == 1);
    CHECK(sessions->Peek(1001)->state.Current().level == 5); // 期望值立即生效

    // 在途期间连续两次 Set：不并发发 SavePatch，只更新期望值排队。
    SetRecord s2;
    SetRecord s3;
    sessions->Set(1001, 7, 6, 20, s2.Make());
    sessions->Set(1001, 7, 7, 30, s3.Make());
    CHECK(store->saves.size() == 1);
    CHECK(sessions->Peek(1001)->write_version == 3);
    CHECK(sessions->Peek(1001)->state.Current().level == 7);
    CHECK(sessions->Peek(1001)->state.Current().exp == 30);
    CHECK(s1.calls == 0);
    CHECK(s2.calls == 0);
    CHECK(s3.calls == 0);

    // 同一玩家的 Get 看到已接受的最新期望值。
    GetRecord mid_get;
    sessions->Get(1001, 7, mid_get.Make());
    CHECK(mid_get.calls == 1);
    CHECK(mid_get.code == kPlayerDataOk);
    REQUIRE(mid_get.entry != nullptr);
    CHECK(mid_get.entry->state.Current().level == 7);
    CHECK(mid_get.entry->state.Current().exp == 30);

    // 第一笔保存成功：只回 s1；基线推进到 {5,10}；再用最新期望 {7,30} 发下一笔。
    store->CompleteSave(0, 0, false, true);
    CHECK(s1.calls == 1);
    CHECK(s1.code == kPlayerDataOk);
    CHECK(s1.level == 5);
    CHECK(s1.exp == 10);
    CHECK_FALSE(s1.created);
    CHECK(s1.changed);
    CHECK(s2.calls == 0);
    CHECK(s3.calls == 0);
    REQUIRE(store->saves.size() == 2);
    CHECK(store->saves[1].current.level == 7);
    CHECK(store->saves[1].current.exp == 30);
    CHECK(store->saves[1].baseline.level == 5);
    CHECK(store->saves[1].baseline.exp == 10);
    CHECK(sessions->SaveInFlight(1001));

    // 第二笔成功：覆盖的两条排队请求各自按自己的 level/exp 回包。
    store->CompleteSave(1, 0, true, true);
    CHECK(s2.calls == 1);
    CHECK(s2.code == kPlayerDataOk);
    CHECK(s2.level == 6);
    CHECK(s2.exp == 20);
    CHECK(s2.created);
    CHECK(s2.changed);
    CHECK(s3.calls == 1);
    CHECK(s3.code == kPlayerDataOk);
    CHECK(s3.level == 7);
    CHECK(s3.exp == 30);
    CHECK(s3.created);

    CHECK_FALSE(sessions->SaveInFlight(1001));
    const PlayerDataEntry* entry = sessions->Peek(1001);
    REQUIRE(entry != nullptr);
    CHECK(entry->exists);
    CHECK(entry->write_version == 3);
    CHECK(entry->state.Current().level == 7);
    CHECK(entry->state.Current().exp == 30);
    CHECK(entry->state.Baseline().level == 7);
    CHECK(entry->state.Baseline().exp == 30);
    CHECK_FALSE(entry->state.Dirty());
}

TEST_CASE("player_data_sessions: 保存失败回退基线并继续排队的最新写入", "[unit][game][player_data]")
{
    auto store    = std::make_shared<ManualStore>();
    auto sessions = MakeSessions(store);
    LoadExisting(*store, *sessions, 7, 1, 0);

    SetRecord s1;
    sessions->Set(1001, 7, 5, 10, s1.Make());
    SetRecord s2;
    SetRecord s3;
    sessions->Set(1001, 7, 6, 20, s2.Make());
    sessions->Set(1001, 7, 7, 30, s3.Make());
    REQUIRE(store->saves.size() == 1);

    // 第一笔失败：s1 报存储错误；内存态回退到基线，但排队的更新继续用最新值重试。
    store->CompleteSave(0, 2, false, false);
    CHECK(s1.calls == 1);
    CHECK(s1.code == kPlayerDataStoreError);
    CHECK(s1.message == "mongo save failed");
    CHECK(s1.level == 0);
    CHECK(s1.exp == 0);
    CHECK_FALSE(s1.created);
    CHECK_FALSE(s1.changed);
    CHECK(s2.calls == 0);
    CHECK(s3.calls == 0);
    REQUIRE(store->saves.size() == 2);
    CHECK(store->saves[1].current.level == 7); // 最新期望值
    CHECK(store->saves[1].current.exp == 30);
    CHECK(store->saves[1].baseline.level == 1); // 基线未被失败保存推进
    CHECK(store->saves[1].baseline.exp == 0);

    const PlayerDataEntry* entry = sessions->Peek(1001);
    REQUIRE(entry != nullptr);
    CHECK(entry->state.Current().level == 7);
    CHECK(entry->state.Baseline().level == 1);
    CHECK(entry->write_version == 3);

    store->CompleteSave(1, 0, false, true);
    CHECK(s2.calls == 1);
    CHECK(s2.code == kPlayerDataOk);
    CHECK(s2.level == 6);
    CHECK(s2.exp == 20);
    CHECK(s3.calls == 1);
    CHECK(s3.code == kPlayerDataOk);
    CHECK(s3.level == 7);
    CHECK(s3.exp == 30);
    entry = sessions->Peek(1001);
    REQUIRE(entry != nullptr);
    CHECK(entry->state.Current().level == 7);
    CHECK(entry->state.Baseline().level == 7);
    CHECK_FALSE(entry->state.Dirty());
}

TEST_CASE("player_data_sessions: 旧代次保存在途时新 epoch 加载等待，旧结果不落新缓存", "[unit][game][player_data]")
{
    auto store    = std::make_shared<ManualStore>();
    auto sessions = MakeSessions(store);
    LoadExisting(*store, *sessions, 1, 1, 0);
    const uint64_t old_generation = sessions->Peek(1001)->generation;

    SetRecord s1;
    sessions->Set(1001, 1, 5, 10, s1.Make());
    REQUIRE(store->saves.size() == 1);
    CHECK(sessions->SaveInFlight(1001));

    // 新 epoch 到来：旧代次缓存/请求立即按 stale 结束；旧保存在途，新加载被挂起。
    GetRecord g2;
    sessions->Get(1001, 2, g2.Make());
    CHECK(s1.calls == 1);
    CHECK(s1.code == kPlayerDataStale);
    CHECK(g2.calls == 0);
    CHECK(store->loads.size() == 1); // epoch=2 的 Load 尚未发出
    const PlayerDataEntry* placeholder = sessions->Peek(1001);
    REQUIRE(placeholder != nullptr);
    CHECK(placeholder->epoch == 2);
    CHECK(placeholder->generation != old_generation);
    CHECK(placeholder->write_version == 0);
    CHECK(placeholder->state.Current().level == 1);

    // 旧保存完成：不得改成 epoch=2 的缓存；之后才真正发出新加载。
    store->CompleteSave(0, 0, false, true);
    CHECK(s1.calls == 1);
    REQUIRE(store->loads.size() == 2);
    CHECK(sessions->Peek(1001)->epoch == 2);
    CHECK(sessions->Peek(1001)->write_version == 0);
    CHECK(sessions->Peek(1001)->state.Current().level == 1);
    CHECK_FALSE(sessions->Peek(1001)->exists);

    // 新加载读到旧保存落库后的值。
    store->CompleteLoad(1, 0, true, 5, 10);
    CHECK(g2.calls == 1);
    CHECK(g2.code == kPlayerDataOk);
    REQUIRE(g2.entry != nullptr);
    CHECK(g2.entry->epoch == 2);
    CHECK(g2.entry->generation == placeholder->generation);
    CHECK(g2.entry->state.Current().level == 5);
    CHECK(g2.entry->state.Current().exp == 10);
    CHECK(g2.entry->state.Baseline().level == 5);
}

TEST_CASE("player_data_sessions: 保存在途时被淘汰，重建条目仍等待旧写完成且旧结果不落缓存", "[unit][game][player_data]")
{
    auto store    = std::make_shared<ManualStore>();
    auto sessions = MakeSessions(store);
    LoadExisting(*store, *sessions, 1, 1, 0);

    SetRecord s1;
    sessions->Set(1001, 1, 5, 10, s1.Make());
    REQUIRE(store->saves.size() == 1);

    // 离线淘汰：缓存立即释放，该请求按 stale 失败；在途写保留闸门。
    CHECK(sessions->Evict(1001, 1));
    CHECK(s1.calls == 1);
    CHECK(s1.code == kPlayerDataStale);
    CHECK(sessions->Peek(1001) == nullptr);
    CHECK(sessions->SaveInFlight(1001));

    // 同一 epoch 重新请求：分配新 generation，Load 等旧写完成后再发。
    GetRecord g;
    sessions->Get(1001, 1, g.Make());
    CHECK(g.calls == 0);
    CHECK(store->loads.size() == 1);
    REQUIRE(sessions->Peek(1001) != nullptr);
    const uint64_t new_generation = sessions->Peek(1001)->generation;
    CHECK(new_generation != 0);

    store->CompleteSave(0, 0, false, true);
    REQUIRE(store->loads.size() == 2);
    CHECK(sessions->Peek(1001)->generation == new_generation);
    CHECK_FALSE(sessions->Peek(1001)->exists); // 旧保存没有把新条目改成已存在/新值

    store->CompleteLoad(1, 0, true, 5, 10);
    CHECK(g.calls == 1);
    CHECK(g.code == kPlayerDataOk);
    REQUIRE(g.entry != nullptr);
    CHECK(g.entry->generation == new_generation);
    CHECK(g.entry->state.Current().level == 5);
    CHECK(g.entry->state.Current().exp == 10);
}

TEST_CASE("player_data_sessions: 旧 epoch 离线不淘汰新缓存，当前 epoch 离线才淘汰", "[unit][game][player_data]")
{
    auto store    = std::make_shared<ManualStore>();
    auto sessions = MakeSessions(store);
    LoadExisting(*store, *sessions, 20, 7, 70);

    PlayerTable table;
    std::string err;
    REQUIRE(table.Add(MakePlayer(1001, 20), err));

    // 旧连接（epoch=10）的离线通知被 PlayerTable 判为 stale；handler 只在 Removed 时调用
    // EvictPlayerData，因此这里不调用 Evict，新会话（epoch=20）的缓存必须保留。
    CHECK(RemovePlayerOnOffline(table, 1001, 10) == OfflineOutcome::StaleEpoch);
    REQUIRE(sessions->Peek(1001) != nullptr);
    CHECK(sessions->Peek(1001)->epoch == 20);
    CHECK(sessions->Peek(1001)->state.Current().level == 7);

    // 当前 epoch 的离线通知：PlayerTable 移除成功，用被移除的 epoch 精确淘汰缓存。
    const GamePlayer* current = table.Find(1001);
    REQUIRE(current != nullptr);
    const uint64_t removed_epoch = current->epoch;
    CHECK(RemovePlayerOnOffline(table, 1001, 20) == OfflineOutcome::Removed);
    CHECK(sessions->Evict(1001, removed_epoch));
    CHECK(sessions->Peek(1001) == nullptr);
}
